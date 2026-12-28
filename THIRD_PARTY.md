# Libraries that nodenative uses

nodenative includes or links these libraries. Each keeps its own license, all of them permissive and compatible with
the AGPLv3 of nodenative. A binary that contains them carries their copyright notices: the files named below, in each
library's folder.

| Library | Where | License | Linked |
|---|---|---|---|
| [libuv](https://github.com/libuv/libuv) | `deps/libuv` | MIT; `tree.h` BSD-2-Clause, `src/inet.c` ISC (`LICENSE`, `LICENSE-extra`) | always |
| [llhttp](https://github.com/nodejs/llhttp) | `deps/llhttp` | MIT (`LICENSE`) | always |
| [nghttp2](https://github.com/nghttp2/nghttp2) | `deps/nghttp2` | MIT (`COPYING`) | always |
| [nghttp3](https://github.com/ngtcp2/nghttp3) | `deps/nghttp3` | MIT (`COPYING`) | with HTTP/3 |
| [ngtcp2](https://github.com/ngtcp2/ngtcp2) | `deps/ngtcp2` | MIT (`COPYING`) | with HTTP/3 |
| [Quill](https://github.com/odygrd/quill) | `deps/quill` | MIT (`LICENSE`) | always |
| [yaml-cpp](https://github.com/jbeder/yaml-cpp) | `deps/yaml-cpp` | MIT (`LICENSE`) | always |
| [RapidJSON](https://github.com/Tencent/rapidjson) | `deps/rapidjson` | MIT for `include/`, the only part used (`license.txt`) | always |
| [RE2](https://github.com/google/re2) | `deps/re2` | BSD-3-Clause (`LICENSE`) | `NNATIVE_REGEX=re2`, the default |
| [Abseil](https://github.com/abseil/abseil-cpp) | `deps/abseil-cpp` | Apache-2.0 (`LICENSE`) | with RE2 |
| [OpenSSL](https://www.openssl.org) 3 | the system's | Apache-2.0 | always |
| [GoogleTest](https://github.com/google/googletest) | `deps/googletest` | BSD-3-Clause (`LICENSE`) | tests only |
| [DuckDB](https://duckdb.org) | downloaded, or `NNATIVE_DUCKDB_DIR` | MIT | on by default, not with a sanitizer (`-DNNATIVE_DUCKDB=OFF`) |
| [libpq](https://www.postgresql.org) | the system's | PostgreSQL License | `-DNNATIVE_POSTGRESQL=ON` |
| [MIT Kerberos](https://web.mit.edu/kerberos/) | the system's | MIT-style (its `NOTICE`) | `-DNNATIVE_GSSAPI=ON` |

The sample `samples/desk/ui` uses npm packages under their own licenses (`package-lock.json`), MIT for most.

Under the Apache License 2.0, from the clients of kdb+: `test/engine/KdbIpc_test.cpp` holds q expressions and the bytes
that q serializes them to, from the tests of [qPython](https://github.com/exxeleron/qPython); the compression of q in
`src/engine/KdbIpc.cpp` follows `c.java` of [javakdb](https://github.com/KxSystems/javakdb) (Copyright Kx Systems).
