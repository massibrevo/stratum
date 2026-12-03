# Performance

## Workloads

- `csv_ingest` opens a local CSV, decodes, validates, and converts all four columns, then destroys the table. Each timed iteration processes one file. Counters report data records per second and input bytes per second, including the header bytes.
- `amount_scan` loads a table before timing begins. Each timed iteration sums its contiguous `double` amount column in row order. Counters report values per second and logical bytes scanned at eight bytes per value. This is a storage-access benchmark.

Each timer measures single-threaded elapsed time through Google Benchmark. File ingestion repeatedly visits the same file with no cache purge. Fresh-process timing and resident memory are collected separately. Neither setup controls the operating system's file cache. [Google Benchmark user guide](https://github.com/google/benchmark/blob/v1.9.1/docs/user_guide.md)

## Reproduce

Build the Release benchmark preset, then generate the four synthetic datasets with Python 3. Inputs contain one header and four columns in the transactions schema. The generator uses seed 42, sequential transaction IDs, five country names, decimal amounts with two fractional digits, and years 2023 through 2026.

```sh
cmake --preset bench
cmake --build --preset bench
for rows in 1000 100000 1000000 10000000; do
  file="datasets/generated/transactions-$rows.csv"
  python3 scripts/generate_transactions.py --rows "$rows" --seed 42 --output "$file"
done
for rows in 1000 100000 1000000 10000000; do
  cat "datasets/generated/transactions-$rows.csv" > /dev/null
done
build/bench/stratum_bench \
  --csv=datasets/generated/transactions-1000.csv \
  --csv=datasets/generated/transactions-100000.csv \
  --csv=datasets/generated/transactions-1000000.csv \
  --csv=datasets/generated/transactions-10000000.csv \
  --benchmark_min_time=0.15s --benchmark_repetitions=3 \
  --benchmark_out=build/bench/results.json --benchmark_out_format=json
```

For fresh-process measurements, launch one Python process per file. This example reports elapsed seconds and peak child RSS. The raw `ru_maxrss` unit is bytes on macOS and KiB on Linux.

```sh
schema=transaction_id:int64,country:string,amount:double,year:int64
for rows in 1000 100000 1000000 10000000; do
  python3 - build/bench/stratum inspect "datasets/generated/transactions-$rows.csv" --schema "$schema" <<'PY'
import resource
import subprocess
import sys
import time

start = time.perf_counter()
subprocess.run(sys.argv[1:], stdout=subprocess.DEVNULL, check=True)
print(sys.argv[3], time.perf_counter() - start,
      resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss)
PY
done
```

## v0.1.0 ingestion and column access baseline

Measured on 2026-12-01. Apple M3 Pro, arm64, 18 GB RAM, macOS 27.2 (26B123). Apple Clang 21.0.0 (clang-2100.3.34.2), macOS 14 deployment target, Release, CMake 3.31.6, Ninja 1.13.0, Google Benchmark 1.9.1, and Python 3.15.2. Measurements use the reproduction configuration above. Google Benchmark could not determine CPU frequency or set thread affinity on this host. The hardware identification comes from macOS System Information.

The first table reports median elapsed time and throughput over three repetitions. Iteration counts are per repetition. MiB and GiB use powers of 1024.

| Rows | File bytes | Ingest iterations | Ingest time | Million rows/s | CSV MiB/s | Scan iterations | Scan time | Column GiB/s |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1,000 | 24,059 | 575 | 0.375 ms | 2.67 | 61.2 | 292,057 | 0.741 µs | 10.06 |
| 100,000 | 2,597,334 | 6 | 37.6 ms | 2.66 | 65.8 | 2,663 | 81.0 µs | 9.20 |
| 1,000,000 | 26,978,368 | 1 | 387 ms | 2.58 | 66.5 | 258 | 0.791 ms | 9.42 |
| 10,000,000 | 279,783,733 | 1 | 3.83 s | 2.61 | 69.7 | 28 | 7.38 ms | 10.10 |

Each memory observation below comes from one fresh CLI process with stdout redirected. It includes process startup and all typed buffers. Operating system cache state was uncontrolled.

| Rows | Fresh-process elapsed | Peak RSS |
| ---: | ---: | ---: |
| 1,000 | 4.66 ms | 1.9 MiB |
| 100,000 | 42.0 ms | 9.0 MiB |
| 1,000,000 | 398 ms | 80.2 MiB |
| 10,000,000 | 4.30 s | 843.9 MiB |

Allocation counts and controlled cold-cache measurements are pending. Worker scaling is a future workload.


## v0.2.0 query baseline

Measured on 2026-12-01 on the same Apple M3 Pro with Apple Clang 21.0.0 (clang-2100.3.34.2), the Release preset, and the same seed-42 inputs. Four SQL workloads populate an in-memory database with the explicit transactions schema before timing. Each timed iteration includes parsing, binding, execution, and result construction. CSV loading is outside the measured interval.

