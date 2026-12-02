#include "sstable.hpp"

#include "encoding.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace lsmkv::sst {
namespace {

using encoding::Append;
using encoding::Crc32c;
using encoding::Decode;

constexpr std::string_view kMagic = "LSMKVSST";
constexpr std::uint32_t kVersion = 1;
constexpr std::size_t kFooterSize = 48;
constexpr std::size_t kTargetBlockSize = 4096;
constexpr std::size_t kRecordHeader = 17;
constexpr std::size_t kChecksumSize = 4;
constexpr std::size_t kMaxPayload = 64 * 1024 * 1024;
constexpr std::uint32_t kBloomVersion = 1;
constexpr std::uint32_t kBloomProbes = 7;
constexpr std::size_t kBloomHeader = 8;

[[noreturn]] void BadTable(const std::filesystem::path& path,
                          const char* reason, std::uint64_t offset) {
    throw std::runtime_error("SSTable " + path.string() + " at offset " +
                             std::to_string(offset) + ": " + reason);
}

std::string ReadAt(std::istream& file, const std::filesystem::path& path,
                   std::uint64_t offset, std::uint64_t length) {
    if (offset > static_cast<std::uint64_t>((std::numeric_limits<std::streamoff>::max)()) ||
        length > static_cast<std::uint64_t>((std::numeric_limits<std::streamsize>::max)()) ||
        length > std::string().max_size()) {
        BadTable(path, "unsupported read size", offset);
    }
    std::string bytes(static_cast<std::size_t>(length), '\0');
    file.seekg(static_cast<std::streamoff>(offset));
    if (!file || !file.read(bytes.data(), static_cast<std::streamsize>(length))) {
        BadTable(path, "could not read expected bytes", offset);
    }
    return bytes;
}

bool ValidChecksum(std::string_view bytes) {
    if (bytes.size() < kChecksumSize) {
        return false;
    }
    const auto offset = bytes.size() - kChecksumSize;
    return Crc32c(bytes.substr(0, offset)) == Decode<std::uint32_t>(bytes, offset);
}

void AddChecksum(std::string& bytes) {
    Append(bytes, Crc32c(bytes));
}

std::uint64_t Hash(std::string_view key) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char byte : key) {
        hash = (hash ^ byte) * 1099511628211ULL;
    }
    // Mix the two halves before using them for double hashing.
    hash ^= hash >> 33;
    hash *= 0xff51afd7ed558ccdULL;
    hash ^= hash >> 33;
    hash *= 0xc4ceb9fe1a85ec53ULL;
    return hash ^ (hash >> 33);
}

template <class Test>
bool ProbeBits(std::uint64_t hash, std::size_t bytes, Test test) {
    const auto bit_count = static_cast<std::uint64_t>(bytes) * 8;
    const std::uint64_t delta = (hash >> 32) | 1;
    std::uint64_t bit = static_cast<std::uint32_t>(hash) % bit_count;
    for (std::uint32_t probe = 0; probe < kBloomProbes; ++probe) {
        if (!test(static_cast<std::size_t>(bit / 8), 1U << (bit % 8))) {
            return false;
        }
        bit = (bit + delta) % bit_count;
    }
    return true;
}

std::size_t BloomPayloadSize(std::size_t count) {
    // Ten bits per key rounded to bytes, with at least 64 bits.
    return (std::max)(std::size_t{8}, count + count / 4 + (count % 4 != 0));
}

std::size_t EntrySize(const Entry& entry) {
    return kRecordHeader + entry.key.size() + (entry.value ? entry.value->size() : 0);
}

}  // namespace

