#!/usr/bin/env python3
"""Measure IVF candidates, recall, and latency on synthetic cosine queries."""

import argparse
import csv
import json
import math
from pathlib import Path
import random
import statistics
import subprocess
import tempfile


def vector(cluster, dimensions, randomizer, cluster_strength):
    values = [round(randomizer.uniform(-0.25, 0.25), 5) for _ in range(dimensions)]
    values[cluster] += cluster_strength
    return json.dumps(values, separators=(",", ":"))


def fixture_vector(identity, cluster, args):
    randomizer = random.Random(42 ^ (identity * 0x9E3779B9))
    return vector(cluster, args.dimensions, randomizer, args.cluster_strength)


def benchmark_append(run, root, args, index_ddl):
    source = root / "append.csv"
    with source.open("w", newline="") as output:
        writer = csv.writer(output)
        writer.writerow(("id", "embedding"))
        for offset in range(args.append_rows):
            cluster = offset * args.lists // args.append_rows
            identity = args.rows + offset
            writer.writerow((identity, fixture_vector(identity, cluster, args)))
    imported = run("import", "points", source, "--append")
    assert imported["rows"] == args.append_rows, imported

    needle = fixture_vector(args.rows, 0, args)
    query = (f"SELECT id FROM points ORDER BY array_cosine_distance(embedding,{needle}),id "
             f"LIMIT {args.k} APPROXIMATE USING INDEX points_ivf PROBES 1")
    pending = run("sql", query)
    assert int(pending["rows"][0][0]) == args.rows, pending
    assert pending["metrics"]["vectorTailRowsScanned"] == args.append_rows, pending

    refreshed = run("sql", "REFRESH INDEX points_ivf")
    assert refreshed["affectedRows"] == args.append_rows, refreshed
    indexed = run("sql", query)
    assert int(indexed["rows"][0][0]) == args.rows, indexed
    assert indexed["metrics"]["vectorTailRowsScanned"] == 0, indexed

    rebuilt = run("sql", index_ddl.replace("CREATE INDEX", "CREATE OR REPLACE INDEX", 1))
    return {"rows": args.append_rows, "queryWhilePending": pending["metrics"],
            "refresh": refreshed["metrics"], "queryAfterRefresh": indexed["metrics"],
            "rebuild": rebuilt["metrics"]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--rows", type=int, default=32768)
    parser.add_argument("--dimensions", type=int, default=32)
    parser.add_argument("--lists", type=int, default=16)
    parser.add_argument("--queries", type=int, default=16)
    parser.add_argument("--k", type=int, default=10)
    parser.add_argument("--cluster-strength", type=float, default=4.0,
                        help="Size of each cluster's signal relative to random component noise")
    parser.add_argument("--append-rows", type=int, default=0,
                        help="Measure incremental refresh and full rebuild after this many appends")
    parser.add_argument("--shuffle", action="store_true", help="Shuffle physical row order before import")
    args = parser.parse_args()
    if not 2 <= args.lists <= min(128, args.dimensions) or not 1 <= args.dimensions <= 16384:
        parser.error("--lists must be between 2 and the smaller of --dimensions and 128")
    if min(args.k, args.queries) < 1 or args.rows < max(args.lists, args.k):
        parser.error("--rows must cover --lists and --k. Query and result counts must be positive")
    if not math.isfinite(args.cluster_strength) or args.cluster_strength <= 0:
        parser.error("--cluster-strength must be positive and finite")
    if args.append_rows < 0:
        parser.error("--append-rows must be nonnegative")
    randomizer = random.Random(42)
    binary = args.binary.resolve()
    with tempfile.TemporaryDirectory(prefix="stratum-vector-bench-") as directory:
        root = Path(directory)
        database = root / "data"
        source = root / "embeddings.csv"
        ids = list(range(args.rows))
        if args.shuffle:
            random.Random(19).shuffle(ids)
        with source.open("w", newline="") as output:
            writer = csv.writer(output)
            writer.writerow(("id", "embedding"))
            for identity in ids:
                cluster = identity * args.lists // args.rows
                writer.writerow((identity, fixture_vector(identity, cluster, args)))

        def run(*command):
            return json.loads(subprocess.check_output([binary, *command, "--db", database, "--json"],
                                                     timeout=180))

        imported = run("import", "points", source, "--schema", f"id:int64,embedding:vector({args.dimensions})")
        assert imported["rows"] == args.rows, imported
        ddl = f"CREATE INDEX points_ivf ON points USING IVF (embedding) WITH (lists={args.lists})"
        built = run("sql", ddl)
        assert built["affectedRows"] == args.rows, built
        index_bytes = (database / "points_ivf.svi").stat().st_size
        probes = sorted({1, min(4, args.lists), args.lists})
        reports = {"exact": []} | {str(count): [] for count in probes}
        for attempt in range(args.queries + 1):
            needle = vector(attempt % args.lists, args.dimensions, randomizer, args.cluster_strength)
            query = (f"SELECT id,array_cosine_distance(embedding,{needle}) AS distance "
                     f"FROM points ORDER BY distance,id LIMIT {args.k}")
            exact = run("sql", query)
            exact_ids = {row[0] for row in exact["rows"]}
            if attempt:
                reports["exact"].append((1.0, exact["metrics"]))
            for count in probes:
                approx = run("sql", f"{query} APPROXIMATE USING INDEX points_ivf PROBES {count}")
                ids_found = {row[0] for row in approx["rows"]}
                if count == args.lists:
                    assert approx["rows"] == exact["rows"], (approx, exact)
                if attempt:
                    reports[str(count)].append((len(ids_found & exact_ids) / len(exact_ids), approx["metrics"]))

        summary = {}
        for label, results in reports.items():
            summary[label] = {"recallAtK": statistics.mean(recall for recall, _ in results)}
            for metric in ("elapsedMs", "rowsScanned", "storageBytesRead", "vectorIndexBytesRead"):
                summary[label][metric + "Median"] = statistics.median(data[metric] for _, data in results)
        report = {"rows": args.rows, "dimensions": args.dimensions, "lists": args.lists,
                  "queries": args.queries, "k": args.k, "shuffled": args.shuffle,
                  "clusterStrength": args.cluster_strength, "indexBytes": index_bytes,
                  "buildMs": built["metrics"]["elapsedMs"], "runs": summary}
        if args.append_rows:
            report["append"] = benchmark_append(run, root, args, ddl)
        print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
