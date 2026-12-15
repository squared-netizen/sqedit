// SPDX-License-Identifier: MIT
//
// sqedit.recipes: refactors written in Lua. A recipe is a named function in
// a refactors.lua (the workspace's, the person's in ~/.config/sqide, or one
// sqedit ships); run, it plans changes to the workspace's files, and nothing
// is written: the plan is shown, then made all or none (replace.apply).
//
//   recipe{name = "module", summary = "...", args = {"old", "new"},
//          run = function(old, new) ... end}
//
// A recipe's file runs sandboxed, as the SDK's rule for Lua says: Lua's
// string, table, math and utf8, os.getenv, and sqedit's API, nothing else:
//
//   files(glob, ...)        the workspace's files matching any glob (* and ?
//                           in a name, ** across folders), sorted; not under
//                           a folder that starts with '.', nor build/
//   read(path)              a file's text as the plan has made it so far, or
//                           nil when there is none (paths are the
//                           workspace's: relative, no ..)
//   sub{pattern=, with=, files=, whole=, literal=, word=, scope=, grammars=}
//                           every match replaced (sqedit sub's patterns and
//                           replacements); `files` a glob, or a list of
//                           paths and globs; `word`:
//                           only matches that are whole words; how many
//   match(pattern, files [, {whole=, literal=, word=, scope=, grammars=}])
//                           every match: {path=, line=, column=, text=,
//                           [1]=, [name]= (its captures)}
//
// `scope`, in a C or C++ file: "code" leaves comments, strings and
// characters alone; "code and comments" leaves strings and characters
// alone; "all" (the default) touches anything. An #include's path, and a
// header unit's, is code. cpp.peg's `piece` rule says which is which, and
// other files are all code.
//
// `grammars` names the grammars a pattern may call. NAME is the
// workspace's grammars/NAME.peg, else the person's in
// ~/.config/sqide/grammars, else the one sqedit ships (c, cpp, ini, json);
// so a grammars/cpp.peg of one's own changes what `scope` reads too. A
// mistake in one is reported at its file, line and column.
//   insert(path, line, text) a line put before `line` (1-based; one past
//                           the last puts it at the end)
//   move(from, to)          the file moved (after every change is written)
//   quote(text)             `text` as a pattern's literal ('...')
//
// Steps over the same file compose: each sees what the steps before made,
// and the plan holds them as changes to the file as it is on the disk.

module;

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

export module sqedit.recipes;

import std;
import sq.text;
import sqedit.grammars;

namespace {

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
constexpr char shipped_text[] = {
#embed "../recipes/shipped.lua"
};
#pragma clang diagnostic pop

}  // namespace

export namespace sqedit {

/// What a recipe is, as listed.
struct RecipeInfo {
    std::string name;
    std::string summary;
    std::vector<std::string> args;
    std::string from;  ///< the file it came from ("shipped" for sqedit's own)
};

/// A file's changes, as planned: over `text`, the file as read. Paths
/// here are the workspace's (relative to its root, '/' between parts).
struct RecipeFile {
    std::string path;
    std::string text;
    std::vector<sq::text::TextChange> changes;
};

/// A file moved, once every change is made (a moved file's changes are
/// planned under its old path).
struct RecipeMove {
    std::string from, to;
};

struct RecipePlan {
    std::vector<RecipeFile> files;  ///< only those that change
    std::vector<RecipeMove> moves;
};

/// Why recipes could not be listed or run: "recipe" (its Lua failed),
/// "no_recipe" (none by that name), "args" (not the arguments it takes).
struct RecipeError {
    std::string code;
    std::string message;
};

template <class T>
using RecipeResult = std::expected<T, RecipeError>;

/// The recipe files read for `root`: sqedit's, the person's, the
/// workspace's (a later one's recipe of the same name wins).
[[nodiscard]] std::vector<std::filesystem::path> recipe_files(const std::filesystem::path& root);

[[nodiscard]] RecipeResult<std::vector<RecipeInfo>> list_recipes(const std::filesystem::path& root);

[[nodiscard]] RecipeResult<RecipePlan> plan_recipe(const std::filesystem::path& root, std::string_view name,
                                                   std::span<const std::string> args);

/// `name` matched against `glob`: * and ? within a name, ** across folders.
[[nodiscard]] bool glob_matches(std::string_view glob, std::string_view name) noexcept;

}  // namespace sqedit

