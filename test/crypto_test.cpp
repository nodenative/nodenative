#include "native/native.hpp"
#include "gtest/gtest.h"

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
