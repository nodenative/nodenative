#ifndef __NATIVE_CRYPTO_PBKDF2_HPP__
#define __NATIVE_CRYPTO_PBKDF2_HPP__

#include <cstdint>
#include <string>
#include <string_view>

namespace native {
namespace crypto {

bool PBKDF2(const std::string &iPassword,
            const std::string &iSalt,
            const int iIterations,
            const int iKeyLen,
            const std::string &iDigest,
            std::string &oData);

/// A hash of a password to keep instead of it: $pbkdf2-sha256$ITERATIONS$SALT$HASH, with a random salt of 16 bytes,
/// SALT and HASH in base64 without padding. PBKDF2-HMAC-SHA256: 600,000 iterations take about 0.3 s, on purpose.
std::string hashPassword(std::string_view password, uint32_t iterations = 600000);
/// The password has the hash. False for another password, or a text that is not such a hash.
bool verifyPassword(std::string_view hash, std::string_view password);

} // namespace crypto
} // namespace native

#endif /* __NATIVE_CRYPTO_PBKDF2_HPP__ */