Table::Table(const std::filesystem::path& path) : path_(path) {
    std::ifstream file(path_, std::ios::binary | std::ios::ate);
    if (!file) {
        BadTable(path_, "could not open file", 0);
    }
    const auto size = static_cast<std::streamoff>(file.tellg());
    if (size < static_cast<std::streamoff>(kFooterSize)) {
        BadTable(path_, "missing footer", 0);
    }
    file_size_ = static_cast<std::uint64_t>(size);
    const auto footer_offset = file_size_ - kFooterSize;
    const auto footer = ReadAt(file, path_, footer_offset, kFooterSize);
    if (!footer.starts_with(kMagic) || !ValidChecksum(footer) ||
        Decode<std::uint32_t>(footer, 8) != kVersion) {
        BadTable(path_, "invalid footer", footer_offset);
    }
    const auto index_offset = Decode<std::uint64_t>(footer, 12);
    const auto index_length = Decode<std::uint64_t>(footer, 20);
    const auto bloom_offset = Decode<std::uint64_t>(footer, 28);
    bloom_bytes_ = Decode<std::uint64_t>(footer, 36);
    if (index_offset == 0 || index_offset > footer_offset ||
        index_length < 12 || index_length > footer_offset - index_offset) {
        BadTable(path_, "invalid index range", footer_offset);
    }
    const auto index_end = index_offset + index_length;
    if ((bloom_bytes_ == 0 && (bloom_offset != 0 || index_end != footer_offset)) ||
        (bloom_bytes_ != 0 && (bloom_offset != index_end ||
                               bloom_bytes_ != footer_offset - index_end))) {
        BadTable(path_, "invalid Bloom filter range", footer_offset);
    }

    const auto index_bytes = ReadAt(file, path_, index_offset, index_length);
    if (!ValidChecksum(index_bytes)) {
        BadTable(path_, "index checksum mismatch", index_offset);
    }
    const std::string_view index(index_bytes.data(), index_bytes.size() - kChecksumSize);
    const auto first_size = Decode<std::uint32_t>(index, 0);
    const auto count = Decode<std::uint32_t>(index, 4);
    std::size_t cursor = 8;
    if (first_size > kMaxPayload || first_size > index.size() - cursor) {
        BadTable(path_, "invalid first key size", index_offset);
    }
    first_key_ = index.substr(cursor, first_size);
    cursor += first_size;
    if (count == 0 || count > (index.size() - cursor) / 16) {
        BadTable(path_, "invalid block count", index_offset);
    }
    blocks_.reserve(count);
    std::uint64_t expected_offset = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (index.size() - cursor < 16) {
            BadTable(path_, "incomplete index entry", index_offset + cursor);
        }
        const auto offset = Decode<std::uint64_t>(index, cursor);
        const auto length = Decode<std::uint32_t>(index, cursor + 8);
        const auto key_size = Decode<std::uint32_t>(index, cursor + 12);
        cursor += 16;
        if (offset != expected_offset || offset > index_offset ||
            length < kRecordHeader + kChecksumSize ||
            length > kMaxPayload + kRecordHeader + kChecksumSize ||
            length > index_offset - offset || key_size > kMaxPayload ||
            key_size > index.size() - cursor) {
            BadTable(path_, "invalid index entry", index_offset + cursor - 16);
        }
        const auto last_key = index.substr(cursor, key_size);
        if (blocks_.empty() ? last_key < first_key_ : last_key <= blocks_.back().last_key) {
            BadTable(path_, "unordered block keys", index_offset + cursor);
        }
        blocks_.push_back({std::string(last_key), offset, length});
        expected_offset += length;
        cursor += key_size;
    }
    if (cursor != index.size() || expected_offset != index_offset) {
        BadTable(path_, "index does not cover the data region", index_offset);
    }

    if (bloom_bytes_ != 0) {
        auto bloom = ReadAt(file, path_, bloom_offset, bloom_bytes_);
        if (bloom.size() >= kBloomHeader + 8 + kChecksumSize &&
            ValidChecksum(bloom) && Decode<std::uint32_t>(bloom, 0) == kBloomVersion &&
            Decode<std::uint32_t>(bloom, 4) == kBloomProbes) {
            bloom_ = bloom.substr(kBloomHeader, bloom.size() - kBloomHeader - kChecksumSize);
        } else {
            bloom_corrupt_ = true;
        }
    }
}

