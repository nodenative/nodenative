cmake_minimum_required(VERSION 3.21) # PROJECT_IS_TOP_LEVEL
project(nodenative VERSION 0.2.0 LANGUAGES C CXX)

option(NNATIVE_BUILD_TESTS "Build unit tests" ${PROJECT_IS_TOP_LEVEL})
option(NNATIVE_BUILD_SAMPLES "Build samples" ${PROJECT_IS_TOP_LEVEL})
option(NNATIVE_HTTP3 "Enable HTTP/3 (needs OpenSSL >= 3.5)" ON)
option(NNATIVE_DISRUPTOR_SPSC "Disruptor: an SpscRing for 1 publisher and 1 subscriber (slower, to measure)" OFF)
option(NNATIVE_TRACE "Enable verbose NNATIVE_DEBUG tracing" OFF)
option(NNATIVE_ASAN "Build with address and undefined behaviour sanitizers" OFF)
option(NNATIVE_TSAN "Build with thread sanitizer" OFF)
# DuckDB by default, but not with a sanitizer: its prebuilt library has none, and they don't see into it
if(NNATIVE_ASAN OR NNATIVE_TSAN)
  set(nnative_duckdb_default OFF)
else()
  set(nnative_duckdb_default ON)
endif()
option(NNATIVE_DUCKDB "Tables in DuckDB: Parquet, SQL, the DuckDbPublisher node (downloads a prebuilt libduckdb)"
       ${nnative_duckdb_default})
set(NNATIVE_DUCKDB_DIR "" CACHE PATH "With NNATIVE_DUCKDB: a folder with duckdb.h and libduckdb, instead of the download")
option(NNATIVE_POSTGRESQL "PgPublisher and PgSubscriber nodes (needs libpq)" OFF)
option(NNATIVE_GSSAPI "KerberosAuth in the HttpServer node: SPNEGO with the GSSAPI of MIT Kerberos" OFF)
set(NNATIVE_LOG_COMPILE_LEVEL "" CACHE STRING
  "Remove the log calls below this level at compile time: TRACE_L1, DEBUG, INFO, NOTICE, WARNING, ERROR or CRITICAL")
set(NNATIVE_REGEX "re2" CACHE STRING "Regex backend: re2 or std")
set_property(CACHE NNATIVE_REGEX PROPERTY STRINGS re2 std)

if(NOT CMAKE_CXX_STANDARD)
  set(CMAKE_CXX_STANDARD 23) # -DCMAKE_CXX_STANDARD=26 works too
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()
if(NNATIVE_ASAN)
  # An error of UBSan ends the test, as one of ASan does: printed only, it is seen only in a test that fails anyway
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined)
endif()

if(NNATIVE_TSAN)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
endif()

find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)
if(NNATIVE_HTTP3 AND OPENSSL_VERSION VERSION_LESS 3.5)
  message(FATAL_ERROR "HTTP/3 needs OpenSSL >= 3.5 (found ${OPENSSL_VERSION}). "
                      "Set OPENSSL_ROOT_DIR or use -DNNATIVE_HTTP3=OFF.")
endif()

add_subdirectory(deps EXCLUDE_FROM_ALL)