namespace sqedit {

bool glob_matches(std::string_view glob, std::string_view name) noexcept {
    if (glob.empty()) {
        return name.empty();
    }
    if (glob.starts_with("**")) {
        std::string_view rest = glob.substr(2);
        if (rest.starts_with('/')) {
            // "**/x": x here, or under any folder.
            rest.remove_prefix(1);
            if (glob_matches(rest, name)) {
                return true;
            }
            for (std::size_t i = 0; i < name.size(); ++i) {
                if (name[i] == '/' && glob_matches(rest, name.substr(i + 1))) {
                    return true;
                }
            }
            return false;
        }
        for (std::size_t i = 0; i <= name.size(); ++i) {
            if (glob_matches(rest, name.substr(i))) {
                return true;
            }
        }
        return false;
    }
    if (glob[0] == '*') {
        for (std::size_t i = 0; i <= name.size(); ++i) {
            if (glob_matches(glob.substr(1), name.substr(i))) {
                return true;
            }
            if (i < name.size() && name[i] == '/') {
                return false;
            }
        }
        return false;
    }
    if (name.empty()) {
        return false;
    }
    if (glob[0] == '?' ? name[0] != '/' : glob[0] == name[0]) {
        return glob_matches(glob.substr(1), name.substr(1));
    }
    return false;
}

namespace {

/// A file of the workspace as a run has made it so far.
/// What a stretch of a C++ file is, as the grammar's `piece` rule says.
enum class PieceKind : std::uint8_t { Comment, Literal };

/// A comment or a string (or character) in a C++ file: [begin, end) of its text now.
struct Piece {
    std::size_t begin = 0, end = 0;
    PieceKind kind = PieceKind::Comment;
};

struct Open {
    std::string text;                    ///< as read
    std::optional<std::string> changed;  ///< with the changes made, once there are any
    std::vector<sq::text::TextChange> changes;  ///< over `text`
    std::optional<std::vector<Piece>> pieces;   ///< its comments and strings now, once a scope asks

