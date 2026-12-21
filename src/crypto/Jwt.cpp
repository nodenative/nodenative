#include "native/crypto/Jwt.hpp"
#include "native/crypto/utils.hpp"

#include <openssl/bio.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <stdexcept>

namespace native::crypto {

namespace {

enum class Family { Rsa, RsaPss, Ec, Ed };

struct Algorithm {
  std::string_view name;
  Family family;
  const EVP_MD *(*digest)();
  std::string_view curve; // EC: the crv of its keys
  size_t size;            // EC: bytes of r, and of s, in a signature
};

const EVP_MD *noDigest() { return nullptr; }

const Algorithm Algorithms[] = {
    {"RS256", Family::Rsa, &EVP_sha256, {}, 0},      {"RS384", Family::Rsa, &EVP_sha384, {}, 0},
    {"RS512", Family::Rsa, &EVP_sha512, {}, 0},      {"PS256", Family::RsaPss, &EVP_sha256, {}, 0},
    {"PS384", Family::RsaPss, &EVP_sha384, {}, 0},   {"PS512", Family::RsaPss, &EVP_sha512, {}, 0},
    {"ES256", Family::Ec, &EVP_sha256, "P-256", 32}, {"ES384", Family::Ec, &EVP_sha384, "P-384", 48},
    {"ES512", Family::Ec, &EVP_sha512, "P-521", 66}, {"EdDSA", Family::Ed, &noDigest, {}, 0},
};

const Algorithm *findAlgorithm(std::string_view name) {
  for (const Algorithm &algorithm : Algorithms) {
    if (algorithm.name == name) {
      return &algorithm;
    }
  }
  return nullptr;
}

struct Curve {
  std::string_view crv;   // of JWK
  std::string_view group; // of OpenSSL
  size_t size;            // bytes of a coordinate
};

const Curve Curves[] = {{"P-256", "prime256v1", 32}, {"P-384", "secp384r1", 48}, {"P-521", "secp521r1", 66}};

template <auto Free> struct Deleter {
  template <class T> void operator()(T *pointer) const { Free(pointer); }
};
using Pkey = std::unique_ptr<EVP_PKEY, Deleter<&EVP_PKEY_free>>;
using Bignum = std::unique_ptr<BIGNUM, Deleter<&BN_free>>;

[[noreturn]] void fail(const std::string &message) {
  ERR_clear_error();
  throw std::invalid_argument(message);
}

std::string decoded(std::string_view text, const std::string &what) {
  std::string bytes;
  if (!base64Decode(text, bytes, true)) {
    fail(what + " is not base64url");
  }
  return bytes;
}

/// A string member, empty without it
std::string_view member(const rapidjson::Value &object, const char *name) {
  const auto found = object.FindMember(name);
  if (found == object.MemberEnd()) {
    return {};
  }
  if (!found->value.IsString()) {
    fail(std::string(name) + " of a JWK is not a string");
  }
  return {found->value.GetString(), found->value.GetStringLength()};
}

Pkey fromData(const char *type, OSSL_PARAM_BLD *builder, const std::string &what) {
  const std::unique_ptr<OSSL_PARAM, Deleter<&OSSL_PARAM_free>> params(OSSL_PARAM_BLD_to_param(builder));
  const std::unique_ptr<EVP_PKEY_CTX, Deleter<&EVP_PKEY_CTX_free>> context(
      EVP_PKEY_CTX_new_from_name(nullptr, type, nullptr));
  EVP_PKEY *pkey = nullptr;
  if (!params || !context || EVP_PKEY_fromdata_init(context.get()) != 1 ||
      EVP_PKEY_fromdata(context.get(), &pkey, EVP_PKEY_PUBLIC_KEY, params.get()) != 1) {
    fail(what + " is not a valid public key");
  }
  return Pkey(pkey);
}

Bignum bignum(const std::string &bytes) {
  return Bignum(BN_bin2bn(reinterpret_cast<const unsigned char *>(bytes.data()), int(bytes.size()), nullptr));
}

} // namespace

struct JwkSet::Key {
  Pkey pkey;
  std::string kid;
  std::string alg; // empty: any algorithm of its type
  Family family;   // Rsa for the keys of RS and PS
  std::string curve;
};

namespace {

bool fits(const Algorithm &algorithm, const JwkSet::Key &key) {
  if (!key.alg.empty() && key.alg != algorithm.name) {
    return false;
  }
  switch (algorithm.family) {
  case Family::Rsa:
  case Family::RsaPss:
    return key.family == Family::Rsa;
  case Family::Ec:
    return key.family == Family::Ec && key.curve == algorithm.curve;
  case Family::Ed:
    return key.family == Family::Ed;
  }
  return false;
}

/// The type of a key of OpenSSL
void describe(const EVP_PKEY *pkey, JwkSet::Key &key) {
  if (EVP_PKEY_is_a(pkey, "RSA")) {
    key.family = Family::Rsa;
  } else if (EVP_PKEY_is_a(pkey, "EC")) {
    key.family = Family::Ec;
    char group[64] = {};
    size_t length = 0;
    if (EVP_PKEY_get_utf8_string_param(pkey, OSSL_PKEY_PARAM_GROUP_NAME, group, sizeof(group), &length) != 1) {
      fail("an EC key without curve");
    }
    for (const Curve &curve : Curves) {
      if (curve.group == group) {
        key.curve = curve.crv;
      }
    }
    if (key.curve.empty()) {
      fail(std::string("the curve ") + group + ": not one of P-256, P-384, P-521");
    }
  } else if (EVP_PKEY_is_a(pkey, "ED25519")) {
    key.family = Family::Ed;
    key.curve = "Ed25519";
  } else if (EVP_PKEY_is_a(pkey, "ED448")) {
    key.family = Family::Ed;
    key.curve = "Ed448";
  } else {
    fail("a key of another type than RSA, EC, Ed25519 or Ed448");
  }
}

Pkey readPem(std::string_view pem, const bool publicFirst) {
  for (int attempt = publicFirst ? 0 : 1; attempt < 2; ++attempt) {
    const std::unique_ptr<BIO, Deleter<&BIO_free>> bio(BIO_new_mem_buf(pem.data(), int(pem.size())));
    EVP_PKEY *pkey = attempt == 0 ? PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr, nullptr)
                                  : PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr);
    if (pkey != nullptr) {
      ERR_clear_error();
      return Pkey(pkey);
    }
  }
  fail(publicFirst ? "not a key in PEM" : "not a private key in PEM");
}

