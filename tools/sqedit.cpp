// SPDX-License-Identifier: MIT
//
// sqedit: a text tool built on parsing expression grammars, to replace sed
// and grep in scripts. One command a job:
//
//   sqedit match PATTERN [FILE...]            lines that match (grep)
//   sqedit pick PATTERN [FILE...]             the captures of every match
//   sqedit lines RANGE [FILE...]              a range of lines (2..29, 2.."set -euo")
//   sqedit sub PATTERN REPLACEMENT [FILE...]  every match replaced
//   sqedit wrap PATTERN BEFORE AFTER [FILE...] a line (or --lines N) wrapped
//   sqedit json PATH [FILE]                   a value from JSON, by a dotted path
//   sqedit recipe NAME ARGS...                a refactor recipe (Lua) run
//   sqedit call < request.json                replace.plan, replace.apply,
//                                             recipe.list, recipe.plan (JSON)
//
// A command that changes a file takes --expect N, the number of matches the
// script assumes: a different number fails it, with nothing written. Exit
// status as grep's: 0 matched (or changed as expected), 1 no match or the
// wrong count, 2 a usage, pattern or file error.

import std;
import sq.data;
import sq.text;
import sqedit.grammars;
import sqedit.recipes;

namespace {

using Match = sq::text::PatternMatch;
using sq::text::Pattern;

constexpr std::string_view version = "0.4.0";

constexpr std::string_view usage_text = R"(usage: sqedit COMMAND ARGUMENTS [FILE...]

  match PATTERN [FILE...]              print the lines that match
      -o  only the matches   -c  count them   -q  print nothing
      -v  lines that do not  -n  line numbers
  pick PATTERN [FILE...]               print the captures of every match, one
                                       match a line, tab-separated (the match
                                       itself when the pattern captures nothing)
  lines RANGE [FILE...]                print lines: 2..29, 5, 3.., ..$,
                                       2.."set -euo" (to the first line after 2
                                       that starts with the pattern)
  sub PATTERN REPLACEMENT [FILE...]    replace every match; in REPLACEMENT,
                                       {name} is a named capture, {1}.. the
                                       captures in order, {0} the match, {{ }}
                                       braces, \n a newline, \t a tab, \\ a
                                       backslash
  wrap PATTERN BEFORE AFTER [FILE...]  put BEFORE above each matching line and
                                       AFTER below it (or below --lines N lines)
  json PATH [FILE]                     the value at a dotted path
                                       (consumers.sqterm.key, items.0): a string
                                       as itself, anything else as JSON

  recipe NAME ARGS...                  run a refactor recipe here: its changes
                                       printed (--in-place: made, every file or
                                       none); --list: the recipes there are
                                       (sqedit's, ~/.config/sqide/refactors.lua,
                                       ./refactors.lua)
  call                                 one JSON request on standard input
                                       (replace.plan, replace.apply, recipe.list,
                                       recipe.plan), one JSON response out: the
                                       SDK's tool protocol
  describe                             what call can be asked, as JSON

  -x           match, pick, sub: the pattern must match the whole line
               (or, with --whole, the whole file), as grep -x
  -F           the pattern is literal text
  -g GRAMMAR   rules a pattern may call: a .peg file, or one sqedit ships
               (c, cpp, ini, json)
  --whole      match across the whole file, not line by line
  --in-place   sub, wrap: change the files (each written beside, then renamed)
  --expect N   sub, wrap: fail, writing nothing, unless there are N matches
               in each file
  --lines N    wrap: wrap N lines from the matching one (default 1)
  --strict     a file that is not valid UTF-8 is an error

Patterns are parsing expression grammars, as LPeg's re module writes them:
"text" 'text' . [a-z] [^"] p q  p / q  p* p+ p?  &p !p  (p)  {p}  {:name: p :}
{~ p ~}  p -> 'text'  name <- p  %nl %s %d %w %a %l %u %x %p %c %g (%S ... not).
Exit status: 0 matched, 1 no match or not --expect, 2 an error.
)";

struct Failure {
    int status;
    std::string message;
};

[[noreturn]] void fail(std::string message, int status = 2) { throw Failure{status, std::move(message)}; }

struct Options {
    bool literal = false, whole = false, in_place = false, strict = false;
    bool only = false, count = false, quiet = false, invert = false, full_line = false, numbers = false;
    std::optional<std::size_t> expect;
    std::size_t wrap_lines = 1;
    std::vector<sq::text::PatternGrammar> grammars;
    std::vector<std::string> args;  ///< positional, after the command
};

std::size_t number(std::string_view option, std::string_view text) {
    std::size_t n = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
    if (ec != std::errc() || end != text.data() + text.size()) fail(std::format("{} takes a number, not '{}'", option, text));
    return n;
}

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

std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) fail(std::format("{}: cannot read it", path));
    return read_all(in);
}

std::string read_stdin() { return std::string(std::istreambuf_iterator<char>(std::cin), {}); }

sq::text::PatternGrammar grammar(const std::string& name) {
    std::string text;
    std::string shown = name;
    const auto shipped = std::ranges::find(sqedit::shipped_grammars(), std::string_view(name), &sqedit::ShippedGrammar::name);
    if (shipped != sqedit::shipped_grammars().end() && name.find('/') == std::string::npos && !name.ends_with(".peg")) {
        text = std::string(shipped->text);
        shown = name + ".peg";
    } else {
        text = read_file(name);
    }
    auto g = sq::text::load_pattern_grammar(shown, text);
    if (!g.has_value()) {
        const sq::text::PatternPlace at = sq::text::pattern_place(g.error(), text);
        fail(std::format("{}:{}:{}: {}", shown, at.line, at.column, g.error().what()));
    }
    return std::move(*g);
}

