# Builds nodenative on Linux with GCC and runs the tests. See "Linux" in README.md.
#   docker build -t nodenative .
#   docker run --rm nodenative
# Sanitizers: --build-arg CMAKE_ARGS="-DNNATIVE_ASAN=ON -DCMAKE_BUILD_TYPE=Debug" (or -DNNATIVE_TSAN=ON)
# DuckDB is on (downloads a prebuilt libduckdb), but not with a sanitizer: without, -DNNATIVE_DUCKDB=OFF
# KerberosAuth: -DNNATIVE_GSSAPI=ON. Its tests start a KDC of MIT Kerberos (krb5-kdc, krb5-admin-server).
# PostgreSQL nodes: -DNNATIVE_POSTGRESQL=ON (libpq-dev). Their tests start a server (postgresql), as the user postgres.
FROM debian:trixie

RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends g++ cmake ninja-build libssl-dev ca-certificates \
    libkrb5-dev krb5-kdc krb5-admin-server libpq-dev postgresql \
 && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

ARG CMAKE_ARGS=""
RUN cmake -S . -B out/linux -G Ninja ${CMAKE_ARGS} && ninja -C out/linux

CMD ["ctest", "--test-dir", "out/linux", "--output-on-failure"]
