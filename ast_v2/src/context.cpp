#include "context.hpp"

#include "ast.hpp"
#include "resolve.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace hx {
namespace {

using nlohmann::json;

constexpr size_t kNone = static_cast<size_t>(-1);
constexpr int kMaxAnchorsExpanded = 5;    // anchors whose neighbours are added
constexpr int kMaxUsesPerAnchor = 12;     // "used inside" entries per anchor
constexpr int kMaxUsersPerAnchor = 8;     // "used by" entries per anchor
constexpr size_t kMaxNameHits = 6;        // a name defined more often than this is too ambiguous to follow
constexpr size_t kMaxWordHits = 12;       // a word found in more names than this is too common to use
constexpr int kSmallFileLines = 80;       // a file named in the question goes in whole up to this size
constexpr size_t kOverviewFiles = 80;     // above this many files, an overview lists folders instead of files

// Words that say nothing about which code a question is about.
const std::unordered_set<std::string>& stopwords() {
  static const std::unordered_set<std::string> s = {
      "the", "and", "for", "are", "but", "not", "you", "all", "any", "can", "was", "one", "our", "out", "has",
      "had", "his", "her", "its", "who", "how", "why", "what", "when", "where", "which", "does", "did", "doing",
      "done", "this", "that", "these", "those", "with", "from", "into", "onto", "about", "there", "their", "they",
      "them", "then", "than", "have", "been", "being", "will", "would", "could", "should", "shall", "may", "might",
      "must", "make", "makes", "made", "use", "used", "uses", "using", "work", "works", "working", "function",
      "functions", "method", "methods", "class", "classes", "file", "files", "code", "line", "lines", "repo",
      "repository", "project", "defined", "define", "definition", "call", "calls", "called", "explain", "show",
      "tell", "give", "find", "list", "please", "each", "every", "some", "more", "most", "other", "also", "only",
      "just", "like", "such", "here", "implemented", "implementation", "happen", "happens", "get", "gets", "got",
      "way", "ways", "need", "needs", "want", "know", "see", "look", "part", "parts", "thing", "things", "much",
      "many", "very", "well", "into", "over", "under", "after", "before", "while", "between", "through", "same",
      "different", "both", "either", "neither", "yes", "no", "if", "else", "whole", "main", "fit", "fits"};
  return s;
}

// Everyday words that are also common code names (total, items, model, error, data ...). A question
// usually means them in their plain sense, so they pick code only when nothing more specific in the question
// does, or inside a file the question is already about ("the cart total" -> total in cart.py, not
// Ledger::total).
const std::unordered_set<std::string>& generic_words() {
  static const std::unordered_set<std::string> s = {
      "item", "items", "total", "totals", "model", "models", "error", "errors", "data", "value", "values", "result",
      "results", "name", "names", "size", "sizes", "test", "tests", "time", "times", "type", "types", "key", "keys",
      "index", "info", "state", "status", "count", "input", "inputs", "output", "outputs", "number", "numbers",
      "string", "strings", "object", "objects", "default", "defaults", "option", "options", "param", "params",
      "argument", "arguments", "add", "adds", "added", "set", "sets", "run", "runs", "start", "starts", "stop",
      "step", "steps", "load", "loads", "save", "saves", "read", "reads", "write", "writes", "open", "close",
      "print", "prints", "check", "checks", "handle", "handles", "create", "creates", "delete", "deletes", "remove",
      "removes", "update", "updates", "change", "changes", "process", "return", "returns", "raise", "raises", "new",
      "old", "first", "last", "next", "low", "high", "top", "end", "none", "true", "false", "current", "wrong",
      "right", "good", "bad", "simple", "path", "paths", "text", "message", "messages"};
  return s;
}

// The question asks which files do not parse.
bool asks_about_syntax_errors(const std::string& lq) {
  return lq.find("syntax") != std::string::npos || lq.find("parse error") != std::string::npos ||
         lq.find("parsing error") != std::string::npos || lq.find("doesn't parse") != std::string::npos ||
         lq.find("does not parse") != std::string::npos;
}

std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
  return s;
}

bool ident_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// True if `line` contains `name` as a whole word.
bool has_word(const std::string& line, const std::string& name) {
  if (name.empty()) return false;
  for (size_t pos = line.find(name); pos != std::string::npos; pos = line.find(name, pos + 1)) {
    bool left = pos == 0 || !ident_char(line[pos - 1]);
    bool right = pos + name.size() >= line.size() || !ident_char(line[pos + name.size()]);
    if (left && right) return true;
  }
  return false;
}

// "apples" -> "apple", "classes" -> "class", "entries" -> "entry".
std::string singular(const std::string& w) {
  if (w.size() > 4 && w.compare(w.size() - 3, 3, "ies") == 0) return w.substr(0, w.size() - 3) + "y";
  if (w.size() > 4 && (w.compare(w.size() - 4, 4, "sses") == 0 || w.compare(w.size() - 4, 4, "ches") == 0 ||
                       w.compare(w.size() - 4, 4, "shes") == 0 || w.compare(w.size() - 3, 3, "xes") == 0)) {
    return w.substr(0, w.size() - 2);
  }
  if (w.size() > 3 && w.back() == 's' && w[w.size() - 2] != 's') return w.substr(0, w.size() - 1);
  return w;
}

std::string basename(const std::string& p) {
  size_t slash = p.rfind('/');
  return slash == std::string::npos ? p : p.substr(slash + 1);
}

std::string clip(std::string s, size_t n) {
  if (s.size() > n) s = s.substr(0, n) + "...";
  return s;
}

std::string trim(const std::string& s) {
  size_t b = s.find_first_not_of(" \t\r");
  if (b == std::string::npos) return {};
  size_t e = s.find_last_not_of(" \t\r");
  return s.substr(b, e - b + 1);
}

bool is_declaration(const std::string& kind) { return kind == "prototype" || kind == "method_decl"; }

// One thing that could go into the pack.
struct Cand {
  size_t sym = kNone;      // an entry of CommitIndex::syms, or kNone for a line range / outline
  std::string path;        // line ranges and outlines
  int from = 0, to = 0;    // line ranges
  double score = 0;
  std::string section;     // focus | uses | used_by | related | also
  std::string want;        // full | signature | usage | lines | outline | name
  std::string reason;
  std::string used_name;   // usage: the name whose uses are shown
  std::string text;        // hit: the source line
  int order = 0;           // insertion order, so equal scores keep a stable order
};

struct Rendered {
  std::string text;
  std::string level;
  int line = 0, end_line = 0;
};

class Builder {
 public:
  Builder(RepoService& repo, const ContextRequest& req)
      : repo_(repo), req_(req), ci_(repo.symbol_index(req.commit)), snap_(repo.indexed_snapshot(req.commit)),
        res_(repo.resolver(req.commit)) {}

