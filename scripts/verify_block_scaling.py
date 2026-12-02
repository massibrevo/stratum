#!/usr/bin/env python3
"""Exercise an oversized persisted table and report query work."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--scratch", type=Path, help="Parent directory for the synthetic data")
    parser.add_argument("--rows", type=int, default=192_000)
    parser.add_argument("--payload-bytes", type=int, default=768)
    args = parser.parse_args()
    if args.rows < 40_000 or args.payload_bytes < 1:
        parser.error("--rows must be at least 40000 and --payload-bytes must be positive")

    binary = args.binary.resolve()
    with tempfile.TemporaryDirectory(prefix="stratum-scale-", dir=args.scratch) as name:
        root = Path(name)
        csv = root / "events.csv"
        database = root / "db"
        payload = b"x" * args.payload_bytes
        schema = "id:int64,amount:int64,payload:string"
        with csv.open("wb") as file:
            file.write(b"id,amount,payload\n")
            for row in range(args.rows):
                file.write(f"{row},{row % 100},".encode() + payload + b"\n")

        def run(*command):
            return json.loads(subprocess.check_output([binary, *command, "--db", database, "--json"],
                                                     timeout=90))

        def query(sql, *options):
            return run("sql", *options, sql)

        imported = run("import", "events", csv, "--schema", schema)
        assert imported["rows"] == args.rows, imported
        full = query("SELECT SUM(LENGTH(payload)) FROM events", "--max-memory-bytes", "16777216")
        assert full["rows"] == [[str(args.rows * args.payload_bytes)]], full
        predicate = f"SELECT COUNT(*) FROM events WHERE id >= {args.rows // 2}"
        parallel = query(predicate, "--max-memory-bytes", "16777216", "--threads", "4")
        assert parallel["rows"] == [[str((args.rows + 1) // 2)]], parallel
        assert parallel["metrics"]["scanWorkers"] == 4, parallel
        assert parallel["metrics"]["blocksSkipped"] > 0, parallel

        ordered = "SELECT id, amount FROM events ORDER BY amount DESC LIMIT 10 OFFSET 30000"
        spill = query(ordered, "--max-memory-bytes", "2097152", "--max-temp-bytes", "67108864",
                      "--temp-dir", root / "spill")
        assert spill["rows"] == query(ordered)["rows"], spill
        assert spill["metrics"]["spillBytesWritten"] > 0, spill
        assert not list((root / "spill").iterdir()), "query scratch files leaked"

        with ThreadPoolExecutor(max_workers=4) as readers:
            read_counts = list(readers.map(lambda _: query(predicate)["rows"], range(4)))
        assert all(result == parallel["rows"] for result in read_counts), read_counts

        subprocess.run([binary, "verify", "--db", database], check=True,
                       stdout=subprocess.DEVNULL, timeout=90)
        print(json.dumps({"csvBytes": csv.stat().st_size, "rows": args.rows,
                          "payloadBytesPerRow": args.payload_bytes, "fullScan": full["metrics"],
                          "parallelFilteredCount": parallel["metrics"], "externalSort": spill["metrics"],
                          "concurrentReaders": len(read_counts)}, indent=2))


if __name__ == "__main__":
    main()
