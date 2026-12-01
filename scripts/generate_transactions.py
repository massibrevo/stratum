#!/usr/bin/env python3
"""Write a seeded synthetic transactions CSV using only the Python standard library."""

import argparse
import csv
from pathlib import Path
import random

COUNTRIES = ("Italy", "Spain", "Germany", "France", "Portugal")
MAX_INT64 = (1 << 63) - 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rows", type=int, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--seed", type=int, default=42)
    args = parser.parse_args()
    if not 0 <= args.rows <= MAX_INT64:
        parser.error("--rows must be between 0 and the maximum int64 value")

    rng = random.Random(args.seed)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open("w", encoding="utf-8", newline="") as output:
        writer = csv.writer(output, lineterminator="\n")
        writer.writerow(("transaction_id", "country", "amount", "year"))
        for transaction_id in range(1, args.rows + 1):
            country = rng.choice(COUNTRIES)
            units, cents = divmod(rng.randrange(1_000_001), 100)
            writer.writerow((transaction_id, country, f"{units}.{cents:02d}", rng.randint(2023, 2026)))


if __name__ == "__main__":
    main()
