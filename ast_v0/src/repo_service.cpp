#include "repo_service.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <regex>
#include <sstream>

#include "ast.hpp"
#include "hooks.hpp"

namespace hx {
namespace {

constexpr size_t kMaxSourceBytes = 2u << 20;   // largest file the UI will show
constexpr size_t kMaxReadBytes = 1u << 20;     // largest file read_lines will open

std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
  return s;
}

std::string short_sha(const std::string& s) { return s.substr(0, 7); }

void check_path(const std::string& p) {
  if (p.empty() || p.size() > 500 || p[0] == '/' || p.find('\0') != std::string::npos) throw BadRequest("invalid path");
  size_t i = 0;
  while (i <= p.size()) {
    size_t j = p.find('/', i);
    if (j == std::string::npos) j = p.size();
    if (p.compare(i, j - i, "..") == 0) throw BadRequest("invalid path");
    i = j + 1;
  }
}

std::vector<std::string> split(const std::string& s, char sep) {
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

// Line number (1-based) of a byte offset.
int line_of(const std::vector<size_t>& starts, size_t byte) {
  return static_cast<int>(std::upper_bound(starts.begin(), starts.end(), byte) - starts.begin());
}

std::vector<size_t> line_starts(const std::string& src) {
  std::vector<size_t> v{0};
  for (size_t i = 0; i < src.size(); ++i) {
    if (src[i] == '\n') v.push_back(i + 1);
  }
  return v;
}

struct Outline {
  std::string text;
  size_t lines = 0;
  size_t max_lines = 0;
  size_t omitted = 0;
};

void outline_node(const json& n, int depth, int max_depth, const std::vector<size_t>& starts, Outline& o) {
  if (o.lines >= o.max_lines) {
    ++o.omitted;
  } else {
    std::string line(static_cast<size_t>(depth) * 2, ' ');
    if (n.contains("f")) line += n["f"].get<std::string>() + ": ";
    line += n.value("t", "");
    if (n.contains("x")) line += " " + json(n["x"].get<std::string>()).dump();
    if (n.value("err", false)) line += " [syntax error]";
    int a = line_of(starts, n.value("s", 0));
    int b = line_of(starts, std::max<size_t>(n.value("e", 0), 1) - 1);
    line += "  L" + std::to_string(a);
    if (b > a) line += "-" + std::to_string(b);
    auto kids = n.find("c");
    if (kids != n.end() && depth >= max_depth) line += "  (+" + std::to_string(kids->size()) + " children)";
    o.text += line + "\n";
    ++o.lines;
  }
  auto kids = n.find("c");
  if (kids == n.end() || depth >= max_depth) return;
  for (const json& c : *kids) outline_node(c, depth + 1, max_depth, starts, o);
}

}  // namespace

RepoService::RepoService(Repo repo, std::string name, const std::string& pipeline_id, unsigned jobs)
    : repo_(std::move(repo)), name_(std::move(name)), store_(repo_.git_dir / "hxast", pipeline_id), jobs_(jobs) {}

std::string RepoService::resolve_rev(const std::string& rev_in) {
  std::string rev = rev_in.empty() ? "HEAD" : rev_in;
  static const std::regex ok("^[A-Za-z0-9._/@~^{}-]{1,120}$");
  if (!std::regex_match(rev, ok) || rev[0] == '-') throw BadRequest("invalid revision");
  try {
    return repo_.resolve(rev);
  } catch (const std::exception&) {
    throw NotFound("unknown revision: " + rev);
  }
}

// ------------------------------------------------------------------ caches

std::shared_ptr<const Snapshot> RepoService::snapshot(const std::string& commit) {
  {
    std::lock_guard<std::mutex> lock(cache_mu_);
    auto it = snapshots_.find(commit);
    if (it != snapshots_.end()) return it->second;
  }
  if (!store_.has_snapshot(commit)) {
    throw NotIndexed("commit " + short_sha(commit) + " is not indexed yet");
  }
  auto snap = std::make_shared<const Snapshot>(store_.get_snapshot(commit));
  std::lock_guard<std::mutex> lock(cache_mu_);
  if (snapshots_.size() >= 6) snapshots_.erase(snapshots_.begin());
  snapshots_[commit] = snap;
  return snap;
}

std::shared_ptr<const RepoService::CommitFiles> RepoService::commit_files(const std::string& commit) {
  {
    std::lock_guard<std::mutex> lock(cache_mu_);
    auto it = files_.find(commit);
    if (it != files_.end()) return it->second;
  }
  auto cf = std::make_shared<CommitFiles>();
  cf->files = repo_.list_files(commit);
  std::sort(cf->files.begin(), cf->files.end(), [](const TreeEntry& a, const TreeEntry& b) { return a.path < b.path; });
  for (size_t i = 0; i < cf->files.size(); ++i) cf->by_path[cf->files[i].path] = i;
  std::lock_guard<std::mutex> lock(cache_mu_);
  if (files_.size() >= 6) files_.erase(files_.begin());
  files_[commit] = cf;
  return cf;
}

std::shared_ptr<const RepoService::CommitIndex> RepoService::commit_index(const std::string& commit) {
  {
    std::lock_guard<std::mutex> lock(cache_mu_);
    auto it = indexes_.find(commit);
    if (it != indexes_.end()) return it->second;
  }
  auto snap = snapshot(commit);
  auto ci = std::make_shared<CommitIndex>();
  for (const SnapshotFile& f : snap->files) {
    json doc = json::parse(store_.get_symbols(f.lang, f.oid), nullptr, false);
    if (doc.is_discarded()) continue;
    for (const json& s : doc.value("symbols", json::array())) {
      std::string n = s.value("n", "");
      ci->syms.push_back({f.path, n, lower(n), s.value("k", ""), s.value("l", 0)});
    }
    for (const json& im : doc.value("imports", json::array())) {
      std::string m = im.value("m", "");
      ci->imports.push_back({f.path, m, lower(m), im.value("l", 0)});
    }
  }
  std::lock_guard<std::mutex> lock(cache_mu_);
  if (indexes_.size() >= 6) indexes_.erase(indexes_.begin());
  indexes_[commit] = ci;
  return ci;
}

const SnapshotFile& RepoService::indexed_file(const Snapshot& snap, const std::string& path) {
  check_path(path);
  auto it = std::lower_bound(snap.files.begin(), snap.files.end(), path,
                             [](const SnapshotFile& f, const std::string& p) { return f.path < p; });
  if (it == snap.files.end() || it->path != path) {
    throw NotFound("'" + path + "' is not an indexed file at this commit (only Python and C/C++ files are indexed)");
  }
  return *it;
}

// ------------------------------------------------------------ overview

json RepoService::head() {
  std::string sha = repo_.resolve("HEAD");
  std::string subject = run_git(repo_.root, {"log", "-1", "--format=%s", sha});
  while (!subject.empty() && subject.back() == '\n') subject.pop_back();
  return {{"sha", sha}, {"short", short_sha(sha)}, {"subject", subject}, {"indexed", store_.has_snapshot(sha)}};
}

json RepoService::info() {
  json j = {{"name", name_}, {"root", repo_.root.string()}, {"hooks", hooks_installed(repo_)},
            {"astsStored", store_.count_asts()}, {"snapshots", store_.count_snapshots()},
            {"lastUpdate", store_.last_update()}};
  try {
    j["head"] = head();
  } catch (const std::exception&) {
    j["head"] = nullptr;  // no commits yet
  }
  return j;
}

json RepoService::commits(size_t limit) {
  limit = std::clamp<size_t>(limit, 1, 200);
  std::string out;
  try {
    out = run_git(repo_.root, {"log", "-n", std::to_string(limit), "--format=%H%x1f%an%x1f%aI%x1f%s"});
  } catch (const std::exception&) {
    return json::array();
  }
  json arr = json::array();
  for (const std::string& line : split(out, '\n')) {
    if (line.empty()) continue;
    auto f = split(line, '\x1f');
    if (f.size() < 4) continue;
    arr.push_back({{"sha", f[0]}, {"short", short_sha(f[0])}, {"author", f[1]}, {"date", f[2]}, {"subject", f[3]},
                   {"indexed", store_.has_snapshot(f[0])}});
  }
  return arr;
}

json RepoService::changed_files(const std::string& rev) {
  std::string commit = resolve_rev(rev);
  std::string out = run_git(repo_.root, {"diff-tree", "--no-commit-id", "--name-status", "-r", "-z", "--root", commit});
  json arr = json::array();
  auto parts = split(out, '\0');
  for (size_t i = 0; i + 1 < parts.size(); i += 2) {
    if (parts[i].empty()) break;
    arr.push_back({{"status", parts[i]}, {"path", parts[i + 1]}});
  }
  return {{"commit", commit}, {"files", arr}};
}

json RepoService::diff(const std::string& from, const std::string& to) {
  auto a = snapshot(resolve_rev(from));
  auto b = snapshot(resolve_rev(to));
  std::unordered_map<std::string, std::string> before;
  for (const auto& f : a->files) before[f.path] = f.oid;
  json added = json::array(), modified = json::array(), removed = json::array();
  for (const auto& f : b->files) {
    auto it = before.find(f.path);
    if (it == before.end()) added.push_back(f.path);
    else {
      if (it->second != f.oid) modified.push_back(f.path);
      before.erase(it);
    }
  }
  std::vector<std::string> gone;
  for (const auto& kv : before) gone.push_back(kv.first);
  std::sort(gone.begin(), gone.end());
  for (const auto& p : gone) removed.push_back(p);
  return {{"from", a->commit}, {"to", b->commit}, {"added", added}, {"modified", modified}, {"removed", removed}};
}

json RepoService::index(const std::string& rev, bool force) {
  std::string commit = resolve_rev(rev);
  std::lock_guard<std::mutex> lock(index_mu_);
  UpdateStats s = update(repo_, store_, commit, jobs_, force);
  return {{"commit", s.commit}, {"short", short_sha(s.commit)}, {"alreadyIndexed", s.already_indexed},
          {"files", s.files}, {"parsed", s.parsed}, {"reused", s.reused}, {"skipped", s.skipped},
          {"changed", s.changed}, {"removed", s.removed}, {"unsupported", s.unsupported}, {"ms", s.ms}};
}

json RepoService::install_hooks_now(bool force) {
  json paths = json::array();
  for (const auto& p : install_hooks(repo_, force)) paths.push_back(p);
  return {{"installed", paths}};
}

// ------------------------------------------------------------ indexed code

json RepoService::tree(const std::string& rev) {
  std::string commit = resolve_rev(rev);
  auto snap = snapshot(commit);
  json files = json::array();
  for (const auto& f : snap->files) files.push_back({{"path", f.path}, {"lang", f.lang}});
  return {{"commit", commit}, {"files", files}};
}

json RepoService::file(const std::string& rev, const std::string& path) {
  std::string commit = resolve_rev(rev);
  auto snap = snapshot(commit);
  const SnapshotFile& f = indexed_file(*snap, path);
  BlobReader reader(repo_);
  std::string data;
  BlobReader::Result r = reader.read(f.oid, kMaxSourceBytes, data);
  if (!r.found) throw NotFound("file content is missing from git");
  return {{"path", f.path}, {"lang", f.lang}, {"oid", f.oid}, {"size", r.size}, {"truncated", r.too_large},
          {"source", data}};
}

std::string RepoService::ast_json(const std::string& rev, const std::string& path) {
  auto snap = snapshot(resolve_rev(rev));
  const SnapshotFile& f = indexed_file(*snap, path);
  return store_.get_ast(f.lang, f.oid);
}

json RepoService::symbols_of(const std::string& rev, const std::string& path) {
  auto snap = snapshot(resolve_rev(rev));
  const SnapshotFile& f = indexed_file(*snap, path);
  return json::parse(store_.get_symbols(f.lang, f.oid));
}

json RepoService::find_symbols(const std::string& rev, const std::string& query, const std::string& kind, size_t limit) {
  if (query.empty() && kind.empty()) throw BadRequest("give a name or a kind to search for");
  limit = std::clamp<size_t>(limit, 1, 200);
  auto ci = commit_index(resolve_rev(rev));
  std::string lq = lower(query);
  struct Hit { int score; const SymEntry* s; };
  std::vector<Hit> hits;
  for (const SymEntry& s : ci->syms) {
    if (!kind.empty() && s.kind != kind) continue;
    int score = 2;
    if (!lq.empty()) {
      if (s.lname == lq) score = 0;
      else if (s.lname.rfind(lq, 0) == 0) score = 1;
      else {
        size_t sep = s.lname.rfind("::");
        if (sep != std::string::npos && s.lname.compare(sep + 2, std::string::npos, lq) == 0) score = 1;
        else if (s.lname.find(lq) == std::string::npos) continue;
      }
    }
    hits.push_back({score, &s});
  }
  std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
    if (a.score != b.score) return a.score < b.score;
    if (a.s->path != b.s->path) return a.s->path < b.s->path;
    return a.s->line < b.s->line;
  });
  json arr = json::array();
  for (size_t i = 0; i < hits.size() && i < limit; ++i) {
    const SymEntry& s = *hits[i].s;
    arr.push_back({{"path", s.path}, {"name", s.name}, {"kind", s.kind}, {"line", s.line}});
  }
  return {{"total", hits.size()}, {"results", arr}};
}

