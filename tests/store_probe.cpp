#include "lsmkv/store.hpp"

#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

std::string Decode(std::string_view hex) {
    if (hex == "-") {
        return {};
    }
    if (hex.empty() || hex.size() % 2 != 0) {
        throw std::invalid_argument("expected a hex string or -");
    }
    const auto nibble = [](char digit) {
        const auto position = std::string_view("0123456789abcdef").find(digit);
        if (position == std::string_view::npos) {
            throw std::invalid_argument("invalid hex digit");
        }
        return position;
    };
    std::string result;
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        result.push_back(static_cast<char>(nibble(hex[i]) * 16 + nibble(hex[i + 1])));
    }
    return result;
}

std::string Encode(std::string_view value) {
    constexpr char digits[] = "0123456789abcdef";
    if (value.empty()) {
        return "-";
    }
    std::string result;
    for (unsigned char byte : value) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 15]);
    }
    return result;
}

void Run(lsmkv::Store& store, std::istringstream& input) {
    std::string operation;
    std::string key;
    std::string value;
    input >> operation;
    if (operation == "put") {
        input >> key >> value;
        store.Put(Decode(key), Decode(value));
    } else if (operation == "get") {
        input >> key;
        const auto found = store.Get(Decode(key));
        std::cout << (found ? "VALUE " + Encode(*found) : "MISSING") << std::endl;
        return;
    } else if (operation == "delete") {
        input >> key;
        store.Delete(Decode(key));
    } else if (operation == "flush") {
        store.Flush();
    } else if (operation == "compact") {
        store.Compact();
    } else if (operation == "stats") {
        const auto stats = store.Stats();
        std::cout << "STATS " << stats.l0_tables << ' ' << stats.l1_tables << ' '
                  << stats.bloom_probes << ' ' << stats.bloom_negatives << ' '
                  << stats.bloom_false_positives << ' ' << stats.data_block_reads << ' '
                  << stats.bloom_corrupt_tables << std::endl;
        return;
    } else {
        throw std::invalid_argument("unknown operation");
    }
    std::cout << "OK" << std::endl;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 7) {
            throw std::invalid_argument(
                "usage: store_probe DIRECTORY MEMTABLE_BYTES WAL_BYTES L0_TRIGGER SST_BYTES BLOOM");
        }
        lsmkv::StoreOptions options;
        options.memtable_bytes = std::stoull(argv[2]);
        options.wal_bytes = std::stoull(argv[3]);
        options.l0_compaction_trigger = static_cast<unsigned>(std::stoul(argv[4]));
        options.sstable_target_bytes = std::stoull(argv[5]);
        options.bloom_enabled = std::string_view(argv[6]) != "off";
        options.build_bloom = std::string_view(argv[6]) != "legacy";

        lsmkv::Store store(argv[1], options);
        std::cout << "READY" << std::endl;
        std::string line;
        while (std::getline(std::cin, line)) {
            std::istringstream input(line);
            try {
                Run(store, input);
            } catch (const std::exception& error) {
                std::cout << "ERROR " << error.what() << std::endl;
            }
        }
    } catch (const std::exception& error) {
        std::cout << "ERROR " << error.what() << std::endl;
        return 1;
    }
}
