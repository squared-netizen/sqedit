#!/usr/bin/env bash
# tools/vendor_squared_text.sh SQUARED: copy squared's text module (sq.text:
# UTF-8, places and patterns) and the error shape it uses (sq.errors) into
# third_party/squared-text/, and record where from.
#
#   tools/vendor_squared_text.sh ../squared/packages/package.squared-core/tree/squared
#
# sqedit's patterns are squared's: the engine lives in sq.text, so that
# sqedit, sqIDE's Code screen and refactor recipes read a pattern the same
# way. The copy is committed, so a checkout builds offline and without
# squared beside it; run this again when squared's text or errors module
# changes, then build, test and commit third_party/squared-text/ with its
# PINNED.
set -euo pipefail
SRC=${1:?"squared's tree (the folder holding text/ and errors/)"}
for m in text errors; do
    [ -f "$SRC/$m/module.cppm" ] || { echo "no $m/module.cppm under $SRC" >&2; exit 1; }
done
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)
OUT=$ROOT/third_party/squared-text
for m in text errors; do
    mkdir -p "$OUT/$m/src"
    find "$OUT/$m" -type f \( -name '*.cppm' -o -name '*.cpp' \) -delete
    cp "$SRC/$m"/*.cppm "$OUT/$m/"
    for f in "$SRC/$m"/src/*.cppm "$SRC/$m"/src/*.cpp; do
        [ -e "$f" ] && cp "$f" "$OUT/$m/src/"
    done
done
commit=$(git -C "$SRC" rev-parse HEAD 2>/dev/null || echo unknown)
{
  echo "# squared's text and errors modules (sq.text, sq.errors), copied by tools/vendor_squared_text.sh."
  echo "# Do not edit: change them in squared, then copy them again."
  echo "from: squared $commit"
  echo "copied: $(date -u +%Y-%m-%d)"
  (cd "$OUT" && find . -type f \( -name '*.cppm' -o -name '*.cpp' \) | LC_ALL=C sort | xargs sha256sum)
} > "$OUT/PINNED"
cp "$SRC/../../../../LICENSE" "$OUT/LICENSE" 2>/dev/null || true
echo "sq.text and sq.errors copied into third_party/squared-text ($commit)"