Options parse(std::span<const std::string_view> args) {
    Options o;
    bool options = true;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const auto value = [&]() -> std::string_view {
            if (i + 1 >= args.size()) fail(std::format("{} needs a value", a));
            return args[++i];
        };
        if (!options || a.size() < 2 || a[0] != '-') {
            o.args.emplace_back(a);
        } else if (a == "--") {
            options = false;
        } else if (a == "-F") {
            o.literal = true;
        } else if (a == "--whole") {
            o.whole = true;
        } else if (a == "--in-place") {
            o.in_place = true;
        } else if (a == "--strict") {
            o.strict = true;
        } else if (a == "--expect") {
            o.expect = number(a, value());
        } else if (a == "--lines") {
            o.wrap_lines = number(a, value());
            if (o.wrap_lines == 0) fail("--lines takes a number of 1 or more");
        } else if (a == "-g") {
            o.grammars.push_back(grammar(std::string(value())));
        } else if (a.size() >= 2 && a[0] == '-' && a[1] != '-') {
            for (const char c : a.substr(1)) {
                switch (c) {
                    case 'o': o.only = true; break;
                    case 'c': o.count = true; break;
                    case 'q': o.quiet = true; break;
                    case 'v': o.invert = true; break;
                    case 'x': o.full_line = true; break;
                    case 'n': o.numbers = true; break;
                    case 'F': o.literal = true; break;
                    default: fail(std::format("no option -{}", c));
                }
            }
        } else {
            fail(std::format("no option {}", a));
        }
    }
    return o;
}

Pattern compile(const Options& o, std::string_view source, bool to_end = false) {
    if (o.literal) return Pattern::literal(source, {.to_end = to_end});
    auto p = Pattern::compile(source, o.grammars, {.to_end = to_end});
    if (!p.has_value()) {
        // A compile error is in the pattern or in one of the grammars (-g).
        const sq::text::PatternPlace at = sq::text::pattern_place(p.error(), source, o.grammars);
        const std::string_view where = at.text == 0 ? std::string_view("pattern") : o.grammars[at.text - 1].name;
        fail(std::format("{}:{}:{}: {}", where, at.line, at.column, p.error().what()));
    }
    return std::move(*p);
}

std::optional<Match> find(const Pattern& p, std::string_view s, std::size_t from) {
    auto m = p.find(s, from);
    if (!m.has_value()) fail(std::format("pattern: {}", m.error().what()));
    return std::move(*m);
}

std::optional<Match> match_at(const Pattern& p, std::string_view s, std::size_t at) {
    auto m = p.match(s, at);
    if (!m.has_value()) fail(std::format("pattern: {}", m.error().what()));
    return std::move(*m);
}

/// Every match in `s`, one after another; an empty match moves on a
/// character, so none is found twice.
std::vector<Match> all_matches(const Pattern& p, std::string_view s) {
    std::vector<Match> out;
    std::size_t at = 0;
    while (at <= s.size()) {
        auto m = find(p, s, at);
        if (!m) break;
        at = m->end > m->begin ? m->end : m->end + (m->end < s.size() ? sq::text::decode_utf8(s, m->end).second : 1);
        out.push_back(std::move(*m));
    }
    return out;
}

/// The matches a command acts on: every one, or with -x the one that is the
/// whole subject (the pattern compiled to reach its end).
std::vector<Match> matches(const Options& o, const Pattern& p, std::string_view s) {
    if (!o.full_line) return all_matches(p, s);
    std::vector<Match> out;
    if (auto m = match_at(p, s, 0)) out.push_back(std::move(*m));
    return out;
}

/// A file split into lines, without their newlines; whether the last had one.
struct Lines {
    std::vector<std::string_view> lines;
    bool final_newline = false;
};

Lines split(std::string_view text) {
    Lines l;
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t nl = text.find('\n', at);
        if (nl == std::string_view::npos) {
            l.lines.push_back(text.substr(at));
            return l;
        }
        l.lines.push_back(text.substr(at, nl - at));
        at = nl + 1;
    }
    l.final_newline = !text.empty();
    return l;
}

std::string join(const std::vector<std::string>& lines, bool final_newline) {
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        out += lines[i];
        if (i + 1 < lines.size() || final_newline) out += '\n';
    }
    return out;
}

bool valid_utf8(std::string_view s) {
    for (std::size_t i = 0; i < s.size();) {
        const auto [cp, n] = sq::text::decode_utf8(s, i);
        if (cp == sq::text::invalid_code_point) return false;
        i += n;
    }
    return true;
}

/// The inputs: each file named, or standard input.
struct Input {
    std::string name;
    std::string text;
};

std::vector<Input> inputs(const Options& o, std::span<const std::string> files) {
    std::vector<Input> in;
    if (files.empty()) {
        if (o.in_place) fail("--in-place needs a file to change");
        in.push_back({"(standard input)", read_stdin()});
    }
    for (const std::string& f : files) in.push_back({f, read_file(f)});
    if (o.strict) {
        for (const Input& i : in) {
            if (!valid_utf8(i.text)) fail(std::format("{}: not valid UTF-8 (--strict)", i.name));
        }
    }
    return in;
}

void out(std::string_view s) { std::cout.write(s.data(), static_cast<std::streamsize>(s.size())); }

/// A replacement's error, where it is: "replacement:1:4: what".
[[noreturn]] void replacement_failed(const sq::text::PatternError& e, std::string_view text) {
    const sq::text::TextPlace at = sq::text::text_place(text, e.at);
    fail(std::format("replacement:{}:{}: {}", at.line, at.column, e.what()));
}

