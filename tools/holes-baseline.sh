#!/usr/bin/env bash
# One line per case of each test-set directory: every hole's lost@lostAt and how it was decided, the
# low-confidence flag, and (with an .orig.jpg beside it) the verify verdict. Written to BASELINE_DIR/<set>.txt,
# or with --diff compared against what is there.
# usage: tools/holes-baseline.sh [--diff] BASELINE_DIR SET_DIR...
set -u
diff_mode=0
if [ "${1:-}" = --diff ]; then diff_mode=1; shift; fi
base=$1; shift
cli="$(dirname "$0")/../build/bin/mcu-studio-cli"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$base"
status=0
for dir in "$@"; do
    set_name=$(basename "$dir")
    out="$tmp/$set_name.txt"
    for f in "$dir"/[0-9]*; do
        case $f in *.json | *.orig.jpg | */out) continue ;; esac
        [ -f "$f" ] || continue
        n=$(basename "$f")
        orig="${f%.*}.orig.jpg"
        verify=()
        [ -f "$orig" ] && verify=(--verify "$orig")
        QT_QPA_PLATFORM=offscreen timeout 300 "$cli" holes "$f" --no-fill --json "${verify[@]}" -o "$tmp/x.jpg" \
            >"$tmp/j" 2>"$tmp/e"
        line=$(python3 -I - "$tmp/j" <<'EOF'
import json, sys
text = open(sys.argv[1]).read()
try:  # with --verify, its line follows the JSON
    o = json.loads(text.split('\nverify:')[0])
except Exception:
    print('NO-JSON'); sys.exit()
hs = ' '.join(f"{h['lost']}@{h['lostAt']}{h['how'][0]}" for h in o.get('holes', []))
print('ok' if o['ok'] else 'ERR', 'LOW' if o.get('lowConfidence') else '-', hs, o['error'][:60])
EOF
)
        verdict=$(grep -o 'EXACT\|JUNK LEAD\|MISPLACED' "$tmp/e" "$tmp/j" 2>/dev/null | head -1 | cut -d: -f2)
        echo "${n%%-*} $line ${verdict:-}" >>"$out"
    done
    if [ $diff_mode = 1 ]; then
        if ! diff -u "$base/$set_name.txt" "$out" >"$tmp/d"; then
            echo "== $set_name changed:"; grep '^[-+][0-9]' "$tmp/d"; status=1
        else
            echo "== $set_name unchanged"
        fi
    else
        cp "$out" "$base/$set_name.txt"
        echo "== $set_name: $(wc -l <"$out") cases"
    fi
done
exit $status
