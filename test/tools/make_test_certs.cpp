// Writes the certificates and private keys of the tests into a folder, so that none is kept in the repository. CMake
// runs it when it builds the tests, into out/<build>/test-certs (NNATIVE_TEST_CERTS); samples/benchmark.sh too.
//
// usage: make_test_certs DIR
//
//   cert.pem, key.pem                 a server: localhost, 127.0.0.1 and ::1, signed by itself (clients trust cert.pem)
//   expired-cert.pem, ...-key.pem     the same server, expired yesterday
//   future-cert.pem, ...-key.pem      the same server, valid in 50 years
//   client-ca.pem, ...-key.pem        the authority of the client certificates
//   client-cert.pem, client-key.pem   a client signed by client-ca: O=nodenative test, CN=ann, email ann@example.com
//   expired-client-cert.pem, ...      the same client, expired yesterday
//   untrusted-cert.pem, ...-key.pem   a client signed by itself: CN=ann
//
// The keys are EC P-256. The others are valid for 100 years from the build.

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace {

// Not long: it has 32 bits on Windows, and 100 years overflow it
constexpr int64_t Day = 24 * 60 * 60;
constexpr int64_t Year = 365 * Day;

[[noreturn]] void fail(const std::string &what) {
  ERR_print_errors_fp(stderr);
  std::fprintf(stderr, "make_test_certs: %s\n", what.c_str());
  std::exit(1);
}

/// Now plus a number of seconds, in days and seconds: X509_gmtime_adj() takes a long
void setTime(ASN1_TIME *time, const int64_t seconds) {
  if (X509_time_adj_ex(time, static_cast<int>(seconds / Day), static_cast<long>(seconds % Day), nullptr) == nullptr) {
    fail("certificate dates");
  }
}

struct Spec {
  const char *subject;               // "O=nodenative test,CN=ann"
  int64_t notBefore, notAfter;       // seconds from now
  bool ca = false;                   // basicConstraints CA:TRUE (a certificate signed by itself is one)
  const char *altNames = nullptr;    // subjectAltName
  const char *keyUsage = nullptr;    // keyUsage
  const char *extendedUse = nullptr; // extendedKeyUsage
};

struct Issued {
  X509 *cert;
  EVP_PKEY *key;
};

void addExtension(X509 *cert, X509 *issuer, int nid, const char *value) {
  X509V3_CTX context;
  X509V3_set_ctx_nodb(&context);
  X509V3_set_ctx(&context, issuer, cert, nullptr, nullptr, 0);
  X509_EXTENSION *extension = X509V3_EXT_nconf_nid(nullptr, &context, nid, value);
  if (extension == nullptr || X509_add_ext(cert, extension, -1) != 1) {
    fail(std::string("extension ") + value);
  }
  X509_EXTENSION_free(extension);
}

void setSubject(X509 *cert, const std::string &subject) {
  X509_NAME *name = X509_NAME_new(); // X509_get_subject_name() is const from OpenSSL 4
  size_t start = 0;
  while (start < subject.size()) {
    size_t end = subject.find(',', start);
    end = end == std::string::npos ? subject.size() : end;
    const std::string entry = subject.substr(start, end - start);
    const size_t equal = entry.find('=');
    const std::string field = entry.substr(0, equal), value = entry.substr(equal + 1);
    if (X509_NAME_add_entry_by_txt(name, field.c_str(), MBSTRING_UTF8,
                                   reinterpret_cast<const unsigned char *>(value.c_str()), -1, -1, 0) != 1) {
      fail("subject " + subject);
    }
    start = end + 1;
  }
  if (X509_set_subject_name(cert, name) != 1) {
    fail("subject " + subject);
  }
  X509_NAME_free(name);
}

/// Signed by issuer, or by itself without one
Issued issue(const Spec &spec, const Issued *issuer) {
  EVP_PKEY *key = EVP_EC_gen("P-256");
  X509 *cert = X509_new();
  if (key == nullptr || cert == nullptr) {
    fail("new key");
  }
  X509_set_version(cert, X509_VERSION_3);
  BIGNUM *serial = BN_new();
  if (serial == nullptr || BN_rand(serial, 63, BN_RAND_TOP_ANY, BN_RAND_BOTTOM_ANY) != 1 ||
      BN_to_ASN1_INTEGER(serial, X509_get_serialNumber(cert)) == nullptr) {
    fail("serial number");
  }
  BN_free(serial);
  setTime(X509_getm_notBefore(cert), spec.notBefore);
  setTime(X509_getm_notAfter(cert), spec.notAfter);
  setSubject(cert, spec.subject);
  X509_set_pubkey(cert, key);
  X509 *signer = issuer != nullptr ? issuer->cert : cert;
  X509_set_issuer_name(cert, X509_get_subject_name(signer));
  addExtension(cert, signer, NID_basic_constraints, spec.ca ? "critical,CA:TRUE" : "CA:FALSE");
  addExtension(cert, signer, NID_subject_key_identifier, "hash");
  addExtension(cert, signer, NID_authority_key_identifier, "keyid:always");
  if (spec.altNames != nullptr) {
    addExtension(cert, signer, NID_subject_alt_name, spec.altNames);
  }
  if (spec.keyUsage != nullptr) {
    addExtension(cert, signer, NID_key_usage, spec.keyUsage);
  }
  if (spec.extendedUse != nullptr) {
    addExtension(cert, signer, NID_ext_key_usage, spec.extendedUse);
  }
  if (X509_sign(cert, issuer != nullptr ? issuer->key : key, EVP_sha256()) == 0) {
    fail(std::string("sign ") + spec.subject);
  }
  return {cert, key};
}

// Through a BIO, not a FILE: OpenSSL's DLLs on Windows can't use the FILE of the program (no OPENSSL_Applink)
template <typename Write> void writeFile(const std::string &path, Write write) {
  BIO *bio = BIO_new_file(path.c_str(), "w");
  const bool written = bio != nullptr && write(bio) == 1 && BIO_flush(bio) == 1;
  BIO_free(bio);
  if (!written) {
    fail("write " + path);
  }
}

void write(const std::string &dir, const char *certName, const char *keyName, const Issued &issued) {
  writeFile(dir + "/" + certName, [&](BIO *bio) { return PEM_write_bio_X509(bio, issued.cert); });
  const std::string keyFile = dir + "/" + keyName;
  writeFile(keyFile, [&](BIO *bio) {
    // Only the owner reads the key (Windows: not read-only, all it can say), before it is written
    std::error_code error;
    std::filesystem::permissions(keyFile, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                 error);
    return error ? 0 : PEM_write_bio_PrivateKey(bio, issued.key, nullptr, nullptr, 0, nullptr, nullptr);
  });
}

void release(const Issued &issued) {
  X509_free(issued.cert);
  EVP_PKEY_free(issued.key);
}

} // namespace

