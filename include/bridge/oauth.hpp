// IBKR's Web API with OAuth 1.0a (first-party: keys from IBKR's self-service portal), on OpenSSL: the live session
// token (a Diffie-Hellman exchange signed RSA-SHA256 with the private signature key, the access token secret decrypted
// with the private encryption key) and every later request signed HMAC-SHA256 with it. The same computations as the
// community library ibind (ibind/oauth/oauth1a.py), checked against it byte for byte (tests/bridge/oauth_check.cpp,
// tools/check/oauth_ibind.py). No IB Gateway: plain HTTPS to api.ibkr.com, from anywhere (GitHub Actions).
#pragma once

#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>

#include <chrono>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace bridge::oauth {

// The keys (GitHub secrets IBKR_*): consumer key, access token and its secret (base64, encrypted to the encryption
// key), the two private keys (PEM), the Diffie-Hellman prime (hex) and generator, and the realm.
struct Keys {
  std::string consumerKey, accessToken, accessTokenSecret, signatureKey, encryptionKey, dhPrime, dhGenerator = "2", realm = "limited_poa";
};

// --- encodings
inline std::string base64(const std::string& in) {
  std::string out(4 * ((in.size() + 2) / 3), '\0');
  const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), reinterpret_cast<const unsigned char*>(in.data()), int(in.size()));
  out.resize(std::size_t(n));
  return out;
}
inline std::string unbase64(std::string in) {
  std::string s;
  for (char c : in)
    if (c != '\n' && c != '\r' && c != ' ') s += c;
  while (s.size() % 4) s += '=';
  std::string out(s.size() / 4 * 3, '\0');
  const int n = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(out.data()), reinterpret_cast<const unsigned char*>(s.data()), int(s.size()));
  if (n < 0) throw std::runtime_error("not base64");
  std::size_t pad = 0;
  for (std::size_t i = s.size(); i > 0 && s[i - 1] == '='; --i) ++pad;
  out.resize(std::size_t(n) - pad);
  return out;
}
inline std::string hex(const std::string& b) {
  static const char* d = "0123456789abcdef";
  std::string o;
  for (unsigned char c : b) o += d[c >> 4], o += d[c & 15];
  return o;
}
inline std::string unhex(const std::string& h) {
  std::string o;
  for (std::size_t i = 0; i + 1 < h.size(); i += 2) o += char(std::stoi(h.substr(i, 2), nullptr, 16));
  return o;
}
// Python's urllib.parse.quote_plus: letters, digits and _.-~ kept, a space as +, the rest %XX.
inline std::string quotePlus(const std::string& s) {
  static const char* d = "0123456789ABCDEF";
  std::string o;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '_' || c == '.' || c == '-' || c == '~') o += char(c);
    else if (c == ' ') o += '+';
    else o += '%', o += d[c >> 4], o += d[c & 15];
  }
  return o;
}

