#!/bin/sh
# tests/run_check.sh SQEDIT: sqedit's commands, end to end.
#
# Each row of the design's commands table, on files shaped like the ones
# the sed calls it replaces read: its output as written here, and, where sed
# and grep are on this machine, the same as theirs (the design's phase 2
# gate). Neither is needed to run it: on a phone without them, the expected
# outputs alone are checked.
set -u
SQEDIT=${1:?usage: run_check.sh path/to/sqedit}
case $SQEDIT in /*) ;; *) SQEDIT=$PWD/$SQEDIT ;; esac
T=${TMPDIR:-/tmp}/sqedit-check.$$
mkdir -p "$T" || exit 2
trap 'rm -r -f -- "$T"' EXIT
cd "$T" || exit 2

failed=0
pass=0
ok() { pass=$((pass + 1)); }
bad() { failed=$((failed + 1)); printf 'FAIL %s\n' "$1" >&2; }
# same NAME EXPECTED ACTUAL
same() { if [ "$2" = "$3" ]; then ok; else bad "$1"; printf '  expected: %s\n  actual:   %s\n' "$2" "$3" >&2; fi; }
# status NAME EXPECTED COMMAND...
status() { name=$1 want=$2; shift 2; "$@" >/dev/null 2>&1; got=$?; same "$name (exit status)" "$want" "$got"; }
have() { command -v "$1" >/dev/null 2>&1; }

# --- the files ---------------------------------------------------------------
printf 'llvm: 23.1.0\nlibc++: 23.1.0+r1\nndk: r28\n' > PINNED
cat > script.sh <<'EOF'
#!/usr/bin/env bash
# script.sh: does a thing.
#
#   script.sh [--fast] FILE
#
# Options are read once.
set -euo pipefail
echo "the work"
EOF
cat > manifest.json <<'EOF'
{
  "format": "squared-cartridge",
  "version": "1.2.3",
  "consumers": { "sqterm": { "key": "abc", "links": ["a", "b"] } }
}
EOF
cat > hostid.c <<'EOF'
long get(void) {
  long id = gethostid ();
  return id;
}
EOF
cat > exec.c <<'EOF'
int run(char **argv) { return execve("/bin/sh", argv, 0); }
EOF
cat > setgid.c <<'EOF'
int drop(void) {
    if (setgid(getgid()) != 0)
        return -1;
    return 0;
}
EOF
cat > classes.cpp <<'EOF'
class Widget {};
struct Point {};
class Window : Widget {};
EOF

# --- pick: take a field --------------------------------------------------------
got=$("$SQEDIT" pick '"libc++: " {.*}' PINNED)
same "pick a field" "23.1.0+r1" "$got"
have sed && same "pick = sed -n s///p" "$(sed -n 's/^libc++: //p' PINNED)" "$got"
got=$("$SQEDIT" pick '{%d+} "." {%d+}' PINNED | head -n 1)
same "pick two captures, tab-separated" "$(printf '23\t1')" "$got"

# --- json ------------------------------------------------------------------------
same "json a top-level string" "1.2.3" "$("$SQEDIT" json version manifest.json)"
have sed && same "json = sed on the version line" \
    "$(sed -n 's/^  "version": "\([^"]*\)".*/\1/p' manifest.json)" "$("$SQEDIT" json version manifest.json)"
same "json a dotted path" "abc" "$("$SQEDIT" json consumers.sqterm.key manifest.json)"
same "json an array element" "b" "$("$SQEDIT" json consumers.sqterm.links.1 manifest.json)"
same "json an object, as JSON" '["a","b"]' "$("$SQEDIT" json consumers.sqterm.links manifest.json)"
status "json a path that is not there" 1 "$SQEDIT" json consumers.nothing manifest.json
same "json from standard input" "1.2.3" "$("$SQEDIT" json version < manifest.json)"

