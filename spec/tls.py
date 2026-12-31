"""Ephemeral certificates only. Never read or persist a developer's private key."""

import os
from pathlib import Path
import socket
import ssl
import struct
import subprocess
import tempfile
from contextlib import contextmanager


def identity(directory, name):
    cert, key = (str(Path(directory) / (name + ext)) for ext in (".crt", ".key"))
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-days", "1", "-subj", "/CN=localhost", "-addext",
                    "subjectAltName=DNS:localhost,IP:127.0.0.1", "-keyout", key,
                    "-out", cert], check=True, capture_output=True)
    os.chmod(key, 0o600)
    return cert, key


@contextmanager
def server(directory, env):
    proc = subprocess.Popen(["./tuplephant", "--listen", directory + "/db", "0"],
                            stderr=subprocess.PIPE, env=env)
    try:
        line = proc.stderr.readline()
        assert line.startswith(b"Tuplephant listening on 127.0.0.1:"), line
        yield int(line.split(b":")[-1])
    finally:
        proc.terminate()
        _, logs = proc.communicate(timeout=5)
        assert not logs, logs


def login(port, context, direct=False, host="localhost"):
    with socket.create_connection(("127.0.0.1", port), 3) as raw:
        if not direct:
            raw.sendall(struct.pack("!II", 8, 80877103))
            assert raw.recv(1) == b"S"
        with context.wrap_socket(raw, server_hostname=host) as conn:
            assert conn.version() in ("TLSv1.2", "TLSv1.3")
            conn.sendall(startup)
            return conn.recv(1) == b"R"


startup_data = struct.pack("!I", 196608) + b"user\0writer\0\0"
startup = struct.pack("!I", 4 + len(startup_data)) + startup_data


def refused(*args, **kwargs):
    try:
        assert not login(*args, **kwargs), "unexpectedly authenticated transport"
    except (ssl.SSLError, ConnectionResetError):
        pass


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        cert, key = identity(directory, "server")
        client, client_key = identity(directory, "client")
        env = {k: v for k, v in os.environ.items() if not k.startswith("TUPLEPHANT_")}
        env["TUPLEPHANT_WRITER_PASSWORD"] = os.urandom(18).hex()

        def invalid():
            result = subprocess.run(["./tuplephant", "--listen", directory + "/db", "0"],
                                    env=env, timeout=3, capture_output=True)
            assert result.returncode == 1, result.stderr

        invalid()
        env.update(TUPLEPHANT_TLS_CERT=cert, TUPLEPHANT_TLS_KEY=client_key)
        invalid()
        env["TUPLEPHANT_TLS_KEY"] = key
        os.chmod(key, 0o644)
        invalid()
        os.chmod(key, 0o600)
        env["TUPLEPHANT_AUTH"] = "invalid"
        invalid()
        del env["TUPLEPHANT_AUTH"]
        ctx = ssl.create_default_context(cafile=cert)
        with server(directory, env) as port:
            with socket.create_connection(("127.0.0.1", port), 3) as conn:
                conn.sendall(startup)
                assert conn.recv(1) == b"E", "password requested without TLS"
            assert login(port, ctx)
            refused(port, ctx, host="untrusted.invalid")
            refused(port, ssl.create_default_context(cafile=client))
            refused(port, ctx, direct=True)
            ctx.set_alpn_protocols(["postgresql"])
            assert login(port, ctx, direct=True)
        env["TUPLEPHANT_TLS_CA"] = client
        with server(directory, env) as port:
            refused(port, ctx)
            ctx.load_cert_chain(client, client_key)
            assert login(port, ctx)
        print("TLS negotiation, downgrade refusal, key validation and mutual TLS passed")