// --- OpenSSL helpers
struct BnFree {
  void operator()(BIGNUM* b) const { BN_free(b); }
};
using Bn = std::unique_ptr<BIGNUM, BnFree>;
inline Bn bnHex(const std::string& h) {
  BIGNUM* b = nullptr;
  if (!BN_hex2bn(&b, h.c_str())) throw std::runtime_error("not a hex number");
  return Bn(b);
}
// As Python's hex(x)[2:]: lower case, no leading zeros.
inline std::string bnToHex(const BIGNUM* b) {
  char* c = BN_bn2hex(b);
  std::string s(c);
  OPENSSL_free(c);
  for (auto& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
  const auto nz = s.find_first_not_of('0');
  return nz == std::string::npos ? "0" : s.substr(nz);
}
// g^e mod p
inline Bn modExp(const BIGNUM* g, const BIGNUM* e, const BIGNUM* p) {
  Bn r(BN_new());
  BN_CTX* ctx = BN_CTX_new();
  const int ok = BN_mod_exp(r.get(), g, e, p, ctx);
  BN_CTX_free(ctx);
  if (!ok) throw std::runtime_error("BN_mod_exp");
  return r;
}

struct KeyFree {
  void operator()(EVP_PKEY* k) const { EVP_PKEY_free(k); }
};
inline std::unique_ptr<EVP_PKEY, KeyFree> privateKey(const std::string& pem) {
  BIO* bio = BIO_new_mem_buf(pem.data(), int(pem.size()));
  EVP_PKEY* k = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
  BIO_free(bio);
  if (!k) throw std::runtime_error("not a private key (PEM)");
  return std::unique_ptr<EVP_PKEY, KeyFree>(k);
}

inline std::string hmac(const EVP_MD* md, const std::string& key, const std::string& msg) {
  unsigned char out[EVP_MAX_MD_SIZE];
  unsigned int n = 0;
  if (!HMAC(md, key.data(), int(key.size()), reinterpret_cast<const unsigned char*>(msg.data()), msg.size(), out, &n)) throw std::runtime_error("HMAC");
  return std::string(reinterpret_cast<char*>(out), n);
}

// --- the OAuth 1.0a computations (ibind's names in the comments)

// generate_dh_random_bytes: a random 256-bit number in hex.
inline std::string dhRandom() {
  unsigned char b[32];
  if (RAND_bytes(b, 32) != 1) throw std::runtime_error("RAND_bytes");
  Bn r(BN_bin2bn(b, 32, nullptr));
  return bnToHex(r.get());
}
// generate_oauth_nonce: 16 letters and digits.
inline std::string nonce() {
  static const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
  unsigned char b[16];
  if (RAND_bytes(b, 16) != 1) throw std::runtime_error("RAND_bytes");
  std::string s;
  for (unsigned char c : b) s += a[c % 62];
  return s;
}
inline std::string timestamp() {
  return std::to_string(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

// generate_dh_challenge: g^random mod prime, hex.
inline std::string dhChallenge(const std::string& prime, const std::string& random, const std::string& generator = "2") {
  Bn g(BN_new());
  BN_set_word(g.get(), std::stoul(generator));
  return bnToHex(modExp(g.get(), bnHex(random).get(), bnHex(prime).get()).get());
}

// calculate_live_session_token_prepend: the access token secret decrypted (RSA PKCS#1 v1.5) with the encryption key, hex.
inline std::string prepend(const std::string& accessTokenSecret, const std::string& encryptionKeyPem) {
  auto key = privateKey(encryptionKeyPem);
  const std::string in = unbase64(accessTokenSecret);
  EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new(key.get(), nullptr);
  std::size_t n = 0;
  std::string out;
  bool ok = ctx && EVP_PKEY_decrypt_init(ctx) == 1 && EVP_PKEY_CTX_set_rsa_padding(ctx, RSA_PKCS1_PADDING) == 1 &&
            EVP_PKEY_decrypt(ctx, nullptr, &n, reinterpret_cast<const unsigned char*>(in.data()), in.size()) == 1;
  if (ok) {
    out.resize(n);
    ok = EVP_PKEY_decrypt(ctx, reinterpret_cast<unsigned char*>(out.data()), &n, reinterpret_cast<const unsigned char*>(in.data()), in.size()) == 1;
    out.resize(n);
  }
  EVP_PKEY_CTX_free(ctx);
  if (!ok) throw std::runtime_error("the access token secret does not decrypt with the encryption key");
  return hex(out);
}

// generate_base_string: METHOD & quote(url) & quote(the sorted key=value pairs joined by &), after the prepend if any.
inline std::string baseString(const std::string& method, const std::string& url, const std::map<std::string, std::string>& params, const std::string& pre = "") {
  std::string p;
  for (const auto& [k, v] : params) p += (p.empty() ? "" : "&") + k + "=" + v;
  return pre + method + "&" + quotePlus(url) + "&" + quotePlus(p);
}

// generate_rsa_sha_256_signature: RSA-SHA256 (PKCS#1 v1.5) with the signature key, base64, quoted.
inline std::string rsaSignature(const std::string& base, const std::string& signatureKeyPem) {
  auto key = privateKey(signatureKeyPem);
  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  std::size_t n = 0;
  std::string sig;
  bool ok = ctx && EVP_DigestSignInit(ctx, nullptr, EVP_sha256(), nullptr, key.get()) == 1 &&
            EVP_DigestSign(ctx, nullptr, &n, reinterpret_cast<const unsigned char*>(base.data()), base.size()) == 1;
  if (ok) {
    sig.resize(n);
    ok = EVP_DigestSign(ctx, reinterpret_cast<unsigned char*>(sig.data()), &n, reinterpret_cast<const unsigned char*>(base.data()), base.size()) == 1;
    sig.resize(n);
  }
  EVP_MD_CTX_free(ctx);
  if (!ok) throw std::runtime_error("RSA-SHA256 signature");
  return quotePlus(base64(sig));
}

// generate_hmac_sha_256_signature: HMAC-SHA256 keyed with the live session token's bytes, base64, quoted.
inline std::string hmacSignature(const std::string& base, const std::string& liveSessionToken) {
  return quotePlus(base64(hmac(EVP_sha256(), unbase64(liveSessionToken), base)));
}

// calculate_live_session_token: K = response^random mod prime (big-endian, a zero byte first when its top bit is
// set), the token = base64(HMAC-SHA1(K, the prepend's bytes)).
inline std::string liveSessionToken(const std::string& prime, const std::string& random, const std::string& response, const std::string& pre) {
  Bn k = modExp(bnHex(response).get(), bnHex(random).get(), bnHex(prime).get());
  std::string kb(std::size_t(BN_num_bytes(k.get())), '\0');
  BN_bn2bin(k.get(), reinterpret_cast<unsigned char*>(kb.data()));
  if (BN_num_bits(k.get()) % 8 == 0) kb.insert(kb.begin(), '\0');
  return base64(hmac(EVP_sha1(), kb, unhex(pre)));
}

// validate_live_session_token: hex(HMAC-SHA1(token, consumer key)) is IBKR's signature of it.
inline bool validToken(const std::string& liveSessionToken, const std::string& signature, const std::string& consumerKey) {
  return hex(hmac(EVP_sha1(), unbase64(liveSessionToken), consumerKey)) == signature;
}

// generate_authorization_header_string: OAuth realm="...", the sorted key="value" pairs.
inline std::string authorization(const std::map<std::string, std::string>& params, const std::string& realm) {
  std::string s = "OAuth realm=\"" + realm + "\"";
  for (const auto& [k, v] : params) s += ", " + k + "=\"" + v + "\"";
  return s;
}

// The OAuth parameters of a request (before its signature).
inline std::map<std::string, std::string> params(const Keys& k, const std::string& method, const std::string& n = nonce(), const std::string& t = timestamp()) {
  return {{"oauth_consumer_key", k.consumerKey}, {"oauth_nonce", n}, {"oauth_signature_method", method}, {"oauth_timestamp", t}, {"oauth_token", k.accessToken}};
}

// The live session token request's Authorization header, its DH random kept for the answer, and the prepend.
struct TokenRequest {
  std::string authorization, random, prepend;
};
inline TokenRequest tokenRequest(const Keys& k, const std::string& url, const std::string& random = dhRandom(), const std::string& n = nonce(),
                                 const std::string& t = timestamp()) {
  TokenRequest r;
  r.random = random;
  r.prepend = prepend(k.accessTokenSecret, k.encryptionKey);
  auto p = params(k, "RSA-SHA256", n, t);
  p["diffie_hellman_challenge"] = dhChallenge(k.dhPrime, random, k.dhGenerator);
  p["oauth_signature"] = rsaSignature(baseString("POST", url, p, r.prepend), k.signatureKey);
  r.authorization = authorization(p, k.realm);
  return r;
}

// A request's Authorization header, signed with the live session token (query: the request's query parameters).
inline std::string signedRequest(const Keys& k, const std::string& liveSessionToken, const std::string& method, const std::string& url,
                                 const std::map<std::string, std::string>& query = {}, const std::string& n = nonce(), const std::string& t = timestamp()) {
  auto p = params(k, "HMAC-SHA256", n, t);
  auto all = p;
  for (const auto& [a, b] : query) all[a] = b;
  p["oauth_signature"] = hmacSignature(baseString(method, url, all), liveSessionToken);
  return authorization(p, k.realm);
}

}  // namespace bridge::oauth
