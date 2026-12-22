#!/usr/bin/env bash
# tools/vendor_squared_lua.sh SQUARED: copy squared's lua module (sq.lua: the
# Lua sandbox on a budget, and settings files) and the Lua it carries
# (third_party/lua) into third_party/squared-lua/, and record where from.
#
#   tools/vendor_squared_lua.sh ../squared/packages/package.squared-core/tree/squared
#
# sqedit's recipes run in squared's one Lua sandbox, as sqmake's build files
# do (squared's docs/plans/extensions.md, Sprint 5), so the environment and
# the budgets are said once. The copy is committed, so a checkout builds
# offline and without squared beside it; run this again when squared's lua
# module changes, then build, test and commit third_party/squared-lua/ with
# its PINNED.
set -euo pipefail
SRC=${1:?"squared's tree (the folder holding lua/)"}
[ -f "$SRC/lua/module.cppm" ] || { echo "no lua/module.cppm under $SRC" >&2; exit 1; }
[ -f "$SRC/third_party/lua/lua.h" ] || { echo "no third_party/lua/lua.h under $SRC" >&2; exit 1; }
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)
OUT=$ROOT/third_party/squared-lua
rm -rf "$OUT/src" "$OUT/lua"
mkdir -p "$OUT/src" "$OUT/lua"
find "$OUT" -maxdepth 1 -type f -name '*.cppm' -delete
cp "$SRC"/lua/*.cppm "$OUT/"
cp "$SRC"/lua/src/*.cpp "$OUT/src/"
cp "$SRC"/third_party/lua/* "$OUT/lua/"
commit=$(git -C "$SRC" rev-parse HEAD 2>/dev/null || echo unknown)
{
  echo "# squared's lua module (sq.lua) and its Lua, copied by tools/vendor_squared_lua.sh."
  echo "# Do not edit: change it in squared, then copy it again."
  echo "from: squared $commit"
  echo "copied: $(date -u +%Y-%m-%d)"
  (cd "$OUT" && find . -type f ! -name PINNED ! -name LICENSE | LC_ALL=C sort | xargs sha256sum)
} > "$OUT/PINNED"
cp "$SRC/../../../../LICENSE" "$OUT/LICENSE" 2>/dev/null || true
echo "sq.lua copied into third_party/squared-lua ($commit)"
