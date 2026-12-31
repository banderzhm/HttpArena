FROM ubuntu:24.04 AS build

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        ca-certificates cmake curl git gnupg libbrotli-dev libdeflate-dev libicu-dev liburing-dev \
        nghttp2-client ninja-build openssl python3 zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*

RUN curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key \
        | gpg --dearmor -o /usr/share/keyrings/apt.llvm.org.gpg \
    && echo "deb [signed-by=/usr/share/keyrings/apt.llvm.org.gpg] https://apt.llvm.org/noble/ llvm-toolchain-noble-23 main" \
        > /etc/apt/sources.list.d/apt.llvm.org.list \
    && apt-get update \
    && apt-get install -y --no-install-recommends \
        clang-23 libc++-23-dev libc++abi-23-dev libclang-rt-23-dev lld-23 llvm-23 \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
RUN git clone --filter=blob:none \
        https://github.com/banderzhm/cnetmod.git /src/cnetmod \
    && git -C /src/cnetmod checkout bbfcfec9d2a7f610bbe171bc024bea5d535b261d \
    && git -C /src/cnetmod submodule update --init --depth 1 \
        3rdparty/boringssl 3rdparty/mimalloc 3rdparty/pfr \
        3rdparty/simdjson 3rdparty/spdlog 3rdparty/stdexec

COPY CMakeLists.txt server.cpp arena_h3_server.cpp h3_pgo_client.cpp pgo-train.sh /src/entry/
WORKDIR /src/entry

ARG HTTPARENA_ENABLE_PGO=1
RUN if [ "$HTTPARENA_ENABLE_PGO" = "1" ]; then \
        cmake -S . -B build-pgo-gen -G Ninja \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_C_COMPILER=clang-23 \
            -DCMAKE_CXX_COMPILER=clang++-23 \
            -DSTDLIB_MODULE_DIRS=/usr/lib/llvm-23/share/libc++/v1 \
            -DSTDLIB_INCLUDE_DIRS=/usr/lib/llvm-23/include/c++/v1 \
            -DCMAKE_EXE_LINKER_FLAGS="-fuse-ld=lld" \
            -DCNETMOD_HAS_IO_URING=OFF \
            -DHTTPARENA_SIMDJSON_SOURCE_DIR=/src/cnetmod/3rdparty/simdjson \
            -DHTTPARENA_PGO_MODE=GENERATE \
            -DHTTPARENA_PGO_PROFILE_PATH=/tmp/pgo-profraw \
        && cmake --build build-pgo-gen \
            --target cnetmod-httparena cnetmod-httparena-h3 cnetmod-httparena-h3-pgo-client \
            --parallel "$(nproc)" \
        && sed -i 's/\r$//' /src/entry/pgo-train.sh \
        && bash /src/entry/pgo-train.sh \
            /src/entry/build-pgo-gen/cnetmod-httparena \
            /src/entry/build-pgo-gen/cnetmod-httparena-h3 \
            /tmp/pgo-profraw \
            /src/entry/build-pgo-gen/cnetmod-httparena-h3-pgo-client \
        && llvm-profdata-23 merge -output=/tmp/cnetmod.profdata /tmp/pgo-profraw/*.profraw \
        && rm -rf build-pgo-gen /tmp/pgo-profraw \
        && cmake -S . -B build -G Ninja \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_C_COMPILER=clang-23 \
            -DCMAKE_CXX_COMPILER=clang++-23 \
            -DSTDLIB_MODULE_DIRS=/usr/lib/llvm-23/share/libc++/v1 \
            -DSTDLIB_INCLUDE_DIRS=/usr/lib/llvm-23/include/c++/v1 \
            -DCMAKE_EXE_LINKER_FLAGS="-fuse-ld=lld" \
            -DHTTPARENA_SIMDJSON_SOURCE_DIR=/src/cnetmod/3rdparty/simdjson \
            -DHTTPARENA_PGO_MODE=USE \
            -DHTTPARENA_PGO_PROFILE_PATH=/tmp/cnetmod.profdata \
        && cmake --build build \
            --target cnetmod-httparena cnetmod-httparena-h3 \
            --parallel "$(nproc)" \
        && rm -f /tmp/cnetmod.profdata; \
    else \
        cmake -S . -B build -G Ninja \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_C_COMPILER=clang-23 \
            -DCMAKE_CXX_COMPILER=clang++-23 \
            -DSTDLIB_MODULE_DIRS=/usr/lib/llvm-23/share/libc++/v1 \
            -DSTDLIB_INCLUDE_DIRS=/usr/lib/llvm-23/include/c++/v1 \
            -DCMAKE_EXE_LINKER_FLAGS="-fuse-ld=lld" \
            -DHTTPARENA_SIMDJSON_SOURCE_DIR=/src/cnetmod/3rdparty/simdjson \
        && cmake --build build \
            --target cnetmod-httparena cnetmod-httparena-h3 \
            --parallel "$(nproc)"; \
    fi

FROM ubuntu:24.04

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        libatomic1 libbrotli1 libdeflate0 libicu74 liburing2 zlib1g \
    && rm -rf /var/lib/apt/lists/*

COPY --from=build /usr/lib/x86_64-linux-gnu/libc++.so.1* /usr/local/lib/
COPY --from=build /usr/lib/x86_64-linux-gnu/libc++abi.so.1* /usr/local/lib/
COPY --from=build /src/entry/build/cnetmod-httparena /server
COPY --from=build /src/entry/build/cnetmod-httparena-h3 /server-h3
COPY entrypoint.sh /entrypoint.sh
RUN chmod +x /entrypoint.sh && ldconfig

EXPOSE 8080 8081 8082 8443/tcp 8443/udp
ENTRYPOINT ["/entrypoint.sh"]
