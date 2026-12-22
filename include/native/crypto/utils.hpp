#ifndef __NATIVE_CRYPTO_UTILS_HPP__
#define __NATIVE_CRYPTO_UTILS_HPP__

#include <cstddef>
#include <string>
#include <string_view>

namespace native {
namespace crypto {

/** Init crypto module. This method can be called multiple times, but will be initiated only first time
 */
void initCrypto();

/// Bytes of the secure random generator of OpenSSL. Throws std::runtime_error if it fails.
std::string randomBytes(size_t size);
/// SHA-256 of the data: 32 bytes
std::string sha256(std::string_view data);
/// Lowercase hexadecimal
std::string toHex(std::string_view bytes);
/// Base64 of RFC 4648: url, the alphabet of URLs (- and _ for + and /); padding, '=' to a multiple of 4
std::string base64Encode(std::string_view bytes, bool url = false, bool padding = true);
/// Decodes base64, with or without padding. Returns false for another character, or a wrong length.
bool base64Decode(std::string_view text, std::string &bytes, bool url = false);
/// Compares in a time that doesn't tell where the texts differ: for secrets
bool equalConstantTime(std::string_view a, std::string_view b);

} // namespace crypto
} // namespace native

#endif /* __NATIVE_CRYPTO_UTILS_HPP__ */
