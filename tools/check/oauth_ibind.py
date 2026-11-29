"""IBKR OAuth 1.0a test vectors from the community library ibind's own functions (ibind/oauth/oauth1a.py), for
tests/bridge/oauth_check.cpp: the C++ bridge's signing must give the same bytes. Throwaway test keys only
(tests/bridge/oauth/*.pem: never IBKR's). Usage: python3 tools/check/oauth_ibind.py IBIND_SRC > tests/bridge/oauth/vectors.json
(IBIND_SRC: an unpacked ibind source tree; needs pycryptodome)."""
import base64, importlib.util, json, sys, types
from pathlib import Path

src = Path(sys.argv[1])
# oauth1a.py alone, with stand-ins for the two ibind modules it imports
ibind = types.ModuleType("ibind"); var = types.ModuleType("ibind.var"); oauth = types.ModuleType("ibind.oauth")
var.__getattr__ = lambda name: None
class OAuthConfig: pass
oauth.OAuthConfig = OAuthConfig
ibind.var = var
sys.modules.update({"ibind": ibind, "ibind.var": var, "ibind.oauth": oauth})
spec = importlib.util.spec_from_file_location("oauth1a", src / "ibind" / "oauth" / "oauth1a.py")
o = importlib.util.module_from_spec(spec); spec.loader.exec_module(o)

from Crypto.Cipher import PKCS1_v1_5
from Crypto.PublicKey import RSA

here = Path(__file__).resolve().parents[2] / "tests" / "bridge" / "oauth"
sig_pem = (here / "signature.pem").read_text(); enc_pem = (here / "encryption.pem").read_text()
# RFC 2409's 1024-bit MODP group (Oakley group 2), generator 2
prime = ("FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B139B22514A08798E3404DD"
         "EF9519B3CD3A431B302B0A6DF25F14374FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7EDEE386BFB5A899FA5AE9F24117C4B1FE649286651ECE65381FFFFFFFFFFFFFFFF").lower()
secret_plain = bytes(range(1, 21))
secret = base64.b64encode(PKCS1_v1_5.new(RSA.importKey(enc_pem).publickey()).encrypt(secret_plain)).decode()
random = "1f2e3d4c5b6a79881f2e3d4c5b6a79881f2e3d4c5b6a79881f2e3d4c5b6a7988"
server = "6b7a8998a7b6c5d46b7a8998a7b6c5d46b7a8998a7b6c5d46b7a8998a7b6c5d4"
response = o.generate_dh_challenge(prime, server, 2)  # the server's half
consumer, token, realm, nonce, ts = "TESTCONS1", "abcdef0123456789", "limited_poa", "AbCdEf0123456789", "1764412345"
url = "https://api.ibkr.com/v1/api/oauth/live_session_token"

class C: pass
cfg = C(); cfg.consumer_key = consumer; cfg.access_token = token; cfg.realm = realm; cfg.signature_key = sig_pem; cfg.signature_key_fp = None
o.generate_oauth_nonce = lambda: nonce
o.generate_request_timestamp = lambda: ts
pre = o.calculate_live_session_token_prepend(secret, RSA.importKey(enc_pem))
challenge = o.generate_dh_challenge(prime, random, 2)
lst_headers = o.generate_oauth_headers(cfg, "POST", url, extra_headers={"diffie_hellman_challenge": challenge}, signature_method="RSA-SHA256", prepend=pre)
lst = o.calculate_live_session_token(prime, random, response, pre)
from Crypto.Hash import HMAC, SHA1
lst_sig = HMAC.new(base64.b64decode(lst), consumer.encode(), digestmod=SHA1).hexdigest()
get_url = "https://api.ibkr.com/v1/api/iserver/marketdata/history"
query = {"conid": "265598", "period": "2d", "bar": "1d"}
get_headers = o.generate_oauth_headers(cfg, "GET", get_url, live_session_token=lst, request_params=query)
json.dump({"consumerKey": consumer, "accessToken": token, "accessTokenSecret": secret, "dhPrime": prime, "realm": realm, "nonce": nonce,
           "timestamp": ts, "random": random, "response": response, "prepend": pre, "challenge": challenge,
           "tokenAuthorization": lst_headers["Authorization"], "liveSessionToken": lst, "liveSessionTokenSignature": lst_sig,
           "getUrl": get_url, "query": query, "getAuthorization": get_headers["Authorization"]}, sys.stdout, indent=1)
print()
