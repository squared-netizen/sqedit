# sqedit

A text tool built on parsing expression grammars, in the spirit of LPeg, to
replace sed and grep in scripts: readable patterns, literals with no
escaping, and a count that is checked rather than hoped for. Part of the
[squared SDK](https://squared-netizen.github.io/squared-netizen/).

| Job | sed or grep | sqedit |
| --- | --- | --- |
| Take a field | `sed -n 's/^libc++: //p' PINNED` | `sqedit pick '"libc++: " {.*}' PINNED` |
| A field from JSON | `sed -n 's/^  "version": "\([^"]*\)".*/\1/p'` | `sqedit json version manifest.json` |
| Print lines | `sed -n '2,29p' "$0"` | `sqedit lines 2..29 "$0"` |
| Lines to a pattern | `sed -n '2,/^set -euo/p'` | `sqedit lines '2.."set -euo"' "$0"` |
| Change a line | `sed -i 's\|id = gethostid ();\|id = 0;\|' f; grep -q 'id = 0;' f` | `sqedit sub --in-place --expect 1 '"id = gethostid ();"' 'id = 0;' f` |
| Literal, no pattern | (escape by hand) | `sqedit sub -F --in-place --expect 1 'execve("/bin/sh", ' 'execve("/system/bin/sh", ' f` |
| Wrap a line | `sed -i '/^    if (setgid/{i\ ... n;a\ ...}' f` | `sqedit wrap --in-place --expect 1 --lines 2 '"    if (setgid(getgid()) != 0)"' '#if !defined(__ANDROID__)' '#endif' f` |
| Find lines | `grep -E`, `grep -q`, `grep -c` | `sqedit match '"class " %w+' f` (`-o -c -q -v -x -n`) |
| Rename a C++ module | (sed over every file, by hand) | `sqedit recipe module app.net app.network --in-place` |

`--expect N` makes a command that changes a file fail, with nothing written,
when the file holds a different number of matches than the script assumes.
Exit status as grep's: 0 matched (or changed as expected), 1 no match or a
count other than `--expect`, 2 a usage, pattern or file error, reported with
where it is (`sqedit: pattern:1:14: expected a closing quote`).

## Refactors: `call`, plan then apply

For editors and other tools, sqedit speaks the SDK's tool protocol (squared's
`docs/developer/sdk-tools.md`): one JSON request on standard input, one JSON
response on standard output, and `sqedit describe` for what it can be asked.

```sh
echo '{"sq":1,"command":"replace.plan","args":{"pattern":"{\"foo\"}","replacement":"bar","files":["a.c","b.c"]}}' \
  | sqedit call > plan.json
```

- **`replace.plan`** (`pattern`, `replacement`, `files`; `grammars`, `whole`,
  `literal`): every change, nothing written. Each file that would change
  comes with its `size` and `hash`, and each change with its bytes
  (`begin`, `end`), its `line` and `column`, the `old` text and the `new`.
- **`replace.apply`** (`files` as the plan gives them, `moves`, `count`):
  makes the changes, every file or none, then the moves. A file that is not
  the one planned for (`changed`), changes that overlap (`overlapping`) or
  run past a file's end (`out_of_range`), a count other than `count`, or a
  move onto a file that is there (`exists`), write nothing. Every file is
  written beside itself first, and only then renamed over it.
- **`recipe.list`** (`root`): the refactor recipes a workspace has.
- **`recipe.plan`** (`root`, `name`, `args`): a recipe run, planned as
  `replace.plan` plans (paths under `root`), with the files it `moves`.

Show the plan, then send its `result` back as `replace.apply`'s `args`.

## Recipes: refactors in Lua

A recipe is a refactor written in Lua 5.4, run sandboxed: it plans, and
nothing is written until the plan is applied. sqedit ships three:

| Recipe | Does |
| --- | --- |
| `module OLD NEW` | renames a C++ module: its declaration, its implementation units' and every import |
| `file OLD NEW` | moves a file, and changes every `#include` and header-unit import of it (relative, or through an include folder) |
| `import NAME MODULE` | adds `import MODULE;` to every C++ source that uses NAME and does not import it |

