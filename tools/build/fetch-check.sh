#!/bin/sh
# Probe the download URLs recorded in configs/dependencies.lock.json and name
# the ones that no longer answer.
#
# fetch.sh is the stage that moves bytes; this script only asks each locked URL
# whether it still serves, using a locked fallback when needed, so a failure
# surfaces before a build stops for missing cache bytes. Both scripts use the
# reliefos-deps --fetch-list contract to cover the same packages. No files are
# saved: probes are HEAD requests, confirmed by a one-byte ranged
# GET only when a mirror refuses HEAD.
set -eu

. "$(CDPATH= cd -- "$(dirname "$0")/../../scripts" && pwd)/logging.sh"

die() {
    printf 'fetch-check: %s\n' "$*" >&2
    exit 1
}

deps=""
lock=""
selected=""

while [ "$#" -gt 0 ]; do
    case "$1" in
        --deps) deps=$2; shift 2 ;;
        --lock) lock=$2; shift 2 ;;
        --only) selected=$2; shift 2 ;;
        --help|-h)
            printf '%s\n' \
                'usage: fetch-check.sh --deps PATH --lock PATH [--only id[,id]]' \
                '' \
                'Probe the locked download sources and fail if neither the primary' \
                'nor a configured fallback answers. Nothing is downloaded.' >&2
            exit 2 ;;
        *) printf 'fetch-check: unknown argument: %s\n' "$1" >&2; exit 2 ;;
    esac
done

for required in deps lock; do
    eval "value=\${$required}"
    [ -n "$value" ] || { printf 'fetch-check: --%s is required\n' "$required" >&2; exit 2; }
done
[ -x "$deps" ] || die "$deps is not executable; run make tools first"
command -v curl >/dev/null 2>&1 || die "curl is required to probe the locked URLs"

wanted=$("$deps" --lock "$lock" --fetch-list)
[ -n "$wanted" ] || die "the lock file lists nothing to download"

# Probe one locked URL and set probe_result.  HEAD is the cheap primary; a
# mirror that refuses HEAD (405/403) can still serve the file, so anything
# outside 2xx/3xx is confirmed with a one-byte ranged GET before the URL is
# called broken.  probe_code 000 means curl failed below HTTP; the result then
# carries curl's exit code (6 name resolution, 7 connection, 28 timeout,
# 35 TLS, 60 certificate) instead of a status.
probe() {
    probe_url=$1
    probe_code=000
    probe_status=0
    probe_code=$(curl --silent --location --proto '=https' --proto-redir '=https' --tlsv1.2 --head \
        --output /dev/null --write-out '%{http_code}' \
        --connect-timeout 10 --max-time 20 --retry 1 --retry-delay 1 \
        "$probe_url") || probe_status=$?
    [ "$probe_status" -eq 0 ] && [ -n "$probe_code" ] || probe_code=000
    case "$probe_code" in
        [23]??) probe_result="HTTP $probe_code"; return 0 ;;
    esac
    probe_attempt=1
    while :; do
        probe_status=0
        probe_code=$(curl --silent --location --proto '=https' --proto-redir '=https' --tlsv1.2 \
            --range 0-0 --output /dev/null --write-out '%{http_code}' \
            --connect-timeout 10 --max-time 20 --retry 1 --retry-delay 1 \
            "$probe_url") || probe_status=$?
        [ "$probe_status" -eq 0 ] && [ -n "$probe_code" ] || probe_code=000
        case "$probe_code" in
            [23]??) probe_result="HTTP $probe_code"; return 0 ;;
            000)
                # A transport-level failure gets one delayed second look:
                # handshake bursts are not a dead mirror, and a check that
                # cries wolf on them stops being read.
                if [ "$probe_attempt" -lt 2 ]; then
                    probe_attempt=2
                    sleep 2
                    continue
                fi
                probe_result="curl exit $probe_status"
                return 1 ;;
            *) probe_result="HTTP $probe_code"; return 1 ;;
        esac
    done
}

TAB=$(printf '\t')
checked=0
failed=""
while IFS=$TAB read -r id _digest url _name fallback_url; do
    [ -n "$id" ] || continue
    if [ -n "$selected" ]; then
        case ",$selected," in
            *",$id,"*) ;;
            *) continue ;;
        esac
    fi
    checked=$((checked + 1))
    if probe "$url"; then
        reliefos_log OK "$id ($probe_result)"
        continue
    fi
    if [ -n "$fallback_url" ]; then
        reliefos_log RETRY "$id ($probe_result) $url; trying $fallback_url"
        url=$fallback_url
        if probe "$url"; then
            reliefos_log OK "$id (fallback, $probe_result)"
            continue
        fi
    fi
    reliefos_log FAIL "$id ($probe_result) $url"
    failed="$failed $id"
done <<EOF
$wanted
EOF

[ "$checked" -gt 0 ] || die "nothing selected to check"
if [ -n "$failed" ]; then
    printf 'fetch-check: these locked URLs do not answer:%s\n' "$failed" >&2
    printf '       fix the mirror or the lock entry, then run make fetch-check again\n' >&2
    exit 1
fi
reliefos_log OK "all $checked locked URLs answer"