/// Writes `text` over `path`: beside it first, then renamed over it.
void write_over(const std::string& path, const std::string& text) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto perms = fs::status(path, ec).permissions();
    const std::string part = path + ".sqedit-part";
    {
        std::ofstream o(part, std::ios::binary | std::ios::trunc);
        o.write(text.data(), static_cast<std::streamsize>(text.size()));
        o.flush();
        if (!o) {
            fs::remove(part, ec);
            fail(std::format("{}: cannot write it", path));
        }
    }
    if (!ec) fs::permissions(part, perms, ec);
    fs::rename(part, path, ec);
    if (ec) {
        fs::remove(part, ec);
        fail(std::format("{}: cannot replace it", path));
    }
}

/// A changed text for each input, its count checked against --expect;
/// then written (--in-place) or printed. Nothing is written when any
/// file's count is not what was expected.
int finish(const Options& o, const std::vector<Input>& in, const std::vector<std::string>& changed,
           const std::vector<std::size_t>& counts) {
    bool short_of = false;
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (o.expect && counts[i] != *o.expect) {
            std::cerr << std::format("sqedit: {}: {} match{}, expected {}\n", in[i].name, counts[i], counts[i] == 1 ? "" : "es", *o.expect);
            short_of = true;
        }
    }
    if (short_of) return 1;
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (o.in_place) {
            if (changed[i] != in[i].text) write_over(in[i].name, changed[i]);
        } else {
            out(changed[i]);
        }
    }
    return std::ranges::any_of(counts, [](std::size_t c) { return c > 0; }) ? 0 : 1;
}

// --- the commands -----------------------------------------------------------------

int cmd_match(const Options& o) {
    if (o.args.empty()) fail("match needs a PATTERN");
    const Pattern p = compile(o, o.args[0], o.full_line);
    const auto in = inputs(o, std::span(o.args).subspan(1));
    const bool names = in.size() > 1;
    std::size_t total = 0;
    for (const Input& f : in) {
        std::size_t count = 0;
        const auto prefix = [&](std::size_t line) {
            std::string s;
            if (names) s += f.name + ":";
            if (o.numbers) s += std::format("{}:", line);
            return s;
        };
        if (o.whole) {
            for (const Match& m : o.full_line ? std::vector<Match>{} : all_matches(p, f.text)) {
                ++count;
                if (!o.quiet && !o.count) out(std::format("{}{}\n", names ? f.name + ":" : "", std::string_view(f.text).substr(m.begin, m.end - m.begin)));
            }
            if (o.full_line) {
                if (auto m = match_at(p, f.text, 0)) {
                    ++count;
                    if (!o.quiet && !o.count) out(f.text.ends_with('\n') ? f.text : f.text + "\n");
                }
            }
        } else {
            const Lines lines = split(f.text);
            for (std::size_t n = 0; n < lines.lines.size(); ++n) {
                const std::string_view line = lines.lines[n];
                if (o.only && !o.invert) {
                    for (const Match& m : o.full_line ? std::vector<Match>{} : all_matches(p, line)) {
                        ++count;
                        if (!o.quiet && !o.count) out(std::format("{}{}\n", prefix(n + 1), line.substr(m.begin, m.end - m.begin)));
                    }
                    if (o.full_line && match_at(p, line, 0)) {
                        ++count;
                        if (!o.quiet && !o.count) out(std::format("{}{}\n", prefix(n + 1), line));
                    }
                    continue;
                }
                const bool hit = (o.full_line ? match_at(p, line, 0) : find(p, line, 0)).has_value();
                if (hit == o.invert) continue;
                ++count;
                if (!o.quiet && !o.count) out(std::format("{}{}\n", prefix(n + 1), line));
            }
        }
        if (o.count && !o.quiet) out(names ? std::format("{}:{}\n", f.name, count) : std::format("{}\n", count));
        total += count;
    }
    return total > 0 ? 0 : 1;
}

int cmd_pick(const Options& o) {
    if (o.args.empty()) fail("pick needs a PATTERN");
    const Pattern p = compile(o, o.args[0], o.full_line);
    const auto in = inputs(o, std::span(o.args).subspan(1));
    std::size_t total = 0;
    const auto print = [&](std::string_view s, const Match& m) {
        ++total;
        if (m.captures.empty()) {
            out(s.substr(m.begin, m.end - m.begin));
        } else {
            for (std::size_t i = 0; i < m.captures.size(); ++i) {
                if (i) out("\t");
                out(m.captures[i].value);
            }
        }
        out("\n");
    };
    for (const Input& f : in) {
        if (o.whole) {
            for (const Match& m : matches(o, p, f.text)) print(f.text, m);
        } else {
            for (const std::string_view line : split(f.text).lines) {
                for (const Match& m : matches(o, p, line)) print(line, m);
            }
        }
    }
    return total > 0 ? 0 : 1;
}

/// One end of a RANGE: a line number, $ (the last), or a pattern the line
/// starts with.
struct Bound {
    std::optional<std::size_t> number;
    bool last = false;
    std::optional<Pattern> pattern;
};

Bound bound(const Options& o, std::string_view text) {
    Bound b;
    if (text == "$") {
        b.last = true;
    } else if (!text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; })) {
        b.number = number("a range", text);
        if (*b.number == 0) fail("lines are numbered from 1");
    } else {
        b.pattern = compile(o, text);
    }
    return b;
}

