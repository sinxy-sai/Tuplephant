"""Exercise actual libpq messages against the authenticated loopback server."""

import ctypes as c
import os
import secrets
import subprocess
import tempfile

pq = c.CDLL("libpq.so.5")
ptr, string, integer = c.c_void_p, c.c_char_p, c.c_int


def api(name, result, *args):
    function = getattr(pq, name)
    function.restype, function.argtypes = result, args
    return function


connect = api("PQconnectdb", ptr, string)
status = api("PQstatus", integer, ptr)
finish = api("PQfinish", None, ptr)
error = api("PQerrorMessage", string, ptr)
execute = api("PQexec", ptr, ptr, string)
prepare = api("PQprepare", ptr, ptr, string, string, integer, ptr)
prepared = api("PQexecPrepared", ptr, ptr, string, integer, ptr, ptr, ptr, integer)
params = api("PQexecParams", ptr, ptr, string, integer, ptr, ptr, ptr, ptr, integer)
result_status = api("PQresultStatus", integer, ptr)
value = api("PQgetvalue", string, ptr, integer, integer)
clear = api("PQclear", None, ptr)


def check(client, result, expected=1, first=None):
    try:
        assert result and result_status(result) == expected, error(client)
        if first is not None:
            assert value(result, 0, 0) == first
    finally:
        clear(result)


def test(port, passwords):
    def login(user, password):
        return connect(f"host=127.0.0.1 port={port} user={user} password={password} "
                       "dbname=tuplephant connect_timeout=4 sslmode=disable".encode())

    bad = login("reader", "wrong")
    assert status(bad) != 0 and b"authentication failed" in error(bad), error(bad)
    finish(bad)
    w, r = (login(role, key) for role, key in passwords.items())
    try:
        assert status(w) == 0 and status(r) == 0, (error(w), error(r))
        check(w, execute(w, b"CREATE TABLE t(id INT PRIMARY KEY, v TEXT);"))
        payload = b"It's $1; DROP TABLE t; --"
        args = (string * 2)(b"1", payload)
        check(w, params(w, b"INSERT INTO t VALUES ($1,$2) RETURNING v", 2, None,
                        args, None, None, 0), 2, payload)
        check(w, prepare(w, b"lookup", b"SELECT v FROM t WHERE id=$1", 1, None))
        for _ in range(2):
            check(w, prepared(w, b"lookup", 1, args, None, None, 0), 2, payload)
        check(w, params(w, b"SELECT $1+5", 1, (c.c_uint * 1)(23), args, None, None, 0), 2, b"6")
        for sql in (b"UPDATE t SET v='bad'", b"DELETE FROM t", b"ANALYZE t",
                    b"DROP TABLE t", b"INSERT INTO t VALUES (2,NULL)"):
            check(r, execute(r, sql), 7)
            assert b"read-only" in error(r)
        check(r, params(r, b"UPDATE t SET v=$1", 1, None, args, None, None, 0), 7)
        check(r, execute(r, b"SELECT v FROM t"), 2, payload)
    finally:
        finish(w)
        finish(r)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        passwords = {role: secrets.token_hex(16) for role in ("writer", "reader")}
        env = dict(os.environ)
        for role, password in passwords.items():
            env[f"TUPLEPHANT_{role.upper()}_PASSWORD"] = password
        proc = subprocess.Popen(["./tuplephant", "--listen", directory + "/db", "0"],
                                stderr=subprocess.PIPE, env=env)
        try:
            line = proc.stderr.readline()
            assert line.startswith(b"Tuplephant listening on 127.0.0.1:"), line
            test(int(line.split(b":")[-1]), passwords)
            print("libpq TCP authentication, prepared queries and read-only roles passed")
        finally:
            proc.terminate()
            _, logs = proc.communicate(timeout=5)
            assert not logs, logs
