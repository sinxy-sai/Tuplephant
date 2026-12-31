"""Exercise actual libpq messages against the authenticated loopback server."""

import ctypes as c
import os
import secrets
import shutil
import subprocess
import struct
import time
import tempfile
from tls import identity, server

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


def test_copy(w, r):
    put = api("PQputCopyData", integer, ptr, string, integer)
    end = api("PQputCopyEnd", integer, ptr, string)
    get = api("PQgetCopyData", integer, ptr, c.POINTER(ptr), integer)
    release = api("PQfreemem", None, ptr)
    result = api("PQgetResult", ptr, ptr)

    def upload(sql, payload, expected=1, abort=None, extended=False):
        start = (params(w, sql, 0, None, None, None, None, 0)
                 if extended else execute(w, sql))
        check(w, start, 4)
        for off in range(0, len(payload), 7):
            part = payload[off:off + 7]
            assert put(w, part, len(part)) == 1, error(w)
        assert end(w, abort) == 1, error(w)
        check(w, result(w), expected)
        assert not result(w), error(w)

    def download(sql):
        check(r, execute(r, sql), 3)
        out = bytearray()
        buf = ptr()
        while True:
            length = get(r, c.byref(buf), 0)
            if length == -1:
                break
            assert length > 0, error(r)
            out.extend(c.string_at(buf, length))
            release(buf)
        check(r, result(r))
        assert not result(r), error(r)
        return bytes(out)

    for name in (b"bulk", b"replica"):
        check(w, execute(w, b"CREATE TABLE " + name + b"(id INT PRIMARY KEY,n TEXT,x REAL,b BOOL)"))
    rows = b'id,n,x,b\n1,"a""b,\nc",1.25,true\n2,"",,false\n3,,,true\n'
    upload(b"COPY bulk FROM STDIN WITH (FORMAT CSV, HEADER true)", rows)
    assert download(b"COPY bulk TO STDOUT CSV HEADER") == rows
    text = b'4\tline\\tbreak\\n\\\\N\t-2.5\t\\N\n'
    upload(b"COPY bulk FROM STDIN", text, extended=True)
    expected = b'1\ta"b,\\nc\t1.25\ttrue\n2\t\t\\N\tfalse\n3\t\\N\t\\N\ttrue\n' + text
    assert download(b"COPY bulk TO STDOUT") == expected
    binary = download(b"COPY bulk TO STDOUT (FORMAT binary)")
    assert binary.startswith(b"PGCOPY\n\xff\r\n\0" + bytes(8) + struct.pack("!hIq", 4, 8, 1))
    assert binary.endswith(b"\xff\xff")
    feed = b"COPY replica FROM STDIN (FORMAT binary)"
    upload(feed, binary[:-1], 7)
    upload(feed, binary + b"trailing", 7)
    upload(feed, binary)
    assert download(b"COPY replica TO STDOUT") == expected
    upload(b"COPY bulk FROM STDIN", b"5\tabc\t2\tt\n1\tdup\t3\tt\n", 7)
    upload(b"COPY bulk FROM STDIN", b"5\txyz\t4\tf\n", 7, b"client abort")
    check(r, execute(r, b"COPY bulk FROM STDIN"), 7)
    check(w, execute(w, b"COPY bulk TO '/tmp/file'"), 7)
    assert download(b"COPY bulk TO STDOUT") == expected