int cmd_lines(const Options& o) {
    if (o.args.empty()) fail("lines needs a RANGE: 2..29, 5, 3.., ..$, 2..\"set -euo\"");
    const std::string_view range = o.args[0];
    const std::size_t dots = range.find("..");
    const bool span_given = dots != std::string_view::npos;
    const std::string_view from_text = span_given ? range.substr(0, dots) : range;
    const std::string_view to_text = span_given ? range.substr(dots + 2) : range;
    if (!span_given && from_text.empty()) fail("lines needs a RANGE");
    const std::optional<Bound> from = from_text.empty() ? std::nullopt : std::optional(bound(o, from_text));
    const std::optional<Bound> to = to_text.empty() ? std::nullopt : std::optional(bound(o, to_text));
    std::size_t printed = 0;
    for (const Input& f : inputs(o, std::span(o.args).subspan(1))) {
        const Lines lines = split(f.text);
        const std::size_t n = lines.lines.size();
        const auto starts = [&](const Pattern& p, std::size_t i) { return match_at(p, lines.lines[i], 0).has_value(); };
        // The first line: its number, or the first that starts with the pattern.
        std::size_t first = 0;
        if (from) {
            if (from->number) first = *from->number - 1;
            else if (from->last) first = n == 0 ? 0 : n - 1;
            else {
                first = n;
                for (std::size_t i = 0; i < n; ++i) {
                    if (starts(*from->pattern, i)) {
                        first = i;
                        break;
                    }
                }
            }
        }
        if (first >= n) continue;
        // The last: its number, $, or the first line after the first that starts with the pattern.
        std::size_t last = n - 1;
        if (to) {
            if (to->number) last = std::min(*to->number - 1, n - 1);
            else if (to->pattern) {
                const std::size_t search = span_given ? first + 1 : first;
                last = n - 1;
                for (std::size_t i = search; i < n; ++i) {
                    if (starts(*to->pattern, i)) {
                        last = i;
                        break;
                    }
                }
            }
        }
        if (!span_given) last = first;
        for (std::size_t i = first; i <= last && i < n; ++i) {
            out(lines.lines[i]);
            out("\n");
            ++printed;
        }
    }
    return printed > 0 ? 0 : 1;
}

int cmd_sub(const Options& o) {
    if (o.args.size() < 2) fail("sub needs a PATTERN and a REPLACEMENT");
    const Pattern p = compile(o, o.args[0], o.full_line);
    const std::string_view text = o.args[1];
    auto replacement = sq::text::Replacement::compile(text);
    if (!replacement.has_value()) replacement_failed(replacement.error(), text);
    const auto in = inputs(o, std::span(o.args).subspan(2));
    std::vector<std::string> changed;
    std::vector<std::size_t> counts;
    const auto substitute = [&](std::string_view s, std::size_t& count) {
        std::string r;
        std::size_t at = 0;
        for (const Match& m : matches(o, p, s)) {
            r += s.substr(at, m.begin - at);
            if (auto made = replacement->expand(s, m, r); !made.has_value()) replacement_failed(made.error(), text);
            at = m.end;
            ++count;
        }
        r += s.substr(at);
        return r;
    };
    for (const Input& f : in) {
        std::size_t count = 0;
        if (o.whole) {
            changed.push_back(substitute(f.text, count));
        } else {
            const Lines lines = split(f.text);
            std::vector<std::string> result;
            for (const std::string_view line : lines.lines) result.push_back(substitute(line, count));
            changed.push_back(join(result, lines.final_newline));
        }
        counts.push_back(count);
    }
    return finish(o, in, changed, counts);
}

int cmd_wrap(const Options& o) {
    if (o.args.size() < 3) fail("wrap needs a PATTERN, the line to put BEFORE and the line to put AFTER");
    if (o.whole) fail("wrap works on lines: --whole does not apply");
    const Pattern p = compile(o, o.args[0]);
    const std::string& before = o.args[1];
    const std::string& after = o.args[2];
    const auto in = inputs(o, std::span(o.args).subspan(3));
    std::vector<std::string> changed;
    std::vector<std::size_t> counts;
    for (const Input& f : in) {
        const Lines lines = split(f.text);
        std::vector<std::string> result;
        std::size_t count = 0;
        for (std::size_t i = 0; i < lines.lines.size();) {
            if (!find(p, lines.lines[i], 0)) {
                result.emplace_back(lines.lines[i++]);
                continue;
            }
            ++count;
            result.push_back(before);
            const std::size_t end = std::min(i + o.wrap_lines, lines.lines.size());
            for (; i < end; ++i) result.emplace_back(lines.lines[i]);
            result.push_back(after);
        }
        changed.push_back(join(result, lines.final_newline || (count > 0 && lines.lines.empty())));
        counts.push_back(count);
    }
    return finish(o, in, changed, counts);
}

int cmd_json(const Options& o) {
    if (o.args.empty()) fail("json needs a PATH: name, or name.name, or name.0");
    if (o.args.size() > 2) fail("json reads one file");
    const auto in = inputs(o, std::span(o.args).subspan(1));
    auto parsed = sq::data::parse_json(in[0].text);
    if (!parsed) fail(std::format("{}: not JSON: {}", in[0].name, parsed.error.message));
    const sq::data::JsonValue* v = &parsed.value;
    const std::string_view path = o.args[0];
    for (std::size_t at = 0; at <= path.size();) {
        std::size_t dot = path.find('.', at);
        if (dot == std::string_view::npos) dot = path.size();
        const std::string_view key = path.substr(at, dot - at);
        if (key.empty()) fail(std::format("'{}' is not a path: an empty name", path));
        if (v->object_if()) {
            v = v->find(key);
        } else if (const auto* list = v->array_if()) {
            std::size_t i = 0;
            const auto [end, ec] = std::from_chars(key.data(), key.data() + key.size(), i);
            v = ec == std::errc() && end == key.data() + key.size() && i < list->size() ? &(*list)[i] : nullptr;
        } else {
            v = nullptr;
        }
        if (!v) return 1;
        at = dot + 1;
    }
    if (const std::string* s = v->string_if()) {
        out(*s);
    } else {
        auto text = sq::data::write_json(*v);
        if (!text) fail(text.error.message);
        out(text.text);
    }
    out("\n");
    return 0;
}

// ---- call and describe: the SDK's tool protocol ---------------------------
//
// One JSON request on standard input, one JSON response on standard output
// (squared's docs/developer/sdk-tools.md). A refactor plans its changes with
// replace.plan, shows them, then makes them with replace.apply, which writes
// every file or none.

