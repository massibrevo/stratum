#!/usr/bin/env python3
"""Measure the same persisted projection on indexed and optionally legacy snapshots."""

import argparse
from hashlib import sha256
import json
from pathlib import Path
import platform
import statistics
import subprocess
import tempfile
import time

SCHEMA = "id:int64,payload:string,amount:int64"
SQL = "SELECT SUM(amount) FROM wide WHERE id % 2 = 0"


def hash_file(path):
    digest = sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def generate(path, rows, payload_bytes):
    payload = b"x" * payload_bytes
    with path.open("wb") as output:
        output.write(b"id,payload,amount\n")
        for index in range(rows):
            output.write(str(index).encode() + b"," + payload + b"," + str(index % 100).encode() + b"\n")


def measure(binary, writer, directory, source, runs, expected_format):
    subprocess.run([writer, "import", "wide", source, "--db", directory, "--schema", SCHEMA],
                   check=True, stdout=subprocess.DEVNULL)
    snapshot = directory / "wide.stbl"
    with snapshot.open("rb") as file:
        signature = file.read(19)
    if signature.startswith(b"STRATUM SEGMENTS 1\n"):
        actual_format = 3
    elif signature.startswith(b"STRATUM") and len(signature) > 7:
        actual_format = signature[7]
    else:
        raise RuntimeError(f"{writer} produced an unrecognized snapshot")
    if expected_format is not None and actual_format != expected_format:
        raise RuntimeError(f"{writer} did not write snapshot format {expected_format}")
    command = [binary, "sql", "--db", directory, "--json", SQL]
    wall = []
    engine = []
    readings = []
    answer = None
    for attempt in range(runs + 1):
        start = time.perf_counter_ns()
        result = json.loads(subprocess.check_output(command))
        elapsed = (time.perf_counter_ns() - start) / 1_000_000
        if attempt:
            wall.append(elapsed)
            engine.append(result["metrics"]["elapsedMs"])
            readings.append(result["metrics"]["storageBytesRead"])
        if attempt and answer != result["rows"]:
            raise RuntimeError("query result changed between repetitions")
        answer = result["rows"]
    if len(set(readings)) != 1:
        raise RuntimeError("logical byte count changed between repetitions")
    snapshot_bytes = snapshot.stat().st_size
    snapshot_bytes += sum(file.stat().st_size for file in (directory / ".stratum-segments").glob("*.blk"))
    return {"format": actual_format, "snapshotBytes": snapshot_bytes,
            "logicalBytesRead": readings[0], "rowsScanned": result["metrics"]["rowsScanned"],
            "medianEngineMs": statistics.median(engine), "medianCliMs": statistics.median(wall),
            "result": answer}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True, help="Stratum v0.3.0 or newer")
    parser.add_argument("--legacy-binary", type=Path, help="Stratum v0.2.0 or v0.3.0 for writing legacy files")
    parser.add_argument("--rows", type=int, default=100_000)
    parser.add_argument("--payload-bytes", type=int, default=512)
    parser.add_argument("--runs", type=int, default=5)
    args = parser.parse_args()
    if args.rows < 1 or args.payload_bytes < 1 or args.runs < 1:
        parser.error("--rows, --payload-bytes, and --runs must be positive")
    binary = args.binary.resolve()
    with tempfile.TemporaryDirectory(prefix="stratum-projection-") as directory:
        root = Path(directory)
        data = root / "wide.csv"
        generate(data, args.rows, args.payload_bytes)
        output = {"platform": platform.platform(), "architecture": platform.machine(),
                  "version": subprocess.check_output([binary, "--version"], text=True).strip(),
                  "binarySha256": hash_file(binary), "inputSha256": hash_file(data),
                  "rows": args.rows, "payloadBytesPerRow": args.payload_bytes,
                  "inputBytes": data.stat().st_size, "runs": args.runs, "sql": SQL,
                  "indexed": measure(binary, binary, root / "indexed", data, args.runs, None)}
        if args.legacy_binary:
            legacy = args.legacy_binary.resolve()
            output["legacyWriterVersion"] = subprocess.check_output([legacy, "--version"], text=True).strip()
            output["legacy"] = measure(binary, legacy, root / "legacy", data, args.runs, None)
            if output["legacy"]["result"] != output["indexed"]["result"]:
                raise RuntimeError("legacy and indexed results differ")
    print(json.dumps(output, indent=2))


if __name__ == "__main__":
    main()
