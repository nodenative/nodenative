# libpq for the PostgreSQL nodes (-DNNATIVE_POSTGRESQL=ON): found with its pg_config. Defines the target libpq, and
# NNATIVE_PG_BIN: the folder of initdb and pg_ctl for the tests, empty if there is none (then they are skipped).
# Homebrew's postgresql@15 and later are keg-only: their folders come before the PATH. Debian keeps the server's
# programs in /usr/lib/postgresql/<version>/bin.
set(NNATIVE_POSTGRESQL_DIR "" CACHE PATH "With NNATIVE_POSTGRESQL: the prefix of PostgreSQL or libpq (its bin/pg_config)")

file(GLOB brew_postgresql /opt/homebrew/opt/postgresql@*/bin /usr/local/opt/postgresql@*/bin)
list(SORT brew_postgresql COMPARE NATURAL ORDER DESCENDING)
find_program(NNATIVE_PG_CONFIG pg_config
  HINTS ${NNATIVE_POSTGRESQL_DIR}/bin ${brew_postgresql} /opt/homebrew/opt/libpq/bin /usr/local/opt/libpq/bin
  NO_CACHE)
if(NOT NNATIVE_PG_CONFIG)
  message(FATAL_ERROR "NNATIVE_POSTGRESQL: no pg_config. Install libpq (brew install postgresql@17, apt install libpq-dev) "
                      "or set NNATIVE_POSTGRESQL_DIR")
endif()
execute_process(COMMAND ${NNATIVE_PG_CONFIG} --includedir OUTPUT_VARIABLE pg_include OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${NNATIVE_PG_CONFIG} --libdir OUTPUT_VARIABLE pg_lib OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${NNATIVE_PG_CONFIG} --bindir OUTPUT_VARIABLE pg_bin OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${NNATIVE_PG_CONFIG} --version OUTPUT_VARIABLE pg_version OUTPUT_STRIP_TRAILING_WHITESPACE)
find_library(pg_libpq NAMES pq HINTS ${pg_lib} NO_DEFAULT_PATH NO_CACHE)
if(NOT pg_libpq)
  find_library(pg_libpq NAMES pq NO_CACHE)
endif()
if(NOT pg_libpq OR NOT EXISTS ${pg_include}/libpq-fe.h)
  message(FATAL_ERROR "NNATIVE_POSTGRESQL: no libpq in ${pg_lib} or no libpq-fe.h in ${pg_include}")
endif()
add_library(libpq INTERFACE IMPORTED)
set_target_properties(libpq PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "${pg_include}" INTERFACE_LINK_LIBRARIES "${pg_libpq}")

file(GLOB debian_postgresql /usr/lib/postgresql/*/bin)
list(SORT debian_postgresql COMPARE NATURAL ORDER DESCENDING)
find_program(pg_initdb initdb HINTS ${pg_bin} ${NNATIVE_POSTGRESQL_DIR}/bin ${brew_postgresql} ${debian_postgresql} NO_CACHE)
if(pg_initdb)
  get_filename_component(NNATIVE_PG_BIN ${pg_initdb} DIRECTORY)
  message(STATUS "PostgreSQL: ${pg_version} (${NNATIVE_PG_CONFIG}), servers of the tests from ${NNATIVE_PG_BIN}")
else()
  set(NNATIVE_PG_BIN "")
  message(STATUS "PostgreSQL: ${pg_version} (${NNATIVE_PG_CONFIG}), no initdb: the tests with a server are skipped")
endif()
