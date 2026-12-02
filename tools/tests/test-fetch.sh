#!/bin/sh
# Exercise the real fetch scripts and lock reader without network access.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd -P)
deps=${1:?missing dependency lock reader}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT HUP INT TERM
primary=https://primary.invalid/font.hex.gz
fallback=https://fallback.invalid/font.hex.gz
export TEST_PRIMARY="$primary" TEST_FALLBACK="$fallback" TEST_CURL_LOG="$work/curl.log"
export PATH="$work:$PATH"

cat >"$work/curl" <<'CURL'
#!/bin/sh
set -eu
probe=no
while [ "$#" -gt 1 ]; do
    case $1 in
        --output) output=$2; shift ;;
        --head|--range) probe=yes ;;
    esac
    shift
done
url=$1
printf '%s\n' "$url" >>"$TEST_CURL_LOG"
case "$url" in
    "$TEST_PRIMARY"|"$TEST_FALLBACK") ;;
    *) exit 99 ;;
esac
if [ "$url" = "$TEST_PRIMARY" ] && [ "${TEST_PRIMARY_AVAILABLE:-no}" != yes ]; then
    if [ "$probe" = yes ]; then
        printf '503'
    else
        printf 'partial primary download' >"$output"
        exit 28
    fi
elif [ "$probe" = yes ]; then
    printf '200'
elif [ "${TEST_BAD_DIGEST:-no}" = yes ]; then
    printf 'unverified input' >"$output"
else
    printf 'verified input' >"$output"
fi
CURL
chmod +x "$work/curl"

lock=$work/lock.json
digest=$(printf 'verified input' | sha256sum | cut -d' ' -f1)
cat >"$lock" <<LOCK
{"schema_version":1,"dependencies":[{"id":"font","kind":"binary","version":"1",
"url":"$primary","fallback_url":"$fallback","sha256":"$digest","directory":"font.hex.gz",
"license":"LICENSE"}]}
LOCK
run_fetch() {
    "$src/tools/build/fetch.sh" --deps "$deps" --lock "$lock" --only font "$@"
}

run_fetch --cache "$work/cache"
[ "$(cat "$work/cache/font.hex.gz")" = 'verified input' ]
printf '%s\n' "$primary" "$fallback" >"$work/expected"
cmp "$work/expected" "$TEST_CURL_LOG"
run_fetch --cache "$work/cache" --verify-only
cmp "$work/expected" "$TEST_CURL_LOG"

: >"$TEST_CURL_LOG"
TEST_PRIMARY_AVAILABLE=yes run_fetch --cache "$work/primary"
[ "$(cat "$TEST_CURL_LOG")" = "$primary" ]

if TEST_BAD_DIGEST=yes run_fetch --cache "$work/rejected" >"$work/error" 2>&1; then
    echo 'accepted an input with a mismatched digest' >&2
    exit 1
fi
grep -Fq 'the lock file pins' "$work/error"
[ -z "$(ls -A "$work/rejected")" ]

: >"$TEST_CURL_LOG"
if TEST_PRIMARY_AVAILABLE=yes TEST_BAD_DIGEST=yes run_fetch --cache "$work/bad-primary" >"$work/error" 2>&1; then
    echo 'accepted an input with a mismatched primary digest' >&2
    exit 1
fi
grep -Fq 'the lock file pins' "$work/error"
[ "$(cat "$TEST_CURL_LOG")" = "$primary" ]
[ -z "$(ls -A "$work/bad-primary")" ]

: >"$TEST_CURL_LOG"
"$src/tools/build/fetch-check.sh" --deps "$deps" --lock "$lock" --only font
printf '%s\n' "$primary" "$primary" "$fallback" >"$work/expected"
cmp "$work/expected" "$TEST_CURL_LOG"

sed 's|https://fallback.invalid/font.hex.gz|https://fallback.invalid/wrong.hex.gz|' "$lock" >"$work/bad.json"
if "$deps" --lock "$work/bad.json" --fetch-list >"$work/bad.out" 2>"$work/error"; then
    echo 'accepted a fallback with a different filename' >&2
    exit 1
fi
grep -Fq 'fallback_url' "$work/error"
printf 'Locked dependency fallback checks passed\n'
