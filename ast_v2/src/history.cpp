// Change awareness: which functions, classes and fields a commit added, removed, modified, renamed or moved,
// and the history of one definition across commits. Old file versions that no indexed commit contains are
// parsed on demand and stored like any other (content-addressed, so each version is parsed once, ever).
#include <algorithm>
#include <map>
#include <set>
#include <sstream>

#include "ast.hpp"
#include "indexer.hpp"
#include "repo_service.hpp"

namespace hx {
namespace {

const std::string kZeroOid(40, '0');

std::string trim_nl(std::string s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
  return s;
}

std::vector<std::string> split_on(const std::string& s, char sep) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i <= s.size()) {
    size_t j = s.find(sep, i);
    if (j == std::string::npos) j = s.size();
    out.push_back(s.substr(i, j - i));
    i = j + 1;
  }
  return out;
}

bool is_container(const std::string& kind) {
  return kind == "class" || kind == "struct" || kind == "union" || kind == "interface" || kind == "namespace" ||
         kind == "enum";
}

// Definitions of one file version keyed by qualified name; a name defined twice (overloads) gets "#2", "#3".
std::map<std::string, json> keyed(const json& syms) {
  std::map<std::string, json> out;
  std::map<std::string, int> seen;
  for (const json& s : syms.value("symbols", json::array())) {
    std::string q = s.value("q", s.value("n", ""));
    int k = ++seen[q];
    out[k == 1 ? q : q + "#" + std::to_string(k)] = s;
  }
  return out;
}

// A small line diff (longest common subsequence) of two short texts: "- " removed, "+ " added, "  " context
// (one line around each change). Long texts are cut at `max_lines` output lines.
std::string line_diff(const std::vector<std::string>& a, const std::vector<std::string>& b, size_t max_lines) {
  const size_t n = a.size(), m = b.size();
  if (n * m > 4'000'000) return "  (too long to compare)\n";
  std::vector<std::vector<uint32_t>> L(n + 1, std::vector<uint32_t>(m + 1, 0));
  for (size_t i = n; i-- > 0;) {
    for (size_t j = m; j-- > 0;) L[i][j] = a[i] == b[j] ? L[i + 1][j + 1] + 1 : std::max(L[i + 1][j], L[i][j + 1]);
  }
  struct Op { char k; std::string text; };
  std::vector<Op> ops;
  size_t i = 0, j = 0;
  while (i < n || j < m) {
    if (i < n && j < m && a[i] == b[j]) ops.push_back({' ', a[i++]}), ++j;
    else if (i < n && (j == m || L[i + 1][j] >= L[i][j + 1])) ops.push_back({'-', a[i++]});   // old lines first
    else ops.push_back({'+', b[j++]});
  }
  std::vector<bool> keep(ops.size(), false);
  for (size_t k = 0; k < ops.size(); ++k) {
    if (ops[k].k == ' ') continue;
    for (size_t d = (k > 0 ? k - 1 : 0); d <= std::min(ops.size() - 1, k + 1); ++d) keep[d] = true;
  }
  std::string out;
  size_t lines = 0;
  bool gap = false;
  for (size_t k = 0; k < ops.size(); ++k) {
    if (!keep[k]) {
      gap = true;
      continue;
    }
    if (gap && !out.empty()) out += "  ...\n";
    gap = false;
    if (++lines > max_lines) {
      out += "  ... (more changes)\n";
      break;
    }
    out += std::string(1, ops[k].k) + " " + ops[k].text + "\n";
  }
  return out;
}

}  // namespace

json RepoService::blob_symbols(const std::string& lang, const std::string& oid) {
  ensure_parsed(repo_, store_, {{lang, oid}});
  json j = json::parse(store_.get_symbols(lang, oid), nullptr, false);
  return j.is_discarded() ? json::object() : j;
}

std::vector<std::string> RepoService::blob_lines(const std::string& oid, int from, int to) {
  BlobReader reader(repo_);
  std::string data;
  BlobReader::Result r = reader.read(oid, 1u << 20, data);
  std::vector<std::string> out;
  if (!r.found || r.too_large) return out;
  std::vector<std::string> lines = split_on(data, '\n');
  for (int l = std::max(1, from); l <= to && l <= static_cast<int>(lines.size()); ++l) out.push_back(lines[static_cast<size_t>(l - 1)]);
  return out;
}

