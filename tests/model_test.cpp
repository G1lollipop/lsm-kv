#include "lsmkv/store.hpp"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

constexpr unsigned kSeed = 0x702c18;
using Model = std::unordered_map<std::string, std::string>;

class TestDirectory {
public:
    TestDirectory() {
        const auto root = std::filesystem::temp_directory_path();
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (unsigned attempt = 0; attempt < 100; ++attempt) {
            path = root / ("lsmkv-model-" + std::to_string(stamp) + "-" +
                           std::to_string(attempt));
            if (std::filesystem::create_directory(path)) {
                return;
            }
        }
        throw std::runtime_error("could not create a unique test directory");
    }

    ~TestDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }

    std::filesystem::path path;
};

std::string RandomBytes(std::mt19937& random, std::size_t size) {
    std::string bytes(size, '\0');
    for (char& byte : bytes) {
        byte = static_cast<char>(random() & 0xff);
    }
    return bytes;
}

void Check(const lsmkv::Store& store, const Model& model,
           const std::vector<std::string>& keys, std::size_t index,
           unsigned round, unsigned step, const char* phase) {
    const auto it = model.find(keys[index]);
    std::optional<std::string> expected;
    if (it != model.end()) {
        expected = it->second;
    }
    if (store.Get(keys[index]) != expected) {
        throw std::runtime_error(std::string("Get mismatch ") + phase + ", round " +
                                 std::to_string(round) + ", step " + std::to_string(step) +
                                 ", key index " + std::to_string(index));
    }
}

void CheckAll(const lsmkv::Store& store, const Model& model,
              const std::vector<std::string>& keys,
              unsigned round, unsigned step, const char* phase) {
    for (std::size_t index = 0; index < keys.size(); ++index) {
        Check(store, model, keys, index, round, step, phase);
    }
}

void Run() {
    TestDirectory directory;
    std::mt19937 random(kSeed);
    std::vector<std::string> keys{"", "a", std::string("a\0", 2),
                                  std::string("a\0\xff", 3), std::string("\xff", 1)};
    for (unsigned i = 0; i < 32; ++i) {
        auto key = RandomBytes(random, 2 + random() % 18);
        key.push_back(static_cast<char>(i));
        keys.push_back(key);
    }

    lsmkv::StoreOptions options;
    options.memtable_bytes = 384;
    options.wal_bytes = 768;
    options.l0_compaction_trigger = 3;
    options.sstable_target_bytes = 1024;
    Model model;
    constexpr unsigned rounds = 8;
    constexpr unsigned steps = 52;

    for (unsigned round = 0; round < rounds; ++round) {
        options.bloom_enabled = round % 2 == 0;
        lsmkv::Store store(directory.path, options);
        CheckAll(store, model, keys, round, 0, "after open");

        for (unsigned step = 0; step < steps; ++step) {
            const auto operation = random() % 10;
            const auto index = random() % (keys.size() - 1);
            const auto& key = keys[index];
            if (step == 0) {
                store.Put("", "");
                model[""] = "";
            } else if (step == 1) {
                store.Delete("");
                model.erase("");
            } else if (operation < 5) {
                const auto size = random() % 8 == 0 ? 0 : 1 + random() % 147;
                const auto value = RandomBytes(random, size);
                store.Put(key, value);
                model[key] = value;
            } else if (operation < 8) {
                store.Delete(key);
                model.erase(key);
            }
            Check(store, model, keys, step < 2 ? 0 : index, round, step, "after operation");
            if (step == 0 || step == 13) {
                store.Flush();
                CheckAll(store, model, keys, round, step, "after flush");
            }
            if (step == 31) {
                store.Compact();
                CheckAll(store, model, keys, round, step, "after compaction");
            }
        }
        CheckAll(store, model, keys, round, steps, "before close");
    }

    lsmkv::Store store(directory.path, options);
    CheckAll(store, model, keys, rounds, 0, "after final reopen");
}

}  // namespace

int main() {
    try {
        Run();
    } catch (const std::exception& error) {
        std::cerr << "model test seed " << kSeed << ": " << error.what() << '\n';
        return 1;
    }
}
