#!/bin/sh
# Rebuilds the encoder library on Linux (.so) or macOS (.dylib).
cd "$(dirname "$0")" || exit 1
case "$(uname)" in Darwin) ext=dylib ;; *) ext=so ;; esac
${CC:-cc} -O3 -std=gnu11 -Wall -Wextra -ffp-contract=off -fno-math-errno -fno-trapping-math -fvisibility=hidden \
    -shared -fPIC -o "../pc/reelds_codec.$ext" codec.c -lm
