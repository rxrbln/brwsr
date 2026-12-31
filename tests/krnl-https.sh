#!/bin/sh
# Live smoke test for a JS-enabled krnl build. Error pages also exit with status 0.
set -eu
browser=${1:-/tmp/brwsr-tls}
check_page() {
    result=$("$browser" --headless --size 320x200 --eval 'document.title + " " + document.body.innerText.slice(0,160)' "https://$1/")
    case "$result" in
        *"$2"*) echo "PASS $1" ;;
        *) echo "FAIL $1 $result" >&2; return 1 ;;
    esac
}
check_page example.com 'Example Domain'
check_page sha256.badssl.com 'sha256.badssl.com '
check_page expired.badssl.com 'TLS certificate expired'
check_page wrong.host.badssl.com 'TLS certificate hostname mismatch'
check_page self-signed.badssl.com 'no matching root CA'
