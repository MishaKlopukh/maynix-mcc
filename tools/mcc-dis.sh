#!/bin/sh
set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
MCC_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

if [ $# -eq 0 ]; then
    set -- "$MCC_DIR/tests/opt_sample.c"
fi

if [ ! -x "$MCC_DIR/build/mcc" ] || [ ! -x "$MCC_DIR/build/dis_mo" ]; then
    make -C "$MCC_DIR" all build/dis_mo >/dev/null
fi

OUT="$MCC_DIR/build/dis_tmp.mo"
trap 'rm -f "$OUT"' EXIT

"$MCC_DIR/build/mcc" -c -I"$MCC_DIR/../include/libc" -I"$MCC_DIR/../include/maynix" -o "$OUT" "$@"
"$MCC_DIR/build/dis_mo" "$OUT" > disasm.txt
