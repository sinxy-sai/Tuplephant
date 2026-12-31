"""Measure file growth and end-to-end latency. Each sample reopens the file."""

import argparse
import subprocess
import tempfile
import time
from pathlib import Path


def measure(size):
    with tempfile.TemporaryDirectory() as folder:
        path = Path(folder) / "bench.db"

        def run(sql):
            before = path.stat().st_size if path.exists() else 0
            start = time.perf_counter()
            result = subprocess.run(
                ["./tuplephant", "--sql", str(path)], input=sql, text=True,
                capture_output=True, timeout=120,
            )
            if result.returncode:
                raise RuntimeError(result.stderr)
            return result.stdout, (time.perf_counter() - start) * 1000, path.stat().st_size - before

        values = ",".join(f"({i},100)" for i in range(size))
        _, load, _ = run("CREATE TABLE accounts (id INT PRIMARY KEY, balance INT);"
                         f"INSERT INTO accounts VALUES {values};")
        changed, update, delta = run("UPDATE accounts SET balance=balance+1 WHERE id=0;")
        row, read, _ = run("SELECT balance FROM accounts WHERE id=0;")
        if changed != "UPDATE 1\n" or row.splitlines() != ["balance", "101", "SELECT 1"]:
            raise AssertionError((changed, row))
        if delta != 4116:
            raise AssertionError(f"expected one changed heap page, got {delta} bytes")
        print(f"{size},{load:.2f},{update:.2f},{read:.2f},{delta}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("rows", nargs="*", type=int, default=[1000, 10000, 50000])
    args = parser.parse_args()
    print("rows,load_ms,update_ms,read_ms,update_bytes")
    for size in args.rows:
        if size <= 0:
            parser.error("row count must be positive")
        measure(size)