std::vector<Entry> Table::ReadBlock(std::istream& file, std::size_t index) const {
    const auto& block = blocks_[index];
    const auto bytes = ReadAt(file, path_, block.offset, block.length);
    if (!ValidChecksum(bytes)) {
        BadTable(path_, "data block checksum mismatch", block.offset);
    }
    const auto payload_size = bytes.size() - kChecksumSize;
    std::vector<Entry> entries;
    std::size_t pos = 0;
    while (pos < payload_size) {
        if (payload_size - pos < kRecordHeader) {
            BadTable(path_, "incomplete record header", block.offset + pos);
        }
        const auto sequence = Decode<std::uint64_t>(bytes, pos);
        const auto key_size = Decode<std::uint32_t>(bytes, pos + 8);
        const auto value_size = Decode<std::uint32_t>(bytes, pos + 12);
        const auto type = bytes[pos + 16];
        pos += kRecordHeader;
        if (sequence == 0 || (type != 0 && type != 1) ||
            (type == 0 && value_size != 0) || key_size > kMaxPayload ||
            value_size > kMaxPayload - key_size || key_size > payload_size - pos ||
            value_size > payload_size - pos - key_size) {
            BadTable(path_, "invalid record", block.offset + pos - kRecordHeader);
        }
        Entry entry{bytes.substr(pos, key_size), sequence, std::nullopt};
        pos += key_size;
        if (type == 1) {
            entry.value.emplace(bytes.substr(pos, value_size));
        }
        pos += value_size;
        if ((!entries.empty() && entry.key <= entries.back().key) ||
            (entries.empty() && index > 0 && entry.key <= blocks_[index - 1].last_key)) {
            BadTable(path_, "unordered records", block.offset);
        }
        entries.push_back(std::move(entry));
    }
    if (entries.empty() || entries.back().key != block.last_key ||
        (index == 0 && entries.front().key != first_key_)) {
        BadTable(path_, "data block key range does not match its index", block.offset);
    }
    return entries;
}

std::optional<Entry> Table::Get(std::string_view key, bool use_bloom, ReadStats* stats) const {
    if (key < FirstKey() || key > LastKey()) {
        return std::nullopt;
    }
    const bool checked_bloom = use_bloom && BloomUsable();
    if (checked_bloom) {
        if (stats) {
            ++stats->bloom_checks;
        }
        if (!ProbeBits(Hash(key), bloom_.size(), [this](std::size_t byte, unsigned mask) {
                return (static_cast<unsigned char>(bloom_[byte]) & mask) != 0;
            })) {
            if (stats) {
                ++stats->bloom_negatives;
            }
            return std::nullopt;
        }
    }
    const auto block = std::lower_bound(blocks_.begin(), blocks_.end(), key,
                                       [](const Block& item, std::string_view query) {
                                           return item.last_key < query;
                                       });
    std::ifstream file(path_, std::ios::binary);
    if (stats) {
        ++stats->data_blocks_read;
    }
    auto entries = ReadBlock(file, static_cast<std::size_t>(block - blocks_.begin()));
    const auto entry = std::lower_bound(entries.begin(), entries.end(), key,
                                        [](const Entry& item, std::string_view query) {
                                            return item.key < query;
                                        });
    if (entry != entries.end() && entry->key == key) {
        return std::move(*entry);
    }
    if (checked_bloom && stats) {
        ++stats->bloom_false_positives;
    }
    return std::nullopt;
}

Iterator::Iterator(const Table& table, std::uint64_t* bytes_read)
    : table_(table), file_(table.path_, std::ios::binary), bytes_read_(bytes_read) {
    LoadBlock();
}

void Iterator::LoadBlock() {
    entry_index_ = 0;
    if (block_index_ == table_.blocks_.size()) {
        entries_.clear();
        return;
    }
    entries_ = table_.ReadBlock(file_, block_index_);
    if (bytes_read_) {
        *bytes_read_ += table_.blocks_[block_index_].length;
    }
}

void Iterator::Next() {
    if (Valid() && ++entry_index_ == entries_.size()) {
        ++block_index_;
        LoadBlock();
    }
}

Writer::Writer(const std::filesystem::path& path, bool build_bloom)
    : path_(path), file_(wal::Create(path)), build_bloom_(build_bloom) {}

