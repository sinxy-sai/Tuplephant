"""Check Tuplephant SELECT results against the common subset of SQLite SQL."""

from pathlib import Path
import random
import sqlite3
import subprocess
import tempfile


def fixture(rng):
    rows = []
    for i in range(1, 220):
        a = "NULL" if i % 19 == 0 else rng.randint(-7, 14)
        b = "NULL" if i % 11 == 0 else rng.randint(1, 30)
        rows.append(f"({i},{a},{b},'item{i % 9}')")
    rng.shuffle(rows)
    return (
        "CREATE TABLE t (id INT PRIMARY KEY, a INT, b INT, c TEXT);\n"
        f"INSERT INTO t VALUES {','.join(rows)};\n"
        "CREATE INDEX idx_a ON t(a);\n"
        "CREATE INDEX idx_b ON t(b);\n"
    )


def queries(rng):
    for _ in range(400):
        n = rng.randrange(-10, 26)
        op = rng.choice(("=", "!=", "<", ">", "<=", ">="))
        where = rng.choice([
            f"a {op} {n}", f"{n} {op} a", f"b {op} {n} AND a<=10",
            f"a {op} {n} OR b>12", f"NOT a {op} {n}", f"(a+2)*3 {op} {n}",
            f"{n} {op} b OR b IS NULL",
        ])
        yield rng.choice([
            f"SELECT a, count(b), sum(b), min(c), max(id) FROM t WHERE {where} GROUP BY a ORDER BY a",
            f"SELECT id, c, b FROM t WHERE {where} ORDER BY b,id LIMIT 11 OFFSET 3",
            f"SELECT DISTINCT b FROM t WHERE {where} ORDER BY b",
            f"SELECT count(*), max(b), min(a), sum(a*b) FROM t WHERE {where}",
            f"SELECT x.id, count(y.id), max(y.c) FROM t x LEFT JOIN t y ON x.a=y.b "
            f"WHERE x.id>{n} GROUP BY x.id ORDER BY x.id LIMIT 15",
            f"SELECT id, a, b FROM t WHERE {where} ORDER BY a,id DESC LIMIT 23",
        ])


def main():
    rng = random.Random(1641)
    setup = fixture(rng)
    statements = list(queries(rng))
    reference = sqlite3.connect(":memory:")
    reference.executescript(setup)
    with tempfile.TemporaryDirectory() as directory:
        command = ["./tuplephant", "--sql", str(Path(directory) / "test.db")]
        subprocess.run(command, text=True, input=setup, check=True, stdout=subprocess.DEVNULL)
        result = subprocess.run(
            command, text=True, input=";\n".join(statements) + ";\n",
            stdout=subprocess.PIPE, check=True, timeout=60,
        )
    lines = iter(result.stdout.splitlines())
    for i, query in enumerate(statements):
        # SQLite sorts NULL first by default, Tuplephant follows PostgreSQL.
        sql = query.replace("ORDER BY a", "ORDER BY a NULLS LAST")
        sql = sql.replace("ORDER BY b", "ORDER BY b NULLS LAST")
        expected = [
            " | ".join("NULL" if v is None else str(v) for v in row)
            for row in reference.execute(sql)
        ]
        expected.append(f"SELECT {len(expected)}")
        next(lines, None)  # Column display names differ for expressions.
        actual = [next(lines, None) for _ in expected]
        if actual != expected:
            raise AssertionError(f"query {i}: {query}\nexpected {expected}\ngot {actual}")
    if next(lines, None) is not None:
        raise AssertionError("unexpected output after final result")
    reference.close()
    print(f"{len(statements)} SELECT results matched SQLite")


if __name__ == "__main__":
    main()