std::string RepoService::definition_diff(const std::string& old_oid, const json& old_sym, const std::string& new_oid,
                                         const json& new_sym, size_t max_lines) {
  std::vector<std::string> a = blob_lines(old_oid, old_sym.value("l", 0), old_sym.value("el", 0));
  std::vector<std::string> b = blob_lines(new_oid, new_sym.value("l", 0), new_sym.value("el", 0));
  return line_diff(a, b, max_lines);
}

json RepoService::symbol_changes(const std::string& rev) {
  const std::string commit = resolve_rev(rev);
  if (auto cached = store_.get_cached("changes", commit)) {
    json j = json::parse(*cached, nullptr, false);
    if (!j.is_discarded()) return j;
  }
  std::string parent;
  try {
    parent = trim_nl(run_git(repo_.root, {"rev-parse", "--verify", "--quiet", commit + "^1"}));
  } catch (const std::exception&) {
    parent.clear();   // the first commit: everything is added
  }
  std::vector<std::string> args = {"-c", "core.quotePath=false", "diff-tree", "-r", "-z", "--raw", "--no-commit-id",
                                   "-M", "--no-abbrev"};
  if (parent.empty()) args.push_back("--root");
  else args.push_back(parent);
  args.push_back(commit);
  const std::vector<std::string> parts = split_on(run_git(repo_.root, args), '\0');

  struct FileChange { char status; std::string old_oid, new_oid, old_path, new_path; };
  std::vector<FileChange> files;
  for (size_t k = 0; k + 1 < parts.size();) {
    const std::string& meta = parts[k];
    if (meta.empty() || meta[0] != ':') {
      ++k;
      continue;
    }
    // ":100644 100644 <old> <new> M"
    std::vector<std::string> f = split_on(meta.substr(1), ' ');
    if (f.size() < 5) break;
    FileChange fc{f[4][0], f[2], f[3], parts[k + 1], parts[k + 1]};
    k += 2;
    if ((fc.status == 'R' || fc.status == 'C') && k < parts.size()) fc.new_path = parts[k++];
    if (!language_for_path(fc.old_path) && !language_for_path(fc.new_path)) continue;
    files.push_back(fc);
  }

  std::vector<std::pair<std::string, std::string>> todo;
  for (const FileChange& fc : files) {
    if (fc.old_oid != kZeroOid) {
      if (const Language* l = language_for_path(fc.old_path)) todo.emplace_back(l->name, fc.old_oid);
    }
    if (fc.new_oid != kZeroOid) {
      if (const Language* l = language_for_path(fc.new_path)) todo.emplace_back(l->name, fc.new_oid);
    }
  }
  ensure_parsed(repo_, store_, todo);

  json out_files = json::array();
  std::map<std::string, int> counts;
  // Removed and added definitions with the same fingerprint, matched afterwards into renames and moves.
  struct Loose { size_t file; size_t index; std::string hash, kind, q, path; };
  std::vector<Loose> removed_all, added_all;
  for (const FileChange& fc : files) {
    const Language* ol = fc.old_oid != kZeroOid ? language_for_path(fc.old_path) : nullptr;
    const Language* nl = fc.new_oid != kZeroOid ? language_for_path(fc.new_path) : nullptr;
    json old_syms = ol ? blob_symbols(ol->name, fc.old_oid) : json::object();
    json new_syms = nl ? blob_symbols(nl->name, fc.new_oid) : json::object();
    std::map<std::string, json> a = keyed(old_syms), b = keyed(new_syms);
    json changes = json::array();
    std::set<std::string> changed_q;
    for (const auto& [key, s] : b) {
      auto it = a.find(key);
      if (it == a.end()) {
        changes.push_back({{"change", "added"}, {"kind", s["k"]}, {"name", s["n"]}, {"q", s.value("q", "")}, {"line", s["l"]}});
        added_all.push_back({out_files.size(), changes.size() - 1, s.value("h", ""), s.value("k", ""), s.value("q", ""), fc.new_path});
        changed_q.insert(s.value("q", ""));
      } else if (it->second.value("h", "") != s.value("h", "")) {
        json c = {{"change", "modified"}, {"kind", s["k"]}, {"name", s["n"]}, {"q", s.value("q", "")}, {"line", s["l"]},
                  {"old_line", it->second["l"]}};
        changes.push_back(std::move(c));
        changed_q.insert(s.value("q", ""));
      }
    }
    for (const auto& [key, s] : a) {
      if (b.count(key)) continue;
      changes.push_back({{"change", "removed"}, {"kind", s["k"]}, {"name", s["n"]}, {"q", s.value("q", "")}, {"line", s["l"]}});
      removed_all.push_back({out_files.size(), changes.size() - 1, s.value("h", ""), s.value("k", ""), s.value("q", ""), fc.old_path});
      changed_q.insert(s.value("q", ""));
    }
    // A class whose only change is inside a method is not "modified" itself: the method says it.
    json kept = json::array();
    for (json& c : changes) {
      if (c["change"] == "modified" && is_container(c["kind"].get<std::string>())) {
        std::string prefix = c["q"].get<std::string>();
        bool inner = std::any_of(changed_q.begin(), changed_q.end(), [&](const std::string& q) {
          return q.size() > prefix.size() && q.compare(0, prefix.size(), prefix) == 0 &&
                 (q[prefix.size()] == '.' || q[prefix.size()] == ':');
        });
        if (inner) continue;
      }
      if (c["change"] == "modified" && !is_container(c["kind"].get<std::string>())) {
        const json& os = a[c["q"].get<std::string>()];
        const json& ns = b[c["q"].get<std::string>()];
        if (!os.is_null() && !ns.is_null()) c["diff"] = definition_diff(fc.old_oid, os, fc.new_oid, ns, 24);
      }
      kept.push_back(c);
    }
    json f = {{"path", fc.new_path}, {"status", std::string(1, fc.status)}, {"symbols", kept}};
    if (fc.new_path != fc.old_path) f["old_path"] = fc.old_path;
    out_files.push_back(std::move(f));
  }
  // Renames (same file) and moves (other file): a removed and an added definition with the same fingerprint.
  for (Loose& r : removed_all) {
    if (r.hash.empty()) continue;
    for (Loose& ad : added_all) {
      if (ad.hash != r.hash || ad.kind != r.kind || ad.hash.empty()) continue;
      json& added = out_files[ad.file]["symbols"];
      json& removed = out_files[r.file]["symbols"];
      for (json& c : added) {
        if (c["q"] == ad.q && c["change"] == "added") {
          c["change"] = r.path == ad.path ? "renamed" : "moved";
          c["from"] = r.path == ad.path ? r.q : r.path + ":" + r.q;
        }
      }
      for (json& c : removed) {
        if (c["q"] == r.q && c["change"] == "removed") c["change"] = "_gone";   // shown by its rename/move
      }
      ad.hash.clear();
      break;
    }
  }
  for (json& f : out_files) {
    json kept = json::array();
    for (json& c : f["symbols"]) {
      if (c["change"] == "_gone") continue;
      ++counts[c["change"].get<std::string>()];
      kept.push_back(c);
    }
    f["symbols"] = kept;
  }
  std::string subject = trim_nl(run_git(repo_.root, {"log", "-1", "--format=%s", commit}));
  json result = {{"commit", commit}, {"short", commit.substr(0, 7)}, {"parent", parent.empty() ? json(nullptr) : json(parent)},
                 {"subject", subject}, {"files", out_files}, {"counts", counts}};
  store_.put_cached("changes", commit, result.dump(-1, ' ', false, json::error_handler_t::replace));
  return result;
}

