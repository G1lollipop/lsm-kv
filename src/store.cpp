#include "lsmkv/store.hpp"

#include "encoding.hpp"
#include "sstable.hpp"
#include "wal_file.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <map>
#include <queue>
#include <set>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace lsmkv {
namespace {

using encoding::Append;
using encoding::Crc32c;
using encoding::Decode;
using Clock = std::chrono::steady_clock;
constexpr std::uint32_t max_payload = 64 * 1024 * 1024;
constexpr std::uint32_t wal_magic = 0x574d534c;
constexpr std::uint32_t manifest_magic = 0x4d4d534c;
constexpr std::size_t wal_header_size = 28;
constexpr std::uint8_t put_operation = 1;
constexpr std::uint8_t delete_operation = 2;

[[noreturn]] void FileError(const std::filesystem::path& path, std::string reason) {
    throw std::runtime_error(path.string() + ": " + std::move(reason));
}

std::uint64_t Elapsed(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

bool TestPoint(const char* variable, std::string_view name) {
#ifdef LSMKV_TEST_HOOKS
    const char* value = std::getenv(variable);
    return value && name == value;
#else
    static_cast<void>(variable);
    static_cast<void>(name);
    return false;
#endif
}

void PauseAt(const char* name) {
    if (TestPoint("LSMKV_TEST_PAUSE_AT", name)) {
        std::printf("PAUSED %s\n", name);
        std::fflush(stdout);
        for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

void FailAt(const char* name) {
    if (TestPoint("LSMKV_TEST_FAIL_AT", name)) {
        throw std::runtime_error(std::string("injected WAL failure at ") + name);
    }
}

void SyncDirectory(const std::filesystem::path& directory) {
#ifdef _WIN32
    // Publication uses a same-directory rename with MOVEFILE_WRITE_THROUGH.
    static_cast<void>(directory);
#else
    const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        throw std::system_error(errno, std::generic_category(), "open directory " + directory.string());
    }
    int result;
    do {
        result = ::fsync(fd);
    } while (result < 0 && errno == EINTR);
    const auto error = errno;
    ::close(fd);
    if (result < 0) {
        throw std::system_error(error, std::generic_category(), "sync directory " + directory.string());
    }
#endif
}

void Publish(const std::filesystem::path& source, const std::filesystem::path& destination) {
#ifdef _WIN32
    if (!MoveFileExW(source.c_str(), destination.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        throw std::system_error(GetLastError(), std::system_category(), "publish " + destination.string());
    }
#else
    std::filesystem::rename(source, destination);
#endif
    SyncDirectory(destination.parent_path());
}

std::string TableName(std::uint64_t number) {
    return "table-" + std::to_string(number) + ".sst";
}

std::string Filename(const std::filesystem::path& path) {
    const auto bytes = path.filename().u8string();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

std::optional<std::uint64_t> TableNumber(std::string_view name) {
    if (!name.starts_with("table-") || !name.ends_with(".sst")) return std::nullopt;
    const auto digits = name.substr(6, name.size() - 10);
    std::uint64_t number = 0;
    const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), number);
    if (error != std::errc{} || end != digits.data() + digits.size() || number == 0 ||
        TableName(number) != name) return std::nullopt;
    return number;
}

bool ManagedTemporaryName(std::string_view name) {
    return name == "MANIFEST.tmp" ||
           (name.ends_with(".tmp") && TableNumber(name.substr(0, name.size() - 4)).has_value());
}

struct TableFile {
    std::uint64_t number;
    std::shared_ptr<const sst::Table> table;
};

struct Version {
    std::uint64_t checkpoint = 0;
    std::uint64_t next_number = 1;
    std::vector<TableFile> l0;
    std::vector<TableFile> l1;
};

struct MemEntry {
    std::uint64_t sequence;
    std::optional<std::string> value;
};

std::string EncodeRecord(const sst::Entry& entry) {
    std::string record;
    const auto value_size = entry.value ? entry.value->size() : 0;
    record.reserve(wal_header_size + entry.key.size() + value_size + sizeof(std::uint32_t));
    Append(record, wal_magic);
    Append(record, std::uint8_t{1});
    Append(record, entry.value ? put_operation : delete_operation);
    Append(record, std::uint16_t{0});
    Append(record, entry.sequence);
    Append(record, static_cast<std::uint32_t>(entry.key.size()));
    Append(record, static_cast<std::uint32_t>(value_size));
    Append(record, Crc32c(record));
    record.append(entry.key);
    if (entry.value) record.append(*entry.value);
    Append(record, Crc32c(std::string_view(record).substr(wal_header_size)));
    return record;
}

}  // namespace

class Store::Impl {
public:
    Impl(const std::filesystem::path& directory, StoreOptions options)
        : directory_(std::filesystem::absolute(directory)), options_(options),
          wal_(wal::Open(directory_)) {
        SyncDirectory(directory_);
        RecoverManifest();
        RecoverWal();
        RemoveObsolete();
    }

    void Write(std::string key, std::optional<std::string> value) {
        CheckUsable();
        if (key.size() > max_payload || (value && value->size() > max_payload - key.size())) {
            throw std::length_error("WAL key and value exceed the 64 MiB record payload limit");
        }
        if (last_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("WAL sequence exhausted");
        }
        sst::Entry entry{std::move(key), last_sequence_ + 1, std::move(value)};
        const auto record = EncodeRecord(entry);
        try {
            Maintain(!table_.empty() && (memtable_bytes_ >= options_.memtable_bytes ||
                                         wal_bytes_ >= options_.wal_bytes), false);
            FailAt("wal_append");
            if (std::fwrite(record.data(), 1, record.size(), wal_.get()) != record.size()) {
                throw std::system_error(errno, std::generic_category(), "append WAL");
            }
            FailAt("wal_sync");
            wal::Sync(wal_.get());
            ++stats_.wal_syncs;
            stats_.wal_bytes_written += record.size();
            wal_bytes_ += record.size();
            last_sequence_ = entry.sequence;
            Apply(std::move(entry));
        } catch (...) {
            usable_ = false;
            throw;
        }
    }

    std::optional<std::string> Get(std::string_view key) const {
        CheckUsable();
        ++stats_.get_calls;
        const auto found = table_.find(key);
        if (found != table_.end()) return found->second.value;

        const auto probe = [&](const TableFile& file) {
            ++stats_.table_probes;
            sst::ReadStats read;
            auto entry = file.table->Get(key, options_.bloom_enabled, &read);
            stats_.bloom_probes += read.bloom_checks;
            stats_.bloom_negatives += read.bloom_negatives;
            stats_.bloom_false_positives += read.bloom_false_positives;
            stats_.data_block_reads += read.data_blocks_read;
            return entry;
        };
        for (const auto& file : version_.l0) {
            if (key < file.table->FirstKey() || key > file.table->LastKey()) continue;
            if (auto entry = probe(file)) return std::move(entry->value);
        }
        const auto candidate = std::lower_bound(version_.l1.begin(), version_.l1.end(), key,
            [](const auto& file, std::string_view target) { return file.table->LastKey() < target; });
        if (candidate != version_.l1.end() && key >= candidate->table->FirstKey()) {
            if (auto entry = probe(*candidate)) return std::move(entry->value);
        }
        return std::nullopt;
    }

    void RunMaintenance(bool flush, bool compact) {
        CheckUsable();
        try {
            Maintain(flush, compact);
        } catch (...) {
            usable_ = false;
            throw;
        }
    }

    StoreStats Stats() const {
        CheckUsable();
        auto result = stats_;
        result.l0_tables = version_.l0.size();
        result.l1_tables = version_.l1.size();
        for (const auto* level : {&version_.l0, &version_.l1}) {
            for (const auto& file : *level) {
                result.bloom_bytes += file.table->BloomBytes();
                result.bloom_corrupt_tables += file.table->BloomCorrupt();
            }
        }
        return result;
    }

    void ResetStats() {
        CheckUsable();
        stats_ = {};
    }

private:
    void CheckUsable() const {
        if (!usable_) throw std::runtime_error("store is unusable after a write failure; reopen to recover");
    }

    void Apply(sst::Entry entry) {
        const auto key_size = entry.key.size();
        const auto value_size = entry.value ? entry.value->size() : 0;
        auto [found, inserted] = table_.try_emplace(std::move(entry.key));
        if (inserted) {
            memtable_bytes_ += key_size + wal_header_size + sizeof(std::uint32_t);
        } else {
            memtable_bytes_ -= found->second.value ? found->second.value->size() : 0;
        }
        found->second = {entry.sequence, std::move(entry.value)};
        memtable_bytes_ += value_size;
    }

    void RecoverWal() {
        const auto path = directory_ / "store.wal";
        wal::Seek(wal_.get(), 0, SEEK_END);
        const auto file_size = wal::Tell(wal_.get());
        wal::Seek(wal_.get(), 0, SEEK_SET);
        std::int64_t offset = 0;
        std::uint64_t previous = 0;
        last_sequence_ = version_.checkpoint;
        while (offset < file_size) {
            const auto fail = [&](std::string reason) {
                FileError(path, "offset " + std::to_string(offset) + ": " + std::move(reason));
            };
            if (file_size - offset < static_cast<std::int64_t>(wal_header_size)) break;
            std::array<char, wal_header_size> header{};
            if (std::fread(header.data(), 1, header.size(), wal_.get()) != header.size()) {
                fail("unable to read WAL header");
            }
            const std::string_view bytes(header.data(), header.size());
            if (Decode<std::uint32_t>(bytes, 0) != wal_magic ||
                Decode<std::uint8_t>(bytes, 4) != 1 || Decode<std::uint16_t>(bytes, 6) != 0 ||
                Decode<std::uint32_t>(bytes, 24) != Crc32c(bytes.substr(0, 24))) {
                fail("invalid WAL header");
            }
            const auto operation = Decode<std::uint8_t>(bytes, 5);
            const auto sequence = Decode<std::uint64_t>(bytes, 8);
            const auto key_size = Decode<std::uint32_t>(bytes, 16);
            const auto value_size = Decode<std::uint32_t>(bytes, 20);
            if ((operation != put_operation && operation != delete_operation) ||
                (operation == delete_operation && value_size != 0) ||
                key_size > max_payload || value_size > max_payload - key_size ||
                sequence <= previous) {
                fail("invalid WAL record fields");
            }
            const auto payload_size = key_size + value_size;
            const auto record_size = static_cast<std::int64_t>(
                wal_header_size + payload_size + sizeof(std::uint32_t));
            if (file_size - offset < record_size) break;
            std::string payload(payload_size + sizeof(std::uint32_t), '\0');
            if (std::fread(payload.data(), 1, payload.size(), wal_.get()) != payload.size()) {
                fail("unable to read WAL payload");
            }
            if (Decode<std::uint32_t>(payload, payload_size) !=
                Crc32c(std::string_view(payload).substr(0, payload_size))) {
                fail("invalid WAL payload checksum");
            }
            if (sequence > version_.checkpoint) {
                sst::Entry entry{payload.substr(0, key_size), sequence, std::nullopt};
                if (operation == put_operation) entry.value = payload.substr(key_size, value_size);
                Apply(std::move(entry));
                last_sequence_ = sequence;
            }
            previous = sequence;
            offset += record_size;
        }
        if (table_.empty()) offset = 0;
        if (offset != file_size) wal::Truncate(wal_.get(), offset);
        else wal::Seek(wal_.get(), 0, SEEK_END);
        wal_bytes_ = static_cast<std::uint64_t>(offset);
    }

    void RecoverManifest();
    void PublishManifest(const Version& version);
    void RemoveObsolete();
    void Maintain(bool flush, bool compact);
    void FlushMemTable();
    void CompactTables();
    TableFile FinishTable(sst::Writer& writer, std::uint64_t number, std::uint64_t& bytes_written);

    std::filesystem::path directory_;
    StoreOptions options_;
    wal::File wal_;
    Version version_;
    std::map<std::string, MemEntry, std::less<>> table_;
    std::uint64_t last_sequence_ = 0;
    std::uint64_t memtable_bytes_ = 0;
    std::uint64_t wal_bytes_ = 0;
    mutable StoreStats stats_;
    bool manifest_exists_ = false;
    bool usable_ = true;
};

void Store::Impl::RecoverManifest() {
    const auto path = directory_ / "MANIFEST";
    manifest_exists_ = std::filesystem::exists(path);
    if (!manifest_exists_) {
        for (const auto& file : std::filesystem::directory_iterator(directory_)) {
            if (TableNumber(Filename(file.path()))) {
                FileError(path, "missing manifest for existing SSTables");
            }
        }
        return;
    }

    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = stream.tellg();
    constexpr std::size_t header_size = 32;
    constexpr std::size_t checksum_size = sizeof(std::uint32_t);
    constexpr std::size_t file_header_size = 16;
    if (size < static_cast<std::streamoff>(header_size + checksum_size) ||
        static_cast<std::uintmax_t>(size) > std::string().max_size()) {
        FileError(path, "invalid manifest size");
    }
    std::string bytes(static_cast<std::size_t>(size), '\0');
    stream.seekg(0);
    if (!stream.read(bytes.data(), size)) FileError(path, "unable to read manifest");
    const auto body = std::string_view(bytes).substr(0, bytes.size() - checksum_size);
    if (Decode<std::uint32_t>(body, 0) != manifest_magic ||
        Decode<std::uint32_t>(body, 4) != 1 ||
        Decode<std::uint32_t>(bytes, body.size()) != Crc32c(body)) {
        FileError(path, "invalid manifest header or checksum");
    }
    version_.checkpoint = Decode<std::uint64_t>(body, 8);
    version_.next_number = Decode<std::uint64_t>(body, 16);
    const auto l0_count = Decode<std::uint32_t>(body, 24);
    const auto l1_count = Decode<std::uint32_t>(body, 28);
    if (version_.next_number == 0 ||
        (version_.checkpoint == 0 && (l0_count != 0 || l1_count != 0)) ||
        std::uint64_t{l0_count} + l1_count > (body.size() - header_size) / file_header_size) {
        FileError(path, "invalid manifest checkpoint or table counts");
    }

    std::size_t offset = header_size;
    std::set<std::uint64_t> seen;
    const auto read_level = [&](std::vector<TableFile>& level, std::uint32_t count, bool l0) {
        for (std::uint32_t index = 0; index < count; ++index) {
            if (body.size() - offset < file_header_size) FileError(path, "truncated table metadata");
            const auto number = Decode<std::uint64_t>(body, offset);
            const auto first_size = Decode<std::uint32_t>(body, offset + 8);
            const auto last_size = Decode<std::uint32_t>(body, offset + 12);
            offset += file_header_size;
            if (number == 0 || number >= version_.next_number || !seen.insert(number).second ||
                first_size > max_payload || last_size > max_payload ||
                std::uint64_t{first_size} + last_size > body.size() - offset) {
                FileError(path, "invalid table metadata");
            }
            const auto first = body.substr(offset, first_size);
            offset += first_size;
            const auto last = body.substr(offset, last_size);
            offset += last_size;
            if (first > last || (!level.empty() && (l0 ? level.back().number <= number
                    : level.back().table->LastKey() >= first))) {
                FileError(path, "invalid table order or range");
            }
            const auto table_path = directory_ / TableName(number);
            auto table = std::make_shared<sst::Table>(table_path);
            if (table->FirstKey() != first || table->LastKey() != last) {
                FileError(path, "table range differs from manifest: " + table_path.string());
            }
            level.push_back({number, std::move(table)});
        }
    };
    read_level(version_.l0, l0_count, true);
    read_level(version_.l1, l1_count, false);
    if (offset != body.size()) FileError(path, "extra data after table metadata");
}

void Store::Impl::PublishManifest(const Version& version) {
    if (version.l0.size() > std::numeric_limits<std::uint32_t>::max() ||
        version.l1.size() > std::numeric_limits<std::uint32_t>::max()) {
        throw std::overflow_error("manifest table count exhausted");
    }
    std::string bytes;
    Append(bytes, manifest_magic);
    Append(bytes, std::uint32_t{1});
    Append(bytes, version.checkpoint);
    Append(bytes, version.next_number);
    Append(bytes, static_cast<std::uint32_t>(version.l0.size()));
    Append(bytes, static_cast<std::uint32_t>(version.l1.size()));
    for (const auto* level : {&version.l0, &version.l1}) {
        for (const auto& file : *level) {
            const auto& first = file.table->FirstKey();
            const auto& last = file.table->LastKey();
            Append(bytes, file.number);
            Append(bytes, static_cast<std::uint32_t>(first.size()));
            Append(bytes, static_cast<std::uint32_t>(last.size()));
            bytes.append(first);
            bytes.append(last);
        }
    }
    Append(bytes, Crc32c(bytes));

    const auto temporary = directory_ / "MANIFEST.tmp";
    auto file = wal::Create(temporary);
    if (std::fwrite(bytes.data(), 1, bytes.size(), file.get()) != bytes.size()) {
        throw std::system_error(errno, std::generic_category(), "write " + temporary.string());
    }
    wal::Sync(file.get());
    if (std::fclose(file.release()) != 0) {
        throw std::system_error(errno, std::generic_category(), "close " + temporary.string());
    }
    Publish(temporary, directory_ / "MANIFEST");
    manifest_exists_ = true;
    stats_.manifest_bytes_written += bytes.size();
}

void Store::Impl::RemoveObsolete() {
    std::set<std::uint64_t> live;
    for (const auto* level : {&version_.l0, &version_.l1}) {
        for (const auto& file : *level) live.insert(file.number);
    }
    std::error_code error;
    std::filesystem::directory_iterator iterator(directory_, error);
    const std::filesystem::directory_iterator end;
    while (!error && iterator != end) {
        const auto path = iterator->path();
        const auto name = Filename(path);
        const auto number = TableNumber(name);
        if ((manifest_exists_ && number && !live.contains(*number)) || ManagedTemporaryName(name)) {
            std::error_code remove_error;
            if (std::filesystem::is_regular_file(iterator->symlink_status(remove_error))) {
                std::filesystem::remove(path, remove_error);
            }
        }
        iterator.increment(error);
    }
}

void Store::Impl::Maintain(bool flush, bool compact) {
    stats_.last_maintenance_time_ns = 0;
    const auto start = Clock::now();
    const bool flush_requested = flush && !table_.empty();
    if (flush_requested) FlushMemTable();

    const bool compact_requested = !version_.l0.empty() &&
        (compact || (options_.l0_compaction_trigger != 0 &&
                     version_.l0.size() >= options_.l0_compaction_trigger));
    if (compact_requested) CompactTables();
    if (flush_requested || compact_requested) {
        stats_.last_maintenance_time_ns = Elapsed(start);
        stats_.max_maintenance_time_ns =
            std::max(stats_.max_maintenance_time_ns, stats_.last_maintenance_time_ns);
    }
}

TableFile Store::Impl::FinishTable(sst::Writer& writer, std::uint64_t number,
                                 std::uint64_t& bytes_written) {
    bytes_written += writer.Finish();
    const auto name = TableName(number);
    const auto path = directory_ / name;
    Publish(directory_ / (name + ".tmp"), path);
    return {number, std::make_shared<sst::Table>(path)};
}

void Store::Impl::FlushMemTable() {
    const auto start = Clock::now();
    // A published empty version lets recovery distinguish a first-flush orphan
    // from a directory whose manifest was lost.
    if (!manifest_exists_) PublishManifest(version_);
    auto next = version_;
    if (next.next_number == std::numeric_limits<std::uint64_t>::max()) {
        throw std::overflow_error("SSTable file numbers exhausted");
    }
    const auto number = next.next_number++;
    sst::Writer writer(directory_ / (TableName(number) + ".tmp"), options_.build_bloom);
    for (const auto& [key, entry] : table_) writer.Add({key, entry.sequence, entry.value});
    auto output = FinishTable(writer, number, stats_.flush_bytes_written);
    next.l0.insert(next.l0.begin(), std::move(output));
    next.checkpoint = last_sequence_;
    PauseAt("flush_before_manifest");
    PublishManifest(next);
    PauseAt("flush_after_manifest");
    version_ = std::move(next);
    table_.clear();
    memtable_bytes_ = 0;
    wal::Truncate(wal_.get(), 0);
    ++stats_.wal_syncs;
    wal_bytes_ = 0;
    PauseAt("flush_after_wal_truncate");
    ++stats_.flush_count;
    stats_.flush_time_ns += Elapsed(start);
}

void Store::Impl::CompactTables() {
    const auto start = Clock::now();
    auto next = version_;
    const auto by_first = [](const TableFile& lhs, const TableFile& rhs) {
        return lhs.table->FirstKey() < rhs.table->FirstKey();
    };
    const auto by_last = [](const TableFile& lhs, const TableFile& rhs) {
        return lhs.table->LastKey() < rhs.table->LastKey();
    };
    const auto& first = std::min_element(next.l0.begin(), next.l0.end(), by_first)->table->FirstKey();
    const auto& last = std::max_element(next.l0.begin(), next.l0.end(), by_last)->table->LastKey();
    auto inputs = std::move(next.l0);
    next.l0.clear();
    std::erase_if(next.l1, [&](const TableFile& file) {
        if (file.table->LastKey() < first || file.table->FirstKey() > last) return false;
        inputs.push_back(file);
        return true;
    });

    std::vector<std::unique_ptr<sst::Iterator>> iterators;
    iterators.reserve(inputs.size());
    for (const auto& file : inputs) {
        iterators.push_back(std::make_unique<sst::Iterator>(*file.table, &stats_.compaction_bytes_read));
    }
    const auto later_key = [&](std::size_t lhs, std::size_t rhs) {
        return iterators[lhs]->Current().key > iterators[rhs]->Current().key;
    };
    std::priority_queue<std::size_t, std::vector<std::size_t>, decltype(later_key)> queue(later_key);
    for (std::size_t index = 0; index < iterators.size(); ++index) {
        if (iterators[index]->Valid()) queue.push(index);
    }

    std::unique_ptr<sst::Writer> writer;
    std::uint64_t number = 0;
    while (!queue.empty()) {
        auto newest = iterators[queue.top()]->Current();
        do {
            const auto index = queue.top();
            queue.pop();
            auto& iterator = *iterators[index];
            if (iterator.Current().sequence > newest.sequence) newest = iterator.Current();
            iterator.Next();
            if (iterator.Valid()) queue.push(index);
        } while (!queue.empty() && iterators[queue.top()]->Current().key == newest.key);

        // All L0 tables and any L1 table that could contain this key are inputs.
        if (!newest.value) continue;
        if (!writer) {
            if (next.next_number == std::numeric_limits<std::uint64_t>::max()) {
                throw std::overflow_error("SSTable file numbers exhausted");
            }
            number = next.next_number++;
            writer = std::make_unique<sst::Writer>(
                directory_ / (TableName(number) + ".tmp"), options_.build_bloom);
        }
        writer->Add(newest);
        if (writer->EstimatedBytes() >= options_.sstable_target_bytes) {
            next.l1.push_back(FinishTable(*writer, number, stats_.compaction_bytes_written));
            writer.reset();
        }
    }
    if (writer) next.l1.push_back(FinishTable(*writer, number, stats_.compaction_bytes_written));
    std::sort(next.l1.begin(), next.l1.end(), by_first);
    PauseAt("compaction_before_manifest");
    PublishManifest(next);
    PauseAt("compaction_after_manifest");
    version_ = std::move(next);
    iterators.clear();
    inputs.clear();
    RemoveObsolete();
    ++stats_.compaction_count;
    stats_.compaction_time_ns += Elapsed(start);
}

Store::Store(const std::filesystem::path& directory, StoreOptions options)
    : impl_(std::make_unique<Impl>(directory, options)) {}

Store::~Store() = default;

void Store::Put(std::string key, std::string value) {
    impl_->Write(std::move(key), std::move(value));
}

std::optional<std::string> Store::Get(std::string_view key) const {
    return impl_->Get(key);
}

void Store::Delete(std::string key) {
    impl_->Write(std::move(key), std::nullopt);
}

void Store::Flush() {
    impl_->RunMaintenance(true, false);
}

void Store::Compact() {
    impl_->RunMaintenance(false, true);
}

StoreStats Store::Stats() const {
    return impl_->Stats();
}

void Store::ResetStats() {
    impl_->ResetStats();
}

}  // namespace lsmkv