  ContextPack run() {
    find_anchors();
    expand();
    add_time();
    return pack();
  }

 private:
  // ------------------------------------------------------------------ helpers

  const SymEntry& sym(size_t i) const { return ci_->syms[i]; }

  bool indexed(const std::string& path) const {
    auto it = std::lower_bound(snap_->files.begin(), snap_->files.end(), path,
                               [](const SnapshotFile& f, const std::string& p) { return f.path < p; });
    return it != snap_->files.end() && it->path == path;
  }

  // Lines of any text file at the commit, read once per pack; null if it cannot be read.
  const std::vector<std::string>* lines_of(const std::string& path) {
    auto it = lines_.find(path);
    if (it != lines_.end()) return it->second.get();
    std::unique_ptr<std::vector<std::string>> v;
    try {
      v = std::make_unique<std::vector<std::string>>(repo_.file_lines(req_.commit, path));
    } catch (const std::exception&) {
      v = nullptr;
    }
    auto* raw = v.get();
    lines_[path] = std::move(v);
    return raw;
  }

  // The innermost definition covering lines [a, b] of a file (namespaces are too wide to be useful).
  size_t innermost(const std::string& path, int a, int b) const {
    auto it = ci_->by_path.find(path);
    if (it == ci_->by_path.end()) return kNone;
    size_t best = kNone;
    for (size_t i : it->second) {
      const SymEntry& s = sym(i);
      if (s.kind == "namespace" || s.line > a || s.end_line < b) continue;
      if (best == kNone || s.end_line - s.line < sym(best).end_line - sym(best).line ||
          (s.end_line - s.line == sym(best).end_line - sym(best).line && s.line >= sym(best).line)) {
        best = i;
      }
    }
    return best;
  }

  // True if the line is inside a function or method body (those uses are found through the "u" lists).
  bool in_function(const std::string& path, int line) const {
    auto it = ci_->by_path.find(path);
    if (it == ci_->by_path.end()) return false;
    for (size_t i : it->second) {
      const SymEntry& s = sym(i);
      if ((s.kind == "function" || s.kind == "method") && s.line <= line && line <= s.end_line) return true;
    }
    return false;
  }

  // True if a definition named `name` covers the line (a declaration such as "int total() const;").
  bool declares(const std::string& path, int line, const std::string& name) const {
    auto it = ci_->by_path.find(path);
    if (it == ci_->by_path.end()) return false;
    for (size_t i : it->second) {
      const SymEntry& s = sym(i);
      if (s.line <= line && line <= s.end_line && last_name_part(s.name) == name) return true;
    }
    return false;
  }

  std::string describe(size_t i) const {
    const SymEntry& s = sym(i);
    return s.name + " (" + s.path + ":" + std::to_string(s.line) + ")";
  }

  // Adds a candidate, or raises the score of the same one if it is already there.
  void add(Cand c, const std::string& key) {
    auto it = cands_.find(key);
    if (it == cands_.end()) {
      c.order = next_order_++;
      cands_.emplace(key, std::move(c));
    } else if (c.score > it->second.score) {
      c.order = it->second.order;
      it->second = std::move(c);
    }
  }
  void add_sym(size_t i, double score, const char* section, const char* want, std::string reason) {
    Cand c;
    c.sym = i;
    c.score = score;
    c.section = section;
    c.want = want;
    c.reason = std::move(reason);
    add(std::move(c), "s" + std::to_string(i));
  }
  void add_usage(size_t i, const std::string& name, double score, std::string reason) {
    Cand c;
    c.sym = i;
    c.score = score;
    c.section = "used_by";
    c.want = "usage";
    c.used_name = name;
    c.reason = std::move(reason);
    add(std::move(c), "s" + std::to_string(i));
  }
  void add_lines(const std::string& path, int from, int to, double score, const char* section, std::string reason) {
    Cand c;
    c.path = path;
    c.from = std::max(1, from);
    c.to = std::max(c.from, to);
    c.score = score;
    c.section = section;
    c.want = "lines";
    c.reason = std::move(reason);
    add(std::move(c), "l" + path + ":" + std::to_string(c.from) + "-" + std::to_string(c.to));
  }
  void add_outline(const std::string& path, double score, const char* section, std::string reason) {
    Cand c;
    c.path = path;
    c.score = score;
    c.section = section;
    c.want = "outline";
    c.reason = std::move(reason);
    add(std::move(c), "o" + path);
  }

  void add_dir(const std::string& dir, double score, std::string reason) {
    Cand c;
    c.path = dir;
    c.score = score;
    c.section = "focus";
    c.want = "dir";
    c.reason = std::move(reason);
    add(std::move(c), "d" + dir);
    anchors_.push_back(dir.empty() ? "repository overview" : dir);
  }

  // All file paths of the commit (any type) and lookups by file name, name without extension and
  // folder name, built once per pack.
  void load_paths() {
    if (paths_loaded_) return;
    paths_loaded_ = true;
    try {
      paths_ = repo_.file_paths(req_.commit);
    } catch (const std::exception&) {
      return;
    }
    for (const std::string& p : paths_) {
      std::string base = lower(basename(p));
      by_base_[base].push_back(p);
      size_t dot = base.rfind('.');
      if (dot != std::string::npos && dot > 0) by_stem_[base.substr(0, dot)].push_back(p);
      for (size_t slash = p.find('/'); slash != std::string::npos; slash = p.find('/', slash + 1)) {
        std::string dir = p.substr(0, slash + 1);
        auto& v = by_dir_[lower(basename(dir.substr(0, dir.size() - 1)))];
        if (std::find(v.begin(), v.end(), dir) == v.end()) v.push_back(dir);
      }
    }
  }

  // A whole file: small files go in whole; larger ones as an outline of their definitions (or their start).
  void anchor_file(const std::string& path, double score, const std::string& reason) {
    const std::vector<std::string>* lines = lines_of(path);
    int n = lines ? static_cast<int>(lines->size()) : 0;
    if (lines && n > 0 && n <= kSmallFileLines) add_lines(path, 1, n, score, "focus", reason);
    else if (ci_->by_path.count(path)) add_outline(path, score, "focus", reason);
    else if (lines && n > 0) add_lines(path, 1, kSmallFileLines, score, "focus", reason);
    else return;
    anchors_.push_back(path);
  }

  // A file and line range the user pointed at (UI selection or a path:line in the question).
  void anchor_range(const std::string& path, int a, int b, double score, const std::string& reason) {
    if (a <= 0) {   // the whole file
      anchor_file(path, score, reason);
      return;
    }
    b = std::max(a, b);
    size_t s = innermost(path, a, b);
    if (s != kNone) {
      add_sym(s, score, "focus", "full", reason);
      anchors_.push_back(describe(s));
    } else if (lines_of(path)) {
      add_lines(path, a - 2, b + 2, score, "focus", reason);
      anchors_.push_back(path + ":" + std::to_string(a) + (b > a ? "-" + std::to_string(b) : ""));
    }
  }

