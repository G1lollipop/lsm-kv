# LSM-Tree benchmark comparison

Each cell is the median of the corresponding per-run statistic.
Operations per second uses summed API-call time. Disk size is logical file size.

## Synchronous writes

| Order | Runs | Puts | Puts/s | p50 µs | p95 µs | p99 µs | WAL syncs | Flushes | Compactions | Write amplification |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| sequential_insert | 5 | 2,048 | 371.29 | 2,498.85 | 3,423.09 | 5,273.75 | 2,057 | 9 | 2 | 3.05 |
| random_overwrite | 5 | 2,048 | 361.01 | 2,526.69 | 3,716.82 | 6,163.04 | 2,057 | 9 | 2 | 4.29 |

## Bloom and compaction reads

| Experiment | Variant | Runs | Gets | p50 µs | p95 µs | p99 µs | SST probes/Get | Block reads/Get | Bloom false positive % | Bloom bytes |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| bloom | hit_off | 5 | 16,384 | 198.61 | 412.39 | 604.63 | 5.700 | 5.700 | — | 2,680 |
| bloom | miss_off | 5 | 16,384 | 347.83 | 534.29 | 846.44 | 9.896 | 9.896 | — | 2,680 |
| bloom | hit_on | 5 | 16,384 | 34.44 | 74.14 | 140.21 | 5.700 | 1.037 | 0.782 | 2,680 |
| bloom | miss_on | 5 | 16,384 | 0.79 | 33.34 | 54.32 | 9.896 | 0.080 | 0.810 | 2,680 |
| compaction | before | 5 | 16,384 | 293.23 | 485.21 | 727.03 | 7.787 | 7.787 | — | 2,680 |
| compaction | after | 5 | 16,384 | 33.80 | 65.64 | 129.38 | 1.000 | 1.000 | — | 2,572 |

## Forced compaction cost

| Runs | L0 before | L1 after | Read MiB | Written MiB | Time ms | Disk before MiB | Disk after MiB |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 5 | 10 | 1 | 0.57 | 0.57 | 21.39 | 0.57 | 0.57 |

## Mixed operations

| Operation | Runs | Calls | p50 µs | p95 µs | p99 µs | Max µs | Longest maintenance ms | Write amplification |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| all | 5 | 16,384 | 37.49 | 2,737.55 | 3,595.87 | 45,854.39 | 39.65 | 5.09 |
| get | 5 | 13,108 | 32.68 | 124.53 | 179.58 | 2,408.31 | — | — |
| put | 5 | 2,457 | 2,503.74 | 3,648.95 | 5,620.64 | 45,854.39 | — | — |
| delete | 5 | 819 | 2,481.40 | 3,676.40 | 6,715.61 | 24,449.26 | — | — |
| write_plain | 5 | 3,264 | 2,495.17 | 3,542.74 | 5,105.57 | 12,193.29 | — | — |
| write_maintenance | 5 | 12 | 17,061.57 | 42,322.49 | 42,322.49 | 42,322.49 | — | — |
| put_plain | 5 | 2,449 | 2,502.24 | 3,579.59 | 5,079.60 | 11,773.26 | — | — |
| put_maintenance | 5 | 8 | 16,624.69 | 42,322.49 | 42,322.49 | 42,322.49 | — | — |
| delete_plain | 5 | 815 | 2,478.39 | 3,492.58 | 5,038.90 | 8,728.42 | — | — |
| delete_maintenance | 5 | 4 | 15,887.55 | 24,449.26 | 24,449.26 | 24,449.26 | — | — |