void Writer::Add(const Entry& entry) {
    if (!file_) {
        throw std::logic_error("cannot add records to a closed SSTable");
    }
    if (entry.sequence == 0 || entry.key.size() > kMaxPayload ||
        (entry.value && entry.value->size() > kMaxPayload - entry.key.size())) {
        throw std::invalid_argument("invalid SSTable record sequence or size");
    }
    if (block_.empty() && blocks_.empty()) {
        first_key_ = entry.key;
    } else if (entry.key <= last_key_) {
        throw std::invalid_argument("SSTable keys must be strictly increasing");
    }
    if (!block_.empty() && block_.size() + EntrySize(entry) + kChecksumSize > kTargetBlockSize) {
        FlushBlock();
    }
    Append(block_, entry.sequence);
    Append(block_, static_cast<std::uint32_t>(entry.key.size()));
    Append(block_, static_cast<std::uint32_t>(entry.value ? entry.value->size() : 0));
    block_.push_back(entry.value ? '\1' : '\0');
    block_ += entry.key;
    if (entry.value) {
        block_ += *entry.value;
    }
    last_key_ = entry.key;
    if (build_bloom_) {
        hashes_.push_back(Hash(entry.key));
    }
}

std::uint64_t Writer::EstimatedBytes() const {
    const auto pending = block_.empty() ? 0 :
        block_.size() + kChecksumSize + 16 + last_key_.size();
    const auto bloom_size = hashes_.empty() ? 0 :
        kBloomHeader + BloomPayloadSize(hashes_.size()) + kChecksumSize;
    return offset_ + pending + index_bytes_ + 12 + first_key_.size() +
           bloom_size + kFooterSize;
}

void Writer::Write(std::string_view bytes) {
    if (std::fwrite(bytes.data(), 1, bytes.size(), file_.get()) != bytes.size()) {
        BadTable(path_, "write failed", offset_);
    }
    offset_ += bytes.size();
}

void Writer::FlushBlock() {
    AddChecksum(block_);
    blocks_.push_back({last_key_, offset_, static_cast<std::uint32_t>(block_.size())});
    index_bytes_ += 16 + last_key_.size();
    Write(block_);
    block_.clear();
}

std::uint64_t Writer::Finish() {
    if (!file_ || block_.empty()) {
        throw std::logic_error("cannot finish an empty or closed SSTable");
    }
    FlushBlock();
    if (blocks_.size() > (std::numeric_limits<std::uint32_t>::max)()) {
        throw std::length_error("too many SSTable blocks");
    }
    std::string index;
    Append(index, static_cast<std::uint32_t>(first_key_.size()));
    Append(index, static_cast<std::uint32_t>(blocks_.size()));
    index += first_key_;
    for (const auto& block : blocks_) {
        Append(index, block.offset);
        Append(index, block.length);
        Append(index, static_cast<std::uint32_t>(block.last_key.size()));
        index += block.last_key;
    }
    AddChecksum(index);
    const auto index_offset = offset_;
    Write(index);

    std::uint64_t bloom_offset = 0;
    std::uint64_t bloom_length = 0;
    if (!hashes_.empty()) {
        std::string bloom;
        Append(bloom, kBloomVersion);
        Append(bloom, kBloomProbes);
        const auto payload_size = BloomPayloadSize(hashes_.size());
        bloom.resize(kBloomHeader + payload_size, '\0');
        for (const auto hash : hashes_) {
            ProbeBits(hash, payload_size, [&bloom](std::size_t byte, unsigned mask) {
                bloom[kBloomHeader + byte] = static_cast<char>(
                    static_cast<unsigned char>(bloom[kBloomHeader + byte]) | mask);
                return true;
            });
        }
        AddChecksum(bloom);
        bloom_offset = offset_;
        bloom_length = bloom.size();
        Write(bloom);
    }

    std::string footer(kMagic);
    Append(footer, kVersion);
    Append(footer, index_offset);
    Append(footer, static_cast<std::uint64_t>(index.size()));
    Append(footer, bloom_offset);
    Append(footer, bloom_length);
    AddChecksum(footer);
    Write(footer);
    wal::Sync(file_.get());
    if (std::fclose(file_.release()) != 0) {
        BadTable(path_, "close failed", offset_);
    }
    return offset_;
}

}  // namespace lsmkv::sst
