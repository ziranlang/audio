#!/bin/sh
set -eu
work=$(mktemp -d "${TMPDIR:?}/opus.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
cc -std=c99 -Wall -Werror tests/opus.c -o "$work/reference" $(pkg-config --cflags --libs opus)
"$work/reference" > "$work/expected"
../../ziran build tests/opus.c --target zx -o "$work/opus.zx"
../../ziran run "$work/opus.zx" > "$work/actual"
grep -qx 'opus ok' "$work/expected"
cmp "$work/expected" "$work/actual"
cut -d ' ' -f 1 "$work/actual"