file(GLOB_RECURSE NNATIVE_SOURCES CONFIGURE_DEPENDS src/*.cpp)
if(NOT WIN32)
  list(FILTER NNATIVE_SOURCES EXCLUDE REGEX "CallStack_win")
else()
  list(FILTER NNATIVE_SOURCES EXCLUDE REGEX "CallStack_gcc")
endif()
if(NOT NNATIVE_HTTP3)
  list(FILTER NNATIVE_SOURCES EXCLUDE REGEX "/http3/")
endif()
if(NOT NNATIVE_DUCKDB)
  list(FILTER NNATIVE_SOURCES EXCLUDE REGEX "/DuckDb[A-Za-z]*\\.cpp$")
endif()
if(NOT NNATIVE_POSTGRESQL)
  list(FILTER NNATIVE_SOURCES EXCLUDE REGEX "/engine/(Pg[A-Za-z]*|PostgreSql[A-Za-z]*)\\.cpp$")
endif()

add_library(nodenative STATIC ${NNATIVE_SOURCES})
add_library(nodenative::nodenative ALIAS nodenative)
target_include_directories(nodenative PUBLIC include)
target_compile_features(nodenative PUBLIC cxx_std_23) # also for the targets that link it
target_link_libraries(nodenative
  PUBLIC uv_a llhttp_static OpenSSL::SSL OpenSSL::Crypto Threads::Threads quill::quill
  PRIVATE nghttp2_static yaml-cpp::yaml-cpp)
target_include_directories(nodenative SYSTEM PRIVATE deps/rapidjson/include)

# The optional main() of an engine: reads -c FILE and runs the engine (see doc/engine/config.md)
add_library(nodenative_engine_main STATIC main/engine_main.cpp)
add_library(nodenative::engine_main ALIAS nodenative_engine_main)
target_link_libraries(nodenative_engine_main PUBLIC nodenative)
# The optional main() of the shared memory tool, with the types of the application (see doc/engine/shm.md)
add_library(nodenative_shm_main STATIC main/shm_main.cpp)
add_library(nodenative::shm_main ALIAS nodenative_shm_main)
target_link_libraries(nodenative_shm_main PUBLIC nodenative)
if(NNATIVE_LOG_COMPILE_LEVEL)
  target_compile_definitions(nodenative PUBLIC
    QUILL_COMPILE_ACTIVE_LOG_LEVEL=QUILL_COMPILE_ACTIVE_LOG_LEVEL_${NNATIVE_LOG_COMPILE_LEVEL})
endif()
if(MSVC)
  # /utf-8: the sources have characters such as µ. /Zc:preprocessor: the standard preprocessor, for __VA_OPT__.
  # /Zc:__cplusplus: the real value of __cplusplus, not 199711L.
  target_compile_options(nodenative PUBLIC /utf-8 /Zc:preprocessor $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>)
  # windows.h, which uv.h includes: no min and max macros, which break std::min, and not all of it
  target_compile_definitions(nodenative PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
  # /W3 is close to -Wall -Wextra; /W4 adds the conversions, which GCC and clang don't check here
  target_compile_options(nodenative PRIVATE /W3)
  target_compile_definitions(nodenative PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(nodenative PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
if(NNATIVE_REGEX STREQUAL "re2")
  target_compile_definitions(nodenative PUBLIC NNATIVE_USE_RE2=1)
  target_link_libraries(nodenative PRIVATE re2::re2)
else()
  target_compile_definitions(nodenative PUBLIC NNATIVE_USE_STDREGEX=1)
endif()
if(NNATIVE_TRACE)
  target_compile_definitions(nodenative PUBLIC DEBUG)
endif()
if(NNATIVE_DISRUPTOR_SPSC)
  target_compile_definitions(nodenative PUBLIC NNATIVE_DISRUPTOR_SPSC=1)
endif()
if(NNATIVE_HTTP3)
  target_compile_definitions(nodenative PUBLIC NNATIVE_HTTP3=1)
  target_link_libraries(nodenative PRIVATE nghttp3_static ngtcp2_static ngtcp2_crypto_ossl_static)
  target_include_directories(nodenative PRIVATE
    deps/nghttp3/lib/includes deps/ngtcp2/lib/includes deps/ngtcp2/crypto/includes
    ${PROJECT_BINARY_DIR}/deps/nghttp3/lib/includes ${PROJECT_BINARY_DIR}/deps/ngtcp2/lib/includes)
endif()

if(NNATIVE_DUCKDB)
  include(cmake/duckdb.cmake)
  target_compile_definitions(nodenative PUBLIC NNATIVE_DUCKDB=1)
  target_link_libraries(nodenative PRIVATE duckdb)
endif()

if(NNATIVE_POSTGRESQL)
  include(cmake/postgresql.cmake)
  target_compile_definitions(nodenative PUBLIC NNATIVE_POSTGRESQL=1)
  target_link_libraries(nodenative PRIVATE libpq)
endif()

if(NNATIVE_GSSAPI)
  include(cmake/gssapi.cmake)
  target_compile_definitions(nodenative PUBLIC NNATIVE_GSSAPI=1)
  target_link_libraries(nodenative PRIVATE gssapi)
endif()

if(NNATIVE_BUILD_SAMPLES)
  foreach(sample webserver webclient file_test benchmark)
    add_executable(${sample} samples/${sample}.cpp)
    target_link_libraries(${sample} PRIVATE nodenative)
  endforeach()
  # An engine with the standard main(): only its nodes and messages
  add_executable(engine_sample samples/engine/nodes.cpp)
  target_link_libraries(engine_sample PRIVATE nodenative_engine_main)
  # Its shared memory tool: the same types
  add_executable(nnshm_sample samples/engine/nodes.cpp)
  target_link_libraries(nnshm_sample PRIVATE nodenative_shm_main)
  # The desk: an engine for a React UI (samples/desk); its nodes are objects, for its test too
  add_library(desk_nodes OBJECT samples/desk/nodes.cpp)
  target_link_libraries(desk_nodes PUBLIC nodenative)
  add_executable(desk)
  target_link_libraries(desk PRIVATE desk_nodes nodenative_engine_main)
  # Processes in sync over TCP, TLS, UDP, QUIC and shared memory (samples/sync), and its shared memory tool
  add_library(sync_nodes OBJECT samples/sync/nodes.cpp)
  target_link_libraries(sync_nodes PUBLIC nodenative)
  add_executable(sync)
  target_link_libraries(sync PRIVATE sync_nodes nodenative_engine_main)
  add_executable(nnshm_sync)
  target_link_libraries(nnshm_sync PRIVATE sync_nodes nodenative_shm_main)
  # Latency and throughput of publishing in the engine
  add_executable(engine_benchmark samples/engine_benchmark.cpp)
  # MsgPublisher against Publisher: the same instructions (samples/msg_publisher_codegen.py compares them)
  add_library(msg_publisher_codegen OBJECT samples/msg_publisher_codegen.cpp)
  target_link_libraries(msg_publisher_codegen PUBLIC nodenative)
  target_link_libraries(engine_benchmark PRIVATE nodenative)
  add_executable(latency_benchmark samples/latency_benchmark.cpp)
  target_link_libraries(latency_benchmark PRIVATE nodenative)
  # TcpPublisher to TcpSubscriber, plain and with TLS
  add_executable(net_benchmark samples/net_benchmark.cpp)
  target_link_libraries(net_benchmark PRIVATE nodenative)
  # A UDP announcement with many symbols: the publisher's encoding, the subscriber's reading
  add_executable(announce_benchmark samples/announce_benchmark.cpp)
  target_link_libraries(announce_benchmark PRIVATE nodenative)
  # A message in the network nodes' code, without sockets: with and without SymbolRef fields
  add_executable(net_encode_benchmark samples/net_encode_benchmark.cpp)
  target_link_libraries(net_encode_benchmark PRIVATE nodenative)
  # The code of a ShmSubscriber per message, without its thread: SymbolRef fields
  add_executable(shm_subscriber_benchmark samples/shm_subscriber_benchmark.cpp)
  target_link_libraries(shm_subscriber_benchmark PRIVATE nodenative)
  # A snapshot of the latest values: the time the publisher's I/O thread spends on it
  add_executable(snapshot_benchmark samples/snapshot_benchmark.cpp)
  target_link_libraries(snapshot_benchmark PRIVATE nodenative)
  add_executable(announce_latency_benchmark samples/announce_latency_benchmark.cpp)
  target_link_libraries(announce_latency_benchmark PRIVATE nodenative)
  # A handler of the Dispatcher (function pointer and context) against std::function: size, allocations, call
  add_executable(handler_benchmark samples/handler_benchmark.cpp)
  target_link_libraries(handler_benchmark PRIVATE nodenative)
  # Dispatcher::publish(): as it is, converted from an older version, with upgrade(), a book to two versions
  add_executable(dispatcher_benchmark samples/dispatcher_benchmark.cpp)
  target_link_libraries(dispatcher_benchmark PRIVATE nodenative)
  # One TcpPublisher to 1, 4 and 16 TcpSubscribers: the cost per subscriber, against what a shared encoding would save
  add_executable(fanout_benchmark samples/fanout_benchmark.cpp)
  target_link_libraries(fanout_benchmark PRIVATE nodenative)
  # LastValueCache: a read while a publisher writes the same cell, by value size and copies
  add_executable(lvc_benchmark samples/lvc_benchmark.cpp)
  target_link_libraries(lvc_benchmark PRIVATE nodenative)
  add_executable(lvc_cycle_benchmark samples/lvc_cycle_benchmark.cpp)
  target_link_libraries(lvc_cycle_benchmark PRIVATE nodenative)
  add_executable(lvc_engine_benchmark samples/lvc_engine_benchmark.cpp)
  target_link_libraries(lvc_engine_benchmark PRIVATE nodenative)
  add_executable(lvc_local_benchmark samples/lvc_local_benchmark.cpp)
  target_link_libraries(lvc_local_benchmark PRIVATE nodenative)
  # SymbolStore: lookups of known and missing symbols, adds, and the fill of a derived level's fields
  add_executable(symbol_benchmark samples/symbol_benchmark.cpp)
  target_link_libraries(symbol_benchmark PRIVATE nodenative)
  # Tables: loading a CSV, reading the cells and the rows, DuckDB both ways, and the bytes a table holds
  add_executable(table_benchmark samples/table_benchmark.cpp)
  target_link_libraries(table_benchmark PRIVATE nodenative)
  # The IPC of kdb+: a batch of trades written and read, q's compression and expansion
  add_executable(kdb_ipc_benchmark samples/kdb_ipc_benchmark.cpp)
  target_link_libraries(kdb_ipc_benchmark PRIVATE nodenative)
  # KdbPublisher: messages to a fake q over loopback, by batch, compressed and alone
  add_executable(kdb_publisher_benchmark samples/kdb_publisher_benchmark.cpp)
  target_link_libraries(kdb_publisher_benchmark PRIVATE nodenative)
  # KdbSubscriber: updates of a fake tickerplant over loopback, by batch, compressed and alone
  add_executable(kdb_subscriber_benchmark samples/kdb_subscriber_benchmark.cpp)
  target_link_libraries(kdb_subscriber_benchmark PRIVATE nodenative)
  if(NNATIVE_DUCKDB)
    # DuckDbPublisher: messages into DuckDB, by batch and alone
    add_executable(duckdb_publisher_benchmark samples/duckdb_publisher_benchmark.cpp)
    target_link_libraries(duckdb_publisher_benchmark PRIVATE nodenative)
    # DuckDB alone: an appender against an INSERT prepared over a table function
    add_executable(duckdb_append_probe samples/duckdb_append_probe.cpp)
    target_link_libraries(duckdb_append_probe PRIVATE duckdb)
  endif()
  if(NNATIVE_POSTGRESQL)
    # PgSubscriber: a row read from its text and from binary values; with a server, the node end to end
    add_executable(pg_decode_benchmark samples/pg_decode_benchmark.cpp)
    target_link_libraries(pg_decode_benchmark PRIVATE nodenative libpq)
  endif()
endif()

if(NNATIVE_BUILD_TESTS)
  enable_testing()
  include(GoogleTest)
  file(GLOB_RECURSE NNATIVE_TESTS CONFIGURE_DEPENDS test/*.cpp)
  list(FILTER NNATIVE_TESTS EXCLUDE REGEX "/test/(tools|postgresql)/")
  add_executable(nodenative_test ${NNATIVE_TESTS})
  target_link_libraries(nodenative_test PRIVATE nodenative gmock_main)
  if(NNATIVE_DUCKDB)
    target_link_libraries(nodenative_test PRIVATE duckdb) # a format of COPY in place of an extension's
  endif()
  # The certificates and keys of the tests: made at the build, none is in the repository
  add_executable(make_test_certs test/tools/make_test_certs.cpp)
  target_link_libraries(make_test_certs PRIVATE OpenSSL::Crypto)
  set(NNATIVE_TEST_CERTS ${PROJECT_BINARY_DIR}/test-certs)
  add_custom_command(OUTPUT ${NNATIVE_TEST_CERTS}/cert.pem
    COMMAND make_test_certs ${NNATIVE_TEST_CERTS}
    DEPENDS make_test_certs
    COMMENT "Making the certificates of the tests in ${NNATIVE_TEST_CERTS}")
  add_custom_target(test_certs ALL DEPENDS ${NNATIVE_TEST_CERTS}/cert.pem)
  add_dependencies(nodenative_test test_certs)
  target_compile_definitions(nodenative_test PRIVATE NNATIVE_TEST_CERTS="${NNATIVE_TEST_CERTS}")
  if(NNATIVE_GSSAPI)
    # The tests start a KDC, and ask for tickets as browsers do
    target_link_libraries(nodenative_test PRIVATE gssapi)
    target_compile_definitions(nodenative_test PRIVATE NNATIVE_KRB5_SBIN="${NNATIVE_KRB5_SBIN}")
  endif()
  if(NNATIVE_POSTGRESQL)
    # One process for all: its tests share a server, which initdb and pg_ctl make in a temporary folder
    file(GLOB NNATIVE_PG_TESTS CONFIGURE_DEPENDS test/postgresql/*.cpp)
    add_executable(postgresql_test ${NNATIVE_PG_TESTS})
    target_link_libraries(postgresql_test PRIVATE nodenative libpq gmock_main)
    target_compile_definitions(postgresql_test PRIVATE NNATIVE_PG_BIN="${NNATIVE_PG_BIN}")
    add_test(NAME PostgreSql COMMAND postgresql_test WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
    set_tests_properties(PostgreSql PROPERTIES TIMEOUT 300)
  endif()
  gtest_discover_tests(nodenative_test WORKING_DIRECTORY ${PROJECT_SOURCE_DIR} PROPERTIES TIMEOUT 60)
  # nodenative in another project, by add_subdirectory() (test/subdirectory): configured with the options of this
  # build, then one of its files compiled, with Ninja (the path of an object), not linked: it would build nodenative
  set(subdirectory_args -DNNATIVE_SOURCE_DIR=${PROJECT_SOURCE_DIR} -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
    -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER})
  foreach(option NNATIVE_HTTP3 NNATIVE_DUCKDB NNATIVE_POSTGRESQL NNATIVE_GSSAPI NNATIVE_REGEX OPENSSL_ROOT_DIR
                 NNATIVE_POSTGRESQL_DIR NNATIVE_GSSAPI_DIR)
    if(DEFINED ${option})
      list(APPEND subdirectory_args -D${option}=${${option}})
    endif()
  endforeach()
  if(NNATIVE_DUCKDB)
    list(APPEND subdirectory_args -DNNATIVE_DUCKDB_DIR=${duckdb_dir}) # not downloaded again
  endif()
  add_test(NAME Subdirectory.configure COMMAND ${CMAKE_COMMAND} -S ${PROJECT_SOURCE_DIR}/test/subdirectory
    -B ${PROJECT_BINARY_DIR}/subdirectory -G ${CMAKE_GENERATOR} ${subdirectory_args})
  set_tests_properties(Subdirectory.configure PROPERTIES TIMEOUT 300 FIXTURES_SETUP subdirectory)
  if(CMAKE_GENERATOR STREQUAL "Ninja")
    add_test(NAME Subdirectory.compile COMMAND ${CMAKE_COMMAND} --build ${PROJECT_BINARY_DIR}/subdirectory
      --target CMakeFiles/subdirectory_engine.dir/engine.cpp${CMAKE_CXX_OUTPUT_EXTENSION})
    set_tests_properties(Subdirectory.compile PROPERTIES TIMEOUT 300 FIXTURES_REQUIRED subdirectory)
  endif()
  if(NNATIVE_BUILD_SAMPLES)
    foreach(format yaml jsonc)
      add_test(NAME EngineSample.${format}
        COMMAND engine_sample -c samples/engine/engine.${format} -i ci-${format} --check
        WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
    endforeach()
    add_executable(sync_test samples/sync/sync_test.cpp)
    target_link_libraries(sync_test PRIVATE sync_nodes gmock_main)
    add_dependencies(sync_test test_certs sync)
    gtest_discover_tests(sync_test WORKING_DIRECTORY ${PROJECT_SOURCE_DIR} PROPERTIES TIMEOUT 120)
    if(NNATIVE_HTTP3)
      # The feed and its five mirrors as processes, on the ports 17100 to 17104; one of them is QUIC
      if(WIN32)
        # Git's bash: the bash.exe of System32 starts WSL
        find_program(NNATIVE_GIT_BASH bash PATHS "$ENV{ProgramFiles}/Git/bin" NO_DEFAULT_PATH)
        set(sync_run ${NNATIVE_GIT_BASH} samples/sync/run.sh)
      else()
        set(sync_run samples/sync/run.sh)
      endif()
      if(NOT WIN32 OR NNATIVE_GIT_BASH)
        add_test(NAME SyncSample COMMAND ${sync_run} ${PROJECT_BINARY_DIR} 200 WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
        set_tests_properties(SyncSample PROPERTIES TIMEOUT 120)
      endif()
    endif()
    add_executable(desk_test samples/desk/desk_test.cpp)
    target_link_libraries(desk_test PRIVATE desk_nodes gmock_main)
    gtest_discover_tests(desk_test WORKING_DIRECTORY ${PROJECT_SOURCE_DIR} PROPERTIES TIMEOUT 60)
  endif()
endif()
