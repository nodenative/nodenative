#include "native/native.hpp"
#include "gtest/gtest.h"

#include <openssl/evp.h>
#include <openssl/pem.h>

TEST(Crypto, EqConstInt) { EXPECT_EQ(1, 1); }

TEST(Crypto, PBKDF2) {
  const std::string password("password");
  std::string passwordEncExp("\x1E\\\xFF\xDB\xB3*\x1DM\x95\xCB\xC9\xD9VZ\xF1"
                             "eK\xB1\xAD\xCF"
                             "9\xFC\x7F\xB7\x95\xF0\xA5\x87\xD3"
                             "f\xD9"
                             "b\xFD\xDEgH'\xBF\x8Ep\xB0\xD8\xEA\x9E\b\x1D{\xC9\xEA\x86");
  std::string passwordEnc;
  const std::string salt("test");
  const std::string digest("sha1");
  EXPECT_NO_THROW(native::crypto::PBKDF2(password, salt, 2000, 50, digest, passwordEnc));
  EXPECT_EQ(passwordEnc.size(), 50u);
  EXPECT_EQ(passwordEnc, passwordEncExp);
  EXPECT_EQ(1.0, 1.0);
}

TEST(Crypto, PBKDF2InvalidDigest) {
  const std::string password("password");
  std::string passwordEnc;
  const std::string salt("test");
  const std::string digest("sha1Invalid");
  EXPECT_ANY_THROW(native::crypto::PBKDF2(password, salt, 2000, 50, digest, passwordEnc));
}

#include <native/crypto/utils.hpp>

TEST(Crypto, Base64) {
  using native::crypto::base64Decode;
  using native::crypto::base64Encode;
  // RFC 4648
  const std::pair<std::string, std::string> vectors[] = {{"", ""},
                                                         {"f", "Zg=="},
                                                         {"fo", "Zm8="},
                                                         {"foo", "Zm9v"},
                                                         {"foob", "Zm9vYg=="},
                                                         {"fooba", "Zm9vYmE="},
                                                         {"foobar", "Zm9vYmFy"}};
  for (const auto &[text, encoded] : vectors) {
    EXPECT_EQ(base64Encode(text), encoded);
    std::string decoded;
    EXPECT_TRUE(base64Decode(encoded, decoded));
    EXPECT_EQ(decoded, text);
    EXPECT_TRUE(base64Decode(base64Encode(text, true, false), decoded, true));
    EXPECT_EQ(decoded, text);
  }
  EXPECT_EQ(base64Encode("\xfb\xff", true, false), "-_8");
  EXPECT_EQ(base64Encode("\xfb\xff"), "+/8=");
  std::string decoded;
  EXPECT_FALSE(base64Decode("Zm9v!", decoded));
  EXPECT_FALSE(base64Decode("Z", decoded));
  EXPECT_FALSE(base64Decode("-_8", decoded));
}

