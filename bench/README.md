# LSM-Tree benchmarks

Build the benchmark in Release mode and write each run to a fresh output directory.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --target lsm_bench
python bench/run.py --exe build/bench/lsm_bench --output bench/results/linux
```

On Windows with a multi-config generator, use `build/bench/Release/lsm_bench.exe`.
The defaults are five repetitions, 100,000 distinct 16-byte keys, 256-byte values,
100,000 read or mixed operations per repetition, and a 1 MiB MemTable target.
For a shorter run that still generates overlapping tables and synchronous maintenance,
add `--keys 2048 --operations 4096 --memtable-bytes 65536`.
The acceptance run uses a Linux container. Keep each database on the volume whose results you
want to measure.

The output consists of `raw.csv` with one row per workload and subgroup per repetition,
`summary.md` with the medians across repetitions, and `environment.json` with scale,
source identity, hardware and filesystem details where available. Regenerate the
Markdown tables with the following command.

```sh
python bench/summarize.py bench/results/linux/raw.csv bench/results/linux/summary.md
```

## Workloads

| Experiment | Procedure |
| --- | --- |
| Synchronous writes | Insert each key once into a fresh store in sequential order. In a separate store with a compacted copy of the fixture, overwrite each key with a different value in shuffled order. Include automatic flush and compaction in the triggering call. |
| Bloom reads | Reopen the same flushed tables with Bloom lookup enabled and disabled. Replay matching sequences of present even keys and absent odd keys within the database range. |
| Compaction | Copy the same closed database twice. Force compaction on one copy with Bloom lookup disabled on both. Measure forced compaction and replay the same alternating hit and miss sequence on both copies. |
| Mixed operations | Load a fresh copy of the flushed fixture and replay uniform 80% Get, 15% Put, and 5% Delete requests. Integer truncation for writes and deletes assigns any remainder to Gets. Classify writes by whether they triggered synchronous maintenance. |

The mixed copy starts with the fixture's L0 tables and automatic compaction
enabled. If that starting table count meets the trigger, the first write
compacts them, and the measured window includes its cost.

Every timed read is compared against a reference map after its timer stops. The
harness closes and reopens the store and checks every key in the workload key space
against the map. Every read comparison uses an identical untimed warm-up pass.
The seed and operation schedule repeat across runs. `initial_keys` describes the
population at the start of the timing window, so it is zero for sequential inserts.
Comparison runs use one client and issue calls serially.

The latency columns use the nearest-rank percentile per repetition.
Throughput uses the sum of timed API-call durations. The mixed subgroup rows
contain subgroup latencies and counts, while the full mixed row carries the engine
counters for the entire window. Write amplification includes WAL bytes and SST
bytes written by flush and compaction, divided by Put key plus value bytes and
Delete key bytes. Manifest metadata is reported separately. Initial population,
warm-up, reopening and final verification are outside timed windows.

Block reads count Store requests to read an SST data block, including requests
satisfied by the operating system page cache. Bloom false positive percentage
uses probes for keys absent from the probed table as its denominator. These
are the directly excluded keys plus the false positives. Disk bytes count logical
files in the database directory. WAL syncs include both durable operation
appends and WAL checkpoint truncations. Timing varies with the processing
environment, storage, and filesystem. Compare each mode within its recorded
environment.