```sh
build/bench/stratum_bench \
  --csv=datasets/generated/transactions-1000.csv \
  --csv=datasets/generated/transactions-100000.csv \
  --csv=datasets/generated/transactions-1000000.csv \
  --benchmark_filter='^sql_' --benchmark_min_time=0.15s --benchmark_repetitions=3 \
  --benchmark_out=build/bench/sql-results.json --benchmark_out_format=json
```

| Rows | Filtered SUM | GROUP BY and SUM | ORDER BY LIMIT 10 | Metadata COUNT |
| ---: | ---: | ---: | ---: | ---: |
| 1,000 | 24.5 µs | 48.7 µs | 32.1 µs | 0.518 µs |
| 100,000 | 2.45 ms | 4.81 ms | 2.96 ms | 0.516 µs |
| 1,000,000 | 22.6 ms | 46.9 ms | 26.8 ms | 0.515 µs |

Figures are medians over three repetitions. At one million rows the selected iterations per repetition were 9, 4, 8, and 405,624 in table order. The first three workloads scanned all one million rows. The metadata count examined no rows.

A separate one-million-row persistent run imported the same dataset with the explicit schema. Its table snapshot occupied 38,200,613 bytes. Each query ran in a fresh CLI process, with one warm-up and five measurements. The OS file cache was uncontrolled.

| Persisted workload | Median engine time | Median end-to-end CLI time |
| --- | ---: | ---: |
| `SELECT COUNT(*) FROM transactions` | 0.050 ms | 3.02 ms |
| `SELECT SUM(amount) FROM transactions WHERE amount >= 1000.00` | 53.5 ms | 56.9 ms |
| `SELECT country, COUNT(*), SUM(amount) AS total FROM transactions GROUP BY country ORDER BY total DESC` | 78.6 ms | 81.8 ms |
| `SELECT transaction_id, amount FROM transactions ORDER BY amount DESC LIMIT 10` | 59.1 ms | 62.6 ms |

The CLI timing includes process startup and JSON serialization. To reproduce it, import the one-million-row file with `stratum import transactions FILE --schema transaction_id:int64,country:string,amount:double,year:int64 --db PATH`, then time repeated `stratum sql --db PATH --json STATEMENT` invocations with a monotonic wall clock. The JSON `metrics.elapsedMs` field reports the engine interval.

## v0.3.0 projected snapshot reads

The projection benchmark generates a CSV with sequential IDs, a repeated text payload of a specified width, and integer amounts. It runs the same query against version 2 and version 1 snapshots using the v0.3.0 CLI as the reader in both cases. Build the v0.2.0 source tag separately to write the legacy file, or omit `--legacy-binary` to measure the current format alone.

```sh
cmake --preset release
cmake --build --preset release
python3 scripts/benchmark_projection.py --binary build/release/stratum \
  --legacy-binary /path/to/stratum-v0.2.0 --rows 100000 --payload-bytes 512 --runs 5
```

Measured on 2026-12-01 on the Apple M3 Pro with Apple Clang 21.0.0, macOS 27.2, and the Release preset. Each snapshot had one warm-up and five fresh-process runs. The query `SELECT SUM(amount) FROM wide WHERE id % 2 = 0` returned 2,450,000 and visited 100,000 rows on both formats. The input was 52,178,908 bytes with SHA-256 `93aed3797e7b46d26e14c213865235219a5840ea4641a372e3408de9ff73d904`.

| Snapshot format | Snapshot size | Logical bytes read | Median engine time | Median end-to-end CLI time |
| --- | ---: | ---: | ---: | ---: |
| Version 1 | 53,600,069 B | 53,600,069 B | 19.54 ms | 23.34 ms |
| Version 2 | 53,600,093 B | 1,600,093 B | 3.31 ms | 6.13 ms |

Version 2 avoided reading 97% of the snapshot by skipping the text column. The byte counts measure what the snapshot reader requests. OS cache state was uncontrolled. The benchmark reports the source data hash and reader binary hash alongside the median timings.

## v0.4.0 block storage under a container memory limit

The scale test generates 192,000 rows with a 768-byte text field, about 149 MB of CSV. It validates a complete text scan under a managed query budget, a four-worker filtered count, an external sort against an in-memory reference, and four concurrent readers. The complete scan touches every text field. GitHub CI runs the same workload in a container capped at 64 MiB with swap disabled.

```sh
docker build --tag stratum:scale-test .
validation=$(mktemp -d)
trap 'rm -rf -- "$validation"' EXIT
python3 scripts/verify_block_scaling.py --generate "$validation/events.csv"
docker run --rm --memory=64m --memory-swap=64m --cpus=2 --read-only --network none \
  --user "$(id -u):$(id -g)" -v "$validation:/validation" \
  -v "$PWD/scripts/verify_block_scaling.py:/opt/verify_block_scaling.py:ro" \
  stratum:scale-test python3 /opt/verify_block_scaling.py \
  --binary /usr/local/bin/stratum --scratch /validation --input /validation/events.csv
```