json RepoService::find_importers(const std::string& rev, const std::string& module, size_t limit) {
  if (module.empty()) throw BadRequest("give a module or header name");
  limit = std::clamp<size_t>(limit, 1, 200);
  auto ci = commit_index(resolve_rev(rev));
  std::string lm = lower(module);
  json arr = json::array();
  size_t total = 0;
  for (const ImportEntry& im : ci->imports) {
    if (im.lmodule.find(lm) == std::string::npos) continue;
    ++total;
    if (arr.size() < limit) arr.push_back({{"path", im.path}, {"import", im.module}, {"line", im.line}});
  }
  return {{"total", total}, {"results", arr}};
}

// ------------------------------------------------------------ text views

std::string RepoService::outline_text(const std::string& rev, const std::string& path, int max_depth, size_t max_lines) {
  std::string commit = resolve_rev(rev);
  auto snap = snapshot(commit);
  const SnapshotFile& f = indexed_file(*snap, path);
  json doc = json::parse(store_.get_ast(f.lang, f.oid));
  if (doc.contains("skipped")) return path + ": not parsed (" + doc["skipped"].get<std::string>() + ")\n";
  BlobReader reader(repo_);
  std::string src;
  reader.read(f.oid, kMaxSourceBytes, src);
  Outline o;
  o.max_lines = std::clamp<size_t>(max_lines, 10, 1000);
  std::vector<size_t> starts = line_starts(src);
  outline_node(doc["root"], 0, std::clamp(max_depth, 1, 12), starts, o);
  std::string head = path + "  [" + f.lang + ", " + std::to_string(starts.size()) + " lines" +
                     (doc.value("error", false) ? ", has syntax errors" : "") + "]\n";
  std::string tail;
  if (o.omitted) tail = "... " + std::to_string(o.omitted) + " more nodes not shown (raise max_lines or lower max_depth)\n";
  return head + o.text + tail;
}

