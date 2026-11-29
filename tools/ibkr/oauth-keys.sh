#!/bin/sh
# IBKR's OAuth 1.0a keys for the bridge with no NAS, made on your own computer (never on a server, never in the repo).
#   sh tools/ibkr/oauth-keys.sh [folder]        (needs openssl; the folder defaults to ./ibkr-oauth)
# Then, logged in to IBKR's OAuth self-service portal with the PAPER account's username:
#   1. upload public_signature.pem, public_encryption.pem and dhparam.pem;
#   2. note the consumer key (9 characters) you chose, and generate the access token and access token secret;
#   3. in GitHub (svr-net/trading: Settings, Secrets and variables, Actions) add the secrets printed at the end.
# Then run the "Bridge (cloud)" workflow with step "check".
set -eu
d=${1:-ibkr-oauth}
mkdir -p "$d" && cd "$d"
umask 077
[ -f private_signature.pem ] || openssl genrsa -out private_signature.pem 2048 2>/dev/null
[ -f private_encryption.pem ] || openssl genrsa -out private_encryption.pem 2048 2>/dev/null
openssl rsa -in private_signature.pem -pubout -out public_signature.pem 2>/dev/null
openssl rsa -in private_encryption.pem -pubout -out public_encryption.pem 2>/dev/null
[ -f dhparam.pem ] || openssl dhparam -out dhparam.pem 2048 2>/dev/null
prime=$(openssl asn1parse -in dhparam.pem | awk '/INTEGER/ {sub(/.*:/, ""); print; exit}')
printf '%s\n' "$prime" > dh_prime.txt
cat <<MSG
Made in $(pwd):
  upload to IBKR's portal: public_signature.pem public_encryption.pem dhparam.pem
  keep private:           private_signature.pem private_encryption.pem
GitHub secrets (Settings > Secrets and variables > Actions > New repository secret):
  IBKR_CONSUMER_KEY         the consumer key you set in the portal
  IBKR_ACCESS_TOKEN         the access token the portal generated
  IBKR_ACCESS_TOKEN_SECRET  the access token secret the portal generated
  IBKR_SIGNATURE_KEY        the whole of private_signature.pem
  IBKR_ENCRYPTION_KEY       the whole of private_encryption.pem
  IBKR_DH_PRIME             the contents of dh_prime.txt
  IBKR_ACCOUNT              (optional) the paper account id, DU...
MSG