  // ------------------------------------------------------------------ 1. anchors

  void find_anchors() {
    const std::string& q = req_.question;

    // The UI selection.
    if (!req_.focus_path.empty()) anchor_range(req_.focus_path, req_.focus_start, req_.focus_end, 100, "selected in the UI");

    // path:line or path:line-line written in the question.
    static const std::regex cite(R"(([A-Za-z0-9_./+-]+\.[A-Za-z0-9]+):(\d+)(?:[-–](\d+))?)");
    for (auto it = std::sregex_iterator(q.begin(), q.end(), cite); it != std::sregex_iterator(); ++it) {
      const std::smatch& m = *it;
      std::string path = m[1];
      if (!indexed(path) && !lines_of(path)) continue;
      int a = std::atoi(m[2].str().c_str());
      int b = m[3].matched ? std::atoi(m[3].str().c_str()) : a;
      anchor_range(path, a, b, 90, "cited in the question");
    }

    // File names written in the question, of any type: "pricing.py", "shop/pricing.py", "NOTES.txt".
    // The words inside them ("shop", "cart") are blanked out so they are not matched again as names.
    load_paths();
    static const std::regex file_tok(R"([A-Za-z0-9_./+-]+\.[A-Za-z][A-Za-z0-9]{0,4})");
    std::string words_only = q;
    for (auto it = std::sregex_iterator(q.begin(), q.end(), file_tok); it != std::sregex_iterator(); ++it) {
      std::string tok = it->str();
      std::string ltok = lower(tok);
      size_t pos = static_cast<size_t>(it->position(0)), end = pos + tok.size();
      bool path_like = tok.find('/') != std::string::npos || by_base_.count(ltok);
      if (path_like) std::fill(words_only.begin() + static_cast<long>(pos), words_only.begin() + static_cast<long>(end), ' ');
      // "path:line" was handled above as a citation; do not add the whole file as well.
      if (end + 1 < q.size() && q[end] == ':' && std::isdigit(static_cast<unsigned char>(q[end + 1]))) continue;
      std::vector<std::string> hits;
      if (auto b = by_base_.find(ltok); b != by_base_.end()) hits = b->second;
      for (const std::string& p : paths_) {
        if (hits.size() >= 3) break;
        if (lower(p) == ltok && std::find(hits.begin(), hits.end(), p) == hits.end()) hits.push_back(p);
      }
      for (size_t k = 0; k < hits.size() && k < 3; ++k) anchor_file(hits[k], 60, "file named in the question");
    }

    // Identifiers: exact definition names first, then words inside names.
    static const std::regex ident(R"([A-Za-z_][A-Za-z0-9_]*(?:::[A-Za-z_][A-Za-z0-9_]*)*)");
    std::map<size_t, std::set<std::string>> word_hits;   // symbol -> question words found in its name
    std::map<size_t, std::set<std::string>> generic_hits;   // the same for everyday words (decided after the loop)
    std::vector<std::vector<size_t>> generic_exact;      // definitions named exactly like an everyday word
    std::vector<std::string> leftovers;                  // words that matched nothing (for text search)
    std::set<std::string> seen;
    bool specific = false;   // something more specific than an everyday word picked code
    for (const auto& kv : cands_) specific = specific || kv.second.score >= 50;   // a selection, a citation, a file name
    const bool about_errors = asks_about_syntax_errors(lower(q));
    for (auto it = std::sregex_iterator(words_only.begin(), words_only.end(), ident); it != std::sregex_iterator(); ++it) {
      std::string tok = it->str();
      std::string lt = lower(tok);
      if (lt.size() < 3 || stopwords().count(lt) || !seen.insert(lt).second) continue;
      bool code_like = tok.find('_') != std::string::npos || tok.find("::") != std::string::npos ||
                       std::any_of(tok.begin() + 1, tok.end(), [](unsigned char c) { return std::isupper(c); });
      // "Which file has a syntax error?" is answered from the parse results, not from names like PaymentError.
      if (about_errors && !code_like && (lt == "error" || lt == "errors" || lt == "syntax" || lt.rfind("pars", 0) == 0)) continue;
      const bool generic = !code_like && generic_words().count(lt) > 0;

      // A file or folder named without its extension: "the notes", "the report tool", "the shop package".
      bool named_file = false;
      if (lt.size() >= 4) {
        if (auto st = by_stem_.find(lt); st != by_stem_.end() && st->second.size() <= 3) {
          for (const std::string& p : st->second) anchor_file(p, 55, "file named in the question");
          named_file = true;
        }
        if (auto d = by_dir_.find(lt); d != by_dir_.end() && d->second.size() <= 3) {
          for (const std::string& dir : d->second) add_dir(dir, 55, "folder named in the question");
          named_file = true;
        }
      }
      specific = specific || named_file;

      auto exact = ci_->by_name.find(lower(last_name_part(tok)));
      if (exact != ci_->by_name.end()) {
        std::vector<size_t> hits = exact->second;
        std::stable_sort(hits.begin(), hits.end(), [&](size_t a, size_t b) {
          return is_declaration(sym(a).kind) < is_declaration(sym(b).kind);   // definitions first
        });
        if (generic) {
          generic_exact.push_back(std::move(hits));
          continue;
        }
        specific = true;
        double score = hits.size() <= kMaxNameHits ? (code_like ? 85 : 80) : 55;
        for (size_t k = 0; k < hits.size() && k < kMaxNameHits; ++k) {
          add_sym(hits[k], score, "focus", "full", "named in the question");
          anchors_.push_back(describe(hits[k]));
        }
        continue;
      }
      bool matched = false;
      for (const std::string& w : {lt, singular(lt)}) {
        auto wit = ci_->by_word.find(w);
        if (wit == ci_->by_word.end() || wit->second.size() > kMaxWordHits) continue;
        for (size_t i : wit->second) (generic ? generic_hits : word_hits)[i].insert(lt);
        matched = true;
        specific = specific || !generic;
      }
      // Code abbreviates: "vocabulary" -> vocab_size, "optimizer" -> optim, "configuration" -> config.
      // A question word of 5+ letters that starts with a name word of 4+ letters (or the reverse) counts too.
      if (!matched && !generic && lt.size() >= 5) {
        size_t hits = 0;
        std::vector<size_t> found;
        for (const auto& [w, syms] : ci_->by_word) {
          if (w.size() < 4 || syms.size() > kMaxWordHits) continue;
          if (lt.rfind(w, 0) == 0 || w.rfind(lt, 0) == 0) {
            hits += syms.size();
            found.insert(found.end(), syms.begin(), syms.end());
          }
        }
        if (!found.empty() && hits <= kMaxWordHits) {
          for (size_t i : found) word_hits[i].insert(lt);
          matched = true;
          specific = true;
        }
      }
      if (!matched && !named_file) leftovers.push_back(tok);
    }

    // Everyday words: on their own they pick code; next to something specific, only in the files that the
    // specific part already points at, or as an extra word of a name that matched a specific word.
    std::set<std::string> named_files, named_dirs;
    for (const auto& kv : cands_) {
      const Cand& c = kv.second;
      if (c.score < 50) continue;
      if (c.sym != kNone) named_files.insert(sym(c.sym).path);
      else if (c.want == "dir") named_dirs.insert(c.path);
      else if (!c.path.empty()) named_files.insert(c.path);
    }
    auto in_named = [&](size_t i) {
      const std::string& p = sym(i).path;
      if (named_files.count(p)) return true;
      for (const std::string& d : named_dirs) {
        if (!d.empty() && p.rfind(d, 0) == 0) return true;
      }
      return false;
    };
    for (const std::vector<size_t>& hits : generic_exact) {
      double score = hits.size() <= kMaxNameHits ? 80 : 55;
      for (size_t k = 0, used = 0; k < hits.size() && used < kMaxNameHits; ++k) {
        if (specific && !in_named(hits[k])) continue;
        add_sym(hits[k], score, "focus", "full", "named in the question");
        anchors_.push_back(describe(hits[k]));
        ++used;
      }
    }
    for (auto& [i, words] : generic_hits) {
      if (auto w = word_hits.find(i); w != word_hits.end()) w->second.insert(words.begin(), words.end());
      else if (!specific || in_named(i)) word_hits[i] = words;
    }
    for (const auto& [i, words] : word_hits) {
      double score = std::min(75.0, 45.0 + 15.0 * static_cast<double>(words.size() - 1));
      add_sym(i, score, "focus", "full", "its name matches words of the question");
      if (words.size() > 1 || word_hits.size() <= 3) anchors_.push_back(describe(i));
    }

    // Nothing solid yet: search the text for the remaining words (comments, strings, data, docs).
    auto strong = [&] {
      size_t n = 0;
      for (const auto& kv : cands_) n += kv.second.score >= 50;
      return n;
    };
    if (strong() >= 2) return;
    search_leftovers(leftovers);
    // Still nothing found by name (text matches alone are weak): a broad question ("What does this
    // repository do?", "Give me a tour"). Send an overview: the README and the files with what each
    // defines (or the folders, for a big repository).
    bool named = false;
    for (const auto& kv : cands_) named = named || kv.second.score >= 40;
    // A question about syntax errors or the latest commit is answered by the git/parse section (add_time).
    const std::string lq = lower(q);
    const bool about_recent = std::regex_search(lq, std::regex(R"(\b(commit|commits|latest|recent|recently|lately)\b)"));
    if (!named && !about_errors && !about_recent) {
      for (const std::string& p : paths_) {
        if (p.find('/') == std::string::npos && lower(p).rfind("readme", 0) == 0) {
          anchor_file(p, 50, "repository overview");
          break;
        }
      }
      add_dir("", 50, "repository overview");
    }
  }

