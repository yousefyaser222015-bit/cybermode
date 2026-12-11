#!/bin/bash
# Upload one file to the repo with the checkout token (contents API).
#   usage: cybermode-upload.sh <file> <repo-path> [repo-dir]
set -uo pipefail
FILE=${1:?file}
DEST=${2:?repo path}
REPO_DIR=${3:-}
REPO=${GITHUB_REPOSITORY:-}
TOK=""
if [ -n "$REPO_DIR" ] && [ -f "$REPO_DIR/.git/config" ]; then
  TOK=$(grep -i 'extraheader' "$REPO_DIR/.git/config" | sed -n 's/.*[Bb]asic //p' | tr -d '\r' | head -1)
  if [ -z "$REPO" ]; then
    REPO=$(sed -n 's|.*url = https://github.com/||p' "$REPO_DIR/.git/config" | head -1 | sed 's|\.git$||')
  fi
fi
if [ -z "$REPO" ] || [ -z "$TOK" ] || [ ! -f "$FILE" ]; then
  echo "[upload] skip $FILE (repo=${REPO:-none} token=$([ -n "$TOK" ] && echo present || echo missing))"
  exit 0
fi
payload=$(mktemp)
python3 -c 'import base64,json,sys; print(json.dumps({"message":"ci: cybermode artifact","content":base64.b64encode(open(sys.argv[1],"rb").read()).decode(),"branch":"main"}))' "$FILE" > "$payload"
code=$(curl -sS -o /tmp/up.json -w '%{http_code}' -X PUT \
  -H "Authorization: Basic $TOK" -H "Accept: application/vnd.github+json" \
  -H "Content-Type: application/json" --data-binary @"$payload" \
  "https://api.github.com/repos/$REPO/contents/$DEST")
echo "[upload] $DEST -> HTTP $code ($(stat -c%s "$FILE") bytes)"
rm -f "$payload"
