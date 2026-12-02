#pragma once

#include "wal_file.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lsmkv::sst {

struct Entry {
    std::string key;
    std::uint64_t sequence;
    std::optional<std::string> value;
};

struct ReadStats {
    std::uint64_t data_blocks_read = 0;
    std::uint64_t bloom_checks = 0;
    std::uint64_t bloom_negatives = 0;
    std::uint64_t bloom_false_positives = 0;
};

class Table {
public:
    explicit Table(const std::filesystem::path& path);

    const std::string& FirstKey() const { return first_key_; }
    const std::string& LastKey() const { return blocks_.back().last_key; }
    std::uint64_t FileSize() const { return file_size_; }
    std::uint64_t BloomBytes() const { return bloom_bytes_; }
    bool BloomUsable() const { return !bloom_.empty(); }
    bool BloomCorrupt() const { return bloom_corrupt_; }
    std::optional<Entry> Get(std::string_view key, bool use_bloom = true,
                             ReadStats* stats = nullptr) const;

private:
    friend class Iterator;
    friend class Writer;

    struct Block {
        std::string last_key;
        std::uint64_t offset;
        std::uint32_t length;
    };

    std::vector<Entry> ReadBlock(std::istream& file, std::size_t index) const;

    std::filesystem::path path_;
    std::string first_key_;
    std::vector<Block> blocks_;
    std::string bloom_;
    std::uint64_t file_size_ = 0;
    std::uint64_t bloom_bytes_ = 0;
    bool bloom_corrupt_ = false;
};

class Iterator {
public:
    explicit Iterator(const Table& table, std::uint64_t* bytes_read = nullptr);
    bool Valid() const { return !entries_.empty(); }
    const Entry& Current() const { return entries_[entry_index_]; }
    void Next();

private:
    void LoadBlock();

    const Table& table_;
    std::ifstream file_;
    std::uint64_t* bytes_read_;
    std::vector<Entry> entries_;
    std::size_t block_index_ = 0;
    std::size_t entry_index_ = 0;
};

class Writer {
public:
    explicit Writer(const std::filesystem::path& path, bool build_bloom = true);
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;
    void Add(const Entry& entry);
    std::uint64_t EstimatedBytes() const;
    std::uint64_t Finish();

private:
    void FlushBlock();
    void Write(std::string_view bytes);

    std::filesystem::path path_;
    wal::File file_;
    bool build_bloom_;
    std::string first_key_;
    std::string last_key_;
    std::string block_;
    std::vector<Table::Block> blocks_;
    std::vector<std::uint64_t> hashes_;
    std::uint64_t offset_ = 0;
    std::uint64_t index_bytes_ = 0;
};

}  // namespace lsmkv::sst