  void search_leftovers(std::vector<std::string> leftovers) {
    std::stable_sort(leftovers.begin(), leftovers.end(), [](const std::string& a, const std::string& b) {
      return a.size() > b.size();
    });
    int searched = 0;
    for (const std::string& tok : leftovers) {
      if (tok.size() < 4 || searched >= 3) continue;
      ++searched;
      std::vector<std::string> variants = {lower(tok)};
      if (singular(lower(tok)) != lower(tok)) variants.push_back(singular(lower(tok)));
      int hits = 0;
      for (const std::string& v : variants) {
        json r;
        try {
          r = repo_.search_text(req_.commit, v, 12, /*ignore_case=*/true);
        } catch (const std::exception&) {
          continue;
        }
        for (const json& m : r["results"]) {
          if (hits >= 6) break;
          std::string path = m["path"];
          int line = m["line"];
          size_t s = innermost(path, line, line);
          std::string why = "contains \"" + v + "\"";
          if (s != kNone) add_sym(s, 35, "related", "full", why);
          else add_lines(path, line - 2, line + 2, 30, "related", why);
          ++hits;
        }
        if (hits) break;   // the first spelling that matches is enough
      }
    }
  }

  // ------------------------------------------------------------------ 2. neighbours

  void expand() {
    // Only anchors found by name or selection are followed; a plain text match is too weak a lead.
    std::vector<const Cand*> anchors;
    for (const auto& kv : cands_) {
      if (kv.second.sym != kNone && kv.second.score >= 40) anchors.push_back(&kv.second);
    }
    std::stable_sort(anchors.begin(), anchors.end(), [](const Cand* a, const Cand* b) {
      return a->score != b->score ? a->score > b->score : a->order < b->order;
    });
    if (anchors.size() > kMaxAnchorsExpanded) anchors.resize(kMaxAnchorsExpanded);
    std::vector<std::pair<size_t, double>> todo;
    for (const Cand* a : anchors) todo.emplace_back(a->sym, a->score);

    int expanded = 0;
    for (const auto& [s, score] : todo) {
      const SymEntry& e = sym(s);

      // What its body uses: the definitions of those names, as signatures. Member uses ("pricing.bulk_discount",
      // "self.items") and plain names are resolved through the imports first; names the code does not pin
      // down fall back to matching by name.
      int n_uses = 0;
      std::set<std::string> resolved_names;
      for (const std::string& m : e.members) {
        if (n_uses >= kMaxUsesPerAnchor) break;
        size_t p = m.rfind("::");
        size_t len = 2;
        if (p == std::string::npos) p = m.rfind('.'), len = 1;
        if (p == std::string::npos) continue;
        Resolver::Result r = res_->resolve_member(s, m.substr(0, p), m.substr(p + len));
        if (!r.known) continue;
        resolved_names.insert(m.substr(p + len));
        for (size_t k = 0; k < r.defs.size() && k < 2; ++k) {
          if (r.defs[k] != s) add_sym(r.defs[k], score * 0.5, "uses", "signature", "used by " + e.name);
        }
        if (!r.defs.empty()) ++n_uses;
      }
      for (const std::string& u : e.uses) {
        if (n_uses >= kMaxUsesPerAnchor) break;
        if (resolved_names.count(u)) continue;
        Resolver::Result pr = res_->resolve(s, u);
        if (pr.known) {   // the imports or the scope say which definition it is (or that it is outside the repo)
          for (size_t k = 0; k < pr.defs.size() && k < 2; ++k) {
            if (pr.defs[k] != s) add_sym(pr.defs[k], score * 0.5, "uses", "signature", "used by " + e.name);
          }
          if (!pr.defs.empty()) ++n_uses;
          continue;
        }
        auto it = ci_->by_name.find(lower(u));
        if (it == ci_->by_name.end()) continue;
        std::vector<size_t> hits;
        for (size_t j : it->second) {   // same name, same language (Python code does not call C++ by name)
          if (j == s || sym(j).lang != e.lang || last_name_part(sym(j).name) != u) continue;
          // A local name ("n", "optimizer") is not a link to a top-level variable of another file.
          if (sym(j).kind == "variable" && sym(j).path != e.path) continue;
          hits.push_back(j);
        }
        if (hits.empty() || hits.size() > kMaxNameHits) continue;
        std::stable_sort(hits.begin(), hits.end(), [&](size_t a, size_t b) {
          bool sa = sym(a).path == e.path, sb = sym(b).path == e.path;
          if (sa != sb) return sa;
          return is_declaration(sym(a).kind) < is_declaration(sym(b).kind);
        });
        for (size_t k = 0; k < hits.size() && k < 2; ++k) add_sym(hits[k], score * 0.5, "uses", "signature", "used by " + e.name);
        ++n_uses;
      }

      // Where it is used: the lines in other functions that mention its name.
      std::string name = last_name_part(e.name);
      int n_users = 0;
      if (auto it = ci_->users.find(name); it != ci_->users.end()) {
        for (size_t j : it->second) {
          if (j == s || lang_family(sym(j).lang) != lang_family(e.lang)) continue;
          Resolver::Link link = res_->refers_to(j, s);
          if (link == Resolver::Link::No) continue;   // it means another definition with the same name
          if (n_users++ >= kMaxUsersPerAnchor) break;
          add_usage(j, name, score * (link == Resolver::Link::Yes ? 0.45 : 0.35), "uses " + e.name);
        }
      }
      // Few users found that way, and this is one of the two best anchors: also look for the name in code
      // outside any function (a script's top level, like train.py calling model.configure_optimizers()).
      if (n_users < 3 && expanded++ < 2 && name.size() >= 3 && e.kind != "field" && e.kind != "variable") {
        add_text_usages(s, name, score * 0.4);
      }

      // The class a method belongs to.
      if (e.kind == "method" || e.kind == "method_decl") {
        size_t cls = kNone;
        if (auto it = ci_->by_path.find(e.path); it != ci_->by_path.end()) {
          for (size_t j : it->second) {
            const SymEntry& c = sym(j);
            bool type = c.kind == "class" || c.kind == "struct" || c.kind == "union";
            if (type && c.line <= e.line && c.end_line >= e.end_line && j != s) cls = j;
          }
        }
        if (cls == kNone && e.name.find("::") != std::string::npos) {   // Ledger::record defined outside the class
          std::string owner = e.name.substr(0, e.name.rfind("::"));
          if (auto it = ci_->by_name.find(lower(last_name_part(owner))); it != ci_->by_name.end()) {
            for (size_t j : it->second) {
              const std::string& k = sym(j).kind;
              if (k == "class" || k == "struct" || k == "union") { cls = j; break; }
            }
          }
        }
        if (cls != kNone) add_sym(cls, score * 0.6, "related", "signature", "class of " + e.name);
      }

      // Everything else in the same file: names only, so the model knows what else is there.
      if (auto it = ci_->by_path.find(e.path); it != ci_->by_path.end()) {
        int n = 0;
        for (size_t j : it->second) {
          if (j == s || sym(j).kind == "namespace") continue;
          if (n++ >= 25) break;
          add_sym(j, score * 0.15, "also", "name", "in the same file");
        }
      }
    }
  }