using sq::data::JsonValue;

/// Why a call failed: a short stable code, for programs, and a sentence.
struct CallFailure {
    std::string code;
    std::string message;
};

[[noreturn]] void refuse(std::string code, std::string message) { throw CallFailure{std::move(code), std::move(message)}; }

const JsonValue* member(const JsonValue& o, std::string_view key) { return o.object_if() ? o.find(key) : nullptr; }

std::string string_arg(const JsonValue& o, std::string_view key, std::string_view where = "") {
    const JsonValue* v = member(o, key);
    const std::string* s = v ? v->string_if() : nullptr;
    if (!s) refuse("args", std::format("{}'{}' must be a string", where, key));
    return *s;
}

bool flag_arg(const JsonValue& o, std::string_view key) {
    const JsonValue* v = member(o, key);
    if (!v) return false;
    const bool* b = v->boolean_if();
    if (!b) refuse("args", std::format("'{}' must be true or false", key));
    return *b;
}

std::optional<std::uint64_t> whole_number(const JsonValue& v) {
    if (const auto* u = v.unsigned_integer_if()) return *u;
    if (const auto* i = v.signed_integer_if(); i && *i >= 0) return static_cast<std::uint64_t>(*i);
    return std::nullopt;
}

std::uint64_t number_arg(const JsonValue& o, std::string_view key, std::string_view where) {
    const JsonValue* v = member(o, key);
    const auto n = v ? whole_number(*v) : std::nullopt;
    if (!n) refuse("args", std::format("{}'{}' must be a whole number", where, key));
    return *n;
}

const JsonValue::Array& array_arg(const JsonValue& o, std::string_view key, std::string_view where = "") {
    const JsonValue* v = member(o, key);
    const JsonValue::Array* a = v ? v->array_if() : nullptr;
    if (!a) refuse("args", std::format("{}'{}' must be a list", where, key));
    return *a;
}

std::string hex(std::uint64_t n) { return std::format("{:016x}", n); }

std::string call_read(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) refuse("unreadable", std::format("{}: cannot read it", path));
    return read_all(in);
}

/// The pattern and replacement a plan reads, or the call's failure.
struct Plan {
    Pattern pattern;
    sq::text::Replacement replacement;
    bool whole;
};

Plan plan_from(const JsonValue& args) {
    const std::string source = string_arg(args, "pattern");
    const std::string with = string_arg(args, "replacement");
    std::vector<sq::text::PatternGrammar> grammars;
    if (member(args, "grammars")) {
        for (const JsonValue& g : array_arg(args, "grammars")) {
            const std::string* name = g.string_if();
            if (!name) refuse("args", "'grammars' must list names or .peg files");
            try {
                grammars.push_back(grammar(*name));
            } catch (const Failure& f) {
                refuse("grammar", f.message);
            }
        }
    }
    std::optional<Pattern> p;
    if (flag_arg(args, "literal")) {
        p = Pattern::literal(source);
    } else {
        auto compiled = Pattern::compile(source, grammars);
        if (!compiled.has_value()) {
            const sq::text::PatternPlace at = sq::text::pattern_place(compiled.error(), source, grammars);
            const std::string_view where = at.text == 0 ? std::string_view("pattern") : grammars[at.text - 1].name;
            refuse("pattern", std::format("{}:{}:{}: {}", where, at.line, at.column, compiled.error().what()));
        }
        p = std::move(*compiled);
    }
    auto r = sq::text::Replacement::compile(with);
    if (!r.has_value()) {
        const sq::text::TextPlace at = sq::text::text_place(with, r.error().at);
        refuse("replacement", std::format("replacement:{}:{}: {}", at.line, at.column, r.error().what()));
    }
    return Plan{std::move(*p), std::move(*r), flag_arg(args, "whole")};
}

std::vector<std::string> files_arg(const JsonValue& args) {
    std::vector<std::string> files;
    for (const JsonValue& f : array_arg(args, "files")) {
        const std::string* path = f.string_if();
        if (!path) refuse("args", "'files' must list paths");
        files.push_back(*path);
    }
    if (files.empty()) refuse("args", "'files' must list at least one file");
    return files;
}

/// A file's planned changes as replace.plan gives them (and recipe.plan):
/// where each is, what it takes out and puts in, and the file's stamp.
JsonValue planned_file(std::string_view path, std::string_view text, std::span<const sq::text::TextChange> changes) {
    JsonValue::Array listed;
    for (const sq::text::TextChange& c : changes) {
        const sq::text::TextPlace at = sq::text::text_place(text, static_cast<std::size_t>(c.begin));
        listed.emplace_back(JsonValue::Object{
            {"begin", JsonValue(c.begin)},
            {"end", JsonValue(c.end)},
            {"line", JsonValue(static_cast<std::uint64_t>(at.line))},
            {"column", JsonValue(static_cast<std::uint64_t>(at.column))},
            {"old", JsonValue(text.substr(c.begin, c.end - c.begin))},
            {"new", JsonValue(c.text)},
        });
    }
    const sq::text::TextStamp stamp = sq::text::stamp_of(text);
    return JsonValue::Object{
        {"path", JsonValue(path)},
        {"size", JsonValue(stamp.size)},
        {"hash", JsonValue(hex(stamp.hash))},
        {"changes", JsonValue(std::move(listed))},
    };
}