# --- lines -----------------------------------------------------------------------
got=$("$SQEDIT" lines 2..5 script.sh)
same "lines 2..5" "$(printf '# script.sh: does a thing.\n#\n#   script.sh [--fast] FILE\n#')" "$got"
have sed && same "lines = sed -n 2,5p" "$(sed -n '2,5p' script.sh)" "$got"
got=$("$SQEDIT" lines '2.."set -euo"' script.sh)
have sed && same "lines to a pattern = sed -n 2,/^set -euo/p" "$(sed -n '2,/^set -euo/p' script.sh)" "$got"
same "lines to a pattern ends on it" "set -euo pipefail" "$(printf '%s\n' "$got" | tail -n 1)"
same "lines 7" "set -euo pipefail" "$("$SQEDIT" lines 7 script.sh)"
same "lines ..\$ from the start" "$(cat script.sh)" "$("$SQEDIT" lines '..$' script.sh)"
same "lines 8.." 'echo "the work"' "$("$SQEDIT" lines 8.. script.sh)"
status "lines past the end" 1 "$SQEDIT" lines 40..50 script.sh

# --- sub -------------------------------------------------------------------------
cp hostid.c hostid.sed.c
"$SQEDIT" sub --in-place --expect 1 '"id = gethostid ();"' 'id = 0;' hostid.c
same "sub --in-place" "  long id = 0;" "$("$SQEDIT" lines 2 hostid.c)"
if have sed; then
    sed -i 's|id = gethostid ();|id = 0;|' hostid.sed.c
    same "sub = sed -i s|||" "$(cat hostid.sed.c)" "$(cat hostid.c)"
fi
cp hostid.c before.c
status "sub --expect: a count that is not N fails" 1 "$SQEDIT" sub --in-place --expect 1 '"gethostid"' 'x' before.c
same "sub --expect wrote nothing" "$(cat hostid.c)" "$(cat before.c)"
"$SQEDIT" sub -F --in-place --expect 1 'execve("/bin/sh", ' 'execve("/system/bin/sh", ' exec.c
same "sub -F: a literal, no escaping" 'int run(char **argv) { return execve("/system/bin/sh", argv, 0); }' "$(cat exec.c)"
same "sub to standard output" "x 2 y 2" "$(printf 'x 1 y 1\n' | "$SQEDIT" sub '"1"' '2')"
same "sub with a named capture" "1.2.3 -> v1.2.3" \
    "$(printf '1.2.3\n' | "$SQEDIT" sub '{:v: %d+ ("." %d+)* :}' '{v} -> v{v}')"
same "sub with numbered captures" "b=a" "$(printf 'a=b\n' | "$SQEDIT" sub '{%a+} "=" {%a+}' '{2}={1}')"
same "sub {0} and braces" "[x] {x}" "$(printf 'x\n' | "$SQEDIT" sub '"x"' '[{0}] {{{0}}}')"
same "sub --whole across lines" "a b" "$(printf 'a\nb' | "$SQEDIT" sub --whole '%nl' ' ')"
printf 'keep\n' > nonl.txt && printf 'no newline' >> nonl.txt
"$SQEDIT" sub --in-place '"keep"' 'kept' nonl.txt
same "sub keeps a missing last newline" "$(printf 'kept\nno newline')" "$(cat nonl.txt)"
status "sub with no match" 1 "$SQEDIT" sub '"absent"' 'x' hostid.c

# --- wrap ------------------------------------------------------------------------
cp setgid.c setgid.sed.c
"$SQEDIT" wrap --in-place --expect 1 --lines 2 '"    if (setgid(getgid()) != 0)"' '#if !defined(__ANDROID__)' '#endif' setgid.c
want=$(printf 'int drop(void) {\n#if !defined(__ANDROID__)\n    if (setgid(getgid()) != 0)\n        return -1;\n#endif\n    return 0;\n}')
same "wrap --lines 2" "$want" "$(cat setgid.c)"
if have sed; then
    sed -i '/^    if (setgid(getgid()) != 0)/{i\
#if !defined(__ANDROID__)
n;a\
#endif
}' setgid.sed.c
    same "wrap = sed -i /re/{i\\ n;a\\}" "$(cat setgid.sed.c)" "$(cat setgid.c)"
