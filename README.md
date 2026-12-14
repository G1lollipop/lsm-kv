# LSM-Tree Key-Value Store

A C++20 embedded store for binary keys and values. It syncs a write-ahead log before acknowledging writes and uses indexed SSTables, Bloom filters and compaction for reads.

| Question | Evidence |
| --- | --- |
| What survives a process exit? | The [recovery suite](tests/recovery.py) covers 12 scenarios, including forced exits during flush and compaction. [Linux test results](bench/results/docker-20261202-141017-403/test-results.md) |
| How much work does a lookup avoid? | On missing keys within table ranges, Bloom filters cut median data-block reads per lookup from **9.90 to 0.08** across five Linux runs. [Benchmark results](bench/results/docker-20261202-141017-403/summary.md) |

## Minimal example

Each database lives in its own directory. Open one handle per directory and serialize calls on that handle.

```cpp
#include "lsmkv/store.hpp"

int main() {
    lsmkv::Store db("example-db");
    db.Put("language", "C++20");
    auto value = db.Get("language");  // std::optional<std::string>
    db.Delete("language");
    return value == "C++20" ? 0 : 1;
}
```

## Build and test

Use a C++20 compiler, CMake 3.16 or newer, and Python 3.8 or newer. Run from the repository root.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build --config Release --parallel
cmake -E chdir build ctest -C Release --output-on-failure
```

## Storage behavior

- A successful update has been appended to the write-ahead log and synchronized before it becomes visible in memory. Recovery replays complete records and trims a partial final record. An interrupted operation may be present after reopening if its record reached disk.
- The memory table flushes to immutable, indexed SSTables. A manifest identifies live files and records the sequence number covered by the checkpoint. Recovery uses this number to avoid replaying writes already in those tables.
- Point reads check memory, then L0 from newest to oldest, then the matching L1 key range. A deletion marker hides older values. Bloom filters include deleted keys so a filter cannot skip the table containing the deletion.
- Flush and compaction run synchronously. The write that triggers maintenance pays for it, which is reflected in its measured latency.

The recovery suite exercises process termination. See the [development and acceptance plan](DEVELOPMENT_PLAN.md) for the failure model, disk formats, and experimental design.

## Benchmarks

The [benchmark guide](bench/README.md) describes four workloads and the commands to generate raw CSV, latency percentiles, read counts, and write amplification. Run the benchmark on the filesystem you intend to measure.

In a local Linux container, five repetitions with 2,048 keys, 16,384 queries per read workload, and a 64 KiB MemTable produced the following medians. On range-contained missing keys, Bloom filters reduced engine data-block reads per Get from 9.896 to 0.080, using 2,680 bytes across ten tables. With Bloom lookups disabled, merging those ten L0 tables into one L1 table reduced block reads per Get from 7.787 to 1.000 on the mixed hit/miss query sequence. The merge wrote 0.57 MiB and took 21.39 ms. [Results and latency percentiles](bench/results/docker-20261202-141017-403/summary.md) · [Raw CSV](bench/results/docker-20261202-141017-403/raw.csv)
