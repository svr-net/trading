#!/bin/sh
# The bridge's IBKR keys in one go, on your own computer (macOS or Linux; needs openssl and the GitHub CLI "gh",
# logged in: gh auth login). It makes the keys, waits while you register them on IBKR's page, saves them as the
# repository's secrets and starts the first check. Nothing is written to the repository; the private keys stay in
# the folder given (default ./ibkr-oauth), which you may delete afterwards.
#   sh tools/ibkr/oauth-setup.sh
set -eu
REPO=svr-net/trading
d=${1:-ibkr-oauth}
command -v openssl >/dev/null || { echo "openssl is needed"; exit 1; }
command -v gh >/dev/null || { echo "the GitHub CLI is needed: https://cli.github.com (then: gh auth login)"; exit 1; }
gh auth status >/dev/null 2>&1 || { echo "log in to GitHub first: gh auth login"; exit 1; }
mkdir -p "$d" && cd "$d"
umask 077
echo "Making the keys in $(pwd) (a minute)…"
[ -f private_signature.pem ] || openssl genrsa -out private_signature.pem 2048 2>/dev/null
[ -f private_encryption.pem ] || openssl genrsa -out private_encryption.pem 2048 2>/dev/null
openssl rsa -in private_signature.pem -pubout -out public_signature.pem 2>/dev/null
openssl rsa -in private_encryption.pem -pubout -out public_encryption.pem 2>/dev/null
[ -f dhparam.pem ] || openssl dhparam -out dhparam.pem 2048 2>/dev/null
prime=$(openssl asn1parse -in dhparam.pem | awk '/INTEGER/ {sub(/.*:/, ""); print; exit}')

cat <<MSG

Now on IBKR's page (log in with your PAPER account):
  https://ndcdyn.interactivebrokers.com/sso/Login?action=OAUTH&RL=1&ip2loc=US
  1. Consumer key: type any 9 letters A-Z, press Save Key
  2. Upload the three files from $(pwd):
       public_signature.pem, public_encryption.pem, dhparam.pem
  3. Press Generate Token, and switch on "Enable OAuth Access"
Then come back here.

MSG
printf 'The 9 letters you chose: '; read -r consumer
printf 'The access token IBKR showed: '; read -r token
printf 'The access token secret IBKR showed: '; read -r secret
consumer=$(printf '%s' "$consumer" | tr 'a-z' 'A-Z' | tr -d ' ')

echo "Saving the secrets in $REPO…"
printf '%s' "$consumer" | gh secret set IBKR_CONSUMER_KEY -R "$REPO"
printf '%s' "$token" | gh secret set IBKR_ACCESS_TOKEN -R "$REPO"
printf '%s' "$secret" | gh secret set IBKR_ACCESS_TOKEN_SECRET -R "$REPO"
gh secret set IBKR_SIGNATURE_KEY -R "$REPO" < private_signature.pem
gh secret set IBKR_ENCRYPTION_KEY -R "$REPO" < private_encryption.pem
printf '%s' "$prime" | gh secret set IBKR_DH_PRIME -R "$REPO"

echo "Starting the first check (Bridge (cloud), step check)…"
gh workflow run bridge-cloud.yml -R "$REPO" -f step=check
sleep 15
run=$(gh run list -R "$REPO" -w bridge-cloud.yml -L 1 --json databaseId -q '.[0].databaseId')
gh run watch "$run" -R "$REPO" --exit-status >/dev/null 2>&1 && echo "IBKR answered: the bridge is ready." || {
  echo "The check did not pass yet. IBKR can take up to a day (sometimes until after its weekend restart) to activate"
  echo "new keys: run it again later from GitHub (Actions, Bridge (cloud), Run workflow, step check)."
  gh run view "$run" -R "$REPO" --log-failed 2>/dev/null | tail -3 || true
}