bool verify(const Algorithm &algorithm, const JwkSet::Key &key, std::string_view input, std::string_view signature) {
  std::string der; // ECDSA: OpenSSL takes r and s in DER, JWS has them one after the other
  if (algorithm.family == Family::Ec) {
    if (signature.size() != 2 * algorithm.size) {
      return false;
    }
    const std::unique_ptr<ECDSA_SIG, Deleter<&ECDSA_SIG_free>> sig(ECDSA_SIG_new());
    const auto *bytes = reinterpret_cast<const unsigned char *>(signature.data());
    BIGNUM *r = BN_bin2bn(bytes, int(algorithm.size), nullptr);
    BIGNUM *s = BN_bin2bn(bytes + algorithm.size, int(algorithm.size), nullptr);
    if (!sig || r == nullptr || s == nullptr || ECDSA_SIG_set0(sig.get(), r, s) != 1) {
      BN_free(r);
      BN_free(s);
      return false;
    }
    const int length = i2d_ECDSA_SIG(sig.get(), nullptr);
    if (length <= 0) {
      return false;
    }
    der.resize(size_t(length));
    auto *out = reinterpret_cast<unsigned char *>(der.data());
    i2d_ECDSA_SIG(sig.get(), &out);
    signature = der;
  }
  const std::unique_ptr<EVP_MD_CTX, Deleter<&EVP_MD_CTX_free>> context(EVP_MD_CTX_new());
  EVP_PKEY_CTX *pkeyContext = nullptr;
  const bool valid =
      context && EVP_DigestVerifyInit(context.get(), &pkeyContext, algorithm.digest(), nullptr, key.pkey.get()) == 1 &&
      (algorithm.family != Family::RsaPss ||
       (EVP_PKEY_CTX_set_rsa_padding(pkeyContext, RSA_PKCS1_PSS_PADDING) == 1 &&
        EVP_PKEY_CTX_set_rsa_pss_saltlen(pkeyContext, RSA_PSS_SALTLEN_DIGEST) == 1)) &&
      EVP_DigestVerify(context.get(), reinterpret_cast<const unsigned char *>(signature.data()), signature.size(),
                       reinterpret_cast<const unsigned char *>(input.data()), input.size()) == 1;
  if (!valid) {
    ERR_clear_error();
  }
  return valid;
}

} // namespace

