"""Generate a Markdown comparison from lsm_bench CSV rows."""

import argparse
import csv
import statistics
from collections import defaultdict
from pathlib import Path


def summarize(raw_path):
    with raw_path.open(newline="", encoding="utf-8") as source:
        groups = defaultdict(list)
        for row in csv.DictReader(source):
            row["absent_bloom_probes"] = int(row["bloom_negatives"]) + int(row["bloom_false_positives"])
            groups[row["experiment"], row["variant"], row["operation"]].append(row)

    def metric(rows, field, scale=1, precision=2):
        values = [float(row[field]) / scale for row in rows if row[field]]
        return f"{statistics.median(values):,.{precision}f}" if values else "—"

    def ratio(rows, numerator, denominator, scale=1):
        values = [
            scale * float(row[numerator]) / float(row[denominator])
            for row in rows
            if float(row[denominator]) > 0
        ]
        return f"{statistics.median(values):,.3f}" if values else "—"

    def table(title, columns, entries):
        return (
            [f"## {title}", "", "| " + " | ".join(columns) + " |"]
            + ["| " + " | ".join("---" for _ in columns) + " |"]
            + ["| " + " | ".join(entry) + " |" for entry in entries]
            + [""]
        )

    lines = [
        "# LSM-Tree benchmark comparison",
        "",
        "Each cell is the median of the corresponding per-run statistic.",
        "Operations per second uses summed API-call time. Disk size is logical file size.",
        "",
    ]
    lines += table(
        "Synchronous writes",
        ["Order", "Runs", "Puts", "Puts/s", "p50 µs", "p95 µs", "p99 µs",
         "WAL syncs", "Flushes", "Compactions", "Write amplification"],
        [
            [variant, str(len(rows)), metric(rows, "operations", precision=0),
             metric(rows, "ops_per_second"), metric(rows, "p50_ns", 1000),
             metric(rows, "p95_ns", 1000), metric(rows, "p99_ns", 1000),
             metric(rows, "wal_syncs", precision=0), metric(rows, "flushes", precision=0),
             metric(rows, "compactions", precision=0), metric(rows, "write_amplification")]
            for (experiment, variant, _), rows in groups.items()
            if experiment == "sync_writes"
        ],
    )
    lines += table(
        "Bloom and compaction reads",
        ["Experiment", "Variant", "Runs", "Gets", "p50 µs", "p95 µs", "p99 µs",
         "SST probes/Get", "Block reads/Get", "Bloom false positive %", "Bloom bytes"],
        [
            [experiment, variant, str(len(rows)), metric(rows, "gets", precision=0),
             metric(rows, "p50_ns", 1000), metric(rows, "p95_ns", 1000), metric(rows, "p99_ns", 1000),
             ratio(rows, "table_probes", "gets"), ratio(rows, "data_block_reads", "gets"),
             ratio(rows, "bloom_false_positives", "absent_bloom_probes", 100),
             metric(rows, "bloom_bytes", precision=0)]
            for (experiment, variant, operation), rows in groups.items()
            if experiment in ("bloom", "compaction") and operation == "get"
        ],
    )
    lines += table(
        "Forced compaction cost",
        ["Runs", "L0 before", "L1 after", "Read MiB", "Written MiB", "Time ms",
         "Disk before MiB", "Disk after MiB"],
        [
            [str(len(rows)), metric(rows, "l0_before", precision=0),
             metric(rows, "l1_after", precision=0), metric(rows, "compaction_read_bytes", 1024**2),
             metric(rows, "compaction_write_bytes", 1024**2), metric(rows, "compaction_time_ns", 1e6),
             metric(rows, "disk_before_bytes", 1024**2), metric(rows, "disk_after_bytes", 1024**2)]
            for (experiment, _, operation), rows in groups.items()
            if experiment == "compaction" and operation == "compact"
        ],
    )
    lines += table(
        "Mixed operations",
        ["Operation", "Runs", "Calls", "p50 µs", "p95 µs", "p99 µs", "Max µs",
         "Longest maintenance ms", "Write amplification"],
        [
            [operation, str(len(rows)), metric(rows, "operations", precision=0),
             metric(rows, "p50_ns", 1000), metric(rows, "p95_ns", 1000),
             metric(rows, "p99_ns", 1000), metric(rows, "max_ns", 1000),
             metric(rows, "max_maintenance_ns", 1e6) if operation == "all" else "—",
             metric(rows, "write_amplification")]
            for (experiment, _, operation), rows in groups.items()
            if experiment == "mixed"
        ],
    )
    return "\n".join(lines)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("raw", type=Path)
    parser.add_argument("summary", type=Path)
    args = parser.parse_args()
    args.summary.write_text(summarize(args.raw), encoding="utf-8")
