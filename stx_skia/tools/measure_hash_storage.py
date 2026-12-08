"""Hash-table costs and the bounded full-table probe.

Usage: measure_hash_storage.py [--record]

First requires build/candidate/stx_skia_hash_storage_tests --full-probe to finish within two
seconds (deleting the sole entry of a one-slot full table). Then runs its --benchmark seven
times and checks each workload's median and digest against stx_skia's own record
(tools/recorded.py). Writes build/hash-storage-measurements.json.
"""
import subprocess
import sys

import recorded

PROGRAM = "build/candidate/stx_skia_hash_storage_tests"


def run():
    text = subprocess.check_output([PROGRAM, "--benchmark"], text=True)
    rows = {}
    for line in text.splitlines():
        mode, count, iterations, elapsed, digest, table_bytes, slot_bytes = line.split(",")
        rows[f"{mode}:{count}"] = {"iterations": int(iterations), "seconds": float(elapsed),
            "digest": digest, "table_bytes": int(table_bytes), "slot_bytes": int(slot_bytes)}
    return rows


def main():
    probe = subprocess.run([PROGRAM, "--full-probe"], capture_output=True, text=True,
                           check=True, timeout=2)
    if "Removing the sole entry" not in probe.stdout:
        print("The full-table probe did not reach the removal")
        return 1
    return recorded.measure("measure_hash_storage", run, "hash-storage-measurements.json",
        "Tables are populated/reserved before timing. Lookup alternates deterministic "
        "hits/misses; churn removes one key and inserts a new key. Includes key hashing, "
        "probing and backward-shift deletion for two-int values, with distributed and "
        "constant-hash collision controls. Not application throughput, construction/growth "
        "cost or general value-type performance.", warmup=False)


if __name__ == "__main__":
    sys.exit(main())
