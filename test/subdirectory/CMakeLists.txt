# A project that uses nodenative as a subdirectory, as README.md shows. The test Subdirectory.configure configures it:
# each include directory of nodenative's libraries must then exist, also those of the headers that the configuration of
# its dependencies makes (nghttp3/version.h). Subdirectory.compile compiles engine.cpp, with the flags that nodenative
# gives the targets that link it (C++23). Not linked: that would build nodenative.
cmake_minimum_required(VERSION 3.21)
project(nodenative_subdirectory LANGUAGES C CXX)

add_subdirectory(${NNATIVE_SOURCE_DIR} nodenative)
add_executable(subdirectory_engine engine.cpp)
target_link_libraries(subdirectory_engine PRIVATE nodenative::engine_main)

if(NNATIVE_BUILD_TESTS OR NNATIVE_BUILD_SAMPLES)
  message(FATAL_ERROR "nodenative builds its tests or samples in another project")
endif()
foreach(target nodenative nodenative_engine_main nodenative_shm_main)
  foreach(property INCLUDE_DIRECTORIES INTERFACE_INCLUDE_DIRECTORIES)
    get_target_property(dirs ${target} ${property})
    if(NOT dirs)
      continue()
    endif()
    foreach(dir IN LISTS dirs)
      # A generator expression has its value only at the generation
      if(NOT dir MATCHES "\\$<" AND NOT IS_DIRECTORY "${dir}")
        message(FATAL_ERROR "${target}: its include directory ${dir} doesn't exist")
      endif()
    endforeach()
  endforeach()
endforeach()
