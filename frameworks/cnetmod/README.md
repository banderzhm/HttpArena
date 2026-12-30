# cnetmod

Benchmark entry for **[cnetmod](https://github.com/banderzhm/cnetmod)** — a cross-platform pure C++23 Modules asynchronous networking engine and full-stack protocol library built on native stackless coroutines and `io_uring` (with `epoll` fallback).

## Non-Default Build & Runtime Settings

- **Target architecture**: `-march=native` (CMakeLists.txt)
- **Optimization**: Two-stage Clang PGO (instrumented build -> local profile collection across HTTP/1.1, HTTP/2, HTTP/3, WebSocket, and gRPC -> profile-guided release build with ThinLTO)
- **I/O backend**: Linux `io_uring` with queue depth `4096` (`server.cpp`)
- **Protocols served**: HTTP/1.1, HTTP/2 (`h2c` & `h2`), HTTP/3 (QUIC via BoringSSL), WebSocket, gRPC (`h2c` & TLS), plus PostgreSQL / Redis async drivers