JwkSet::JwkSet() = default;
JwkSet::~JwkSet() = default;
JwkSet::JwkSet(JwkSet &&) noexcept = default;
JwkSet &JwkSet::operator=(JwkSet &&) noexcept = default;

JwkSet JwkSet::parse(std::string_view json) {
  rapidjson::Document document;
  document.Parse(json.data(), json.size());
  if (document.HasParseError() || !document.IsObject() || !document.HasMember("keys") || !document["keys"].IsArray()) {
    fail("a JWK set is a JSON object with an array keys");
  }
  JwkSet set;
  for (const rapidjson::Value &jwk : document["keys"].GetArray()) {
    if (!jwk.IsObject()) {
      fail("a key of a JWK set is not an object");
    }
    const std::string_view use = member(jwk, "use");
    const std::string_view alg = member(jwk, "alg");
    const std::string_view kty = member(jwk, "kty");
    if ((!use.empty() && use != "sig") || (!alg.empty() && findAlgorithm(alg) == nullptr)) {
      continue; // for encryption, or HMAC
    }
    auto key = std::make_unique<Key>();
    key->kid = member(jwk, "kid");
    key->alg = alg;
    const std::string what = "the key " + (key->kid.empty() ? std::to_string(set._keys.size()) : key->kid);
    if (kty == "RSA") {
      key->family = Family::Rsa;
      const Bignum n = bignum(decoded(member(jwk, "n"), what + ": n"));
      const Bignum e = bignum(decoded(member(jwk, "e"), what + ": e"));
      const std::unique_ptr<OSSL_PARAM_BLD, Deleter<&OSSL_PARAM_BLD_free>> builder(OSSL_PARAM_BLD_new());
      if (!n || !e || !builder || OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_N, n.get()) != 1 ||
          OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_E, e.get()) != 1) {
        fail(what + " has no n and e");
      }
      key->pkey = fromData("RSA", builder.get(), what);
      if (EVP_PKEY_get_bits(key->pkey.get()) < 2048) {
        fail(what + " has " + std::to_string(EVP_PKEY_get_bits(key->pkey.get())) + " bits: RSA needs 2048 at least");
      }
    } else if (kty == "EC") {
      key->family = Family::Ec;
      key->curve = member(jwk, "crv");
      const Curve *curve = nullptr;
      for (const Curve &known : Curves) {
        curve = known.crv == key->curve ? &known : curve;
      }
      if (curve == nullptr) {
        fail(what + " has the curve " + key->curve + ": not one of P-256, P-384, P-521");
      }
      const std::string x = decoded(member(jwk, "x"), what + ": x");
      const std::string y = decoded(member(jwk, "y"), what + ": y");
      if (x.size() > curve->size || y.size() > curve->size) {
        fail(what + ": x and y are longer than a coordinate of " + key->curve);
      }
      // An uncompressed point: 4, then x and y of the size of the curve
      const std::string point =
          '\x04' + std::string(curve->size - x.size(), '\0') + x + std::string(curve->size - y.size(), '\0') + y;
      const std::string group(curve->group);
      const std::unique_ptr<OSSL_PARAM_BLD, Deleter<&OSSL_PARAM_BLD_free>> builder(OSSL_PARAM_BLD_new());
      if (!builder ||
          OSSL_PARAM_BLD_push_utf8_string(builder.get(), OSSL_PKEY_PARAM_GROUP_NAME, group.c_str(), 0) != 1 ||
          OSSL_PARAM_BLD_push_octet_string(builder.get(), OSSL_PKEY_PARAM_PUB_KEY, point.data(), point.size()) != 1) {
        fail(what + " is not a valid public key");
      }
      key->pkey = fromData("EC", builder.get(), what);
    } else if (kty == "OKP") {
      key->family = Family::Ed;
      key->curve = member(jwk, "crv");
      const int type = key->curve == "Ed25519" ? EVP_PKEY_ED25519 : key->curve == "Ed448" ? EVP_PKEY_ED448 : 0;
      if (type == 0) {
        continue; // X25519, for key agreement
      }
      const std::string x = decoded(member(jwk, "x"), what + ": x");
      key->pkey.reset(
          EVP_PKEY_new_raw_public_key(type, nullptr, reinterpret_cast<const unsigned char *>(x.data()), x.size()));
      if (!key->pkey) {
        fail(what + " is not a valid public key");
      }
    } else {
      continue;
    }
    if (!alg.empty() && !fits(*findAlgorithm(alg), *key)) {
      fail(what + " can't be used with " + std::string(alg));
    }
    set._keys.push_back(std::move(key));
  }
  return set;
}

