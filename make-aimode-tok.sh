#!/bin/bash
# make-aimode-tok.sh — encrypt AI Mode cookie jars into a .tok file
# that `ctok import` can restore on any machine.
#
# Usage:
#   ./make-aimode-tok.sh jar1.jar [jar2.jar ...]
#
# What it does:
#   - reads each Netscape cookie jar (e.g. ~/.claude-pool/jars/aimode-*-aim.jar)
#   - builds one .tok containing an "aimode" account per jar
#   - encrypts it (CTK1: PBKDF2 -> AES-256-CBC + HMAC) with your POOL password
#
# IMPORTANT: the password MUST be the same passphrase as the target pool,
# because `ctok import` uses it to unlock the existing pool.tok too.
# If the passwords differ, import treats the old pool as corrupt and starts fresh.
#
# Restore on the target machine:
#   ctok import ~/Desktop/aimode-accounts.tok     # enter the same password
#
# Edit the settings below if needed.

set -euo pipefail

TOKMAKE="$(cd "$(dirname "$0")" && pwd)/tokmake"
OUT="$HOME/Desktop/aimode-accounts.tok"
JARS_DIR="$HOME/.claude-pool/jars"

if [ ! -x "$TOKMAKE" ]; then
    echo "tokmake not built yet — compiling..."
    (cd "$(dirname "$0")" && clang -O2 -std=gnu11 -D_DARWIN_C_SOURCE -I. \
        -o tokmake tokmake.c json.c tok.c)
fi

if [ $# -eq 0 ]; then
    echo "No jars given — using all aimode jars in $JARS_DIR"
    set -- "$JARS_DIR"/aimode-*.jar
fi

# one temp payload per jar, then merge via a second pass is overkill —
# tokmake aimode writes a single-account .tok; for multiple jars we seal
# each and rely on `ctok import` merging? NO — import replaces nothing,
# it merges accounts, but each .tok is separate. So: build one combined
# payload with jq instead.

TMPD=$(mktemp -d)
trap 'rm -rf "$TMPD"' EXIT

PAYLOAD="$TMPD/payload.json"
echo '{"v":1,"accounts":[],"sessions":{}}' > "$PAYLOAD"

for jar in "$@"; do
    [ -f "$jar" ] || { echo "skip (missing): $jar"; continue; }
    base=$(basename "$jar" .jar); id=${base%-aim}
    # dump this jar's cookies as a JSON array via tokmake? tokmake seals,
    # so we parse the jar here with awk -> JSON lines, then merge with jq.
    awk -F'\t' '
        /^#HttpOnly_/ { $0 = substr($0, 11) }
        /^#/ { next }
        NF>=7 {
            d=$1; if (d !~ /^\./) d="." d
            name=$6; val=$7
            gsub(/\r/,"",val)
            # crude JSON escape for the common cases
            gsub(/\\/,"\\\\",name); gsub(/"/,"\\\"",name)
            gsub(/\\/,"\\\\",val);  gsub(/"/,"\\\"",val)
            sec=($4=="TRUE")?"true":"false"
            printf "{\"name\":\"%s\",\"value\":\"%s\",\"domain\":\"%s\",\"path\":\"%s\",\"secure\":%s}\n", name, val, d, $3, sec
        }' "$jar" > "$TMPD/ck.jsonl"

    nck=$(wc -l < "$TMPD/ck.jsonl" | tr -d ' ')
    [ "$nck" -gt 0 ] || { echo "skip (no cookies): $jar"; continue; }

    cookies_json=$(jq -s '.' "$TMPD/ck.jsonl")
    jq --arg id "$id" --arg ck "$cookies_json" --arg email "${EMAIL:-aimode@local}" \
       '.accounts += [{id:$id,type:"aimode",email:$email,name:"aimode"}]
        | .sessions[$id] = {cookies: ($ck|fromjson)}' \
       "$PAYLOAD" > "$PAYLOAD.new" && mv "$PAYLOAD.new" "$PAYLOAD"
    echo "added $id ($nck cookies)"
done

accts=$(jq '.accounts|length' "$PAYLOAD")
[ "$accts" -gt 0 ] || { echo "nothing to export"; exit 1; }

read -rsp "Pool password: " PASS; echo
read -rsp "Confirm: " PASS2; echo
[ "$PASS" = "$PASS2" ] || { echo "mismatch"; exit 1; }
[ -n "$PASS" ] || { echo "empty password"; exit 1; }

"$TOKMAKE" seal "$PASS" "$OUT" < "$PAYLOAD"
echo "Wrote $OUT ($accts aimode account(s))"
echo "Restore with:  ctok import \"$OUT\""
