"""Reproduce the original 60 rows; fail on any field difference."""
import argparse
import csv
from decimal import Decimal
from pathlib import Path
import subprocess
from statistics import mean

CASES = ("arrival_16ms", "arrival_32ms_uniform_capacity2", "arrival_32ms_uniform_capacity8")
STRATEGIES = ("random", "round_robin", "least_loaded", "cache_slo_adaptive")
METRICS = ("ok", "avg_ms", "p95_ms", "p99_ms", "slo_violation_pct", "token_hit_pct")
SEEDS = range(2026, 2031)


def parse(raw):
    rows = {}
    seed = None
    for line in raw.splitlines():
        if line.startswith("Workload seed: "):
            seed = int(line.split()[-1])
        fields = line.split()
        if not fields or fields[0] not in STRATEGIES:
            continue
        key = (seed, fields[0])
        if key in rows or len(fields) != 7 or seed not in SEEDS:
            raise ValueError(f"Malformed or duplicate row: {line}")
        rows[key] = tuple(Decimal(v.rstrip("%")) for v in fields[1:])
    return rows


def compare(case, actual):
    raw = (Path(__file__).resolve().parent / "results" / (case + ".txt")).read_text()
    expected = parse(raw)
    complete = {(seed, strategy) for seed in SEEDS for strategy in STRATEGIES}
    if set(expected) != complete or set(actual) != complete:
        raise ValueError(f"{case}: incomplete matrix")
    errors = []
    for key, row in expected.items():
        for name, old, new in zip(METRICS, row, actual[key]):
            if old != new:
                errors.append((case, *key, name, old, new))
    return errors


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    parser.add_argument("--out", type=Path, default=Path("build/replay"))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    differences = []
    with (args.out / "means.csv").open("w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(("case", "strategy", *METRICS))
        for case in CASES:
            chunks = []
            for seed in SEEDS:
                result = subprocess.run([str(args.binary.resolve()), str(seed), case],
                                        text=True, capture_output=True, check=True, timeout=120)
                rows = parse(result.stdout)
                if set(rows) != {(seed, s) for s in STRATEGIES}:
                    raise ValueError(f"Unexpected row set for {case}, {seed}")
                chunks.append(result.stdout)
            raw = "".join(chunks)
            (args.out / (case + ".txt")).write_text(raw)
            actual = parse(raw)
            differences.extend(compare(case, actual))
            for strategy in STRATEGIES:
                values = zip(*(actual[seed, strategy] for seed in SEEDS))
                writer.writerow((case, strategy, *(mean(series) for series in values)))
    for error in differences:
        print(*error)
    if differences:
        raise SystemExit(f"{len(differences)} differing fields")
    print("All 60 rows and 360 numeric fields match at the recorded precision.")


if __name__ == "__main__":
    main()