def test(port, passwords, root, legacy=False):
    def login(user, password, mode="require", extra=""):
        return connect(f"host=127.0.0.1 port={port} user={user} password={password} "
                       f"dbname=tuplephant connect_timeout=4 sslmode=verify-full sslrootcert={root} "
                       f"channel_binding={mode} {extra}".encode())

    for user, password in (("reader", "wrong"), ("disabled", passwords["reader"])):
        bad = login(user, password, "disable")
        assert status(bad) != 0 and b"authentication failed" in error(bad), error(bad)
        finish(bad)
    normal = login("reader", passwords["reader"], "disable")
    try:
        assert status(normal) == 0, error(normal)
        check(normal, execute(normal, b"SELECT current_user"), 2, b"reader")
    finally:
        finish(normal)
    if legacy:
        refused = login("reader", passwords["reader"])
        assert status(refused) != 0, "channel binding must not accept password authentication"
        finish(refused)
        return
    if api("PQlibVersion", integer)() >= 170000:
        direct = login("writer", passwords["writer"], extra="sslnegotiation=direct")
        try:
            assert status(direct) == 0, error(direct)
            check(direct, execute(direct, b"SELECT current_user"), 2, b"writer")
        finally:
            finish(direct)
    w, r = (login(role, key) for role, key in passwords.items())
    try:
        assert api("PQsslInUse",integer,ptr)(w)==1
        assert status(w) == 0 and status(r) == 0, (error(w), error(r))
        check(w, execute(w, b"CREATE TABLE t(id INT PRIMARY KEY, v TEXT);"))
        test_copy(w, r)
        payload = b"It's $1; DROP TABLE t; --"
        args = (string * 2)(b"1", payload)
        check(w, params(w, b"INSERT INTO t VALUES ($1,$2) RETURNING v", 2, None,
                        args, None, None, 0), 2, payload)
        check(w, prepare(w, b"lookup", b"SELECT v FROM t WHERE id=$1", 1, None))
        describe = api("PQdescribePrepared", ptr, ptr, string)
        meta = describe(w, b"lookup")
        try:
            assert result_status(meta) == 1, error(w)
            assert api("PQnparams", integer, ptr)(meta) == 1
            assert api("PQparamtype", c.c_uint, ptr, integer)(meta, 0) == 20
            assert api("PQnfields", integer, ptr)(meta) == 1
            assert api("PQftype", c.c_uint, ptr, integer)(meta, 0) == 25
        finally:
            clear(meta)
        for _ in range(2):
            check(w, prepared(w, b"lookup", 1, args, None, None, 0), 2, payload)
        check(w, params(w, b"SELECT $1+5", 1, (c.c_uint * 1)(23), args, None, None, 0), 2, b"6")
        formats = (integer * 6)(1, 1, 1, 1, 0, 1)
        raw = [struct.pack("!i", -9), struct.pack("!h", -2), struct.pack("!d", 1.5),
               bytes([1]), b"hello", None]
        lengths = (integer * 6)(*[len(v or b"") for v in raw])
        result = params(w, b"SELECT $1,$2,$3,$4,$5,$6", 6,
                        (c.c_uint * 6)(23,21,701,16,25,20),
                        (string * 6)(*raw), lengths, formats, 1)
        try:
            assert result_status(result) == 2, error(w)
            binary = c.CFUNCTYPE(ptr, ptr, integer, integer)(("PQgetvalue", pq))
            length = api("PQgetlength", integer, ptr, integer, integer)
            for i, want in enumerate([struct.pack("!q", -9), struct.pack("!q", -2), *raw[2:5]]):
                assert api("PQfformat", integer, ptr, integer)(result, i) == 1
                assert c.string_at(binary(result, 0, i), length(result, 0, i)) == want
            assert api("PQgetisnull", integer, ptr, integer, integer)(result, 0, 5)
        finally:
            clear(result)
        check(w, params(w, b"SELECT $1::bigint + 1", 1, None, args, None, None, 0), 2, b"2")
        waiter = login("writer", passwords["writer"])
        try:
            check(w, execute(w, b"BEGIN; SELECT id FROM t FOR UPDATE;"), 2)
            check(waiter, execute(waiter, b"SET lock_timeout=3000"))
            assert api("PQsendQuery",integer,ptr,string)(waiter,b"DELETE FROM t") == 1
            time.sleep(0.1)
            cancel = api("PQgetCancel",ptr,ptr)(waiter)
            try:
                reason = c.create_string_buffer(256)
                assert api("PQcancel",integer,ptr,ptr,integer)(cancel,reason,256) == 1, reason.value
            finally:
                api("PQfreeCancel",None,ptr)(cancel)
            next_result = api("PQgetResult",ptr,ptr)
            check(waiter, next_result(waiter), 7)
            assert b"cancelled" in error(waiter), error(waiter)
            assert not next_result(waiter)
            check(w, execute(w,b"ROLLBACK"))
            check(waiter,execute(waiter,b"SELECT count(*) FROM t"),2,b"1")
        finally:
            finish(waiter)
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
        env = {k:v for k,v in os.environ.items() if not k.startswith("TUPLEPHANT_")}
        for role, password in passwords.items():
            env[f"TUPLEPHANT_{role.upper()}_PASSWORD"] = password
        root,key = identity(directory,"server")
        env.update(TUPLEPHANT_TLS_CERT=root,TUPLEPHANT_TLS_KEY=key)
        with server(directory, env) as port:
            test(port, passwords, root)
            if shutil.which("psql"):
                client_env = dict(os.environ, PGPASSWORD=passwords["reader"],
                                  PGSSLMODE="verify-full", PGSSLROOTCERT=root,
                                  PGCHANNELBINDING="require")
                result = subprocess.run(["psql", "-XAtw", "-p", str(port), "-h", "127.0.0.1",
                                         "-U", "reader", "-d", "tuplephant", "-v", "ON_ERROR_STOP=1",
                                         "-c", r"\copy t TO STDOUT WITH (FORMAT CSV, HEADER true)"],
                                        env=client_env, capture_output=True, timeout=5, check=True)
                assert result.stdout.startswith(b'id,v\n1,"It'), result.stdout
                print("psql COPY over verified TLS passed")
        env["TUPLEPHANT_AUTH"] = "password"
        with server(directory, env) as port:
            test(port, passwords, root, legacy=True)
        print("libpq verify-full TLS, SCRAM, channel binding, COPY, prepared queries and roles passed")