std::string RepoService::read_lines(const std::string& rev, const std::string& path, int start, int end, size_t max_lines) {
  std::string commit = resolve_rev(rev);
  check_path(path);
  auto cf = commit_files(commit);
  auto it = cf->by_path.find(path);
  if (it == cf->by_path.end()) throw NotFound("no such file at this commit: " + path);
  BlobReader reader(repo_);
  std::string data;
  BlobReader::Result r = reader.read(cf->files[it->second].oid, kMaxReadBytes, data);
  if (!r.found) throw NotFound("file content is missing from git");
  if (r.too_large) throw BadRequest("file is larger than 1 MiB; use search_text or get_ast instead");
  if (std::memchr(data.data(), 0, std::min<size_t>(data.size(), 8000))) throw BadRequest("binary file");
  std::vector<std::string> lines = split(data, '\n');
  if (!lines.empty() && lines.back().empty()) lines.pop_back();
  int total = static_cast<int>(lines.size());
  start = std::max(1, start);
  end = end <= 0 ? total : std::min(end, total);
  if (start > end) throw BadRequest("empty line range (the file has " + std::to_string(total) + " lines)");
  size_t cap = std::clamp<size_t>(max_lines, 1, 500);
  bool cut = static_cast<size_t>(end - start + 1) > cap;
  if (cut) end = start + static_cast<int>(cap) - 1;
  std::ostringstream out;
  out << path << " (lines " << start << "-" << end << " of " << total << ")\n";
  int width = static_cast<int>(std::to_string(end).size());
  for (int i = start; i <= end; ++i) {
    std::string num = std::to_string(i);
    out << std::string(static_cast<size_t>(width) - num.size(), ' ') << num << " | " << lines[static_cast<size_t>(i - 1)] << "\n";
  }
  if (cut) out << "... stopped after " << cap << " lines; ask for the next range\n";
  return out.str();
}

