// IBKR's OAuth 1.0a signing (bridge::oauth) against the community library ibind's own functions, byte for byte: the
// test vectors tests/bridge/oauth/vectors.json (tools/check/oauth_ibind.py, from throwaway test keys): the prepend, the
// DH challenge, the live session token request's signed header, the live session token and its signature, and a
// signed GET with query parameters. OAUTH_DIR: the vectors' folder (tests/bridge/oauth).
#include <cstdlib>
#include <iostream>

#include <nlohmann/json.hpp>

#include "bridge/csv.hpp"
#include "bridge/oauth.hpp"

static void check(bool ok, const std::string& what, const std::string& got = "", const std::string& want = "") {
  if (!ok) {
    std::cerr << "FAILED: " << what << "\n got:  " << got << "\n want: " << want << "\n";
    std::exit(1);
  }
}

int main() {
  namespace o = bridge::oauth;
  const std::string dir = bridge::env("OAUTH_DIR", "tests/bridge/oauth");
  const auto j = nlohmann::json::parse(bridge::csv::slurp(dir + "/vectors.json"));
  std::map<std::string, std::string> v;
  for (const auto& [a, b] : j.items())
    if (b.is_string()) v[a] = b;
  o::Keys k;
  k.consumerKey = v["consumerKey"], k.accessToken = v["accessToken"], k.accessTokenSecret = v["accessTokenSecret"], k.dhPrime = v["dhPrime"], k.realm = v["realm"];
  k.signatureKey = bridge::csv::slurp(dir + "/signature.pem"), k.encryptionKey = bridge::csv::slurp(dir + "/encryption.pem");
  const std::string n = v["nonce"], t = v["timestamp"];

  const std::string pre = o::prepend(k.accessTokenSecret, k.encryptionKey);
  check(pre == v["prepend"], "prepend", pre, v["prepend"]);
  const std::string ch = o::dhChallenge(k.dhPrime, v["random"]);
  check(ch == v["challenge"], "DH challenge", ch, v["challenge"]);
  const auto tr = o::tokenRequest(k, "https://api.ibkr.com/v1/api/oauth/live_session_token", v["random"], n, t);
  check(tr.authorization == v["tokenAuthorization"], "live session token request", tr.authorization, v["tokenAuthorization"]);
  const std::string lst = o::liveSessionToken(k.dhPrime, v["random"], v["response"], pre);
  check(lst == v["liveSessionToken"], "live session token", lst, v["liveSessionToken"]);
  check(o::validToken(lst, v["liveSessionTokenSignature"], k.consumerKey) && !o::validToken(lst, "00", k.consumerKey), "the token's signature");
  std::map<std::string, std::string> q;
  for (const auto& [a, b] : j["query"].items()) q[a] = b;
  const std::string get = o::signedRequest(k, lst, "GET", v["getUrl"], q, n, t);
  check(get == v["getAuthorization"], "signed GET", get, v["getAuthorization"]);
  check(o::quotePlus("a b/+=~") == "a+b%2F%2B%3D~" && o::unbase64(o::base64("xyz12")) == "xyz12" && o::dhRandom().size() > 50 && o::nonce().size() == 16, "encodings");
  std::cout << "oauth: IBKR's OAuth 1.0a signing gives ibind's bytes (prepend, DH challenge, token request, live session token, signed GET); OK\n";
}