  // Lines that mention `name` (as a whole word) outside every definition, found with git grep.
  void add_text_usages(size_t anchor, const std::string& name, double score) {
    json r;
    try {
      r = repo_.search_text(req_.commit, name, 40);
    } catch (const std::exception&) {
      return;
    }
    const SymEntry& a = sym(anchor);
    int added = 0;
    for (const json& m : r["results"]) {
      if (added >= kMaxUsersPerAnchor) break;
      std::string path = m["path"], text = m["text"];
      int line = m["line"];
      if (!has_word(text, name)) continue;
      // An import, an include or a comment names a definition without using it.
      std::string head = trim(text);
      if (head.rfind("//", 0) == 0 || head.rfind("#", 0) == 0 || head.rfind("/*", 0) == 0 || head.rfind("*", 0) == 0 ||
          head.rfind("from ", 0) == 0 || head.rfind("import ", 0) == 0 ||
          head.rfind("using ", 0) == 0 || head.rfind("export {", 0) == 0 || head.find("require(") != std::string::npos) {
        continue;
      }
      if (path == a.path && line >= a.line && line <= a.end_line) continue;   // inside the definition itself
      if (in_function(path, line)) continue;                                  // inside a function: users cover it
      if (declares(path, line, name)) continue;                               // the line declares the name itself
      if (!indexed(path)) continue;                                           // docs and data mentions are not uses
      Cand c;
      c.path = path;
      c.from = c.to = line;
      c.text = text;
      c.score = score;
      c.section = "used_by";
      c.want = "hit";
      c.reason = "uses " + a.name;
      add(std::move(c), "h" + path + ":" + std::to_string(line));
      ++added;
    }
  }

  // ------------------------------------------------------------------ 2b. history, commits, errors

  static bool has_word_in(const std::string& text, std::initializer_list<const char*> words) {
    for (const char* w : words) {
      if (has_word(text, w)) return true;
    }
    return false;
  }

  // Questions about time ("when did ... change", "which commit fixed", "what changed in the latest commit")
  // and about syntax errors get sections built from git history and the index.
  void add_time() {
    const std::string lq = lower(req_.question);
    const bool history = has_word_in(lq, {"history", "changed", "change", "changes", "when", "why", "fix", "fixed",
                                          "fixes", "introduced", "added", "removed", "modified", "previous",
                                          "previously", "before", "regression", "commit", "commits", "latest",
                                          "recent", "recently", "author", "wrote", "who", "last"});
    const bool about_commit = has_word_in(lq, {"commit", "commits", "latest", "recent", "recently", "changed",
                                               "changes", "diff", "last"});
    const bool about_errors = asks_about_syntax_errors(lq);
    if (about_errors) {
      Cand c;
      c.score = 92;
      c.section = "time";
      c.want = "errors";
      c.reason = "the question is about syntax errors";
      add(std::move(c), "errors");
      anchors_.push_back("files with syntax errors");
    }
    // Commit ids written in the question ("what did 1344bce change?").
    static const std::regex hex(R"(\b[0-9a-f]{7,40}\b)");
    std::vector<std::string> commits;
    const std::string& q = req_.question;
    for (auto it = std::sregex_iterator(q.begin(), q.end(), hex); it != std::sregex_iterator() && commits.size() < 2; ++it) {
      try {
        commits.push_back(repo_.resolve_rev(it->str()));
      } catch (const std::exception&) {
      }
    }
    size_t named = 0;
    std::vector<std::pair<double, size_t>> syms;
    for (const auto& kv : cands_) {
      if (kv.second.sym == kNone || kv.second.score < 50 || kv.second.section != "focus") continue;
      ++named;
      syms.emplace_back(kv.second.score, kv.second.sym);
    }
    if (commits.empty() && about_commit && named == 0) commits.push_back(req_.commit);   // "what changed lately?"
    for (const std::string& c : commits) {
      Cand k;
      k.path = c;
      k.score = 95;
      k.section = "time";
      k.want = "commit";
      k.reason = "changes in commit " + c.substr(0, 7);
      add(std::move(k), "c" + c);
      anchors_.push_back("commit " + c.substr(0, 7));
    }
    if (!history) return;
    std::stable_sort(syms.begin(), syms.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t k = 0; k < syms.size() && k < 2; ++k) {
      Cand h;
      h.sym = syms[k].second;
      h.score = syms[k].first * 0.9;
      h.section = "time";
      h.want = "history";
      h.reason = "history of " + sym(syms[k].second).name;
      add(std::move(h), "y" + std::to_string(syms[k].second));
    }
  }

