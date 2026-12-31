#!/usr/bin/env bash
set -euo pipefail

# Multi-protocol PGO training driver for cnetmod-httparena & cnetmod-httparena-h3.
# Works both locally in WSL (with gcannon/h2load if present) and inside a minimal
# Ubuntu Docker build stage (falling back to curl + python3).

SERVER_BIN="${1:?usage: pgo-train.sh <cnetmod-httparena> <cnetmod-httparena-h3> <profraw-dir> [h3-pgo-client]}"
H3_BIN="${2:?usage: pgo-train.sh <cnetmod-httparena> <cnetmod-httparena-h3> <profraw-dir> [h3-pgo-client]}"
PROF_DIR="${3:?usage: pgo-train.sh <cnetmod-httparena> <cnetmod-httparena-h3> <profraw-dir> [h3-pgo-client]}"
H3_CLIENT_BIN="${4:-}"

mkdir -p "$PROF_DIR"
rm -f "$PROF_DIR"/*.profraw

# Ensure /data/dataset.json, /data/static, and /certs exist (for Docker build stage)
CLEANUP_DATA=0
CLEANUP_CERTS=0
if [ ! -f /data/dataset.json ]; then
    mkdir -p /data/static
    python3 - <<'PY'
import json
items = []
for i in range(1, 51):
    items.append({
        "id": i,
        "name": f"Item-{i}",
        "category": f"cat-{i % 5}",
        "price": 100 + i * 7,
        "quantity": 1 + (i % 10),
        "active": (i % 2 == 0),
        "tags": ["alpha", "beta", f"t{i % 7}"],
        "rating": {"score": 45 + (i % 5), "count": 10 + i}
    })
with open("/data/dataset.json", "w") as f:
    json.dump(items, f)
with open("/data/static/sample.txt", "wb") as f:
    raw = bytes((i * 131 + (i >> 3)) & 0xFF for i in range(24576))
    f.write(raw)
import gzip
with open("/data/static/sample.txt.gz", "wb") as f:
    f.write(gzip.compress(raw, compresslevel=1))
PY
    CLEANUP_DATA=1
fi

if [ ! -f /certs/server.crt ] || [ ! -f /certs/server.key ]; then
    mkdir -p /certs
    openssl req -x509 -newkey rsa:2048 -nodes \
        -keyout /certs/server.key -out /certs/server.crt \
        -days 1 -subj "/CN=localhost" >/dev/null 2>&1
    CLEANUP_CERTS=1
fi

cleanup() {
    [ -n "${SRV_PID:-}" ] && kill -TERM "$SRV_PID" 2>/dev/null || true
    [ -n "${H3_PID:-}" ] && kill -TERM "$H3_PID" 2>/dev/null || true
    [ -n "${SRV_PID:-}" ] && wait "$SRV_PID" 2>/dev/null || true
    [ -n "${H3_PID:-}" ] && wait "$H3_PID" 2>/dev/null || true
    if [ "$CLEANUP_DATA" = "1" ]; then
        rm -rf /data
    fi
    if [ "$CLEANUP_CERTS" = "1" ]; then
        rm -rf /certs
    fi
}
trap cleanup EXIT

export LLVM_PROFILE_FILE="${PROF_DIR}/cnetmod-%p-%m.profraw"
export CNETMOD_HTTP_WORKERS="${CNETMOD_PGO_WORKERS:-4}"
export CNETMOD_QUIC_GSO=0

"$SERVER_BIN" >/tmp/pgo_train_srv.log 2>&1 &
SRV_PID=$!

"$H3_BIN" /certs/server.crt /certs/server.key 8443 "$CNETMOD_HTTP_WORKERS" /data/static >/tmp/pgo_train_h3.log 2>&1 &
H3_PID=$!

sleep 1

if ! kill -0 "$SRV_PID" 2>/dev/null; then
    echo "pgo-train: cnetmod-httparena exited early:" >&2
    cat /tmp/pgo_train_srv.log >&2 || true
    exit 1
fi
if ! kill -0 "$H3_PID" 2>/dev/null; then
    echo "pgo-train: cnetmod-httparena-h3 exited early:" >&2
    cat /tmp/pgo_train_h3.log >&2 || true
    exit 1
fi

# 1. HTTP/1.1 + HTTP/1.1 TLS + HTTP/2 h2c + HTTP/2 TLS + JSON + Gzip/Brotli + Async delay + Static
python3 - <<'PY'
import concurrent.futures
import socket
import ssl
import base64
import hashlib
import struct
import subprocess
import shutil

def h1_worker(rounds):
    s = socket.create_connection(("127.0.0.1", 8080), timeout=3)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    reqs = [
        b"GET /baseline11?a=1&b=2&c=3 HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n",
        b"POST /baseline11?a=10&b=20 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\nConnection: keep-alive\r\n\r\nhello",
        b"POST /baseline11?a=7 HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n3\r\nabc\r\n0\r\n\r\n",
        b"GET /json/50?m=2 HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n",
        b"GET /json/25?m=3 HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: gzip, br\r\nConnection: keep-alive\r\n\r\n",
        b"GET /json/50?m=3 HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: gzip, br\r\nConnection: keep-alive\r\n\r\n",
        b"GET /json/25?m=3 HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: br\r\nConnection: keep-alive\r\n\r\n",
        b'POST /json?k=2 HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 112\r\nConnection: keep-alive\r\n\r\n{"version":4,"tags":["a","b","c","d"],"orders":[{"uid":482913077,"lines":[1,2,3]},{"uid":731004512,"lines":[]}]}',
        b"POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/octet-stream\r\nContent-Length: 10240\r\nConnection: keep-alive\r\n\r\n" + (b"x" * 10240),
        b"GET /static/sample.txt HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n",
        b"GET /static/sample.txt HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: gzip\r\nConnection: keep-alive\r\n\r\n",
        b"GET /static/sample.txt HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: br\r\nConnection: keep-alive\r\n\r\n",
    ]
    for i in range(rounds):
        s.sendall(reqs[i % len(reqs)])
        data = s.recv(65536)
        if not data:
            break
    s.close()

def h1_short_lived(rounds):
    req = b"GET /baseline11?a=4&b=5 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
    for _ in range(rounds):
        s = socket.create_connection(("127.0.0.1", 8080), timeout=3)
        s.sendall(req)
        while s.recv(4096):
            pass
        s.close()

def h1_delay(rounds):
    s = socket.create_connection(("127.0.0.1", 8080), timeout=3)
    req = b"GET /delay/1 HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n"
    for _ in range(rounds):
        s.sendall(req)
        s.recv(4096)
    s.close()

def h1_tls_worker(rounds):
    ctx = ssl._create_unverified_context()
    raw = socket.create_connection(("127.0.0.1", 8081), timeout=3)
    s = ctx.wrap_socket(raw, server_hostname="localhost")
    reqs = [
        b"GET /json/50?m=2 HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n",
        b"GET /json/10?m=4 HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n",
        b"GET /baseline11?a=3&b=4 HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n",
        b"GET /static/sample.txt HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: gzip\r\nConnection: keep-alive\r\n\r\n",
    ]
    for i in range(rounds):
        s.sendall(reqs[i % len(reqs)])
        data = s.recv(65536)
        if not data:
            break
    s.close()

def ws_worker(rounds):
    s = socket.create_connection(("127.0.0.1", 8080), timeout=3)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    key = base64.b64encode(b"0123456789abcdef").decode()
    hs = (
        f"GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n"
        f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n"
        f"Sec-WebSocket-Version: 13\r\n\r\n"
    ).encode()
    s.sendall(hs)
    s.recv(4096)
    payload = b"hello-websocket-pgo-payload-0123456789"
    mask = b"\x12\x34\x56\x78"
    masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
    frame = bytes([0x81, 0x80 | len(payload)]) + mask + masked
    for _ in range(rounds):
        s.sendall(frame)
        s.recv(4096)
    s.close()

with concurrent.futures.ThreadPoolExecutor(max_workers=16) as ex:
    futs = []
    # Balanced request counts across H1 persistent, H1 short-lived churn,
    # H1 async delay, H1 TLS JSON, and WebSocket so no single protocol starves others.
    for _ in range(4):
        futs.append(ex.submit(h1_worker, 1500))
    for _ in range(4):
        futs.append(ex.submit(h1_short_lived, 600))
    for _ in range(2):
        futs.append(ex.submit(h1_delay, 80))
    for _ in range(4):
        futs.append(ex.submit(h1_tls_worker, 800))
    for _ in range(4):
        futs.append(ex.submit(ws_worker, 1000))
    for f in futs:
        try:
            f.result()
        except Exception:
            pass

# Exercise HTTP/2 (h2c & TLS) via curl (works identically in Docker build stage)
curl = shutil.which("curl")
if curl:
    urls = [
        ["--http2-prior-knowledge", "http://127.0.0.1:8082/baseline2?a=1&b=2"],
        ["--http2-prior-knowledge", "http://127.0.0.1:8082/json/50?m=2"],
        ["-k", "--http2", "https://127.0.0.1:8443/baseline2?a=1&b=2"],
        ["-k", "--http2", "https://127.0.0.1:8443/json/50?m=2"],
    ]
    def run_curl(args):
        # Multiple rounds of multiplexed/reused HTTP/2 requests (~600 per URL)
        for _ in range(6):
            cmd = [curl, "-sS", "-o", "/dev/null"] + args[:-1] + [args[-1]] * 100
            subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=20)
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
        futs = [ex.submit(run_curl, u) for u in urls]
        for f in futs:
            try:
                f.result()
            except Exception:
                pass
PY

# Exercise HTTP/2 (h2c & TLS) via h2load (Ubuntu nghttp2-client) if available, else curl
H2LOAD_BIN="$(command -v h2load 2>/dev/null || true)"
if [ -z "$H2LOAD_BIN" ] && [ -x /home/benchmark-tools/h2load-bin ]; then
    H2LOAD_BIN="/home/benchmark-tools/h2load-bin"
fi

if [ -n "$H2LOAD_BIN" ]; then
    "$H2LOAD_BIN" -n 15000 -c 32 -m 32 -t 4 "http://127.0.0.1:8082/baseline2?a=1&b=2" >/dev/null 2>&1 || true
    "$H2LOAD_BIN" -n 12000 -c 32 -m 32 -t 4 "http://127.0.0.1:8082/json/50?m=2" >/dev/null 2>&1 || true
    "$H2LOAD_BIN" -n 12000 -c 32 -m 32 -t 4 "https://127.0.0.1:8443/baseline2?a=1&b=2" >/dev/null 2>&1 || true
    "$H2LOAD_BIN" -n 12000 -c 32 -m 32 -t 4 -H "Accept-Encoding: gzip" "https://127.0.0.1:8443/static/sample.txt" >/dev/null 2>&1 || true
fi

# Exercise HTTP/3 + QUIC + QPACK + Static Files against cnetmod-httparena-h3.
# Redirect client LLVM_PROFILE_FILE to /dev/null so only server-h3 counters are recorded.
if [ -n "$H3_CLIENT_BIN" ] && [ -x "$H3_CLIENT_BIN" ]; then
    LLVM_PROFILE_FILE=/dev/null "$H3_CLIENT_BIN" 8443 4 800 400 || true
elif [ -x /home/benchmark-tools/nghttp2-h3-169-build/src/h2load ]; then
    /home/benchmark-tools/nghttp2-h3-169-build/src/h2load --alpn-list=h3 -n 8000 -c 16 -m 32 -t 4 \
        "https://127.0.0.1:8443/baseline2?a=1&b=2" >/dev/null 2>&1 || true
    /home/benchmark-tools/nghttp2-h3-169-build/src/h2load --alpn-list=h3 -n 4000 -c 16 -m 16 -t 4 \
        -H "Accept-Encoding: gzip" "https://127.0.0.1:8443/static/sample.txt" >/dev/null 2>&1 || true
fi

# Graceful shutdown so LLVM writes .profraw files via atexit
kill -TERM "$SRV_PID" "$H3_PID" 2>/dev/null || true
wait "$SRV_PID" 2>/dev/null || true
wait "$H3_PID" 2>/dev/null || true
SRV_PID=""
H3_PID=""

ls -la "$PROF_DIR"/*.profraw