fi

# --- match -----------------------------------------------------------------------
got=$("$SQEDIT" match '"class " %w+' classes.cpp)
same "match lines" "$(printf 'class Widget {};\nclass Window : Widget {};')" "$got"
have grep && same "match = grep -E" "$(grep -E 'class [[:alnum:]]+' classes.cpp)" "$got"
same "match -o" "$(printf 'class Widget\nclass Window')" "$("$SQEDIT" match -o '"class " %w+' classes.cpp)"
same "match -c" "2" "$("$SQEDIT" match -c '"class "' classes.cpp)"
same "match -v" "struct Point {};" "$("$SQEDIT" match -v '"class "' classes.cpp)"
same "match -n" "2:struct Point {};" "$("$SQEDIT" match -n '"struct"' classes.cpp)"
status "match -q, a match" 0 "$SQEDIT" match -q '"Point"' classes.cpp
status "match -q, none" 1 "$SQEDIT" match -q '"Nothing"' classes.cpp
status "match -x, the whole line" 0 "$SQEDIT" match -qx '"struct Point {};"' classes.cpp
status "match -x, not a prefix" 1 "$SQEDIT" match -qx '"struct"' classes.cpp
status "match -xF" 0 "$SQEDIT" match -qxF 'struct Point {};' classes.cpp
same "match two files names them" "classes.cpp:struct Point {};" "$("$SQEDIT" match '"Point"' classes.cpp hostid.c)"
same "match from standard input" "b" "$(printf 'a\nb\n' | "$SQEDIT" match '"b"')"
same "match with a grammar sqedit ships" '  "version": "1.2.3",' "$("$SQEDIT" match -g json "'\"version\":' %s* string" manifest.json)"
same "pick with a shipped grammar" '"1.2.3"' "$("$SQEDIT" pick -g json "'\"version\":' %s* {string}" manifest.json)"
printf 'name = sqedit\nversion: 0.1.0\n' > config.ini
same "pick with ini.peg's named captures" "$(printf 'name\tsqedit')" "$("$SQEDIT" pick -g ini 'pair' config.ini | head -n 1)"

# --- -x, and newlines in a replacement (squared's manifest edits) ---------------------
cat > AndroidManifest.xml <<'EOF'
<manifest>
    <application
        android:hasCode="false">
    </application>
</manifest>
EOF
got=$("$SQEDIT" sub -x '{[ 	]*} "<application" {[ 	]*}' '{1}<uses-permission android:name="android.permission.INTERNET" />\n{1}<application{2}' AndroidManifest.xml)
want=$(printf '<manifest>\n    <uses-permission android:name="android.permission.INTERNET" />\n    <application\n        android:hasCode="false">\n    </application>\n</manifest>')
same "sub -x with \\n: a line put before another" "$want" "$got"
have sed && same "sub -x \\n = sed's \\n insert" \
    "$(sed 's|^\([[:space:]]*\)<application\([[:space:]]*\)$|\1<uses-permission android:name="android.permission.INTERNET" />\n\1<application\2|' AndroidManifest.xml)" "$got"
status "sub -x: not the whole line, no change" 1 "$SQEDIT" sub -x '"application"' 'x' AndroidManifest.xml
same "sub \\t and \\\\" "$(printf 'a\tb\\c')" "$(printf 'a b c\n' | "$SQEDIT" sub '" b "' '\tb\\')"
same "pick -x: the value of a key=value line" "s3cr3t" "$(printf 'port=1\nsecret=s3cr3t\n' | "$SQEDIT" pick -x '"secret=" {.*}')"
have sed && same "pick -x = sed -n s/^secret=//p" "$(printf 'port=1\nsecret=s3cr3t\n' | sed -n 's/^secret=//p')" \
    "$(printf 'port=1\nsecret=s3cr3t\n' | "$SQEDIT" pick -x '"secret=" {.*}')"