json RepoService::symbol_history(const std::string& rev, const std::string& path, const std::string& name, size_t limit) {
  validate_path(path);
  if (name.empty()) throw BadRequest("give the name of a function, class or field");
  const std::string commit = resolve_rev(rev);
  const Language* lang = language_for_path(path);
  if (!lang) throw BadRequest("history needs a source file in a supported language");
  std::string oid;
  try {
    oid = trim_nl(run_git(repo_.root, {"rev-parse", "--verify", "--quiet", commit + ":" + path}));
  } catch (const std::exception&) {
    throw NotFound("no such file at this commit: " + path);
  }
  json syms = blob_symbols(lang->name, oid);
  // Find the definition: by qualified name, else by name (the first one).
  json target;
  for (const json& s : syms.value("symbols", json::array())) {
    if (s.value("q", "") == name) { target = s; break; }
  }
  if (target.is_null()) {
    for (const json& s : syms.value("symbols", json::array())) {
      if (s.value("n", "") == name || last_name_part(s.value("n", "")) == name) { target = s; break; }
    }
  }
  if (target.is_null()) throw NotFound("'" + name + "' is not defined in " + path + " at this commit");
  const std::string q = target.value("q", name);

  // Commits that touched the file (following renames), newest first, with the blob before and after.
  std::string out = run_git(repo_.root, {"-c", "core.quotePath=false", "log", "--follow", "-M", "--raw", "--no-abbrev",
                                         "-n", std::to_string(std::clamp<size_t>(limit * 4, 20, 200)),
                                         "--format=%x1e%H%x1f%aI%x1f%an%x1f%s", commit, "--", path});
  struct Step { std::string sha, date, author, subject, old_oid, new_oid, old_path, new_path; };
  std::vector<Step> steps;
  for (const std::string& rec : split_on(out, '\x1e')) {
    if (rec.empty()) continue;
    std::vector<std::string> lines = split_on(rec, '\n');
    std::vector<std::string> h = split_on(lines[0], '\x1f');
    if (h.size() < 4) continue;
    Step st{h[0], h[1], h[2], h[3], "", "", "", ""};
    for (size_t i = 1; i < lines.size(); ++i) {
      const std::string& l = lines[i];
      if (l.empty() || l[0] != ':') continue;
      size_t tab = l.find('\t');
      if (tab == std::string::npos) continue;
      std::vector<std::string> f = split_on(l.substr(1, tab - 1), ' ');
      std::vector<std::string> p = split_on(l.substr(tab + 1), '\t');
      if (f.size() < 5 || p.empty()) continue;
      st.old_oid = f[2];
      st.new_oid = f[3];
      st.old_path = p[0];
      st.new_path = p.size() > 1 ? p[1] : p[0];
    }
    if (!st.new_oid.empty()) steps.push_back(st);
  }
  std::vector<std::pair<std::string, std::string>> todo;
  for (const Step& st : steps) {
    for (const auto& [o, p] : {std::make_pair(st.old_oid, st.old_path), std::make_pair(st.new_oid, st.new_path)}) {
      if (o.empty() || o == kZeroOid) continue;
      if (const Language* l = language_for_path(p)) todo.emplace_back(l->name, o);
    }
  }
  ensure_parsed(repo_, store_, todo);

  auto find_in = [&](const std::string& o, const std::string& p) -> json {
    if (o.empty() || o == kZeroOid) return nullptr;
    const Language* l = language_for_path(p);
    if (!l) return nullptr;
    for (const json& s : blob_symbols(l->name, o).value("symbols", json::array())) {
      if (s.value("q", "") == q) return s;
    }
    return nullptr;
  };
  json events = json::array();
  for (const Step& st : steps) {
    if (events.size() >= limit) break;
    json before = find_in(st.old_oid, st.old_path), after = find_in(st.new_oid, st.new_path);
    std::string hb = before.is_null() ? "" : before.value("h", ""), ha = after.is_null() ? "" : after.value("h", "");
    if (hb == ha) continue;
    std::string change = hb.empty() ? "added" : ha.empty() ? "removed" : "modified";
    json e = {{"commit", st.sha}, {"short", st.sha.substr(0, 7)}, {"date", st.date}, {"author", st.author},
              {"subject", st.subject}, {"change", change}, {"path", st.new_path}};
    if (!after.is_null()) e["line"] = after["l"];
    if (change == "modified") e["diff"] = definition_diff(st.old_oid, before, st.new_oid, after, 16);
    events.push_back(std::move(e));
  }
  return {{"name", target.value("n", name)}, {"q", q}, {"kind", target.value("k", "")}, {"path", path},
          {"line", target.value("l", 0)}, {"events", events}, {"commits_scanned", steps.size()}};
}

json RepoService::files_with_errors(const std::string& rev, size_t limit) {
  const std::string commit = resolve_rev(rev);
  auto ci = commit_index(commit);
  json arr = json::array();
  for (const auto& [path, lines] : ci->errors) {
    if (arr.size() >= limit) break;
    json e = {{"path", path}, {"lines", lines}};
    std::vector<std::string> text;
    try {
      std::vector<std::string> all = file_lines(commit, path);
      if (!lines.empty() && lines[0] >= 1 && lines[0] <= static_cast<int>(all.size())) e["text"] = all[static_cast<size_t>(lines[0] - 1)];
    } catch (const std::exception&) {
    }
    arr.push_back(std::move(e));
  }
  return {{"total", ci->errors.size()}, {"files", arr}};
}

}  // namespace hx
