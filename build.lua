-- build.lua: sqedit's own build, for sqmake.
--
--   sqmake          build/sqedit and its library (libsqedit.a)
--   sqmake test     tests/run_check.sh with build/sqedit
--   sqmake --debug  -O0 (build/debug)
--
-- The compiler is $CXX (and $CC): clang and libc++ 19 or later (23 is what
-- sqterm and CI use), for `import std;`. Offline, and with no sed, grep or
-- awk: sqedit is built before anything uses it (its design,
-- "Bootstrapping"), by sqmake, which needs neither (tools/bootstrap.sh
-- there). sq.data (squared's JSON module), sq.text (its patterns), sq.errors,
-- sq.lua (its Lua sandbox, with Lua 5.4) and yyjson are vendored.

local opt = mode.debug and {"-O0", "-g"} or {"-O2", "-g"}
toolchain.cxxflags = {"-std=c++23", "-stdlib=libc++", opt}
toolchain.cflags = {opt}
toolchain.ldflags = {"-stdlib=libc++"}

local warn = {"-Wall", "-Wextra", "-Wpedantic", "-Wconversion", "-Wno-sign-conversion",
              "-Wno-missing-field-initializers", "-Wno-missing-designated-field-initializers"}
local yyjson = {"-isystem", "third_party/yyjson-0.12.0/src"}

-- sq.data (squared's, vendored: tools/vendor_squared_data.sh) and yyjson.
local sqd = "third_party/squared-data"
local data_srcs = {"third_party/yyjson-0.12.0/src/yyjson.c"}
for _, f in ipairs(glob(sqd .. "/**/*.cppm")) do data_srcs[#data_srcs + 1] = f end
for _, f in ipairs(glob(sqd .. "/src/*.cpp")) do data_srcs[#data_srcs + 1] = f end
local data = library{name = "sqdata", srcs = data_srcs, flags = {"-w", yyjson}}

-- sq.text (squared's patterns, UTF-8 and places) and sq.errors, the error
-- shape it uses (vendored: tools/vendor_squared_text.sh). Patterns are
-- squared's, tested there (text/test/pattern_test.cpp); sqedit's own tests
-- are its commands (tests/run_check.sh).
local sqt = "third_party/squared-text"
local text_srcs = {}
for _, f in ipairs(glob(sqt .. "/**/*.cppm")) do text_srcs[#text_srcs + 1] = f end
for _, f in ipairs(glob(sqt .. "/**/*.cpp")) do text_srcs[#text_srcs + 1] = f end
local text = library{name = "sqtext", srcs = text_srcs, flags = {"-w"}}

-- sq.lua (squared's Lua sandbox, vendored with the Lua it carries:
-- tools/vendor_squared_lua.sh): recipes run in squared's one sandbox, on its
-- budget, as sqmake's build files do. Lua 5.4 is compiled as C++ so an error
-- in a recipe unwinds through sqedit's frames: its own warnings left to it.
local sql = "third_party/squared-lua"
local lua_srcs = {}
for _, f in ipairs(glob(sql .. "/lua/*.c")) do
  if not f:match("/luac?%.c$") then lua_srcs[#lua_srcs + 1] = f end
end
local lua = library{name = "lua", srcs = lua_srcs,
                    flags = {"-x", "c++", "-std=c++23", "-stdlib=libc++", "-w", "-DLUA_USE_POSIX"}}
local sqlua_srcs = {}
for _, f in ipairs(glob(sql .. "/*.cppm")) do sqlua_srcs[#sqlua_srcs + 1] = f end
for _, f in ipairs(glob(sql .. "/src/*.cpp")) do sqlua_srcs[#sqlua_srcs + 1] = f end
local sqlua = library{name = "sqlua", srcs = sqlua_srcs, deps = {lua, data, text},
                      flags = {"-w", "-I" .. sql .. "/lua"}}

-- The library: the grammars sqedit ships (grammars/*.peg embedded) and
-- the refactor recipes (recipes/shipped.lua embedded, run in sq.lua's sandbox).
local lib = library{name = "sqedit", srcs = {"src/grammars.cppm", "src/recipes.cppm"}, deps = {sqlua, lua, text},
                    flags = {warn, "-I" .. sql .. "/lua"}}

local bin = exe{name = "sqedit", srcs = {"tools/sqedit.cpp"}, deps = {lib, text, data}, flags = {warn, yyjson}}

verb("test", {needs = {bin}, call = function()
  return exec{"sh", "tests/run_check.sh", bin}
end})