same "pick -x: not inside a line" "" "$(printf 'xsecret=1\n' | "$SQEDIT" pick -x '"secret=" {.*}')"
same "pick -x: the last field" "192.168.1.5:37000" \
    "$(printf 'name _adb-tls-connect._tcp 192.168.1.5:37000\n' | "$SQEDIT" pick -x '(%S* %s+)* {%S+} %s*')"

# --- call: replace.plan, then replace.apply, every file or none -------------------
printf 'int foo = 1;\nfoo(foo);\n' > r1.c
printf 'bar foo\n' > r2.c
same "describe: the tool" "sqedit" "$("$SQEDIT" describe | "$SQEDIT" json tool)"
same "describe: the protocol it speaks" "1" "$("$SQEDIT" describe | "$SQEDIT" json speaks.0)"
printf '{"sq":1,"command":"replace.plan","args":{"pattern":"{\\"foo\\"}","replacement":"qux","files":["r1.c","r2.c"]}}' \
    | "$SQEDIT" call > plan.json
same "replace.plan: the count" "4" "$("$SQEDIT" json result.count plan.json)"
same "replace.plan: a change's line" "2" "$("$SQEDIT" json result.files.0.changes.1.line plan.json)"
same "replace.plan: a change's old text" "foo" "$("$SQEDIT" json result.files.0.changes.1.old plan.json)"
same "replace.plan: a file's stamp" "23" "$("$SQEDIT" json result.files.0.size plan.json)"
printf '{"sq":1,"command":"replace.apply","args":%s}' "$("$SQEDIT" json result plan.json)" > apply.json
status "replace.apply: made" 0 "$SQEDIT" call < apply.json
same "replace.apply: the first file" "$(printf 'int qux = 1;\nqux(qux);')" "$(cat r1.c)"
same "replace.apply: the second file" "bar qux" "$(cat r2.c)"
out=$("$SQEDIT" call < apply.json); st=$?
same "replace.apply over a changed file: status 1" 1 "$st"
same "replace.apply over a changed file: the code" "changed" "$(printf '%s' "$out" | "$SQEDIT" json error.code)"
printf 'aaaa\n' > r3.c
printf 'bbbb\n' > r4.c
s3=$(printf '{"sq":1,"command":"replace.plan","args":{"pattern":"\\"a\\"","replacement":"x","files":["r3.c"]}}' \
    | "$SQEDIT" call | "$SQEDIT" json result.files.0.hash)
s4=$(printf '{"sq":1,"command":"replace.plan","args":{"pattern":"\\"b\\"","replacement":"x","files":["r4.c"]}}' \
    | "$SQEDIT" call | "$SQEDIT" json result.files.0.hash)
out=$(printf '{"sq":1,"command":"replace.apply","args":{"files":[{"path":"r3.c","size":5,"hash":"%s","changes":[{"begin":0,"end":1,"new":"x"}]},{"path":"r4.c","size":5,"hash":"%s","changes":[{"begin":0,"end":2,"new":"x"},{"begin":1,"end":3,"new":"y"}]}]}}' "$s3" "$s4" \
    | "$SQEDIT" call)
same "replace.apply, changes that overlap: the code" "overlapping" "$(printf '%s' "$out" | "$SQEDIT" json error.code)"
same "replace.apply, changes that overlap: nothing written" "aaaa" "$(cat r3.c)"
out=$(printf '{"sq":1,"command":"replace.apply","args":{"count":2,"files":[{"path":"r3.c","size":5,"hash":"%s","changes":[{"begin":0,"end":1,"new":"x"}]}]}}' "$s3" \
    | "$SQEDIT" call)
