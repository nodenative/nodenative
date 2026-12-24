# Builds the vendored submodules as static libraries with their own extras off.
set(BUILD_SHARED_LIBS OFF)
set(BUILD_TESTING OFF)
set(BUILD_STATIC_LIBS ON)
set(ENABLE_STATIC_LIB ON)
set(ENABLE_SHARED_LIB OFF)
set(ENABLE_LIB_ONLY ON)
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)

# nghttp2, nghttp3 and ngtcp2 each define a global "check" target, which also clashes with abseil. Drop it.
function(add_custom_target name)
  if(NOT name STREQUAL "check")
    _add_custom_target(${name} ${ARGN})
  endif()
endfunction()

set(LIBUV_BUILD_SHARED OFF)
add_subdirectory(libuv)
if(WIN32)
  # With ABSL_ENABLE_INSTALL (below), abseil names a target "synchronization": libuv's link item of that name then
  # links it instead of Windows' synchronization.lib (WaitOnAddress). The file name is never a target.
  target_link_libraries(uv_a synchronization.lib)
endif()
set(LLHTTP_BUILD_SHARED_LIBS OFF)
set(LLHTTP_BUILD_STATIC_LIBS ON)
add_subdirectory(llhttp)
add_subdirectory(nghttp2)

# Config files in YAML. JSON with comments is read by rapidjson, header-only.
set(YAML_CPP_BUILD_TOOLS OFF)
set(YAML_CPP_BUILD_CONTRIB OFF)
set(YAML_CPP_BUILD_TESTS OFF)
set(YAML_CPP_INSTALL OFF)
set(YAML_CPP_FORMAT_SOURCE OFF)
set(YAML_BUILD_SHARED_LIBS OFF)
add_subdirectory(yaml-cpp)

# Header-only. Only the NN_LOG_* macros of native/log.hpp: no LOG_* macros that could clash with the application's.
set(QUILL_DISABLE_NON_PREFIXED_MACROS ON)
add_subdirectory(quill)

if(NNATIVE_HTTP3)
  add_subdirectory(nghttp3)
  set(ENABLE_OPENSSL ON)
  add_subdirectory(ngtcp2)
endif()

if(NNATIVE_BUILD_TESTS)
  set(INSTALL_GTEST OFF)
  add_subdirectory(googletest)
endif()

# Last, because the compile options below stay for the rest of this directory.
if(NNATIVE_REGEX STREQUAL "re2")
  if(NNATIVE_ASAN AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC 14 with UBSan refuses abseil's constexpr comparisons of function pointers. Keep ASan for abseil and re2.
    add_compile_options(-fno-sanitize=undefined)
  endif()
  set(ABSL_PROPAGATE_CXX_STD ON)
  set(ABSL_ENABLE_INSTALL ON) # re2 exports targets that depend on abseil
  add_subdirectory(abseil-cpp)
  set(RE2_BUILD_TESTING OFF)
  add_subdirectory(re2)
endif()