/// replace.plan: every change a pattern and replacement would make, with
/// each file's stamp, so replace.apply can tell a file that moved on.
JsonValue replace_plan(const JsonValue& args) {
    const Plan plan = plan_from(args);
    JsonValue::Array files;
    std::uint64_t count = 0;
    for (const std::string& path : files_arg(args)) {
        const std::string text = call_read(path);
        auto changes = sq::text::plan_changes(text, plan.pattern, plan.replacement, {.whole = plan.whole});
        if (!changes.has_value()) {
            const sq::text::PatternErrorCode code = changes.error().code;
            const bool in_replacement = code == sq::text::PatternErrorCode::NoSuchCaptureNumber ||
                                        code == sq::text::PatternErrorCode::NoSuchCaptureName;
            refuse(in_replacement ? "replacement" : "pattern", std::format("{}: {}", path, changes.error().what()));
        }
        if (changes->empty()) continue;
        count += changes->size();
        files.push_back(planned_file(path, text, *changes));
    }
    return JsonValue::Object{{"files", JsonValue(std::move(files))}, {"count", JsonValue(count)}};
}

/// A file's part, written beside it, not yet renamed over it.
struct Part {
    std::string path, part;
};

void remove_parts(const std::vector<Part>& parts) {
    std::error_code ec;
    for (const Part& p : parts) std::filesystem::remove(p.part, ec);
}

/// replace.apply: a plan's changes made, every file or none, then its
/// moves (recipe.plan's). A file that is not the one planned for (its size
/// or hash), changes out of order or out of range, a count that is not the
/// plan's, or a move onto a file that is there, write nothing.
JsonValue replace_apply(const JsonValue& args) {
    namespace fs = std::filesystem;
    struct Made {
        std::string path, text;
    };
    std::vector<Made> made;
    std::uint64_t count = 0;
    static const JsonValue::Array none;
    const JsonValue::Array& listed_files = member(args, "files") ? array_arg(args, "files") : none;
    const JsonValue::Array& listed_moves = member(args, "moves") ? array_arg(args, "moves") : none;
    struct Move {
        std::string from, to;
    };
    std::vector<Move> moves;
    for (const JsonValue& m : listed_moves) {
        Move move{string_arg(m, "from", "each move's "), string_arg(m, "to", "each move's ")};
        std::error_code ec;
        if (!fs::is_regular_file(move.from, ec)) refuse("unreadable", std::format("{}: no such file to move; nothing was written", move.from));
        if (fs::exists(move.to, ec) || std::ranges::contains(moves, move.to, &Move::to))
            refuse("exists", std::format("{}: a file is there already; nothing was written", move.to));
        moves.push_back(std::move(move));
    }
    for (const JsonValue& f : listed_files) {
        const std::string path = string_arg(f, "path", "each file's ");
        if (std::ranges::contains(made, path, &Made::path)) refuse("args", std::format("{} is listed twice", path));
        sq::text::TextStamp planned{.size = number_arg(f, "size", "each file's ")};
        const std::string hash = string_arg(f, "hash", "each file's ");
        const auto [end, ec] = std::from_chars(hash.data(), hash.data() + hash.size(), planned.hash, 16);
        if (ec != std::errc() || end != hash.data() + hash.size() || hash.size() != 16)
            refuse("args", std::format("{}: 'hash' must be 16 hex digits, as replace.plan gives it", path));
        std::vector<sq::text::TextChange> changes;
        for (const JsonValue& c : array_arg(f, "changes", "each file's ")) {
            changes.push_back({.begin = number_arg(c, "begin", "each change's "),
                               .end = number_arg(c, "end", "each change's "),
                               .text = string_arg(c, "new", "each change's ")});
        }
        const std::string text = call_read(path);
        auto changed = sq::text::apply_changes(text, planned, changes);
        if (!changed.has_value()) {
            using enum sq::text::ChangeErrorCode;
            const sq::text::ChangeErrorCode code = changed.error().code;
            const std::string_view word = code == Changed ? "changed" : code == OutOfRange ? "out_of_range" : "overlapping";
            refuse(std::string(word), std::format("{}: {}; nothing was written", path, changed.error().what()));
        }
        count += changes.size();
        made.push_back({path, std::move(*changed)});
    }
    if (made.empty() && moves.empty()) refuse("args", "'files' or 'moves' must list at least one");
    if (const JsonValue* expected = member(args, "count")) {
        const auto n = whole_number(*expected);
        if (!n) refuse("args", "'count' must be a whole number");
        if (*n != count)
            refuse("count", std::format("the plan has {} changes, not the {} expected; nothing was written", count, *n));
    }
    // Every file is written beside itself first; only when all are written
    // is any renamed over its file.
    std::vector<Part> parts;
    for (const Made& m : made) {
        std::error_code ec;
        const auto perms = fs::status(m.path, ec).permissions();
        Part p{m.path, m.path + ".sqedit-part"};
        std::ofstream o(p.part, std::ios::binary | std::ios::trunc);
        o.write(m.text.data(), static_cast<std::streamsize>(m.text.size()));
        o.flush();
        const bool written = static_cast<bool>(o);
        o.close();
        parts.push_back(p);
        if (!written) {
            remove_parts(parts);
            refuse("unwritable", std::format("{}: cannot write beside it; nothing was written", m.path));
        }
        if (!ec) fs::permissions(p.part, perms, ec);
    }
    JsonValue::Array written;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        std::error_code ec;
        fs::rename(parts[i].part, parts[i].path, ec);
        if (ec) {
            remove_parts(std::vector(parts.begin() + static_cast<std::ptrdiff_t>(i), parts.end()));
            std::string done;
            for (const JsonValue& w : written) done += std::format(" {}", *w.string_if());
            refuse("unwritable", std::format("{}: cannot replace it; {}", parts[i].path,
                                             written.empty() ? std::string("nothing was written")
                                                             : std::format("already written:{}", done)));
        }
        written.emplace_back(parts[i].path);
    }
    JsonValue::Array moved;
    for (const Move& m : moves) {
        std::error_code ec;
        if (const fs::path dir = fs::path(m.to).parent_path(); !dir.empty()) fs::create_directories(dir, ec);
        if (!ec) fs::rename(m.from, m.to, ec);
        if (ec) {
            refuse("unwritable", std::format("{}: cannot move it to {}; {}", m.from, m.to,
                                             written.empty() && moved.empty() ? std::string("nothing else was done")
                                                                               : std::string("the changes before it were made")));
        }
        moved.emplace_back(JsonValue::Object{{"from", JsonValue(m.from)}, {"to", JsonValue(m.to)}});
    }
    JsonValue::Object result{{"files", JsonValue(std::move(written))}, {"count", JsonValue(count)}};
    if (!moves.empty()) result.emplace("moves", JsonValue(std::move(moved)));
    return result;
}