  // Indents a diff under a list item and cuts it to `max_lines`.
  static std::string indent_diff(const std::string& diff, size_t max_lines) {
    std::string out;
    size_t n = 0;
    std::istringstream in(diff);
    for (std::string line; std::getline(in, line);) {
      if (++n > max_lines) {
        out += "      ...\n";
        break;
      }
      out += "      " + line + "\n";
    }
    return out;
  }

  Rendered render_time(const Cand& c, size_t limit) {
    std::string out;
    auto fits = [&](const std::string& more) { return estimate_tokens(out + more) <= limit; };
    try {
      if (c.want == "errors") {
        json e = repo_.files_with_errors(req_.commit, 30);
        out = "### Files with syntax errors (" + std::to_string(e["total"].get<size_t>()) + ")\n";
        for (const json& f : e["files"]) {
          std::string line = "- " + f["path"].get<std::string>() + ":" + std::to_string(f["lines"][0].get<int>());
          if (f.contains("text")) line += " · " + clip(trim(f["text"].get<std::string>()), 160);
          line += "\n";
          if (!fits(line)) break;
          out += line;
        }
        if (e["total"].get<size_t>() == 0) out += "(none: every indexed file parses cleanly)\n";
        return {out, "changes", 0, 0};
      }
      if (c.want == "commit") {
        json ch = repo_.symbol_changes(c.path);
        out = "### Commit " + ch["short"].get<std::string>() + " · " + ch["subject"].get<std::string>() + "\n";
        bool any = false;
        for (const json& f : ch["files"]) {
          std::string head = "- " + f["status"].get<std::string>() + " " + f["path"].get<std::string>();
          if (f.contains("old_path")) head += " (from " + f["old_path"].get<std::string>() + ")";
          if (f["symbols"].empty()) {
            if (!fits(head + "\n")) break;
            out += head + "\n";
            continue;
          }
          for (const json& s : f["symbols"]) {
            std::string line = head + ": " + s["change"].get<std::string>() + " " + s["kind"].get<std::string>() + " " +
                               s["q"].get<std::string>() + " (line " + std::to_string(s["line"].get<int>()) + ")";
            if (s.contains("from")) line += " from " + s["from"].get<std::string>();
            line += "\n";
            if (s.contains("diff")) line += indent_diff(s["diff"].get<std::string>(), 14);
            if (!fits(line)) {
              out += "... more changes not shown\n";
              return {out, "changes", 0, 0};
            }
            out += line;
            any = true;
          }
        }
        if (!any && ch["files"].empty()) out += "(no changes to source files)\n";
        return {out, "changes", 0, 0};
      }
      if (c.want == "history" && c.sym != kNone) {
        const SymEntry& s = sym(c.sym);
        json h = repo_.symbol_history(req_.commit, s.path, s.qname, 5);
        out = "### History of " + s.qname + " (" + s.path + ")\n";
        bool diffed = false;
        for (const json& e : h["events"]) {
          std::string line = "- " + e["short"].get<std::string>() + " " + e["date"].get<std::string>().substr(0, 10) + " · " +
                             e["change"].get<std::string>() + " · \"" + e["subject"].get<std::string>() + "\" (" +
                             e["author"].get<std::string>() + ")\n";
          if (!diffed && e.contains("diff")) {
            line += indent_diff(e["diff"].get<std::string>(), 12);
            diffed = true;
          }
          if (!fits(line)) break;
          out += line;
        }
        if (h["events"].empty()) out += "(no change found in the recent history of the file)\n";
        return {out, "changes", s.line, s.line};
      }
    } catch (const std::exception&) {
    }
    return {};
  }

  // ------------------------------------------------------------------ 3. rendering within the budget

  std::string numbered(const std::vector<std::string>& lines, int a, int b) const {
    std::string out;
    int width = static_cast<int>(std::to_string(b).size());
    for (int i = a; i <= b; ++i) {
      std::string num = std::to_string(i);
      out += std::string(static_cast<size_t>(width) - num.size(), ' ') + num + " | " + lines[static_cast<size_t>(i - 1)] + "\n";
    }
    return out;
  }

  // Source lines a..b with a header; cut to fit `limit` tokens (keeping at least 6 lines), else "".
  Rendered code_block(const std::string& path, int a, int b, const std::string& title, size_t limit) {
    const std::vector<std::string>* lines = lines_of(path);
    if (!lines || lines->empty()) return {};
    int total = static_cast<int>(lines->size());
    a = std::clamp(a, 1, total);
    b = std::clamp(b, a, total);
    std::string head = "### " + path + ":" + std::to_string(a) + (b > a ? "-" + std::to_string(b) : "") + " · " + title + "\n";
    std::string body = numbered(*lines, a, b);
    if (estimate_tokens(head + body) <= limit) return {head + body, "full", a, b};
    // Too long: keep the first lines that fit.
    int last = a - 1;
    size_t used = estimate_tokens(head) + 16;
    for (int i = a; i <= b; ++i) {
      size_t t = estimate_tokens((*lines)[static_cast<size_t>(i - 1)]) + 2;
      if (used + t > limit) break;
      used += t;
      last = i;
    }
    if (last - a + 1 < 6) return {};
    std::string cut_head = "### " + path + ":" + std::to_string(a) + "-" + std::to_string(last) + " (of " +
                           std::to_string(a) + "-" + std::to_string(b) + ") · " + title + "\n";
    std::string note = "... lines " + std::to_string(last + 1) + "-" + std::to_string(b) + " not shown\n";
    return {cut_head + numbered(*lines, a, last) + note, "partial", a, last};
  }