int main(int argc, char **argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: make_test_certs DIR\n");
    return 2;
  }
  const std::string dir = argv[1];
  std::error_code exists; // an error if it exists: written again
  std::filesystem::create_directory(dir, exists);

  const char *serverNames = "DNS:localhost,IP:127.0.0.1,IP:::1";
  const Issued server = issue({"CN=localhost", -Day, 100 * Year, true, serverNames}, nullptr);
  const Issued expired = issue({"CN=localhost", -10 * Day, -Day, true, serverNames}, nullptr);
  const Issued future = issue({"CN=localhost", 50 * Year, 100 * Year, true, serverNames}, nullptr);
  const Issued clientCa =
      issue({"CN=nodenative test client CA", -Day, 100 * Year, true, nullptr, "critical,keyCertSign,cRLSign"}, nullptr);
  const Spec ann{"O=nodenative test,CN=ann", -Day, 100 * Year, false, "email:ann@example.com", nullptr, "clientAuth"};
  const Issued client = issue(ann, &clientCa);
  Spec expiredAnn = ann;
  expiredAnn.notBefore = -10 * Day;
  expiredAnn.notAfter = -Day;
  const Issued expiredClient = issue(expiredAnn, &clientCa);
  const Issued untrusted = issue({"CN=ann", -Day, 100 * Year, true}, nullptr);

  write(dir, "cert.pem", "key.pem", server);
  write(dir, "expired-cert.pem", "expired-key.pem", expired);
  write(dir, "future-cert.pem", "future-key.pem", future);
  write(dir, "client-ca.pem", "client-ca-key.pem", clientCa);
  write(dir, "client-cert.pem", "client-key.pem", client);
  write(dir, "expired-client-cert.pem", "expired-client-key.pem", expiredClient);
  write(dir, "untrusted-cert.pem", "untrusted-key.pem", untrusted);
  for (const Issued &issued : {server, expired, future, clientCa, client, expiredClient, untrusted}) {
    release(issued);
  }
  return 0;
}
