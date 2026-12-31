"""Force three tree levels, then compare mixed mutations with SQLite."""

from pathlib import Path
import random
import sqlite3
import subprocess
import tempfile


def run(path, command, data="", *args):
    r = subprocess.run(["./tuplephant", command, str(path), *args], input=data, text=True,
                       capture_output=True, timeout=90)
    if r.returncode or (r.stderr and command != "--import-csv"):
        raise AssertionError((command, r.stderr, r.stdout[-500:]))
    return r.stdout


def compare(path, other, query):
    actual = run(path, "--sql", query + ";").splitlines()[1:-1]
    expected = [" | ".join("NULL" if v is None else str(v) for v in row)
                for row in other.execute(query)]
    if actual != expected:
        raise AssertionError((query, actual[:5], expected[:5], len(actual), len(expected)))


def main(folder):
    path = folder / "work.db"
    other = sqlite3.connect(":memory:")
    schema = ("CREATE TABLE t(id INTEGER PRIMARY KEY, k INTEGER, v TEXT);"
              "CREATE UNIQUE INDEX by_key ON t(k,v);")
    other.executescript(schema)
    run(path, "--sql", schema)
    size = 32000
    rows = [(i, i % 97, f"v{i}") for i in range(size)]
    other.executemany("INSERT INTO t VALUES (?,?,?)", rows)
    run(path, "--import-csv", "id,k,v\n" + "".join(f"{i},{k},{v}\n" for i, k, v in rows), "t")
    run(path, "--check")
    rng = random.Random(301)
    for step in range(4):
        batch = ["BEGIN;"]
        for _ in range(64):
            i = rng.randrange(size)
            batch.append(rng.choice([
                f"UPDATE t SET k=NULL WHERE id={i};",
                f"UPDATE t SET v='changed-{i}' WHERE id={i};",
                f"DELETE FROM t WHERE id={i};",
                f"UPDATE t SET k={i%23} WHERE id={i};",
            ]))
        batch.append("COMMIT;")
        if step == 1:
            batch.append("DELETE FROM t WHERE id>=5000;")
        if step == 2:
            batch.append("UPDATE t SET id=id+100000 WHERE k>=50;")
        changes = "\n".join(batch)
        other.executescript(changes)
        run(path, "--sql", changes)
        run(path, "--check")
        compare(path, other, "SELECT id,k,v FROM t WHERE k>=47 ORDER BY k,id")
        compare(path, other, "SELECT id,k,v FROM t WHERE id>=0 ORDER BY id")
    snapshot = folder / "copy.db"
    run(path, "--backup", "", str(snapshot))
    before = path.stat().st_size
    run(path, "--checkpoint")
    assert path.stat().st_size < before
    for db in (snapshot, path):
        run(db, "--check")
        compare(db, other, "SELECT id,k,v FROM t ORDER BY id")
    run(path, "--sql", "DELETE FROM t; INSERT INTO t VALUES(1,2,'new');")
    run(path, "--check")
    assert "1 | 2 | new" in run(path, "--sql", "SELECT * FROM t WHERE k=2;")
    other.close()
    print(f"{size} rows, 256 mixed mutations, backup and checkpoint verified")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        main(Path(directory))
