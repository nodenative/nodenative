#pragma once

// The certificates and keys of the tests, which the build makes (test/tools/make_test_certs.cpp): see the list there

#include <string>
#include <string_view>

/// The path of a file of the test certificates, e.g. testCert("cert.pem")
inline std::string testCert(std::string_view file) { return std::string(NNATIVE_TEST_CERTS) + "/" + std::string(file); }
