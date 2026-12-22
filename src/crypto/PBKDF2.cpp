#include "native/crypto/PBKDF2.hpp"
#include "native/Error.hpp"
#include "native/crypto/OpensslHeaders.hpp"
#include "native/crypto/utils.hpp"

namespace native {
namespace crypto {

bool PBKDF2(const std::string &iPassword,
            const std::string &iSalt,
            const int iIterations,
            const int iKeyLen,
            const std::string &iDigestName,
            std::string &oData) {
  initCrypto();
  oData.resize(iKeyLen);
  const EVP_MD *digest = nullptr;

  if (iDigestName.empty()) {
    digest = EVP_sha1();
  } else {
    digest = EVP_get_digestbyname(iDigestName.c_str());
    if (digest == nullptr) {
      throw Exception("Bad digest name");
    }
  }
  return PKCS5_PBKDF2_HMAC(iPassword.c_str(), iPassword.size(), reinterpret_cast<const unsigned char *>(iSalt.c_str()),
                           iSalt.size(), iIterations, digest, iKeyLen,
                           reinterpret_cast<unsigned char *>(const_cast<char *>(oData.c_str())));
}

} // namespace crypto
} // namespace native

#include <charconv>

namespace {
constexpr std::string_view PasswordScheme = "$pbkdf2-sha256$";
constexpr int PasswordHashSize = 32;

std::string derive(std::string_view password, std::string_view salt, const uint32_t iterations, const int size) {
  std::string key(size_t(size), '\0');
  if (PKCS5_PBKDF2_HMAC(password.data(), int(password.size()), reinterpret_cast<const unsigned char *>(salt.data()),
                        int(salt.size()), int(iterations), EVP_sha256(), size,
                        reinterpret_cast<unsigned char *>(key.data())) != 1) {
    throw native::Exception("PBKDF2 failed");
  }
  return key;
}
} // namespace

std::string native::crypto::hashPassword(std::string_view password, const uint32_t iterations) {
  if (iterations == 0 || iterations > uint32_t(INT32_MAX)) {
    throw native::Exception("PBKDF2 needs from 1 to 2^31 - 1 iterations");
  }
  const std::string salt = randomBytes(16);
  return std::string(PasswordScheme) + std::to_string(iterations) + "$" + base64Encode(salt, false, false) + "$" +
         base64Encode(derive(password, salt, iterations, PasswordHashSize), false, false);
}

bool native::crypto::verifyPassword(std::string_view hash, std::string_view password) {
  if (!hash.starts_with(PasswordScheme)) {
    return false;
  }
  std::string_view rest = hash.substr(PasswordScheme.size());
  const size_t first = rest.find('$');
  const size_t second = first == std::string_view::npos ? first : rest.find('$', first + 1);
  if (second == std::string_view::npos) {
    return false;
  }
  uint32_t iterations = 0;
  const auto [end, error] = std::from_chars(rest.data(), rest.data() + first, iterations);
  std::string salt;
  std::string expected;
  if (error != std::errc() || end != rest.data() + first || iterations == 0 || iterations > uint32_t(INT32_MAX) ||
      !base64Decode(rest.substr(first + 1, second - first - 1), salt) ||
      !base64Decode(rest.substr(second + 1), expected) || expected.empty() || expected.size() > 64) {
    return false;
  }
  return equalConstantTime(derive(password, salt, iterations, int(expected.size())), expected);
}
