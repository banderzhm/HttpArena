# cnetmod

Benchmark entry for **[cnetmod](https://github.com/banderzhm/cnetmod)** — a cross-platform pure C++23 Modules asynchronous networking engine and full-stack protocol library built on native stackless coroutines and `io_uring` (with `epoll` fallback).

## Non-Default Build & Runtime Settings

- **Target architecture**: `-march=native` (`CMakeLists.txt`)
- **Optimization**: Two-stage Clang PGO (instrumented training build compiles with `-DCNETMOD_HAS_IO_URING=OFF` so profile data is collected on the `epoll` path across HTTP/1.1, HTTP/2, HTTP/3, WebSocket, and gRPC -> final release build enables `io_uring`, PGO-USE, and ThinLTO)
- **I/O backend & affinity**: Linux `io_uring` with queue depth `4096` and topology-aware worker CPU pinning (`server.cpp`)
- **HTTP/3 / QUIC**: UDP GSO enabled via `CNETMOD_QUIC_GSO=1` (`entrypoint.sh`)
- **Gateway edges**: nginx edge containers size `worker_processes` to `nproc` (`workers.sh`)
- **Protocols served**: HTTP/1.1, HTTP/2 (`h2c` & `h2`), HTTP/3 (QUIC via BoringSSL), WebSocket, gRPC (`h2c` & TLS), plus PostgreSQL / Redis async drivers