  std::string signature_line(size_t i) const {
    const SymEntry& s = sym(i);
    std::string line = "- " + s.path + ":" + std::to_string(s.line) + " · " + s.kind + " · " + (s.sig.empty() ? s.name : s.sig);
    if (!s.doc.empty()) line += "  — " + s.doc;
    return line + "\n";
  }

  Rendered render(const Cand& c, size_t room, size_t cap) {
    size_t limit = std::min(room, cap);
    if (c.want == "full" && c.sym != kNone) {
      const SymEntry& s = sym(c.sym);
      Rendered r = code_block(s.path, s.line, s.end_line, s.kind + " " + s.name, limit);
      if (!r.text.empty()) return r;
    }
    if (c.want == "lines") {
      Rendered r = code_block(c.path, c.from, c.to, c.reason, limit);
      if (r.level == "full") r.level = "lines";
      return r;
    }
    if (c.want == "errors" || c.want == "commit" || c.want == "history") return render_time(c, limit);
    if (c.want == "hit") {   // one line outside any definition that uses a name
      std::string line = "- " + c.path + ":" + std::to_string(c.from) + " · top-level code · " + clip(trim(c.text), 200) + "\n";
      if (estimate_tokens(line) <= limit) return {line, "usage", c.from, c.from};
      return {};
    }
    if (c.want == "dir" && c.path.empty() && paths_.size() > kOverviewFiles) {
      // The whole of a big repository: its folders with file counts, and the files at the top.
      std::map<std::string, std::pair<int, int>> dirs;   // folder -> (files, parsed files)
      std::vector<std::string> top;
      for (const std::string& p : paths_) {
        size_t slash = p.find('/');
        if (slash == std::string::npos) {
          top.push_back(p);
          continue;
        }
        auto& d = dirs[p.substr(0, slash + 1)];
        ++d.first;
        d.second += indexed(p) ? 1 : 0;
      }
      std::string out = "### the repository · " + std::to_string(paths_.size()) + " files\n";
      for (const auto& [dir, n] : dirs) {
        std::string line = "- " + dir + " — " + std::to_string(n.first) + " files (" + std::to_string(n.second) +
                           " Python/C/C++)\n";
        if (estimate_tokens(out + line) > limit) break;
        out += line;
      }
      for (const std::string& p : top) {
        if (estimate_tokens(out + "- " + p + "\n") > limit) break;
        out += "- " + p + "\n";
      }
      return {out, "folder", 0, 0};
    }
    if (c.want == "dir") {   // a folder: its files and the main things each defines
      std::string out = "### " + (c.path.empty() ? std::string("the repository") : c.path) + " · files and what they define\n";
      size_t shown = 0, total = 0;
      for (const std::string& p : paths_) {
        if (p.compare(0, c.path.size(), c.path) != 0) continue;
        ++total;
        std::string line = "- " + p;
        if (auto it = ci_->by_path.find(p); it != ci_->by_path.end()) {
          int n = 0;
          for (size_t j : it->second) {
            const SymEntry& s = sym(j);
            if (s.kind == "namespace" || is_declaration(s.kind)) continue;
            if (n == 10) {
              line += ", ...";
              break;
            }
            line += (n++ ? ", " : ": ") + s.name + (s.kind == "class" || s.kind == "struct" ? " (" + s.kind + ")" : "");
          }
        }
        line = clip(line, 300) + "\n";
        if (estimate_tokens(out + line) > limit) break;
        out += line;
        ++shown;
      }
      if (shown == 0) return {};
      if (shown < total) out += "... " + std::to_string(total - shown) + " more files\n";
      return {out, "folder", 0, 0};
    }
    if (c.want == "outline") {
      auto it = ci_->by_path.find(c.path);
      if (it == ci_->by_path.end()) return {};
      std::string out = "### " + c.path + " · outline (definitions only)\n";
      size_t shown = 0;
      for (size_t j : it->second) {
        const SymEntry& s = sym(j);
        std::string line = std::to_string(s.line) + "  " + (s.sig.empty() ? s.kind + " " + s.name : s.sig);
        if (!s.doc.empty()) line += "  — " + s.doc;
        line = clip(line, 240) + "\n";
        if (estimate_tokens(out + line) > limit) break;
        out += line;
        ++shown;
      }
      if (shown == 0) return {};
      if (shown < it->second.size()) out += "... " + std::to_string(it->second.size() - shown) + " more definitions\n";
      return {out, "outline", 0, 0};
    }
    if (c.want == "usage" && c.sym != kNone) {
      const SymEntry& u = sym(c.sym);
      const std::vector<std::string>* lines = lines_of(u.path);
      if (lines) {
        std::string out;
        int found = 0, first = 0;
        for (int i = u.line; i <= u.end_line && i <= static_cast<int>(lines->size()) && found < 2; ++i) {
          const std::string& text = (*lines)[static_cast<size_t>(i - 1)];
          if (i == u.line || !has_word(text, c.used_name)) continue;
          out += "- " + u.path + ":" + std::to_string(i) + " · in " + u.kind + " " + u.name + " · " + clip(trim(text), 200) + "\n";
          if (!found++) first = i;
        }
        if (found && estimate_tokens(out) <= limit) return {out, "usage", first, first};
      }
    }
    // Fall back to a one-line signature.
    if (c.sym != kNone && c.want != "name") {
      std::string line = signature_line(c.sym);
      if (estimate_tokens(line) <= limit) return {line, "signature", sym(c.sym).line, sym(c.sym).line};
    }
    return {};
  }

