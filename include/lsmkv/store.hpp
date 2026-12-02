#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace lsmkv {

struct StoreOptions {
    std::uint64_t memtable_bytes = 4 * 1024 * 1024;
    std::uint64_t wal_bytes = 16 * 1024 * 1024;
    unsigned l0_compaction_trigger = 4;
    std::uint64_t sstable_target_bytes = 2 * 1024 * 1024;
    bool bloom_enabled = true;
    bool build_bloom = true;
};

struct StoreStats {
    std::uint64_t get_calls = 0;
    std::uint64_t table_probes = 0;
    std::uint64_t bloom_probes = 0;
    std::uint64_t bloom_negatives = 0;
    std::uint64_t bloom_false_positives = 0;
    std::uint64_t data_block_reads = 0;
    std::uint64_t bloom_bytes = 0;
    std::uint64_t bloom_corrupt_tables = 0;
    std::uint64_t wal_bytes_written = 0;
    std::uint64_t wal_syncs = 0;
    std::uint64_t flush_count = 0;
    std::uint64_t flush_bytes_written = 0;
    std::uint64_t flush_time_ns = 0;
    std::uint64_t manifest_bytes_written = 0;
    std::uint64_t compaction_count = 0;
    std::uint64_t compaction_bytes_read = 0;
    std::uint64_t compaction_bytes_written = 0;
    std::uint64_t compaction_time_ns = 0;
    std::uint64_t max_maintenance_time_ns = 0;
    std::uint64_t last_maintenance_time_ns = 0;
    std::uint64_t l0_tables = 0;
    std::uint64_t l1_tables = 0;
};

// One open handle per directory. Serialize calls on the same handle.
class Store {
public:
    explicit Store(const std::filesystem::path& directory, StoreOptions options = {});
    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    void Put(std::string key, std::string value);
    [[nodiscard]] std::optional<std::string> Get(std::string_view key) const;
    void Delete(std::string key);

    void Flush();
    void Compact();
    [[nodiscard]] StoreStats Stats() const;
    void ResetStats();

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace lsmkv
