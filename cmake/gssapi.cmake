# GSSAPI of MIT Kerberos for KerberosAuth (-DNNATIVE_GSSAPI=ON): found with its krb5-config. Homebrew's krb5 is keg-only,
# so its folder comes before the PATH; macOS' own krb5-config is Heimdal's, which has no gss_acquire_cred_from().
# Defines the target gssapi, and NNATIVE_KRB5_SBIN: the folder of krb5kdc, kdb5_util and kadmin.local for the tests.
set(NNATIVE_GSSAPI_DIR "" CACHE PATH "With NNATIVE_GSSAPI: the prefix of MIT Kerberos (its bin/krb5-config)")

find_program(NNATIVE_KRB5_CONFIG krb5-config
  HINTS ${NNATIVE_GSSAPI_DIR}/bin /opt/homebrew/opt/krb5/bin /usr/local/opt/krb5/bin
  NO_CACHE)
if(NOT NNATIVE_KRB5_CONFIG)
  message(FATAL_ERROR "NNATIVE_GSSAPI: no krb5-config. Install MIT Kerberos (brew install krb5, apt install libkrb5-dev) "
                      "or set NNATIVE_GSSAPI_DIR")
endif()
execute_process(COMMAND ${NNATIVE_KRB5_CONFIG} --vendor OUTPUT_VARIABLE krb5_vendor OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT krb5_vendor MATCHES "Massachusetts")
  message(FATAL_ERROR "NNATIVE_GSSAPI: ${NNATIVE_KRB5_CONFIG} is ${krb5_vendor}, not MIT Kerberos: set NNATIVE_GSSAPI_DIR")
endif()
execute_process(COMMAND ${NNATIVE_KRB5_CONFIG} --cflags gssapi OUTPUT_VARIABLE krb5_cflags OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${NNATIVE_KRB5_CONFIG} --libs gssapi OUTPUT_VARIABLE krb5_libs OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${NNATIVE_KRB5_CONFIG} --prefix OUTPUT_VARIABLE krb5_prefix OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${NNATIVE_KRB5_CONFIG} --version OUTPUT_VARIABLE krb5_version OUTPUT_STRIP_TRAILING_WHITESPACE)
message(STATUS "GSSAPI: ${krb5_version} (${NNATIVE_KRB5_CONFIG})")

separate_arguments(krb5_cflags UNIX_COMMAND "${krb5_cflags}")
separate_arguments(krb5_libs UNIX_COMMAND "${krb5_libs}")
set(krb5_includes "")
set(krb5_options "")
foreach(flag IN LISTS krb5_cflags)
  if(flag MATCHES "^-I(.+)")
    list(APPEND krb5_includes ${CMAKE_MATCH_1})
  else()
    list(APPEND krb5_options ${flag})
  endif()
endforeach()
add_library(gssapi INTERFACE IMPORTED)
set_target_properties(gssapi PROPERTIES
  INTERFACE_INCLUDE_DIRECTORIES "${krb5_includes}"
  INTERFACE_COMPILE_OPTIONS "${krb5_options}"
  INTERFACE_LINK_LIBRARIES "${krb5_libs}")
set(NNATIVE_KRB5_SBIN ${krb5_prefix}/sbin)