  ContextPack pack() {
    ContextPack p;
    p.budget = req_.budget;
    // Strongest first; ties keep the order in which they were found.
    std::vector<const Cand*> order;
    for (const auto& kv : cands_) order.push_back(&kv.second);
    std::stable_sort(order.begin(), order.end(), [](const Cand* a, const Cand* b) {
      return a->score != b->score ? a->score > b->score : a->order < b->order;
    });

    const std::string header = "[Context from the hxast index, commit " + req_.commit.substr(0, 7) +
                               ": code picked automatically for this question. It is partial.]\n";
    const std::string footer = req_.tools_available ? "[End of context. Use the tools for anything not shown here.]\n"
                                                    : "[End of context.]\n";
    size_t used = estimate_tokens(header) + estimate_tokens(footer) + 50;   // 50 for section titles
    std::map<std::string, std::string> sections;
    std::vector<const Cand*> names;
    bool first_big = true;
    // Line ranges already shown as code, per file: anything inside them is not repeated.
    std::map<std::string, std::vector<std::pair<int, int>>> shown_code;
    auto covered = [&](const std::string& path, int a, int b) {
      auto it = shown_code.find(path);
      if (it == shown_code.end()) return false;
      for (const auto& [x, y] : it->second) {
        if (x <= a && b <= y) return true;
      }
      return false;
    };

    for (const Cand* c : order) {
      const bool timeline = c->want == "history" || c->want == "commit" || c->want == "errors";
      if (!timeline && c->sym != kNone && covered(sym(c->sym).path, sym(c->sym).line, sym(c->sym).end_line)) continue;
      if (c->want == "name") {
        names.push_back(c);
        continue;
      }
      if (used >= req_.budget) break;
      size_t room = req_.budget - used;
      // One item may not take the whole pack: the first big one gets 60%, later ones 35%.
      size_t cap = static_cast<size_t>(static_cast<double>(req_.budget) * (first_big ? 0.6 : 0.35));
      Rendered r = render(*c, room, cap);
      if (r.text.empty()) {
        if (c->sym != kNone && !timeline) names.push_back(c);
        continue;
      }
      if (r.level == "full" || r.level == "partial" || r.level == "lines") {
        first_big = false;
        shown_code[c->sym != kNone ? sym(c->sym).path : c->path].emplace_back(r.line, r.end_line);
      }
      size_t t = estimate_tokens(r.text);
      used += t;
      sections[c->section] += r.text;
      ContextItem it;
      it.section = c->section;
      it.level = r.level;
      it.reason = c->reason;
      it.tokens = t;
      if (timeline) {   // history, a commit's changes, or the syntax-error list: no single file to point at
        it.name = c->reason;
        if (c->sym != kNone) {
          it.path = sym(c->sym).path;
          it.kind = sym(c->sym).kind;
          it.line = sym(c->sym).line;
          it.end_line = it.line;
        }
      } else if (c->sym != kNone) {
        const SymEntry& s = sym(c->sym);
        it.path = s.path;
        it.name = s.name;
        it.kind = s.kind;
        it.line = r.line ? r.line : s.line;
        it.end_line = r.level == "full" || r.level == "partial" ? r.end_line : it.line;
      } else {   // a line range, a file outline (line 1) or a folder (no line)
        it.path = c->path;
        it.line = r.level == "folder" ? 0 : (r.line ? r.line : 1);
        it.end_line = r.end_line ? r.end_line : it.line;
      }
      p.items.push_back(std::move(it));
    }

    // Names only, grouped by file, while there is room.
    std::map<std::string, std::vector<const Cand*>> by_file;
    std::set<size_t> shown;
    for (const Cand* c : names) {
      if (c->sym != kNone && !shown.count(c->sym)) {
        shown.insert(c->sym);
        by_file[sym(c->sym).path].push_back(c);
      }
    }
    std::set<std::string> in_pack;
    for (const ContextItem& it : p.items) in_pack.insert(it.path + "\x1f" + it.name);
    for (const auto& [path, list] : by_file) {
      std::string line = "- " + path + ":";
      int n = 0;
      for (const Cand* c : list) {
        const SymEntry& s = sym(c->sym);
        if (in_pack.count(s.path + "\x1f" + s.name) || covered(s.path, s.line, s.end_line)) continue;
        line += (n++ ? ", " : " ") + s.name + " (" + s.kind + ", L" + std::to_string(s.line) + ")";
      }
      if (!n) continue;
      line += "\n";
      size_t t = estimate_tokens(line);
      if (used + t > req_.budget) break;
      used += t;
      sections["also"] += line;
      ContextItem it;
      it.section = "also";
      it.level = "name";
      it.path = path;
      it.reason = "other definitions";
      it.tokens = t;
      p.items.push_back(std::move(it));
    }

    if (p.items.empty()) {
      p.anchors = anchors_;
      return p;
    }
    static const std::pair<const char*, const char*> titles[] = {
        {"focus", "## Code the question is about"},
        {"time", "## History and changes (from git)"},
        {"related", "## Related code"},
        {"uses", "## Used inside that code (signatures)"},
        {"used_by", "## Where it is used"},
        {"also", "## Other definitions (names only)"}};
    std::string text = header;
    for (const auto& [key, title] : titles) {
      auto it = sections.find(key);
      if (it == sections.end() || it->second.empty()) continue;
      text += "\n" + std::string(title) + "\n" + it->second;
    }
    text += "\n" + footer;
    p.text = text;
    p.tokens = estimate_tokens(text);
    // Distinct anchors, in the order found.
    std::set<std::string> seen;
    for (const std::string& a : anchors_) {
      if (seen.insert(a).second) p.anchors.push_back(a);
    }
    return p;
  }

  RepoService& repo_;
  const ContextRequest& req_;
  std::shared_ptr<const CommitIndex> ci_;
  std::shared_ptr<const Snapshot> snap_;
  std::shared_ptr<const Resolver> res_;
  std::map<std::string, Cand> cands_;
  int next_order_ = 0;
  std::vector<std::string> anchors_;
  std::unordered_map<std::string, std::unique_ptr<std::vector<std::string>>> lines_;
  bool paths_loaded_ = false;
  std::vector<std::string> paths_;
  std::unordered_map<std::string, std::vector<std::string>> by_base_, by_stem_, by_dir_;   // lower-case keys
};

}  // namespace

size_t estimate_tokens(const std::string& text) { return (text.size() + 3) / 4; }

ContextSettings ContextSettings::from_env() {
  ContextSettings s;
  if (const char* m = std::getenv("HXAST_CONTEXT"); m && *m) {
    s.mode = m;
    if (s.mode != "tools" && s.mode != "pack" && s.mode != "hybrid") {
      throw std::runtime_error("HXAST_CONTEXT must be 'tools', 'pack' or 'hybrid'");
    }
  }
  if (const char* b = std::getenv("HXAST_CONTEXT_TOKENS"); b && *b) {
    long n = std::atol(b);
    if (n < 500 || n > 200000) throw std::runtime_error("HXAST_CONTEXT_TOKENS must be between 500 and 200000");
    s.budget = static_cast<size_t>(n);
  }
  return s;
}

json ContextPack::to_json(bool with_text) const {
  json items_json = json::array();
  for (const ContextItem& it : items) {
    json j = {{"section", it.section}, {"level", it.level}, {"path", it.path}, {"line", it.line},
              {"end_line", it.end_line}, {"reason", it.reason}, {"tokens", it.tokens}};
    if (!it.name.empty()) j["name"] = it.name;
    if (!it.kind.empty()) j["kind"] = it.kind;
    items_json.push_back(std::move(j));
  }
  json j = {{"tokens", tokens}, {"budget", budget}, {"anchors", anchors}, {"items", std::move(items_json)}};
  if (with_text) j["text"] = text;
  return j;
}

ContextPack build_context(RepoService& repo, const ContextRequest& req) {
  if (req.budget < 100) throw BadRequest("the context budget must be at least 100 tokens");
  return Builder(repo, req).run();
}

}  // namespace hx
