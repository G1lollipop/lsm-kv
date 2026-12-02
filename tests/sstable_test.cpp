#include "../src/encoding.hpp"
#include "../src/sstable.hpp"

#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {

namespace sst = lsmkv::sst;

void Require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <class Operation>
void RequireError(Operation operation, const char* message) {
    try {
        operation();
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error(message);
}

void FlipByte(const std::filesystem::path& path, std::uint64_t offset) {
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    file.seekg(static_cast<std::streamoff>(offset));
    char byte = 0;
    file.get(byte);
    file.seekp(static_cast<std::streamoff>(offset));
    file.put(static_cast<char>(byte ^ 1));
    file.close();
    Require(!file.fail(), "could not flip byte");
}

void TestTable(const std::filesystem::path& path, bool bloom) {
    const std::string large_value(5000, '\0');
    const std::vector<sst::Entry> expected{
        {"", 1, std::string{}},
        {std::string("a\0z", 3), 2, std::nullopt},
        {"b", 3, large_value},
        {"c", 4, std::string("v\0", 2)},
        {std::string(1, static_cast<char>(0xff)), 5, "last"},
    };
    sst::Writer writer(path, bloom);
    RequireError([&] { sst::Writer duplicate(path); }, "writer replaced an existing table");
    for (const auto& entry : expected) {
        writer.Add(entry);
    }
    const auto estimated = writer.EstimatedBytes();
    const auto physical = writer.Finish();
    Require(physical == estimated && physical == std::filesystem::file_size(path),
            "incorrect file size");

    sst::Table table(path);
    Require(table.FirstKey().empty() && table.LastKey() == expected.back().key,
            "incorrect key range");
    Require(table.BloomUsable() == bloom && !table.BloomCorrupt() &&
                (table.BloomBytes() > 0) == bloom,
            "incorrect Bloom metadata");
    for (const auto& entry : expected) {
        sst::ReadStats stats;
        const auto hit = table.Get(entry.key, true, &stats);
        Require(hit && hit->key == entry.key && hit->sequence == entry.sequence &&
                    hit->value == entry.value,
                "lookup changed the record");
        Require(stats.data_blocks_read == 1 && stats.bloom_checks == (bloom ? 1U : 0U),
                "incorrect point read statistics");
    }

    {
        std::uint64_t bytes_read = 0;
        sst::Iterator iterator(table, &bytes_read);
        for (const auto& entry : expected) {
            Require(iterator.Valid() && iterator.Current().key == entry.key &&
                        iterator.Current().sequence == entry.sequence &&
                        iterator.Current().value == entry.value,
                    "iteration changed the record");
            iterator.Next();
        }
        Require(!iterator.Valid() && bytes_read > large_value.size() &&
                    bytes_read < table.FileSize(),
                "incorrect iteration end or data bytes");
    }
    sst::ReadStats bypass;
    Require(!table.Get("missing", false, &bypass) && bypass.data_blocks_read == 1,
            "missing in-range key did not probe a data block");
    if (bloom) {
        sst::ReadStats checks;
        for (int i = 0; i < 100; ++i) {
            Require(!table.Get("missing" + std::to_string(i), true, &checks),
                    "missing key returned a record");
        }
        Require(checks.bloom_checks == 100 && checks.bloom_negatives > 0 &&
                    checks.bloom_negatives + checks.data_blocks_read == 100 &&
                    checks.bloom_false_positives == checks.data_blocks_read,
                "incorrect Bloom miss statistics");

        // Bloom immediately precedes the fixed footer.
        FlipByte(path, physical - 48 - 5);
        sst::Table fallback(path);
        sst::ReadStats stats;
        const auto tombstone = fallback.Get(expected[1].key, true, &stats);
        Require(fallback.BloomCorrupt() && !fallback.BloomUsable() &&
                    tombstone && !tombstone->value && stats.data_blocks_read == 1 &&
                    stats.bloom_checks == 0,
                "damaged Bloom filter did not fall back");
    }

    FlipByte(path, 0);
    RequireError([&] { static_cast<void>(table.Get("", false)); },
                 "data corruption went undetected");
    FlipByte(path, 0);

    FlipByte(path, physical - 48 - table.BloomBytes() - 5);
    RequireError([&] { sst::Table invalid(path); }, "index corruption went undetected");
    FlipByte(path, physical - 48 - table.BloomBytes() - 5);

    FlipByte(path, physical - 1);
    RequireError([&] { sst::Table invalid(path); }, "footer corruption went undetected");
}

}  // namespace

int main() {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto directory = std::filesystem::current_path() /
                           ("sstable_test_" + std::to_string(nonce));
    if (!std::filesystem::create_directory(directory)) {
        return 1;
    }
    try {
        Require(lsmkv::encoding::Crc32c("123456789") == 0xe3069283U,
                "incorrect CRC32C algorithm");
        TestTable(directory / "plain.sst", false);
        TestTable(directory / "filtered.sst", true);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        std::filesystem::remove_all(directory);
        return 1;
    }
    std::filesystem::remove_all(directory);
}