TEST(Crypto, HashesAndSecrets) {
  using namespace native::crypto;
  EXPECT_EQ(toHex(sha256("abc")), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT_EQ(randomBytes(16).size(), 16u);
  EXPECT_NE(randomBytes(16), randomBytes(16));
  EXPECT_TRUE(equalConstantTime("abc", "abc"));
  EXPECT_FALSE(equalConstantTime("abc", "abd"));
  EXPECT_FALSE(equalConstantTime("abc", "ab"));

  const std::string hash = hashPassword("secret", 1000);
  EXPECT_TRUE(hash.starts_with("$pbkdf2-sha256$1000$")) << hash;
  EXPECT_NE(hash, hashPassword("secret", 1000)); // another salt
  EXPECT_TRUE(verifyPassword(hash, "secret"));
  EXPECT_FALSE(verifyPassword(hash, "Secret"));
  EXPECT_FALSE(verifyPassword(hash, ""));
  EXPECT_FALSE(verifyPassword("secret", "secret"));
  EXPECT_FALSE(verifyPassword("$pbkdf2-sha256$x$abc$def", "secret"));
  EXPECT_FALSE(verifyPassword("$pbkdf2-sha256$1000$abc", "secret"));
  EXPECT_FALSE(verifyPassword("$pbkdf2-sha256$0$abc$def", "secret"));
  EXPECT_THROW(hashPassword("secret", 0), native::Exception);
}

namespace {

/// A new private key in PEM: "RSA" (2048 bits), "P-256", "P-384", "P-521", "ED25519", "ED448"
std::string newKey(const std::string &type) {
  EVP_PKEY *pkey = type == "RSA"            ? EVP_PKEY_Q_keygen(nullptr, nullptr, "RSA", size_t(2048))
                   : type.starts_with("P-") ? EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", type.c_str())
                                            : EVP_PKEY_Q_keygen(nullptr, nullptr, type.c_str());
  BIO *bio = BIO_new(BIO_s_mem());
  PEM_write_bio_PrivateKey(bio, pkey, nullptr, nullptr, 0, nullptr, nullptr);
  char *data = nullptr;
  const long size = BIO_get_mem_data(bio, &data);
  std::string pem(data, size_t(size));
  BIO_free(bio);
  EVP_PKEY_free(pkey);
  return pem;
}

std::string keySet(const std::vector<std::string> &jwks) {
  std::string json = R"({"keys": [)";
  for (const std::string &jwk : jwks) {
    json += (json.back() == '[' ? "" : ",") + jwk;
  }
  return json + "]}";
}

} // namespace

TEST(Crypto, Jwt) {
  using native::crypto::JwkSet;
  using native::crypto::JwtResult;
  const std::string payload = R"({"sub":"ann","exp":2000000000})";
  const std::vector<std::pair<std::string, std::vector<std::string>>> types = {
      {"RSA", {"RS256", "RS384", "RS512", "PS256", "PS384", "PS512"}},
      {"P-256", {"ES256"}},
      {"P-384", {"ES384"}},
      {"P-521", {"ES512"}},
      {"ED25519", {"EdDSA"}},
      {"ED448", {"EdDSA"}}};
  const std::string other = newKey("P-256");
  for (const auto &[type, algorithms] : types) {
    SCOPED_TRACE(type);
    const std::string key = newKey(type);
    const JwkSet keys = JwkSet::parse(
        keySet({native::crypto::publicJwk(other, "ES256", "other"), native::crypto::publicJwk(key, {}, "k1")}));
    EXPECT_EQ(keys.size(), 2u);
    for (const std::string &alg : algorithms) {
      SCOPED_TRACE(alg);
      const std::string token = native::crypto::signJwt(payload, key, alg, "k1");
      JwtResult result = native::crypto::verifyJwt(token, keys);
      EXPECT_EQ(result.status, JwtResult::Status::Valid) << result.error;
      EXPECT_EQ(result.payload, payload);
      // Without kid: every key of the algorithm
      EXPECT_EQ(native::crypto::verifyJwt(native::crypto::signJwt(payload, key, alg), keys).status,
                JwtResult::Status::Valid);

      // Another payload with the same signature
      const size_t first = token.find('.');
      const size_t second = token.find('.', first + 1);
      const std::string forged = token.substr(0, first + 1) +
                                 native::crypto::base64Encode(R"({"sub":"bob","exp":2000000000})", true, false) +
                                 token.substr(second);
      EXPECT_EQ(native::crypto::verifyJwt(forged, keys).status, JwtResult::Status::BadSignature);
      // Signed by another key with the same kid
      EXPECT_EQ(native::crypto::verifyJwt(native::crypto::signJwt(payload, newKey(type), alg, "k1"), keys).status,
                JwtResult::Status::BadSignature);
      EXPECT_EQ(native::crypto::verifyJwt(native::crypto::signJwt(payload, key, alg, "k2"), keys).status,
                JwtResult::Status::UnknownKey);
    }
  }

  // The algorithm of a key is its own: a key of RS256 doesn't check PS256
  const std::string rsa = newKey("RSA");
  const JwkSet rs256 = JwkSet::parse(keySet({native::crypto::publicJwk(rsa, "RS256", "r")}));
  EXPECT_EQ(native::crypto::verifyJwt(native::crypto::signJwt(payload, rsa, "RS256", "r"), rs256).status,
            JwtResult::Status::Valid);
  EXPECT_EQ(native::crypto::verifyJwt(native::crypto::signJwt(payload, rsa, "PS256", "r"), rs256).status,
            JwtResult::Status::UnknownKey);

  // Refused: none, HMAC, crit, and what isn't a JWT
  const auto part = [](const std::string &json) { return native::crypto::base64Encode(json, true, false); };
  const std::string body = part(payload);
  for (const std::string &token :
       {part(R"({"alg":"none"})") + "." + body + ".", part(R"({"alg":"HS256"})") + "." + body + ".c2ln",
        part(R"({"alg":"RS256","crit":["x"]})") + "." + body + ".c2ln", std::string("abc"), std::string("a.b"),
        std::string("a.b.c.d"), part("[1]") + "." + body + ".c2ln", "%%%." + body + ".c2ln"}) {
    SCOPED_TRACE(token);
    const JwtResult result = native::crypto::verifyJwt(token, rs256);
    EXPECT_EQ(result.status, JwtResult::Status::Malformed);
    EXPECT_TRUE(result.payload.empty());
    EXPECT_FALSE(result.error.empty());
  }

  // Key sets: keys for encryption and of other types are skipped, wrong ones are errors
  EXPECT_EQ(JwkSet::parse(R"({"keys": [{"kty": "oct", "k": "c2Vj"}, {"kty": "RSA", "use": "enc", "n": "AQ", "e": "AQ"},
            {"kty": "OKP", "crv": "X25519", "x": "AA"}, {"kty": "RSA", "alg": "RSA-OAEP"}]})")
                .size(),
            0u);
  for (const std::string &json :
       {std::string("[]"), std::string("{}"), std::string(R"({"keys": {}})"), std::string(R"({"keys": [1]})"),
        std::string(R"({"keys": [{"kty": "RSA", "n": "AQAB", "e": "AQAB"}]})"),            // 24 bits
        std::string(R"({"keys": [{"kty": "EC", "crv": "P-256", "x": "AQ", "y": "AQ"}]})"), // not on the curve
        std::string(R"({"keys": [{"kty": "EC", "crv": "secp256k1", "x": "AQ", "y": "AQ"}]})"),
        std::string(R"({"keys": [{"kty": "OKP", "crv": "Ed25519", "x": "AQ"}]})"),
        std::string(R"({"keys": [{"kty": "OKP", "crv": "Ed25519", "x": "*"}]})"),
        std::string(R"({"keys": [{"kty": "OKP", "crv": "Ed25519", "kid": 1}]})"),
        keySet({native::crypto::publicJwk(other)}).replace(11, 0, R"("alg": "RS256", )")}) {
    SCOPED_TRACE(json);
    EXPECT_THROW(JwkSet::parse(json), std::invalid_argument);
  }
  EXPECT_THROW(native::crypto::signJwt(payload, rsa, "ES256"), std::invalid_argument);
  EXPECT_THROW(native::crypto::signJwt(payload, rsa, "HS256"), std::invalid_argument);
  EXPECT_THROW(native::crypto::signJwt(payload, "not a key", "RS256"), std::invalid_argument);
  EXPECT_THROW(native::crypto::publicJwk(rsa, "EdDSA"), std::invalid_argument);
}
