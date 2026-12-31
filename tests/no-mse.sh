#!/bin/sh
# Run with a JS-enabled host browser.
set -eu
browser=${1:-build/brwsr}
unset BRWSR_NO_MSE
probe='[typeof MediaSource, typeof SourceBuffer, typeof MediaStream, typeof MediaSource, typeof SourceBuffer].join(",")'
test "$("$browser" --headless --eval "$probe" about:blank)" = function,function,function,function,function
test "$("$browser" --headless --no-mse --eval "$probe" about:blank)" = undefined,undefined,function,undefined,undefined