/// The workspace a recipe call is for: 'root', or where sqedit runs.
std::filesystem::path root_arg(const JsonValue& args) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path root = member(args, "root") ? fs::path(string_arg(args, "root")) : fs::current_path(ec);
    if (ec || !fs::is_directory(root, ec)) refuse("args", std::format("{}: not a folder", root.string()));
    return root;
}

/// recipe.list: the refactors a workspace has, sqedit's own first.
JsonValue recipe_list(const JsonValue& args) {
    auto listed = sqedit::list_recipes(root_arg(args));
    if (!listed) refuse(listed.error().code, listed.error().message);
    JsonValue::Array recipes;
    for (const sqedit::RecipeInfo& r : *listed) {
        JsonValue::Array names;
        for (const std::string& a : r.args) names.emplace_back(a);
        recipes.emplace_back(JsonValue::Object{{"name", JsonValue(r.name)},
                                               {"summary", JsonValue(r.summary)},
                                               {"args", JsonValue(std::move(names))},
                                               {"from", JsonValue(r.from)}});
    }
    return JsonValue::Object{{"recipes", JsonValue(std::move(recipes))}};
}

/// recipe.plan: a recipe run, its changes planned as replace.plan plans
/// them (paths under 'root'), with the files it moves.
JsonValue recipe_plan(const JsonValue& args) {
    const std::filesystem::path root = root_arg(args);
    const std::string name = string_arg(args, "name");
    std::vector<std::string> given;
    if (member(args, "args")) {
        for (const JsonValue& a : array_arg(args, "args")) {
            const std::string* s = a.string_if();
            if (!s) refuse("args", "'args' must list strings");
            given.push_back(*s);
        }
    }
    auto plan = sqedit::plan_recipe(root, name, given);
    if (!plan) refuse(plan.error().code, plan.error().message);
    JsonValue::Array files;
    std::uint64_t count = 0;
    for (const sqedit::RecipeFile& f : plan->files) {
        count += f.changes.size();
        files.push_back(planned_file((root / f.path).string(), f.text, f.changes));
    }
    JsonValue::Array moves;
    for (const sqedit::RecipeMove& m : plan->moves) {
        moves.emplace_back(JsonValue::Object{{"from", JsonValue((root / m.from).string())},
                                             {"to", JsonValue((root / m.to).string())}});
    }
    return JsonValue::Object{{"files", JsonValue(std::move(files))},
                             {"moves", JsonValue(std::move(moves))},
                             {"count", JsonValue(count)}};
}

std::string json_text(const JsonValue& v) {
    auto text = sq::data::write_json(v);
    if (!text) return R"({"sq":1,"ok":false,"error":{"code":"internal","message":"the response could not be written"}})";
    return text.text;
}

int respond_error(std::string_view code, std::string_view message, int status) {
    out(json_text(JsonValue::Object{
        {"sq", JsonValue(std::uint64_t{1})},
        {"ok", JsonValue(false)},
        {"error", JsonValue(JsonValue::Object{{"code", JsonValue(code)}, {"message", JsonValue(message)}})},
    }));
    out("\n");
    return status;
}

int cmd_call() {
    const std::string request = read_stdin();
    auto parsed = sq::data::parse_json(request);
    if (!parsed) return respond_error("request", std::format("the request is not JSON: {}", parsed.error.message), 2);
    const JsonValue& r = parsed.value;
    if (!r.object_if()) return respond_error("request", "the request is not a JSON object", 2);
    const JsonValue* sq_version = member(r, "sq");
    if (!sq_version || whole_number(*sq_version) != 1u) return respond_error("version", "sqedit speaks version 1 (\"sq\": 1)", 1);
    const JsonValue* command = member(r, "command");
    const std::string* name = command ? command->string_if() : nullptr;
    if (!name) return respond_error("request", "the request has no \"command\"", 2);
    static const JsonValue no_args = JsonValue::Object{};
    const JsonValue* args = member(r, "args");
    if (!args || args->is_null()) args = &no_args;
    if (!args->object_if()) return respond_error("args", "\"args\" must be an object", 1);
    try {
        JsonValue result;
        if (*name == "replace.plan") result = replace_plan(*args);
        else if (*name == "replace.apply") result = replace_apply(*args);
        else if (*name == "recipe.list") result = recipe_list(*args);
        else if (*name == "recipe.plan") result = recipe_plan(*args);
        else return respond_error("command", std::format("no command '{}' (replace.plan, replace.apply, recipe.list, recipe.plan; sqedit describe)", *name), 1);
        out(json_text(JsonValue::Object{{"sq", JsonValue(std::uint64_t{1})}, {"ok", JsonValue(true)}, {"result", std::move(result)}}));
        out("\n");
        return 0;
    } catch (const CallFailure& f) {
        return respond_error(f.code, f.message, 1);
    }
}

JsonValue arg(std::string_view type, bool required) {
    return JsonValue::Object{{"type", JsonValue(type)}, {"required", JsonValue(required)}};
}