same "replace.apply, not the count expected: the code" "count" "$(printf '%s' "$out" | "$SQEDIT" json error.code)"
same "replace.apply, not the count expected: nothing written" "aaaa" "$(cat r3.c)"
out=$(printf '{"sq":1,"command":"replace.plan","args":{"pattern":"\\"open","replacement":"x","files":["r3.c"]}}' | "$SQEDIT" call)
same "replace.plan, a pattern error: the code" "pattern" "$(printf '%s' "$out" | "$SQEDIT" json error.code)"
out=$(printf '{"sq":1,"command":"replace.plan","args":{"pattern":"\\"a\\"","replacement":"{2}","files":["r3.c"]}}' | "$SQEDIT" call)
same "replace.plan, a capture it does not have: the code" "replacement" "$(printf '%s' "$out" | "$SQEDIT" json error.code)"
same "call, an unknown command: the code" "command" \
    "$(printf '{"sq":1,"command":"nothing"}' | "$SQEDIT" call | "$SQEDIT" json error.code)"
same "call, another version: the code" "version" \
    "$(printf '{"sq":2,"command":"replace.plan"}' | "$SQEDIT" call | "$SQEDIT" json error.code)"
status "call, a request that is not JSON" 2 sh -c "printf 'nope' | \"$SQEDIT\" call"

# --- recipes: refactors in Lua -----------------------------------------------------
mkdir -p ws/src/net ws/include/app
printf 'export module app.net;\nimport std;\nexport int connect_to(int port);\n' > ws/src/net/socket.cppm
printf 'module app.net;\nint connect_to(int port) { return port; }\n' > ws/src/net/socket_impl.cpp
printf '#include "util.h"\n#include "app/config.h"\nimport app.net;\nint main() { return connect_to(80); }\n' > ws/src/main.cpp
printf '#pragma once\ninline int clamp_it(int v) { return v; }\n' > ws/src/util.h
printf '#pragma once\n#include "../../src/util.h"\n' > ws/include/app/config.h
printf '#include "util.h"\nint f() { return connect_to(1); }\n' > ws/src/other.cpp
same "recipe --list: sqedit's own" "file
import
module" "$(cd ws && "$SQEDIT" recipe --list | "$SQEDIT" pick -x '{[a-z]+} " " .*')"
same "recipe module: the changes it plans" 'src/main.cpp:3:1: "import app.net" -> "import app.network"
src/net/socket.cppm:1:1: "export module app.net" -> "export module app.network"
src/net/socket_impl.cpp:1:1: "module app.net" -> "module app.network"' "$(cd ws && "$SQEDIT" recipe module app.net app.network)"
same "recipe module: nothing written without --in-place" "export module app.net;" "$("$SQEDIT" lines 1 ws/src/net/socket.cppm)"
status "recipe module --in-place" 0 sh -c "cd ws && \"$SQEDIT\" recipe module app.net app.network --in-place"
same "recipe module --in-place: made" "export module app.network;|module app.network;|import app.network;" \
    "$("$SQEDIT" lines 1 ws/src/net/socket.cppm)|$("$SQEDIT" lines 1 ws/src/net/socket_impl.cpp)|$("$SQEDIT" lines 3 ws/src/main.cpp)"
status "recipe module, a module no file has" 1 sh -c "cd ws && \"$SQEDIT\" recipe module app.none x"
status "recipe file --in-place" 0 sh -c "cd ws && \"$SQEDIT\" recipe file src/util.h src/base/util.h --in-place"
same "recipe file: moved, and every include of it" '#include "base/util.h"|#include "base/util.h"|#include "../../src/base/util.h"|moved' \
    "$("$SQEDIT" lines 1 ws/src/main.cpp)|$("$SQEDIT" lines 1 ws/src/other.cpp)|$("$SQEDIT" lines 2 ws/include/app/config.h)|$([ -f ws/src/base/util.h ] && [ ! -e ws/src/util.h ] && echo moved)"
(cd ws && "$SQEDIT" recipe file include/app/config.h include/config.h --in-place >/dev/null)
same "recipe file: an include folder's, and the moved file's own includes" '#include "config.h"|#include "../src/base/util.h"' \
    "$("$SQEDIT" lines 2 ws/src/main.cpp)|$("$SQEDIT" lines 2 ws/include/config.h)"