JwtResult verifyJwt(std::string_view token, const JwkSet &keys) {
  JwtResult result;
  const size_t first = token.find('.');
  const size_t second = first == std::string_view::npos ? first : token.find('.', first + 1);
  if (second == std::string_view::npos || token.find('.', second + 1) != std::string_view::npos) {
    result.error = "not a JWT: three parts separated by '.'";
    return result;
  }
  std::string header;
  std::string signature;
  if (!base64Decode(token.substr(0, first), header, true) || !base64Decode(token.substr(second + 1), signature, true) ||
      !base64Decode(token.substr(first + 1, second - first - 1), result.payload, true)) {
    result.payload.clear();
    result.error = "not a JWT: a part is not base64url";
    return result;
  }
  rapidjson::Document document;
  document.Parse(header.data(), header.size());
  if (document.HasParseError() || !document.IsObject() || !document.HasMember("alg") || !document["alg"].IsString()) {
    result.payload.clear();
    result.error = "the header of the JWT has no alg";
    return result;
  }
  const std::string_view alg(document["alg"].GetString(), document["alg"].GetStringLength());
  const Algorithm *algorithm = findAlgorithm(alg);
  // crit: extensions that must be understood, and none is
  if (algorithm == nullptr || document.HasMember("crit")) {
    result.payload.clear();
    result.error = algorithm == nullptr ? "the algorithm " + std::string(alg) + " is refused" : "crit is not supported";
    return result;
  }
  std::string_view kid;
  if (document.HasMember("kid") && document["kid"].IsString()) {
    kid = {document["kid"].GetString(), document["kid"].GetStringLength()};
  }
  const std::string_view input = token.substr(0, second);
  bool found = false;
  for (const std::unique_ptr<JwkSet::Key> &key : keys.keys()) {
    if ((!kid.empty() && key->kid != kid) || !fits(*algorithm, *key)) {
      continue;
    }
    found = true;
    if (verify(*algorithm, *key, input, signature)) {
      result.status = JwtResult::Status::Valid;
      return result;
    }
  }
  result.payload.clear();
  result.status = found ? JwtResult::Status::BadSignature : JwtResult::Status::UnknownKey;
  result.error = found ? "the signature of the JWT is wrong"
                       : "no key " + std::string(kid) + (kid.empty() ? "" : " ") + "for " + std::string(alg);
  return result;
}