json RepoService::search_text(const std::string& rev, const std::string& query, size_t limit) {
  if (query.empty() || query.size() > 200) throw BadRequest("query must be 1-200 characters");
  limit = std::clamp<size_t>(limit, 1, 100);
  std::string commit = resolve_rev(rev);
  // The query is passed after -e as a fixed string, so it can never be read as an option.
  std::vector<std::string> argv = git_command(repo_.root);
  for (const char* a : {"grep", "-n", "-I", "-F", "--no-color", "-e"}) argv.push_back(a);
  argv.push_back(query);
  argv.push_back(commit);
  argv.push_back("--");
  Subprocess p(argv);
  p.close_stdin();
  json arr = json::array();
  size_t seen = 0;
  std::string line;
  const std::string prefix = commit + ":";
  while (p.read_line(line)) {
    if (line.compare(0, prefix.size(), prefix) != 0) continue;
    std::string rest = line.substr(prefix.size());
    static const std::regex pos(":([0-9]+):");
    std::smatch m;
    if (!std::regex_search(rest, m, pos)) continue;
    ++seen;
    if (arr.size() >= limit) break;
    std::string text = rest.substr(static_cast<size_t>(m.position(0) + m.length(0)));
    if (text.size() > 200) text = text.substr(0, 200) + "...";
    arr.push_back({{"path", rest.substr(0, static_cast<size_t>(m.position(0)))}, {"line", std::stoi(m[1])}, {"text", text}});
  }
  return {{"results", arr}, {"limited", seen > arr.size() || arr.size() >= limit}};
}