In the Linux arm64 run, the full scan consumed 148,999,773 logical snapshot bytes. The filtered count skipped 23 blocks, visited 97,792 rows, and consumed 787,786 logical snapshot bytes. The external sort wrote data to disk, returned the same rows as the in-memory sort, and cleaned up its temporary files.

## v0.4.0 persistent vector search

The benchmark imports 32,768 synthetic 32-dimensional vectors, builds a 16-list cosine IVF index, and runs 16 top-10 queries. Each timed SQL statement runs in a fresh CLI process after one warm-up per mode. Latencies are medians of the engine interval, excluding startup. Recall is the mean fraction of the exact top 10 returned by indexed search. The benchmark checks that requesting all lists reproduces the exact result for every query.

```sh
cmake --preset release
cmake --build --preset release
python3 scripts/benchmark_vector_index.py --binary build/release/stratum
python3 scripts/benchmark_vector_index.py --binary build/release/stratum --shuffle
python3 scripts/benchmark_vector_index.py --binary build/release/stratum --shuffle --cluster-strength 0.6
```

Measured on 2026-12-03 on the Apple M3 Pro with Apple Clang 21.0.0, macOS 27.2, and the Release preset. The operating system's file cache was uncontrolled. The index occupied 266,949 bytes in each run. Snapshot bytes exclude index reads.

| Input | Search | Recall@10 | Median rows scored | Median snapshot bytes read | Median engine time |
| --- | --- | ---: | ---: | ---: | ---: |
| Clusters stored together | Exact | 100% | 32,768 | 8,914,109 | 28.45 ms |
| Clusters stored together | 1 probe | 100% | 2,048 | 1,114,660 | 3.61 ms |
| Same vectors, shuffled storage | Exact | 100% | 32,768 | 8,914,087 | 28.37 ms |
| Same vectors, shuffled storage | 1 probe | 100% | 2,048 | 8,914,087 | 25.75 ms |
| Overlapping clusters, shuffled storage | Exact | 100% | 32,768 | 8,914,087 | 28.73 ms |
| Overlapping clusters, shuffled storage | 1 probe | 91.25% | 2,078.5 | 8,914,087 | 25.26 ms |
| Overlapping clusters, shuffled storage | 4 probes | 97.50% | 8,351.5 | 8,914,087 | 25.79 ms |

With the same vectors shuffled across blocks, one probe still reduced scoring work by 94% but touched every block. The overlapping-cluster run shows how increasing the probe count recovered more exact neighbors. Both effects depend on the embedding distribution and storage order.

### Appending and refreshing

The append benchmark starts with the same clustered dataset and adds 2,048 vectors to the indexed table. A one-probe query looks for one of the new vectors before and after refresh. A full rebuild on the same table provides a baseline. Each command runs in a fresh CLI process.

```sh
for run in 1 2 3; do
  python3 scripts/benchmark_vector_index.py --binary build/release/stratum --append-rows 2048
done
```

Medians over three runs on the same Apple M3 Pro Release configuration are below. During refresh, SQL row visits cover the new embeddings. Refresh also streams the existing posting lists while publishing the new index file.

| Operation | Median rows visited | Median engine time |
| --- | ---: | ---: |
| One-probe query while append is pending | 4,096 | 5.23 ms |
| Incremental refresh | 2,048 | 9.25 ms |
| One-probe query after refresh | 2,176 | 4.95 ms |
| Full rebuild | 69,632 | 67.98 ms |

## v0.4.0 moving aggregate window

The workload computes a 32-row moving integer sum across eight partitions and reduces the 100,000 window results to a checksum. The checksum is `-6418192`, independently verified with a Python deque for each partition. Measured on 2026-12-03 on the Apple M3 Pro Release configuration. Median engine time was 42.39 ms over three fresh CLI runs after one warm-up, with a 128 MiB configured query budget.

```sh
scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT
python3 - <<'PY' > "$scratch/events.csv"
print("id,grp,amount")
for i in range(100000):
    print(i, i % 8, i % 97 - 50, sep=",")
PY
build/release/stratum import events "$scratch/events.csv" --db "$scratch/db" \
  --schema id:int64,grp:int64,amount:int64
build/release/stratum sql --db "$scratch/db" --json --max-memory-bytes 134217728 '
  SELECT SUM(total) FROM (
    SELECT SUM(amount) OVER (
      PARTITION BY grp ORDER BY id ROWS BETWEEN 31 PRECEDING AND CURRENT ROW
    ) AS total FROM events
  ) AS rolling'
```