std::string
signJwt(std::string_view payload, std::string_view privateKeyPem, std::string_view alg, std::string_view kid) {
  const Algorithm *algorithm = findAlgorithm(alg);
  if (algorithm == nullptr) {
    fail("the algorithm " + std::string(alg) + ": not one of RS256, PS256, ES256, EdDSA...");
  }
  JwkSet::Key key;
  key.pkey = readPem(privateKeyPem, false);
  describe(key.pkey.get(), key);
  if (!fits(*algorithm, key)) {
    fail("the key can't sign with " + std::string(alg));
  }

  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  writer.StartObject();
  writer.Key("alg");
  writer.String(alg.data(), rapidjson::SizeType(alg.size()));
  writer.Key("typ");
  writer.String("JWT");
  if (!kid.empty()) {
    writer.Key("kid");
    writer.String(kid.data(), rapidjson::SizeType(kid.size()));
  }
  writer.EndObject();
  const std::string input =
      base64Encode({buffer.GetString(), buffer.GetSize()}, true, false) + "." + base64Encode(payload, true, false);

  const std::unique_ptr<EVP_MD_CTX, Deleter<&EVP_MD_CTX_free>> context(EVP_MD_CTX_new());
  EVP_PKEY_CTX *pkeyContext = nullptr;
  size_t length = 0;
  const auto *data = reinterpret_cast<const unsigned char *>(input.data());
  if (!context || EVP_DigestSignInit(context.get(), &pkeyContext, algorithm->digest(), nullptr, key.pkey.get()) != 1 ||
      (algorithm->family == Family::RsaPss &&
       (EVP_PKEY_CTX_set_rsa_padding(pkeyContext, RSA_PKCS1_PSS_PADDING) != 1 ||
        EVP_PKEY_CTX_set_rsa_pss_saltlen(pkeyContext, RSA_PSS_SALTLEN_DIGEST) != 1)) ||
      EVP_DigestSign(context.get(), nullptr, &length, data, input.size()) != 1) {
    fail("signing with " + std::string(alg) + " failed");
  }
  std::string signature(length, '\0');
  if (EVP_DigestSign(context.get(), reinterpret_cast<unsigned char *>(signature.data()), &length, data, input.size()) !=
      1) {
    fail("signing with " + std::string(alg) + " failed");
  }
  signature.resize(length);
  if (algorithm->family == Family::Ec) {
    const auto *der = reinterpret_cast<const unsigned char *>(signature.data());
    const std::unique_ptr<ECDSA_SIG, Deleter<&ECDSA_SIG_free>> sig(d2i_ECDSA_SIG(nullptr, &der, long(length)));
    if (!sig) {
      fail("signing with " + std::string(alg) + " failed");
    }
    std::string raw(2 * algorithm->size, '\0');
    auto *out = reinterpret_cast<unsigned char *>(raw.data());
    BN_bn2binpad(ECDSA_SIG_get0_r(sig.get()), out, int(algorithm->size));
    BN_bn2binpad(ECDSA_SIG_get0_s(sig.get()), out + algorithm->size, int(algorithm->size));
    signature = std::move(raw);
  }
  return input + "." + base64Encode(signature, true, false);
}

std::string publicJwk(std::string_view keyPem, std::string_view alg, std::string_view kid) {
  JwkSet::Key key;
  key.pkey = readPem(keyPem, true);
  describe(key.pkey.get(), key);
  if (!alg.empty() && (findAlgorithm(alg) == nullptr || !fits(*findAlgorithm(alg), key))) {
    fail("the key can't be used with " + std::string(alg));
  }
  const auto bytesOf = [&key](const char *param, size_t size) {
    BIGNUM *value = nullptr;
    if (EVP_PKEY_get_bn_param(key.pkey.get(), param, &value) != 1) {
      fail(std::string("the key has no ") + param);
    }
    const Bignum owned(value);
    std::string bytes(size > 0 ? size : size_t(BN_num_bytes(value)), '\0');
    BN_bn2binpad(value, reinterpret_cast<unsigned char *>(bytes.data()), int(bytes.size()));
    return base64Encode(bytes, true, false);
  };

  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  const auto field = [&writer](const char *name, std::string_view value) {
    writer.Key(name);
    writer.String(value.data(), rapidjson::SizeType(value.size()));
  };
  writer.StartObject();
  if (key.family == Family::Rsa) {
    field("kty", "RSA");
    field("n", bytesOf(OSSL_PKEY_PARAM_RSA_N, 0));
    field("e", bytesOf(OSSL_PKEY_PARAM_RSA_E, 0));
  } else if (key.family == Family::Ec) {
    size_t size = 0;
    for (const Curve &curve : Curves) {
      size = curve.crv == key.curve ? curve.size : size;
    }
    field("kty", "EC");
    field("crv", key.curve);
    field("x", bytesOf(OSSL_PKEY_PARAM_EC_PUB_X, size));
    field("y", bytesOf(OSSL_PKEY_PARAM_EC_PUB_Y, size));
  } else {
    size_t length = 0;
    EVP_PKEY_get_raw_public_key(key.pkey.get(), nullptr, &length);
    std::string raw(length, '\0');
    if (EVP_PKEY_get_raw_public_key(key.pkey.get(), reinterpret_cast<unsigned char *>(raw.data()), &length) != 1) {
      fail("the key has no public key");
    }
    field("kty", "OKP");
    field("crv", key.curve);
    field("x", base64Encode(raw, true, false));
  }
  field("use", "sig");
  if (!alg.empty()) {
    field("alg", alg);
  }
  if (!kid.empty()) {
    field("kid", kid);
  }
  writer.EndObject();
  return {buffer.GetString(), buffer.GetSize()};
}

} // namespace native::crypto