```sh
sqedit recipe --list                       # sqedit's, yours, the workspace's
sqedit recipe module app.net app.network   # the changes, printed
sqedit recipe module app.net app.network --in-place
```

Your own go in `~/.config/sqide/refactors.lua` (or `$XDG_CONFIG_HOME`), and a
workspace's in its `refactors.lua`; a later one's recipe of the same name
wins. A recipe file has Lua's `string`, `table`, `math` and `utf8`, and:

```lua
recipe{name = "rename-fn", summary = "a function renamed", args = {"old", "new"},
  run = function(old, new)
    local n = sub{pattern = quote(old), with = new, files = {"**/*.cpp", "**/*.cppm"}, word = true}
    if n == 0 then error("no " .. old, 0) end
  end}
```

- `files(glob, ...)`: the workspace's files that match (`*`, `?`, `**`), not
  under a folder that starts with `.` nor the top-level `build`.
- `read(path)`: a file's text as the recipe has made it so far, or nil.
- `sub{pattern, with, files, whole, literal, word, grammars}`: every match
  replaced, as `sqedit sub` replaces; how many.
- `match(pattern, files, {whole, literal, word})`: every match, each with
  `path`, `line`, `column`, `text` and its captures (by number and name).
- `insert(path, line, text)`: a line put before `line`.
- `move(from, to)`: a file moved, once every change is made.
- `quote(text)`: text as a pattern's literal.

Paths are the workspace's, relative, with no `..`. Steps over one file
compose (each sees what the ones before made), and a recipe that fails, by
`error()` or otherwise, plans nothing: nothing is written.

## Patterns

Parsing expression grammars, written as LPeg's `re` module writes them. A
literal is quoted text and means only itself; everything unquoted is pattern.

| Write | Matches |
| --- | --- |
| `"text"` or `'text'` | exactly that text |
| `.` | any one character (a UTF-8 code point, not a byte) |
| `[a-z_]`, `[^"]` | one character in, or not in, a set |
| `p q` | p, then q |
| `p / q` | p; if p fails, q (ordered: the first that matches wins) |
| `p*`, `p+`, `p?` | repetition, greedy and possessive (no backtracking into it) |
| `&p`, `!p` | p must, or must not, follow; nothing is consumed |
| `{p}` | capture what p matched |
| `{:name: p :}` | a named capture |
| `{~ p ~}` | a substitution capture: the match, with the parts inside marked `-> 'new'` replaced |
| `name <- p` | a rule; rules make a grammar, and may call each other and themselves |
| `%nl`, `%s`, `%d`, `%w` | newline, space, digit, alphanumeric (and `%a %l %u %x %p %c %g`; `%S` and the like, their complements) |

A match is anchored where it starts, as in every PEG; the commands search
for the first place a pattern matches, line by line or, with `--whole`,
across the file; with `-x` (`match`, `pick`, `sub`) the pattern must match
the whole line, as with grep -x. In `sub`'s replacement, `{name}` is a named
capture, `{1}` the first capture, `{0}` the whole match, and `\n`, `\t` and
`\\` a newline, a tab and a backslash: one line can become two.

`-g file.peg` makes a file's rules usable by name in a pattern. sqedit ships
`json` (a string and a number), `c` (a string literal, a comment, an
include) and `ini` (a `key: value` line): `-g json`. JSON in a JSON file is
`sqedit json`'s job, not a grammar's.

## Build

```sh
CXX=/path/to/clang++ sqmake test
```

clang and libc++ 19 or later (23 is what sqterm and CI use), C++23 with
`import std;`. Offline, and with no sed, grep or awk anywhere in the build:
sqedit is built before anything uses it. The matching is squared's
(`sq.text`, vendored in `third_party/squared-text`), so sqedit and squared's
apps read a pattern the same way; the command is a thin front end to it.

The design, decided 2026-11-18, is in "sqedit: design".

MIT licence.
