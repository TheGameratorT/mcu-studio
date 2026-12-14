#!/bin/sh
# Repairs every synthetic known-hole case in DIR (NNN-x.jpg + .holes.json + .orig.jpg, from the rescue project's
# jpeg-synth-holes.py) and prints one line per case: per hole how it was placed, then the check against the original.
# usage: tools/holes-synth-check.sh DIR [extra holes args, e.g. --no-fill]
set -u
DIR=$1; shift
CLI=${CLI:-$(dirname "$0")/../build/bin/mcu-studio-cli}
export QT_QPA_PLATFORM=offscreen
mkdir -p "$DIR/out"
for f in "$DIR"/[0-9]*.jpg; do
    case $f in *.orig.jpg) continue;; esac
    b=${f%.jpg}; n=$(basename "$b")
    r=$(timeout 120 "$CLI" holes "$f" --verify "$b.orig.jpg" -o "$DIR/out/$n.jpg" "$@" 2>&1)
    printf '%-14s| %s| %s\n' "$n" \
        "$(echo "$r" | grep -o '[0-9]* MCUs lost at [0-9]* ([^)]*)\|DC offset [-0-9 ]*\|error: .*' \
            | sed 's/ MCUs lost at [0-9]*/ lost/' | tr '\n' ' ')" \
        "$(echo "$r" | grep -o '[0-9]* AC mismatches ([A-Z ]*)\|DC offset error [-0-9 ]*\|fill error [0-9.]*' | tr '\n' ' ')"
done