status "recipe file onto a file that is there" 1 sh -c "cd ws && \"$SQEDIT\" recipe file src/other.cpp src/main.cpp"
same "recipe import: only where the name is used and not imported" 'src/other.cpp:2:1: "" -> "import app.network;\n"' \
    "$(cd ws && "$SQEDIT" recipe import connect_to app.network)"
{
    printf 'recipe{name = "half", summary = "fails halfway", args = {}, run = function()\n'
    printf '  sub{pattern = "%sint%s", with = "long", files = "**/*.cpp"}\n' "'" "'"
    printf '  error("stopped", 0)\nend}\n'
    printf 'recipe{name = "io", summary = "no io", args = {}, run = function() io.open("x") end}\n'
    printf 'recipe{name = "outside", summary = "no ..", args = {}, run = function() read("../x") end}\n'
    printf 'recipe{name = "module", summary = "the workspace%ss own", args = {"what"}, run = function(what)\n' "'"
    printf '  insert("src/main.cpp", 1, "// " .. what)\nend}\n'
    printf 'recipe{name = "spin", summary = "never ends", args = {}, run = function() while true do end end}\n'
    printf 'recipe{name = "dodge", summary = "catches the stop", args = {}, run = function()\n'
    printf '  while true do pcall(function() while true do end end) end\nend}\n'
    printf 'recipe{name = "hoard", summary = "grows forever", args = {}, run = function()\n'
    printf '  local t = {}\n  while true do t[#t + 1] = string.rep("x", 1000000) .. #t end\nend}\n'
} > ws/refactors.lua
before=$(cat ws/src/main.cpp ws/src/other.cpp)
err=$(cd ws && "$SQEDIT" recipe half --in-place 2>&1); st=$?
same "a recipe that fails: why, status 1" "sqedit: recipe half: stopped|1" "$err|$st"
same "a recipe that fails writes nothing" "$before" "$(cat ws/src/main.cpp ws/src/other.cpp)"
status "a recipe has no io" 1 sh -c "cd ws && \"$SQEDIT\" recipe io"
status "a recipe reads nothing outside the workspace" 1 sh -c "cd ws && \"$SQEDIT\" recipe outside"
same "the workspace's recipe of a name wins" 'src/main.cpp:1:1: "" -> "// x\n"' "$(cd ws && "$SQEDIT" recipe module x)"
status "a recipe given the wrong arguments" 2 sh -c "cd ws && \"$SQEDIT\" recipe module"
status "no recipe of that name" 2 sh -c "cd ws && \"$SQEDIT\" recipe nothing"
err=$(cd ws && "$SQEDIT" recipe spin 2>&1); st=$?
same "a recipe that never ends: stopped, status 1" "sqedit: recipe spin: ./refactors.lua:10: ran past 100 million steps|1" "$err|$st"
status "a recipe that catches the stop is stopped again" 1 sh -c "cd ws && \"$SQEDIT\" recipe dodge"
err=$(cd ws && "$SQEDIT" recipe hoard 2>&1); st=$?
same "a recipe that grows forever: out of its memory, status 1" "sqedit: recipe hoard: not enough memory|1" "$err|$st"
rm ws/refactors.lua
out=$(printf '{"sq":1,"command":"recipe.plan","args":{"root":"ws","name":"import","args":["connect_to","app.network"]}}' | "$SQEDIT" call)
same "call recipe.plan: the file, under root" "ws/src/other.cpp|1" \
    "$(printf '%s' "$out" | "$SQEDIT" json result.files.0.path)|$(printf '%s' "$out" | "$SQEDIT" json result.count)"
out=$(printf '{"sq":1,"command":"recipe.plan","args":{"root":"ws","name":"file","args":["src/other.cpp","lib/other.cpp"]}}' | "$SQEDIT" call)
same "call recipe.plan: a move" "ws/src/other.cpp ws/lib/other.cpp" \
    "$(printf '%s' "$out" | "$SQEDIT" json result.moves.0.from) $(printf '%s' "$out" | "$SQEDIT" json result.moves.0.to)"
