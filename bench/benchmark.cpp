#include "lsmkv/store.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using Model = std::map<std::string, std::string>;
using Samples = std::vector<std::uint64_t>;
using lsmkv::Store;
using lsmkv::StoreOptions;
using lsmkv::StoreStats;

constexpr std::uint64_t seed = 20261202;
constexpr std::size_t value_bytes = 256;

std::uint64_t Elapsed(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

std::string Key(std::size_t id) {
    auto key = std::to_string(id);
    return std::string(16 - key.size(), '0') + key;
}

std::string Value(std::size_t id, std::size_t revision) {
    auto value = std::to_string(id) + "/" + std::to_string(revision);
    value.resize(value_bytes, 'v');
    return value;
}

template <typename T>
void Shuffle(std::vector<T>& values, std::mt19937_64& random) {
    for (auto size = values.size(); size > 1; --size) {
        std::swap(values[size - 1], values[random() % size]);
    }
}

void Check(const Store& store, const Model& model, const std::string& key) {
    const auto value = store.Get(key);
    const auto expected = model.find(key);
    if (expected == model.end() ? value.has_value() : value != expected->second) {
        throw std::runtime_error("reference mismatch for key " + key);
    }
}

void Verify(const fs::path& path, const StoreOptions& options, const Model& model,
            std::size_t keys) {
    const Store store(path, options);
    for (std::size_t i = 0; i < keys * 2; ++i) {
        Check(store, model, Key(i));
    }
}

std::uintmax_t DiskBytes(const fs::path& path) {
    std::uintmax_t result = 0;
    for (const auto& file : fs::directory_iterator(path)) {
        if (file.is_regular_file()) {
            result += file.file_size();
        }
    }
    return result;
}

struct Trial {
    std::string_view experiment;
    std::string_view variant;
    std::size_t repetition;
    std::size_t initial_keys;
    StoreStats before;
    std::uintmax_t disk_before;
};

void Report(const Trial& trial, std::string_view operation, Samples samples,
            std::uint64_t elapsed_ns, const StoreStats& stats, std::size_t user_bytes,
            std::uintmax_t disk_after) {
    if (samples.empty()) {
        return;
    }
    std::sort(samples.begin(), samples.end());
    const auto percentile = [&](std::size_t p) {
        return samples[(samples.size() * p + 99) / 100 - 1];
    };
    const auto wa_bytes = stats.wal_bytes_written + stats.flush_bytes_written
                          + stats.compaction_bytes_written;
    std::cout << trial.experiment << ',' << trial.variant << ',' << trial.repetition << ','
              << trial.initial_keys << ',' << seed << ',' << operation << ',' << samples.size()
              << ',' << elapsed_ns << ',' << (1e9 * samples.size() / std::max<std::uint64_t>(1, elapsed_ns))
              << ',' << percentile(50) << ',' << percentile(95) << ',' << percentile(99)
              << ',' << samples.back() << ',' << stats.wal_syncs << ',' << stats.wal_bytes_written
              << ',' << stats.flush_count << ',' << stats.flush_bytes_written << ',' << stats.flush_time_ns
              << ',' << stats.compaction_count << ',' << stats.compaction_bytes_read << ','
              << stats.compaction_bytes_written << ',' << stats.compaction_time_ns << ','
              << stats.max_maintenance_time_ns << ',' << stats.table_probes << ',' << stats.data_block_reads
              << ',' << stats.bloom_probes << ',' << stats.bloom_negatives << ','
              << stats.bloom_false_positives << ',' << stats.bloom_bytes << ',' << stats.get_calls
              << ',' << user_bytes << ',' << stats.manifest_bytes_written << ',';
    if (user_bytes != 0) {
        std::cout << static_cast<double>(wa_bytes) / user_bytes;
    }
    std::cout << ',' << trial.before.l0_tables << ',' << trial.before.l1_tables << ','
              << stats.l0_tables << ',' << stats.l1_tables << ',' << trial.disk_before << ','
              << disk_after << '\n';
}

Trial Begin(std::string_view experiment, std::string_view variant, std::size_t repetition,
            const Model& model, const Store& store, const fs::path& path) {
    return {experiment, variant, repetition, model.size(), store.Stats(), DiskBytes(path)};
}

void Writes(const fs::path& path, const StoreOptions& options, std::size_t repetition,
            const std::vector<std::size_t>& ids, std::string_view variant, Model model,
            std::size_t revision) {
    {
        Store store(path, options);
        const auto trial = Begin("sync_writes", variant, repetition, model, store, path);
        Samples samples;
        samples.reserve(ids.size());
        std::uint64_t elapsed = 0;
        for (const auto id : ids) {
            const auto key = Key(id);
            const auto value = Value(id, revision);
            const auto start = Clock::now();
            store.Put(key, value);
            const auto ns = Elapsed(start);
            samples.push_back(ns);
            elapsed += ns;
            model[key] = value;
        }
        Report(trial, "put", std::move(samples), elapsed, store.Stats(),
               ids.size() * (16 + value_bytes), DiskBytes(path));
    }
    Verify(path, options, model, ids.size());
}

Model Fixture(const fs::path& path, const StoreOptions& options,
              const std::vector<std::size_t>& ids) {
    Store store(path, options);
    Model model;
    for (const auto id : ids) {
        auto key = Key(id);
        auto value = Value(id, 0);
        store.Put(key, value);
        model.emplace(std::move(key), std::move(value));
    }
    store.Flush();
    return model;
}

void Reads(Store& store, const fs::path& path, const Trial& trial, const Model& model,
           const std::vector<std::string>& keys) {
    for (const auto& key : keys) {
        Check(store, model, key);
    }
    store.ResetStats();
    Samples samples;
    samples.reserve(keys.size());
    std::uint64_t elapsed = 0;
    for (const auto& key : keys) {
        const auto start = Clock::now();
        const auto value = store.Get(key);
        const auto ns = Elapsed(start);
        samples.push_back(ns);
        elapsed += ns;
        const auto expected = model.find(key);
        if (expected == model.end() ? value.has_value() : value != expected->second) {
            throw std::runtime_error("reference mismatch for key " + key);
        }
    }
    Report(trial, "get", std::move(samples), elapsed, store.Stats(), 0, DiskBytes(path));
}

void Bloom(const fs::path& path, StoreOptions options, std::size_t repetition,
           const Model& model, const std::vector<std::string>& hits,
           const std::vector<std::string>& misses) {
    for (const auto enabled : {false, true}) {
        options.bloom_enabled = enabled;
        for (const auto* queries : {&hits, &misses}) {
            Store store(path, options);
            const auto variant = queries == &hits ? (enabled ? "hit_on" : "hit_off")
                                                  : (enabled ? "miss_on" : "miss_off");
            const auto trial = Begin("bloom", variant, repetition, model, store, path);
            Reads(store, path, trial, model, *queries);
        }
        Verify(path, options, model, model.size());
    }
}

void Compaction(const fs::path& source, const fs::path& path, StoreOptions options,
                std::size_t repetition, const Model& model, const std::vector<std::string>& reads) {
    fs::copy(source, path, fs::copy_options::recursive);
    options.bloom_enabled = false;
    {
        Store store(path, options);
        const auto trial = Begin("compaction", "before", repetition, model, store, path);
        Reads(store, path, trial, model, reads);
    }
    fs::path compacted = path;
    compacted += "_compacted";
    fs::copy(source, compacted, fs::copy_options::recursive);
    {
        Store store(compacted, options);
        const auto trial = Begin("compaction", "forced", repetition, model, store, compacted);
        const auto start = Clock::now();
        store.Compact();
        const auto elapsed = Elapsed(start);
        Report(trial, "compact", {elapsed}, elapsed, store.Stats(), 0, DiskBytes(compacted));
        const auto after = Begin("compaction", "after", repetition, model, store, compacted);
        Reads(store, compacted, after, model, reads);
    }
    Verify(path, options, model, model.size());
    Verify(compacted, options, model, model.size());
}

void Mixed(const fs::path& source, const fs::path& path, const StoreOptions& options,
           std::size_t repetition, Model model, std::size_t operations, std::mt19937_64& random) {
    fs::copy(source, path, fs::copy_options::recursive);
    const auto keys = model.size();
    {
        Store store(path, options);
        const auto trial = Begin("mixed", "uniform", repetition, model, store, path);
        std::vector<char> actions;
        actions.insert(actions.end(), operations * 15 / 100, 'P');
        actions.insert(actions.end(), operations * 5 / 100, 'D');
        actions.resize(operations, 'G');
        Shuffle(actions, random);
        Samples all_samples;
        constexpr std::array labels{"get", "put", "delete", "write_plain", "write_maintenance",
                                    "put_plain", "put_maintenance", "delete_plain", "delete_maintenance"};
        std::array<Samples, labels.size()> samples;
        std::array<std::uint64_t, labels.size()> times{};
        const auto record = [&](std::size_t bucket, std::uint64_t ns) {
            samples[bucket].push_back(ns);
            times[bucket] += ns;
        };
        std::uint64_t elapsed = 0;
        std::size_t user_bytes = 0;
        for (std::size_t i = 0; i < actions.size(); ++i) {
            const auto id = random() % (keys * 2);
            const auto key = Key(id);
            const auto value = Value(id, i + 1);
            std::optional<std::string> found;
            const auto start = Clock::now();
            switch (actions[i]) {
            case 'P':
                store.Put(key, value);
                break;
            case 'D':
                store.Delete(key);
                break;
            default:
                found = store.Get(key);
                break;
            }
            const auto ns = Elapsed(start);
            all_samples.push_back(ns);
            elapsed += ns;
            if (actions[i] == 'G') {
                const auto expected = model.find(key);
                if (expected == model.end() ? found.has_value() : found != expected->second) {
                    throw std::runtime_error("reference mismatch for key " + key);
                }
                record(0, ns);
            } else {
                if (actions[i] == 'P') {
                    model[key] = value;
                    user_bytes += key.size() + value.size();
                } else {
                    model.erase(key);
                    user_bytes += key.size();
                }
                const bool maintenance = store.Stats().last_maintenance_time_ns != 0;
                record(actions[i] == 'P' ? 1 : 2, ns);
                record(3 + maintenance, ns);
                record((actions[i] == 'P' ? 5 : 7) + maintenance, ns);
            }
        }
        const auto disk = DiskBytes(path);
        Report(trial, "all", std::move(all_samples), elapsed, store.Stats(), user_bytes, disk);
        for (std::size_t i = 0; i < samples.size(); ++i) {
            // Engine counters are window totals and belong to the "all" row.
            StoreStats subgroup{};
            subgroup.l0_tables = store.Stats().l0_tables;
            subgroup.l1_tables = store.Stats().l1_tables;
            Report(trial, labels[i], std::move(samples[i]), times[i], subgroup, 0, disk);
        }
    }
    Verify(path, options, model, keys);
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 6) {
            throw std::runtime_error("usage: lsm_bench NEW_DIRECTORY REPETITION KEYS OPERATIONS MEMTABLE_BYTES");
        }
        const fs::path directory = argv[1];
        const auto repetition = std::stoull(argv[2]);
        const auto keys = std::stoull(argv[3]);
        const auto operations = std::stoull(argv[4]);
        const auto memtable_bytes = std::stoull(argv[5]);
        if (keys < 2 || keys > 100000000 || operations < 20 || operations > 100000000 ||
            memtable_bytes == 0 || !fs::create_directory(directory)) {
            throw std::runtime_error("invalid scale or benchmark directory already exists");
        }

        std::cout << "experiment,variant,repetition,initial_keys,seed,operation,operations,elapsed_ns,"
                     "ops_per_second,p50_ns,p95_ns,p99_ns,max_ns,wal_syncs,wal_bytes,flushes,"
                     "flush_bytes,flush_time_ns,compactions,compaction_read_bytes,compaction_write_bytes,"
                     "compaction_time_ns,max_maintenance_ns,table_probes,data_block_reads,bloom_probes,"
                     "bloom_negatives,bloom_false_positives,bloom_bytes,gets,user_bytes,manifest_bytes,"
                     "write_amplification,l0_before,l1_before,l0_after,l1_after,disk_before_bytes,disk_after_bytes\n";
        StoreOptions options;
        options.memtable_bytes = memtable_bytes;
        StoreOptions fixture_options = options;
        fixture_options.l0_compaction_trigger = 0;
        std::mt19937_64 random(seed);
        std::vector<std::size_t> sequential(keys);
        for (std::size_t i = 0; i < keys; ++i) {
            sequential[i] = i * 2;
        }
        auto uniform = sequential;
        Shuffle(uniform, random);
        const auto fixture = directory / "fixture";
        const auto model = Fixture(fixture, fixture_options, uniform);
        Writes(directory / "sequential", options, repetition, sequential, "sequential_insert", {}, 0);
        const auto overwrite = directory / "overwrite";
        fs::copy(fixture, overwrite, fs::copy_options::recursive);
        {
            Store store(overwrite, fixture_options);
            store.Compact();
        }
        Writes(overwrite, options, repetition, uniform, "random_overwrite", model, 1);
        std::vector<std::string> hits;
        std::vector<std::string> misses;
        std::vector<std::string> reads;
        for (std::size_t i = 0; i < operations; ++i) {
            const auto hit = Key(2 * (random() % keys));
            const auto miss = Key(2 * (random() % (keys - 1)) + 1);
            hits.push_back(hit);
            misses.push_back(miss);
            reads.push_back(i % 2 ? miss : hit);
        }
        Bloom(fixture, fixture_options, repetition, model, hits, misses);
        Compaction(fixture, directory / "before_compaction", fixture_options, repetition, model, reads);
        Mixed(fixture, directory / "mixed", options, repetition, model, operations, random);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
