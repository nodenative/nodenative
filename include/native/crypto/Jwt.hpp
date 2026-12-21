#ifndef __NATIVE_CRYPTO_JWT_HPP__
#define __NATIVE_CRYPTO_JWT_HPP__

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace native::crypto {

/** The public keys of a JSON Web Key Set (RFC 7517) that sign JSON Web Tokens:
 * - RSA: RS256, RS384, RS512, PS256, PS384, PS512, of 2048 bits at least
 * - EC: ES256 (P-256), ES384 (P-384), ES512 (P-521)
 * - OKP: EdDSA (Ed25519, Ed448)
 *
 * Keys for encryption ("use": "enc") and keys of other types are skipped. A set is read only: threads can share it.
 */
class JwkSet {
public:
  struct Key;

  JwkSet();
  ~JwkSet();
  JwkSet(JwkSet &&) noexcept;
  JwkSet &operator=(JwkSet &&) noexcept;

  /// Throws std::invalid_argument for a text that is not a key set ({"keys": [...]}) or a wrong key of a known type
  static JwkSet parse(std::string_view json);

  size_t size() const { return _keys.size(); }
  const std::vector<std::unique_ptr<Key>> &keys() const { return _keys; }

private:
  std::vector<std::unique_ptr<Key>> _keys;
};

struct JwtResult {
  enum class Status {
    Valid,
    Malformed,    ///< not a JWS in compact form, or an algorithm that is refused ("none", HS256...)
    UnknownKey,   ///< no key of the set has the kid of the header and its algorithm: the issuer may have new keys
    BadSignature, ///< a key was found and the signature is wrong
  };
  Status status = Status::Malformed;
  std::string payload; ///< JSON, only if Valid
  std::string error;   ///< why it is not valid
};

/** Checks the signature of a JWT in compact form (RFC 7515, 7519) with a key of the set: the key with the header's kid,
 * or without kid every key of the algorithm. The algorithm is the header's, and it must be the key's own, so a key
 * can't be used with another algorithm. The claims (exp, iss, aud...) are for the caller to check.
 */
JwtResult verifyJwt(std::string_view token, const JwkSet &keys);

/// A JWT signed by a private key (PEM): the header has alg, typ JWT and kid if not empty. The payload is JSON, as
/// given. Throws std::invalid_argument for a key that can't sign with alg.
std::string
signJwt(std::string_view payload, std::string_view privateKeyPem, std::string_view alg, std::string_view kid = {});

/// The public key of a PEM key (private or public) as a JWK, JSON with alg and kid if not empty. Throws
/// std::invalid_argument for a key of another type.
std::string publicJwk(std::string_view keyPem, std::string_view alg = {}, std::string_view kid = {});

} // namespace native::crypto

#endif /* __NATIVE_CRYPTO_JWT_HPP__ */