int cmd_describe() {
    using O = JsonValue::Object;
    const JsonValue plan = O{
        {"summary", JsonValue("every change a pattern and replacement would make, each file stamped")},
        {"args", JsonValue(O{{"pattern", arg("string", true)},
                             {"replacement", arg("string", true)},
                             {"files", arg("array", true)},
                             {"grammars", arg("array", false)},
                             {"whole", arg("boolean", false)},
                             {"literal", arg("boolean", false)}})},
        {"result", JsonValue(O{{"type", JsonValue("object")}})},
    };
    const JsonValue apply = O{
        {"summary", JsonValue("a plan's changes made, every file or none")},
        {"args", JsonValue(O{{"files", arg("array", false)}, {"moves", arg("array", false)}, {"count", arg("integer", false)}})},
        {"result", JsonValue(O{{"type", JsonValue("object")}})},
    };
    const JsonValue list = O{
        {"summary", JsonValue("the refactor recipes a workspace has: sqedit's, the person's, the workspace's")},
        {"args", JsonValue(O{{"root", arg("string", false)}})},
        {"result", JsonValue(O{{"type", JsonValue("object")}})},
    };
    const JsonValue recipe = O{
        {"summary", JsonValue("a recipe run: its changes planned as replace.plan's, with the files it moves")},
        {"args", JsonValue(O{{"root", arg("string", false)}, {"name", arg("string", true)}, {"args", arg("array", false)}})},
        {"result", JsonValue(O{{"type", JsonValue("object")}})},
    };
    out(json_text(O{
        {"sq", JsonValue(std::uint64_t{1})},
        {"tool", JsonValue("sqedit")},
        {"version", JsonValue(version)},
        {"speaks", JsonValue(JsonValue::Array{JsonValue(std::uint64_t{1})})},
        {"commands", JsonValue(O{{"replace.plan", plan}, {"replace.apply", apply}, {"recipe.list", list}, {"recipe.plan", recipe}})},
    }));
    out("\n");
    return 0;
}


/// sqedit recipe [--list] [--in-place] NAME ARGS...: a recipe run in the
/// folder sqedit runs in; its changes printed, or (--in-place) made.
int cmd_recipe(std::span<const std::string_view> args) {
    bool list = false, in_place = false;
    std::vector<std::string> rest;
    for (const std::string_view a : args) {
        if (a == "--list") list = true;
        else if (a == "--in-place") in_place = true;
        else rest.emplace_back(a);
    }
    try {
        if (list) {
            const JsonValue listed = recipe_list(JsonValue::Object{});
            for (const JsonValue& r : *member(listed, "recipes")->array_if()) {
                std::string names;
                for (const JsonValue& a : *member(r, "args")->array_if()) names += std::format(" <{}>", *a.string_if());
                out(std::format("{}{}  {} ({})\n", *member(r, "name")->string_if(), names,
                                *member(r, "summary")->string_if(), *member(r, "from")->string_if()));
            }
            return 0;
        }
        if (rest.empty()) {
            std::cerr << "sqedit: recipe NAME ARGS... (sqedit recipe --list)\n";
            return 2;
        }
        JsonValue::Array given;
        for (std::size_t i = 1; i < rest.size(); ++i) given.emplace_back(rest[i]);
        JsonValue plan = recipe_plan(JsonValue::Object{{"root", JsonValue(".")}, {"name", JsonValue(rest[0])},
                                                       {"args", JsonValue(std::move(given))}});
        const JsonValue::Array& files = *member(plan, "files")->array_if();
        const JsonValue::Array& moves = *member(plan, "moves")->array_if();
        auto shown = [](std::string_view path) { return path.starts_with("./") ? path.substr(2) : path; };
        for (const JsonValue& f : files) {
            const std::string_view path = shown(*member(f, "path")->string_if());
            for (const JsonValue& c : *member(f, "changes")->array_if()) {
                out(std::format("{}:{}:{}: {} -> {}\n", path, *whole_number(*member(c, "line")),
                                *whole_number(*member(c, "column")), json_text(*member(c, "old")),
                                json_text(*member(c, "new"))));
            }
        }
        for (const JsonValue& m : moves)
            out(std::format("{} -> {}\n", shown(*member(m, "from")->string_if()), shown(*member(m, "to")->string_if())));
        if (files.empty() && moves.empty()) {
            std::cerr << "sqedit: the recipe changes nothing\n";
            return 1;
        }
        if (in_place) (void)replace_apply(plan);
        return 0;
    } catch (const CallFailure& f) {
        std::cout.flush();
        std::cerr << "sqedit: " << f.message << "\n";
        return f.code == "no_recipe" || f.code == "args" ? 2 : 1;
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string_view> args(argv + 1, argv + argc);
    if (args.empty() || args[0] == "-h" || args[0] == "--help" || args[0] == "help") {
        out(usage_text);
        return args.empty() ? 2 : 0;
    }
    if (args[0] == "--version") {
        out(std::format("sqedit {}\n", version));
        return 0;
    }
    if (args[0] == "call") return cmd_call();
    if (args[0] == "recipe") return cmd_recipe(std::span(args).subspan(1));
    if (args[0] == "describe") return cmd_describe();
    try {
        const std::string_view command = args[0];
        const Options o = parse(std::span(args).subspan(1));
        int status = 0;
        if (command == "match") status = cmd_match(o);
        else if (command == "pick") status = cmd_pick(o);
        else if (command == "lines") status = cmd_lines(o);
        else if (command == "sub") status = cmd_sub(o);
        else if (command == "wrap") status = cmd_wrap(o);
        else if (command == "json") status = cmd_json(o);
        else fail(std::format("no command '{}' (match, pick, lines, sub, wrap, json; sqedit --help)", command));
        std::cout.flush();
        return status;
    } catch (const Failure& f) {
        std::cout.flush();
        std::cerr << "sqedit: " << f.message << "\n";
        return f.status;
    }
}