    /// The file as the run has made it so far: one copy until it changes.
    [[nodiscard]] std::string_view now() const noexcept { return changed ? std::string_view(*changed) : text; }
};

/// All of `in`, in one read where the stream knows its size.
std::string read_all(std::ifstream& in) {
    std::string out;
    in.seekg(0, std::ios::end);
    const auto size = in.tellg();
    if (size < 0) {  // a pipe, or anything else with no size: a byte at a time
        in.clear();
        return std::string(std::istreambuf_iterator<char>(in), {});
    }
    out.resize(static_cast<std::size_t>(size));
    in.seekg(0);
    in.read(out.data(), size);
    out.resize(static_cast<std::size_t>(in.gcount()));
    return out;
}

/// One run's state: the workspace, its files read so far, the recipes defined.
struct Run {
    std::filesystem::path root;
    std::map<std::string, Open, std::less<>> open;
    std::vector<RecipeMove> moves;
    std::vector<std::string> all_files;  ///< filled on first use
    bool listed = false;
    std::vector<RecipeInfo> recipes;
    std::string loading;  ///< the file being read, for RecipeInfo::from
    std::optional<sq::text::Pattern> piece;  ///< cpp.peg's `piece`, once a scope asks
    /// Grammars read so far, by name, and where each came from (for errors).
    std::map<std::string, std::pair<sq::text::PatternGrammar, std::string>, std::less<>> grammars;
};

Run& run_of(lua_State* L) { return *static_cast<Run*>(lua_touserdata(L, lua_upvalueindex(1))); }

std::filesystem::path path_in(const Run& run, std::string_view path) { return run.root / std::filesystem::path(path); }

/// Whether `path` names a file inside the workspace: relative, no "..".
bool inside(std::string_view path) {
    const std::filesystem::path p(path);
    if (path.empty() || p.is_absolute()) {
        return false;
    }
    return std::ranges::none_of(p, [](const std::filesystem::path& part) { return part == ".."; });
}

/// A workspace path as the plan keeps it: "a/./b" and "./a/b" are "a/b".
std::string tidy(std::string_view path) { return std::filesystem::path(path).lexically_normal().generic_string(); }

/// The file `path` (relative to the workspace), read once; nullptr when it
/// cannot be.
Open* open_file(Run& run, std::string_view given) {
    if (!inside(given)) {
        return nullptr;
    }
    const std::string path = tidy(given);  // "./a" and "a" are one file
    if (auto at = run.open.find(path); at != run.open.end()) {
        return &at->second;
    }
    std::ifstream in(path_in(run, path), std::ios::binary);
    if (!in) {
        return nullptr;
    }
    Open o{.text = read_all(in), .changed = std::nullopt, .changes = {}, .pieces = std::nullopt};
    return &run.open.emplace(path, std::move(o)).first->second;
}

const std::vector<std::string>& workspace_files(Run& run) {
    if (run.listed) {
        return run.all_files;
    }
    run.listed = true;
    namespace fs = std::filesystem;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(run.root, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (it->is_directory(ec)) {
            if (name.starts_with('.') || (it.depth() == 0 && name == "build")) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (it->is_regular_file(ec)) {
            run.all_files.push_back(fs::relative(it->path(), run.root, ec).generic_string());
        }
    }
    std::ranges::sort(run.all_files);
    return run.all_files;
}

/// `later` (over the file's text now) made, and kept with the changes before.
void change(lua_State* L, Open& file, std::vector<sq::text::TextChange> later) {
    if (later.empty()) {
        return;
    }
    auto composed = sq::text::compose_changes(file.text, file.changes, later);
    if (!composed.has_value()) {
        luaL_error(L, "%s", composed.error().what());
    }
    auto made = sq::text::apply_changes(file.now(), sq::text::stamp_of(file.now()), later);
    if (!made.has_value()) {
        luaL_error(L, "%s", made.error().what());
    }
    file.changes = std::move(*composed);
    file.changed = std::move(*made);
    file.pieces.reset();  // read again when a scope asks
}

std::string string_field(lua_State* L, int table, const char* key, bool required) {
    lua_getfield(L, table, key);
    std::string out;
    if (lua_isstring(L, -1) != 0) {
        std::size_t n = 0;
        const char* s = lua_tolstring(L, -1, &n);
        out.assign(s, n);
    } else if (required || !lua_isnil(L, -1)) {
        luaL_error(L, "'%s' must be a string", key);
    }
    lua_pop(L, 1);
    return out;
}

bool flag_field(lua_State* L, int table, const char* key) {
    if (lua_type(L, table) != LUA_TTABLE) {
        return false;
    }
    lua_getfield(L, table, key);
    const bool on = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return on;
}

/// The files a call names at `index`: a glob, or a list of paths.
std::vector<std::string> files_at(lua_State* L, Run& run, int index) {
    // A glob, or a list of paths and globs (an entry with * or ? is one).
    std::vector<std::string> given;
    if (lua_type(L, index) == LUA_TSTRING) {
        given.emplace_back(lua_tostring(L, index));
    } else if (lua_type(L, index) == LUA_TTABLE) {
        const auto n = luaL_len(L, index);
        for (lua_Integer i = 1; i <= n; ++i) {
            lua_geti(L, index, i);
            if (lua_type(L, -1) != LUA_TSTRING) {
                luaL_error(L, "files: a list of paths and globs, each a string");
            }
            given.emplace_back(lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        luaL_error(L, "files: a glob, or a list of paths and globs");
    }
    std::vector<std::string> out;
    std::vector<std::string_view> globs;
    for (const std::string& g : given) {
        if (g.find_first_of("*?") != std::string::npos) {
            globs.emplace_back(g);
        } else {
            out.push_back(tidy(g));
        }
    }
    if (!globs.empty()) {
        for (const std::string& f : workspace_files(run)) {
            if (std::ranges::any_of(globs, [&](std::string_view g) { return glob_matches(g, f); })) {
                out.push_back(f);
            }
        }
    }
    std::ranges::sort(out);
    const auto [first, last] = std::ranges::unique(out);
    out.erase(first, last);
    return out;
}

/// The person's own folder: $XDG_CONFIG_HOME/sqide, else ~/.config/sqide;
/// empty when neither is set.
std::filesystem::path person_folder() {
    const char* config = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    if (config != nullptr && *config != '\0') {
        return std::filesystem::path(config) / "sqide";
    }
    if (home != nullptr && *home != '\0') {
        return std::filesystem::path(home) / ".config" / "sqide";
    }
    return {};
}

/// A grammar file past this is refused: a grammar is a page, not a book.
constexpr std::uintmax_t grammar_cap = 1U << 20U;

/// The grammar `name`: the workspace's grammars/NAME.peg, else the
/// person's, else the one sqedit ships; read once a run. A Lua error when
/// there is none, or it does not load (its file, line and column).
const std::pair<sq::text::PatternGrammar, std::string>& grammar_of(lua_State* L, Run& run, std::string_view name) {
    if (auto at = run.grammars.find(name); at != run.grammars.end()) {
        return at->second;
    }
    const bool plain = !name.empty() && std::ranges::all_of(name, [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-';
    });
    if (!plain) {
        luaL_error(L, "grammars: '%s' is not a grammar's name (letters, digits, _ and -)", std::string(name).c_str());
    }
    const std::string file = std::string(name) + ".peg";
    std::string text;
    std::string from;
    std::error_code ec;
    const std::filesystem::path person = person_folder();
    for (const auto& [path, shown] :
         {std::pair{run.root / "grammars" / file, "grammars/" + file},
          std::pair{person.empty() ? std::filesystem::path() : person / "grammars" / file,
                    person.empty() ? std::string() : (person / "grammars" / file).string()}}) {
        if (path.empty() || !std::filesystem::is_regular_file(path, ec)) {
            continue;
        }
        if (std::filesystem::file_size(path, ec) > grammar_cap) {
            luaL_error(L, "%s: larger than a grammar may be (1 MB)", shown.c_str());
        }
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            luaL_error(L, "%s: cannot read it", shown.c_str());
        }
        text = read_all(in);
        from = shown;
        break;
    }
    if (from.empty()) {
        const auto shipped = std::ranges::find(shipped_grammars(), name, &ShippedGrammar::name);
        if (shipped == shipped_grammars().end()) {
            luaL_error(L, "grammars: no grammar '%s' (sqedit ships c, cpp, ini and json; yours go in grammars/%s)",
                       std::string(name).c_str(), file.c_str());
        }
        text = std::string(shipped->text);
        from = file + " (sqedit's)";
    }
    auto g = sq::text::load_pattern_grammar(file, text);
    if (!g.has_value()) {
        const sq::text::PatternPlace at = sq::text::pattern_place(g.error(), text);
        luaL_error(L, "%s:%d:%d: %s", from.c_str(), static_cast<int>(at.line), static_cast<int>(at.column),
                   g.error().what());
    }
    return run.grammars.emplace(std::string(name), std::pair{std::move(*g), std::move(from)}).first->second;
}

/// `source` compiled with the grammars named, or a Lua error that says
/// where: the pattern's line and column, or the grammar file's.
sq::text::Pattern compile_with(lua_State* L, Run& run, std::string_view source, std::span<const std::string> names) {
    std::vector<sq::text::PatternGrammar> grammars;
    std::vector<std::string> from;
    for (const std::string& name : names) {
        const auto& [g, shown] = grammar_of(L, run, name);
        grammars.push_back(g);
        from.push_back(shown);
    }
    auto p = sq::text::Pattern::compile(source, grammars);
    if (!p.has_value()) {
        const sq::text::PatternPlace at = sq::text::pattern_place(p.error(), source, grammars);
        const std::string where = at.text == 0 ? std::string("pattern") : from.at(at.text - 1);
        luaL_error(L, "%s:%d:%d: %s", where.c_str(), static_cast<int>(at.line), static_cast<int>(at.column),
                   p.error().what());
    }
    return std::move(*p);
}

/// A pattern from a call's options (`literal`, `grammars`), or a Lua error.
sq::text::Pattern pattern_of(lua_State* L, Run& run, std::string_view source, bool literal, int options) {
    if (literal) {
        return sq::text::Pattern::literal(source);
    }
    std::vector<std::string> names;
    if (lua_type(L, options) == LUA_TTABLE) {
        lua_getfield(L, options, "grammars");
        if (lua_type(L, -1) == LUA_TTABLE) {
            const auto n = luaL_len(L, -1);
            for (lua_Integer i = 1; i <= n; ++i) {
                lua_geti(L, -1, i);
                names.emplace_back(luaL_checkstring(L, -1));
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
    }
    return compile_with(L, run, source, names);
}

bool word_byte(char c) noexcept {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || (static_cast<unsigned char>(c) & 0x80U) != 0;
}

/// Whether [begin, end) of `text` is a whole word: no word character
/// right before it or right after.
bool whole_word(std::string_view text, std::uint64_t begin, std::uint64_t end) noexcept {
    return (begin == 0 || !word_byte(text[begin - 1])) && (end >= text.size() || !word_byte(text[end]));
}

/// Which text a sub or match may touch in a C++ file.
enum class Scope : std::uint8_t {
    All,              ///< everything (and every file that is not C++)
    CodeAndComments,  ///< not inside a string or a character
    Code,             ///< not inside a comment, a string or a character
};

Scope scope_field(lua_State* L, int table) {
    if (lua_type(L, table) != LUA_TTABLE) {
        return Scope::All;
    }
    lua_getfield(L, table, "scope");
    Scope out = Scope::All;
    if (!lua_isnil(L, -1)) {
        const std::string_view given = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "";
        if (given == "code") {
            out = Scope::Code;
        } else if (given == "code and comments") {
            out = Scope::CodeAndComments;
        } else if (given != "all") {
            luaL_error(L, "scope: \"code\", \"code and comments\" or \"all\"");
        }
    }
    lua_pop(L, 1);
    return out;
}

/// Whether a scope reads `path` as C or C++, by its name.
bool cxx_path(std::string_view path) {
    static constexpr std::string_view ends[] = {".c",   ".cc",  ".cpp", ".cxx", ".cppm", ".ixx", ".mpp",
                                                ".h",   ".hh",  ".hpp", ".hxx", ".inl",  ".ipp", ".tpp"};
    const std::size_t dot = path.rfind('.');
    if (dot == std::string_view::npos || path.find('/', dot) != std::string_view::npos) {
        return false;
    }
    return std::ranges::find(ends, path.substr(dot)) != std::ranges::end(ends);
}

/// Whether the ' at `at` separates a number's digits (1'000'000), not opens a character.
bool digit_separator(std::string_view text, std::size_t at) {
    std::size_t start = at;
    while (start > 0) {
        const char c = text[start - 1];
        if (word_byte(c) || c == '\'' || c == '.') {
            --start;
        } else {
            break;
        }
    }
    return start < at && std::isdigit(static_cast<unsigned char>(text[start])) != 0;
}

/// `file`'s comments and strings, found once for its text now.
const std::vector<Piece>& pieces_of(lua_State* L, Run& run, std::string_view path, Open& file) {
    if (file.pieces) {
        return *file.pieces;
    }
    if (!run.piece) {
        const auto& [cpp, from] = grammar_of(L, run, "cpp");
        auto p = sq::text::Pattern::compile("piece", std::span(&cpp, 1));
        if (!p.has_value() && p.error().code == sq::text::PatternErrorCode::NoSuchRule) {
            luaL_error(L, "%s: scope reads C++ with a rule named piece, and this grammar has none", from.c_str());
        }
        const std::string names[] = {"cpp"};
        run.piece = p.has_value() ? std::move(*p) : compile_with(L, run, "piece", names);
    }
    std::vector<Piece> out;
    const std::string_view text = file.now();
    for (std::size_t from = 0; from < text.size();) {
        auto m = run.piece->find(text, from);
        if (!m.has_value()) {
            luaL_error(L, "%.*s: cpp.peg: %s", static_cast<int>(path.size()), path.data(), m.error().what());
        }
        if (!m->has_value()) {
            break;
        }
        const sq::text::PatternMatch& found = **m;
        if (found.end == found.begin) {
            from = found.begin + 1;
            continue;
        }
        std::optional<PieceKind> kind;
        for (const sq::text::PatternCapture& c : found.captures) {
            if (c.name == "comment") {
                kind = PieceKind::Comment;
            } else if (c.name == "literal") {
                kind = PieceKind::Literal;
            } else if (c.name == "code") {
                kind.reset();
            } else {
                continue;
            }
            break;
        }
        if (kind == PieceKind::Literal && text[found.begin] == '\'' && digit_separator(text, found.begin)) {
            from = found.begin + 1;
            continue;
        }
        if (kind) {
            out.push_back({found.begin, found.end, *kind});
        }
        from = found.end;
    }
    file.pieces = std::move(out);
    return *file.pieces;
}

/// Whether [begin, end) of the file touches text that `scope` keeps out
/// (an empty stretch: whether it is strictly inside such text).
bool out_of_scope(const std::vector<Piece>& pieces, Scope scope, std::size_t begin, std::size_t end) {
    // The first piece that ends after `begin`; pieces never overlap.
    auto at = std::ranges::upper_bound(pieces, begin, {}, &Piece::end);
    for (; at != pieces.end() && at->begin < std::max(end, begin + 1); ++at) {
        if (scope == Scope::CodeAndComments && at->kind == PieceKind::Comment) {
            continue;
        }
        if (begin == end ? at->begin < begin : true) {
            return true;
        }
    }
    return false;
}

// ---- the API ---------------------------------------------------------------

int l_recipe(lua_State* L) {
    Run& run = run_of(L);
    luaL_checktype(L, 1, LUA_TTABLE);
    RecipeInfo info{.name = string_field(L, 1, "name", true),
                    .summary = string_field(L, 1, "summary", false),
                    .args = {},
                    .from = run.loading};
    if (info.name.empty()) {
        luaL_error(L, "recipe: a name");
    }
    lua_getfield(L, 1, "run");
    if (lua_type(L, -1) != LUA_TFUNCTION) {
        luaL_error(L, "recipe %s: run must be a function", info.name.c_str());
    }
    lua_pop(L, 1);
    lua_getfield(L, 1, "args");
    if (lua_type(L, -1) == LUA_TTABLE) {
        const auto n = luaL_len(L, -1);
        for (lua_Integer i = 1; i <= n; ++i) {
            lua_geti(L, -1, i);
            info.args.emplace_back(luaL_checkstring(L, -1));
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
    // Kept in the registry's table of recipes, by name: a later file's wins.
    lua_getfield(L, LUA_REGISTRYINDEX, "sqedit.recipes");
    lua_pushvalue(L, 1);
    lua_setfield(L, -2, info.name.c_str());
    lua_pop(L, 1);
    std::erase_if(run.recipes, [&](const RecipeInfo& r) { return r.name == info.name; });
    run.recipes.push_back(std::move(info));
    return 0;
}

int l_files(lua_State* L) {
    Run& run = run_of(L);
    const int n = lua_gettop(L);
    lua_newtable(L);
    lua_Integer at = 0;
    for (const std::string& f : workspace_files(run)) {
        for (int i = 1; i <= n; ++i) {
            if (glob_matches(luaL_checkstring(L, i), f)) {
                lua_pushlstring(L, f.data(), f.size());
                lua_seti(L, -2, ++at);
                break;
            }
        }
    }
    return 1;
}

int l_read(lua_State* L) {
    Run& run = run_of(L);
    const char* path = luaL_checkstring(L, 1);
    if (!inside(path)) {
        luaL_error(L, "%s: not a path inside the workspace (relative, no ..)", path);
    }
    const Open* file = open_file(run, path);
    if (file == nullptr) {
        lua_pushnil(L);
        return 1;
    }
    const std::string_view now = file->now();
    lua_pushlstring(L, now.data(), now.size());
    return 1;
}

int l_sub(lua_State* L) {
    Run& run = run_of(L);
    luaL_checktype(L, 1, LUA_TTABLE);
    const std::string source = string_field(L, 1, "pattern", true);
    const std::string with_text = string_field(L, 1, "with", true);
    const bool word = flag_field(L, 1, "word");
    const Scope scope = scope_field(L, 1);
    const sq::text::Pattern pattern = pattern_of(L, run, source, flag_field(L, 1, "literal"), 1);
    auto with = sq::text::Replacement::compile(with_text);
    if (!with.has_value()) {
        const sq::text::TextPlace at = sq::text::text_place(with_text, with.error().at);
        luaL_error(L, "replacement:%d:%d: %s", static_cast<int>(at.line), static_cast<int>(at.column),
                   with.error().what());
    }
    lua_getfield(L, 1, "files");
    const std::vector<std::string> paths = files_at(L, run, lua_gettop(L));
    lua_pop(L, 1);
    lua_Integer count = 0;
    for (const std::string& path : paths) {
        Open* file = open_file(run, path);
        if (file == nullptr) {
            luaL_error(L, "%s: cannot read it", path.c_str());
        }
        auto planned = sq::text::plan_changes(file->now(), pattern, *with, {.whole = flag_field(L, 1, "whole")});
        if (!planned.has_value()) {
            luaL_error(L, "%s: %s", path.c_str(), planned.error().what());
        }
        if (word) {
            std::erase_if(*planned, [&](const sq::text::TextChange& c) { return !whole_word(file->now(), c.begin, c.end); });
        }
        if (scope != Scope::All && cxx_path(path) && !planned->empty()) {
            const std::vector<Piece>& pieces = pieces_of(L, run, path, *file);
            std::erase_if(*planned, [&](const sq::text::TextChange& c) {
                return out_of_scope(pieces, scope, static_cast<std::size_t>(c.begin), static_cast<std::size_t>(c.end));
            });
        }
        count += static_cast<lua_Integer>(planned->size());
        change(L, *file, std::move(*planned));
    }
    lua_pushinteger(L, count);
    return 1;
}

int l_match(lua_State* L) {
    Run& run = run_of(L);
    const std::string source = luaL_checkstring(L, 1);
    const int options = 3;
    const bool whole = flag_field(L, options, "whole");
    const bool word = flag_field(L, options, "word");
    const Scope scope = scope_field(L, options);
    const sq::text::Pattern pattern = pattern_of(L, run, source, flag_field(L, options, "literal"), options);
    const std::vector<std::string> paths = files_at(L, run, 2);
    lua_newtable(L);
    lua_Integer at = 0;
    for (const std::string& path : paths) {
        Open* file = open_file(run, path);
        if (file == nullptr) {
            luaL_error(L, "%s: cannot read it", path.c_str());
        }
        const std::string_view text = file->now();
        const std::vector<Piece>* pieces =
            scope != Scope::All && cxx_path(path) ? &pieces_of(L, run, path, *file) : nullptr;
        std::size_t placed_at = 0;  // where `place` is
        sq::text::TextPlace place{.line = 1, .column = 1};
        // By line (each line its own subject), or the whole text.
        std::vector<std::pair<std::size_t, std::size_t>> subjects;  // begin, size
        if (whole) {
            subjects.emplace_back(0, text.size());
        } else {
            for (std::size_t from = 0; from <= text.size();) {
                const std::size_t nl = text.find('\n', from);
                const std::size_t to = nl == std::string_view::npos ? text.size() : nl;
                subjects.emplace_back(from, to - from);
                if (nl == std::string_view::npos) {
                    break;
                }
                from = nl + 1;
            }
        }
        for (const auto& [base, size] : subjects) {
            const std::string_view subject = text.substr(base, size);
            for (std::size_t from = 0; from <= subject.size();) {
                auto m = pattern.find(subject, from);
                if (!m.has_value()) {
                    luaL_error(L, "%s: %s", path.c_str(), m.error().what());
                }
                if (!m->has_value()) {
                    break;
                }
                const sq::text::PatternMatch& found = **m;
                from = found.end > found.begin ? found.end : found.end + 1;
                if (found.end == found.begin ||
                    (word && !whole_word(text, base + found.begin, base + found.end)) ||
                    (pieces != nullptr && out_of_scope(*pieces, scope, base + found.begin, base + found.end))) {
                    continue;
                }
                // From the match before, not from the top: text_place reads every byte before `at`.
                const std::size_t now_at = base + found.begin;
                const sq::text::TextPlace step = sq::text::text_place(text.substr(placed_at, now_at - placed_at), now_at - placed_at);
                place = step.line > 1 ? sq::text::TextPlace{.line = place.line + step.line - 1, .column = step.column}
                                      : sq::text::TextPlace{.line = place.line, .column = place.column + step.column - 1};
                placed_at = now_at;
                lua_newtable(L);
                lua_pushlstring(L, path.data(), path.size());
                lua_setfield(L, -2, "path");
                lua_pushinteger(L, static_cast<lua_Integer>(place.line));
                lua_setfield(L, -2, "line");
                lua_pushinteger(L, static_cast<lua_Integer>(place.column));
                lua_setfield(L, -2, "column");
                const std::string_view matched = subject.substr(found.begin, found.end - found.begin);
                lua_pushlstring(L, matched.data(), matched.size());
                lua_setfield(L, -2, "text");
                lua_Integer number = 0;
                for (const sq::text::PatternCapture& c : found.captures) {
                    lua_pushlstring(L, c.value.data(), c.value.size());
                    if (!c.name.empty()) {
                        lua_setfield(L, -2, std::string(c.name).c_str());
                    } else {
                        lua_seti(L, -2, ++number);
                    }
                }
                lua_seti(L, -2, ++at);
            }
        }
    }
    return 1;
}

int l_insert(lua_State* L) {
    Run& run = run_of(L);
    const std::string path = luaL_checkstring(L, 1);
    const lua_Integer line = luaL_checkinteger(L, 2);
    std::size_t n = 0;
    const char* s = luaL_checklstring(L, 3, &n);
    Open* file = open_file(run, path);
    if (file == nullptr) {
        luaL_error(L, "%s: cannot read it", path.c_str());
    }
    const std::string_view text = file->now();
    std::size_t at = 0;
    for (lua_Integer l = 1; l < line; ++l) {
        const std::size_t nl = text.find('\n', at);
        if (nl == std::string_view::npos) {
            if (l + 1 == line || text.empty()) {
                at = text.size();
                break;
            }
            luaL_error(L, "%s: no line %d", path.c_str(), static_cast<int>(line));
        }
        at = nl + 1;
    }
    if (line < 1) {
        luaL_error(L, "%s: no line %d", path.c_str(), static_cast<int>(line));
    }
    std::string put(s, n);
    if (at == text.size() && !text.empty() && !text.ends_with('\n')) {
        put.insert(put.begin(), '\n');  // after a last line with no newline
    }
    put += '\n';
    change(L, *file, {sq::text::TextChange{.begin = at, .end = at, .text = std::move(put)}});
    return 0;
}

int l_move(lua_State* L) {
    Run& run = run_of(L);
    const std::string from = luaL_checkstring(L, 1);
    const std::string to = luaL_checkstring(L, 2);
    if (!inside(from) || !inside(to)) {
        luaL_error(L, "move: paths inside the workspace (relative, no ..)");
    }
    run.moves.push_back({tidy(from), tidy(to)});
    return 0;
}

int l_quote(lua_State* L) {
    std::size_t n = 0;
    const char* s = luaL_checklstring(L, 1, &n);
    // A literal in single quotes; a quote in it written as its own literal.
    std::string out = "'";
    for (std::size_t i = 0; i < n; ++i) {
        if (s[i] == '\'') {
            out += "' \"'\" '";
        } else {
            out += s[i];
        }
    }
    out += "'";
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

/// The sandbox: Lua's safe libraries and the API, in a table of its own.
void make_env(lua_State* L, Run& run) {
    lua_newtable(L);
    const int env = lua_gettop(L);
    const auto api = [&](const char* name, lua_CFunction f) {
        lua_pushlightuserdata(L, &run);
        lua_pushcclosure(L, f, 1);
        lua_setfield(L, env, name);
    };
    api("recipe", &l_recipe);
    api("files", &l_files);
    api("read", &l_read);
    api("sub", &l_sub);
    api("match", &l_match);
    api("insert", &l_insert);
    api("move", &l_move);
    api("quote", &l_quote);
    for (const char* lib : {"string", "table", "math", "utf8"}) {
        lua_getglobal(L, lib);
        lua_setfield(L, env, lib);
    }
    for (const char* f : {"ipairs", "pairs", "next", "type", "tostring", "tonumber", "error", "assert", "select",
                          "pcall", "rawget", "rawset", "rawequal", "rawlen", "setmetatable", "getmetatable"}) {
        lua_getglobal(L, f);
        lua_setfield(L, env, f);
    }
    lua_newtable(L);
    lua_getglobal(L, "os");
    lua_getfield(L, -1, "getenv");
    lua_setfield(L, -3, "getenv");
    lua_pop(L, 1);
    lua_setfield(L, env, "os");
}

/// What one run may spend. The shipped recipes over all of squared (652
/// files) peak at about 1.3 MB of Lua heap and 140 thousand VM steps (the
/// matching is sq.text's, in C++, with its own step limit), so these leave
/// hundreds of times that for real recipes and still stop a runaway one (a
/// loop that never ends, a table that grows forever) in about a second,
/// before it holds up sqIDE or the phone's memory.
constexpr std::size_t lua_memory_cap = std::size_t{64} << 20;  // bytes
constexpr std::uint64_t lua_step_cap = 100'000'000;            // VM instructions
constexpr int lua_step_every = 10'000;                         // hook granularity

/// What one Lua state has used, and what it may.
struct Budget {
    std::size_t used = 0;
    std::size_t cap = lua_memory_cap;
    std::uint64_t steps = 0;
    std::uint64_t step_cap = lua_step_cap;
};

/// Lua's allocator, counted against the budget: past the cap, Lua is told
/// there is no memory and raises "not enough memory" in the recipe.
void* budget_alloc(void* ud, void* ptr, std::size_t old_size, std::size_t new_size) noexcept {
    auto& b = *static_cast<Budget*>(ud);
    const std::size_t had = ptr != nullptr ? old_size : 0;
    if (new_size == 0) {
        std::free(ptr);
        b.used -= had;
        return nullptr;
    }
    if (new_size > had && new_size - had > b.cap - b.used) {
        return nullptr;
    }
    void* got = std::realloc(ptr, new_size);
    if (got != nullptr) {
        b.used = b.used - had + new_size;
    }
    return got;
}

/// Every lua_step_every steps: past the cap, the recipe stops. From then on
/// the hook runs on every step, so a recipe that catches the error with
/// pcall is stopped again at its very next instruction outside it.
void step_hook(lua_State* L, lua_Debug*) {
    Budget* b = nullptr;
    lua_getallocf(L, reinterpret_cast<void**>(&b));
    b->steps += lua_step_every;
    if (b->steps > b->step_cap) {
        lua_sethook(L, &step_hook, LUA_MASKCOUNT, 1);
        luaL_where(L, 0);  // the recipe's own line, the one that was running
        lua_pushfstring(L, "ran past %d million steps", static_cast<int>(b->step_cap / 1'000'000));
        lua_concat(L, 2);
        lua_error(L);
    }
}

/// A Lua state of its own, on its own budget, closed when it goes.
struct State {
    Budget budget;
    lua_State* L = nullptr;
    State() : L(lua_newstate(&budget_alloc, &budget)) {
        if (L != nullptr) {
            lua_sethook(L, &step_hook, LUA_MASKCOUNT, lua_step_every);
        }
    }
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    ~State() {
        if (L != nullptr) {
            lua_close(L);
        }
    }
};

/// Every recipe file run in `run`'s environment (left on the stack).
RecipeResult<void> load_all(lua_State* L, Run& run) {
    if (L == nullptr) {
        return std::unexpected(RecipeError{"recipe", "no memory for Lua"});
    }
    for (const char* lib : {LUA_STRLIBNAME, LUA_TABLIBNAME, LUA_MATHLIBNAME, LUA_UTF8LIBNAME, LUA_OSLIBNAME}) {
        const auto open = std::string_view(lib) == LUA_STRLIBNAME    ? &luaopen_string
                          : std::string_view(lib) == LUA_TABLIBNAME  ? &luaopen_table
                          : std::string_view(lib) == LUA_MATHLIBNAME ? &luaopen_math
                          : std::string_view(lib) == LUA_UTF8LIBNAME ? &luaopen_utf8
                                                                     : &luaopen_os;
        luaL_requiref(L, lib, open, 1);
        lua_pop(L, 1);
    }
    luaL_requiref(L, LUA_GNAME, &luaopen_base, 1);
    lua_pop(L, 1);
    lua_newtable(L);
    lua_setfield(L, LUA_REGISTRYINDEX, "sqedit.recipes");
    make_env(L, run);
    const int env = lua_gettop(L);
    const auto load = [&](std::string_view code, const std::string& name) -> RecipeResult<void> {
        run.loading = name;
        const std::string chunk = "@" + name;
        if (luaL_loadbufferx(L, code.data(), code.size(), chunk.c_str(), "t") != LUA_OK) {
            std::string why = lua_tostring(L, -1);
            lua_settop(L, env);
            return std::unexpected(RecipeError{"recipe", std::move(why)});
        }
        lua_pushvalue(L, env);
        lua_setupvalue(L, -2, 1);  // _ENV
        if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
            std::string why = lua_tostring(L, -1) != nullptr ? lua_tostring(L, -1) : "an error";
            lua_settop(L, env);
            return std::unexpected(RecipeError{"recipe", std::move(why)});
        }
        return {};
    };
    if (auto done = load({shipped_text, sizeof shipped_text}, "shipped"); !done.has_value()) {
        return done;
    }
    for (const std::filesystem::path& file : recipe_files(run.root)) {
        std::ifstream in(file, std::ios::binary);
        if (!in) {
            continue;
        }
        const std::string text = read_all(in);
        if (auto done = load(text, file.string()); !done.has_value()) {
            return done;
        }
    }
    return {};
}

}  // namespace

std::vector<std::filesystem::path> recipe_files(const std::filesystem::path& root) {
    std::vector<std::filesystem::path> out;
    std::filesystem::path person = person_folder();
    if (!person.empty()) {
        person /= "refactors.lua";
    }
    std::error_code ec;
    if (!person.empty() && std::filesystem::is_regular_file(person, ec)) {
        out.push_back(person);
    }
    if (const auto own = root / "refactors.lua"; std::filesystem::is_regular_file(own, ec)) {
        out.push_back(own);
    }
    return out;
}

RecipeResult<std::vector<RecipeInfo>> list_recipes(const std::filesystem::path& root) {
    State state;
    Run run{.root = root};
    if (auto done = load_all(state.L, run); !done.has_value()) {
        return std::unexpected(done.error());
    }
    std::ranges::sort(run.recipes, {}, &RecipeInfo::name);
    return std::move(run.recipes);
}

RecipeResult<RecipePlan> plan_recipe(const std::filesystem::path& root, std::string_view name,
                                     std::span<const std::string> args) {
    State state;
    Run run{.root = root};
    lua_State* L = state.L;
    if (auto done = load_all(L, run); !done.has_value()) {
        return std::unexpected(done.error());
    }
    const auto info = std::ranges::find(run.recipes, name, &RecipeInfo::name);
    if (info == run.recipes.end()) {
        return std::unexpected(RecipeError{"no_recipe", std::format("no recipe '{}'", name)});
    }
    if (args.size() != info->args.size()) {
        std::string wanted;
        for (const std::string& a : info->args) {
            wanted += std::format(" {}", a);
        }
        return std::unexpected(RecipeError{
            "args", std::format("recipe {} takes {} arguments:{}", name, info->args.size(), wanted)});
    }
    lua_getfield(L, LUA_REGISTRYINDEX, "sqedit.recipes");
    lua_getfield(L, -1, std::string(name).c_str());
    lua_getfield(L, -1, "run");
    for (const std::string& a : args) {
        lua_pushlstring(L, a.data(), a.size());
    }
    if (lua_pcall(L, static_cast<int>(args.size()), 0, 0) != LUA_OK) {
        std::string why = lua_tostring(L, -1) != nullptr ? lua_tostring(L, -1) : "an error";
        return std::unexpected(RecipeError{"recipe", std::format("recipe {}: {}", name, why)});
    }
    RecipePlan plan;
    for (auto& [path, file] : run.open) {
        if (!file.changes.empty()) {
            plan.files.push_back({.path = path, .text = std::move(file.text),
                                  .changes = std::move(file.changes)});
        }
    }
    for (RecipeMove& m : run.moves) {
        plan.moves.push_back(std::move(m));
    }
    return plan;
}

}  // namespace sqedit
