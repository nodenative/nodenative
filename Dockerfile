# Builds nodenative on Linux with GCC and runs the tests. See "Linux" in README.md.
#   docker build -t nodenative .
#   docker run --rm nodenative
# Sanitizers: --build-arg CMAKE_ARGS="-DNNATIVE_ASAN=ON -DCMAKE_BUILD_TYPE=Debug" (or -DNNATIVE_TSAN=ON)
# DuckDB (downloads a prebuilt libduckdb): --build-arg CMAKE_ARGS="-DNNATIVE_DUCKDB=ON"
FROM debian:trixie

RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends g++ cmake ninja-build libssl-dev ca-certificates \
 && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

ARG CMAKE_ARGS=""
RUN cmake -S . -B out/linux -G Ninja ${CMAKE_ARGS} && ninja -C out/linux

CMD ["ctest", "--test-dir", "out/linux", "--output-on-failure"]