plan=$(printf '%s' "$out" | "$SQEDIT" json result)
same "call replace.apply with moves" "ws/lib/other.cpp|moved" \
    "$(printf '{"sq":1,"command":"replace.apply","args":%s}' "$plan" | "$SQEDIT" call | "$SQEDIT" json result.moves.0.to)|$([ -f ws/lib/other.cpp ] && [ ! -e ws/src/other.cpp ] && echo moved)"
same "call recipe.list: by name" "file" \
    "$(printf '{"sq":1,"command":"recipe.list","args":{"root":"ws"}}' | "$SQEDIT" call | "$SQEDIT" json result.recipes.0.name)"
same "call recipe.plan, no recipe: the code" "no_recipe" \
    "$(printf '{"sq":1,"command":"recipe.plan","args":{"root":"ws","name":"none"}}' | "$SQEDIT" call | "$SQEDIT" json error.code)"

# --- scope: code, comments and strings (grammars/cpp.peg) --------------------------
mkdir -p ws2
cat > ws2/a.cpp <<'CPP'
#include "old/x.h"
import "old/x.h";
// old here in a comment, don't
/* old
   in a block */
auto s = "old in a string";
auto r = R"lua( old ")old" )lua";
auto n = 1'000'000; auto c = 'o'; old(n);
auto u = u8"old"; case'x': old;
CPP
cat > ws2/refactors.lua <<'LUA'
recipe{name = "at", summary = "where old is", args = {"scope"}, run = function(scope)
  local at = {}
  for _, m in ipairs(match("'old'", {"a.cpp"}, {scope = scope})) do at[#at + 1] = m.line .. ":" .. m.column end
  error(table.concat(at, " "), 0)
end}
recipe{name = "count", summary = "how many sub changes", args = {"scope"}, run = function(scope)
  error(sub{pattern = "'old'", with = "new", files = "a.cpp", scope = scope}, 0)
end}
LUA
same "scope all: every old" "sqedit: recipe at: 1:11 2:9 3:4 4:4 6:11 7:17 7:23 8:35 9:13 9:28" "$(cd ws2 && "$SQEDIT" recipe at all 2>&1)"
same "scope code and comments: not in a string, a raw string or a u8 string" "sqedit: recipe at: 1:11 2:9 3:4 4:4 8:35 9:28" \
    "$(cd ws2 && "$SQEDIT" recipe at 'code and comments' 2>&1)"
same "scope code: an include's path is code; 1'000'000 and case'x' are not strings" "sqedit: recipe at: 1:11 2:9 8:35 9:28" \
    "$(cd ws2 && "$SQEDIT" recipe at code 2>&1)"
same "sub, scope code: how many" "sqedit: recipe count: 4" "$(cd ws2 && "$SQEDIT" recipe count code 2>&1)"
same "a scope that is not one" "sqedit: recipe at: ./refactors.lua:3: scope: \"code\", \"code and comments\" or \"all\"" \
    "$(cd ws2 && "$SQEDIT" recipe at everything 2>&1)"
same "match -g cpp: a raw string, to its own delimiter" 'R"lua( old ")old" )lua"	lua' "$("$SQEDIT" pick -g cpp '{raw}' ws2/a.cpp)"
mkdir -p ws3
printf 'export module app.old;\n// Use it as `import app.old;` in a source.\nconst char* how = "import app.old;";\n' > ws3/m.cppm
printf '// connect_to, in a comment\nconst char* s = "connect_to";\n' > ws3/note.cpp
same "recipe module: code and its doc comment, never a string" 'm.cppm:1:1: "export module app.old" -> "export module app.new"
m.cppm:2:15: "import app.old" -> "import app.new"' "$(cd ws3 && "$SQEDIT" recipe module app.old app.new)"
same "recipe import: a name only in a comment or a string is not a use" "sqedit: the recipe changes nothing" \
    "$(cd ws3 && "$SQEDIT" recipe import connect_to app.net 2>&1)"

# --- grammars of one's own: the workspace's grammars/, then the person's ---------
mkdir -p ws4/grammars cfg/sqide/grammars
cp ws2/a.cpp ws2/refactors.lua ws4/
cat >> ws4/refactors.lua <<'LUA'
recipe{name = "use", summary = "a grammar by name", args = {"name", "pattern"}, run = function(name, pattern)
  local got = {}
  for _, m in ipairs(match(pattern, {"a.cpp"}, {grammars = {name}})) do got[#got + 1] = m.text end
  error(table.concat(got, "|"), 0)
end}
LUA
printf 'piece <- {:comment: %s [^%%nl]* :}\n' "'#'" > ws4/grammars/cpp.peg
printf 'kw <- %s\n' "'case'" > cfg/sqide/grammars/mine.peg
printf 'x <- (\n' > ws4/grammars/bad.peg
same "a workspace's cpp.peg is what scope reads" "sqedit: recipe at: 2:9 3:4 4:4 6:11 7:17 7:23 8:35 9:13 9:28" \
    "$(cd ws4 && "$SQEDIT" recipe at code 2>&1)"
same "the person's grammar, by its name" "sqedit: recipe use: case" \
    "$(cd ws4 && XDG_CONFIG_HOME="$PWD/../cfg" "$SQEDIT" recipe use mine kw 2>&1)"
same "a grammar no one has" "sqedit: recipe use: ./refactors.lua:11: grammars: no grammar 'mine' (sqedit ships c, cpp, ini and json; yours go in grammars/mine.peg)" \
    "$(cd ws4 && XDG_CONFIG_HOME="$PWD/../nothing" "$SQEDIT" recipe use mine kw 2>&1)"
same "a mistake in a grammar: its file, line and column" "sqedit: recipe use: ./refactors.lua:11: grammars/bad.peg:2:1: expected ')'" \
    "$(cd ws4 && "$SQEDIT" recipe use bad "'x'" 2>&1)"
same "a grammar's name is a name, not a path" "sqedit: recipe use: ./refactors.lua:11: grammars: '../x' is not a grammar's name (letters, digits, _ and -)" \
    "$(cd ws4 && "$SQEDIT" recipe use ../x "'x'" 2>&1)"
printf 'nothing <- %s\n' "'x'" > ws4/grammars/cpp.peg
same "a cpp.peg with no piece rule" "sqedit: recipe at: ./refactors.lua:3: grammars/cpp.peg: scope reads C++ with a rule named piece, and this grammar has none" \
    "$(cd ws4 && "$SQEDIT" recipe at code 2>&1)"

# --- errors ------------------------------------------------------------------------
err=$("$SQEDIT" match '"unclosed' classes.cpp 2>&1); st=$?
same "a pattern error: status 2" 2 "$st"
same "a pattern error: where" "sqedit: pattern:1:1: expected a closing quote" "$err"
err=$(printf 'k=1\n' | "$SQEDIT" sub '{%a} "="' 'x{3}' 2>&1); st=$?
same "a replacement error: status 2" 2 "$st"
same "a replacement error: where" "sqedit: replacement:1:2: the replacement asks for a capture by a number the pattern does not have" "$err"
status "no command" 2 "$SQEDIT" nothing
status "an option that is not one" 2 "$SQEDIT" match --nothing '"x"' classes.cpp
status "a file that is not there" 2 "$SQEDIT" match '"x"' absent.txt
status "--in-place needs a file" 2 "$SQEDIT" sub --in-place '"a"' 'b'
printf 'ok \377\n' > bad.txt
status "--strict refuses a file that is not UTF-8" 2 "$SQEDIT" match --strict '"ok"' bad.txt
status "without --strict it is read" 0 "$SQEDIT" match '"ok"' bad.txt
status "exponential backtracking stops" 2 sh -c "printf '%040d\n' 0 | \"$SQEDIT\" match 's <- \"0\" s \"1\" / \"0\" s \"2\" / \"0\"'"

if [ "$failed" -ne 0 ]; then
    printf '%d of %d checks failed\n' "$failed" "$((failed + pass))" >&2
    exit 1
fi
printf 'ok   commands (%d checks%s)\n' "$pass" "$(have sed || printf ', without sed')"