json RepoService::list_files(const std::string& rev, const std::string& prefix, const std::string& lang, size_t limit) {
  limit = std::clamp<size_t>(limit, 1, 500);
  auto cf = commit_files(resolve_rev(rev));
  json arr = json::array();
  size_t total = 0;
  for (const TreeEntry& e : cf->files) {
    if (!prefix.empty() && e.path.rfind(prefix, 0) != 0) continue;
    const Language* l = language_for_path(e.path);
    if (!lang.empty() && (lang == "other" ? l != nullptr : (!l || lang != l->name))) continue;
    ++total;
    if (arr.size() < limit) arr.push_back({{"path", e.path}, {"lang", l ? json(l->name) : json(nullptr)}});
  }
  return {{"total", total}, {"files", arr}};
}

std::string RepoService::summary_for_prompt(const std::string& rev) {
  std::string commit = resolve_rev(rev);
  std::string subject = run_git(repo_.root, {"log", "-1", "--format=%s", commit});
  while (!subject.empty() && subject.back() == '\n') subject.pop_back();
  auto cf = commit_files(commit);
  std::map<std::string, size_t> langs, top;
  for (const TreeEntry& e : cf->files) {
    const Language* l = language_for_path(e.path);
    ++langs[l ? l->name : "other"];
    size_t slash = e.path.find('/');
    ++top[slash == std::string::npos ? "(top level files)" : e.path.substr(0, slash) + "/"];
  }
  std::ostringstream out;
  out << "Repository: " << name_ << "\nCommit: " << short_sha(commit) << " \"" << subject << "\"\n";
  out << "Files at this commit: " << cf->files.size() << " (";
  bool first = true;
  for (const auto& kv : langs) {
    out << (first ? "" : ", ") << kv.second << " " << kv.first;
    first = false;
  }
  out << ")\nTop-level layout:";
  size_t shown = 0;
  for (const auto& kv : top) {
    if (shown++ >= 25) break;
    out << " " << kv.first << "(" << kv.second << ")";
  }
  out << "\n";
  return out.str();
}

}  // namespace hx
