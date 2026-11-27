// hxast v0: keep an AST index of a git repository up to date, parsing only what changed.
#include <algorithm>
#include <csignal>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>

#include <nlohmann/json.hpp>

#include "ast.hpp"
#include "git.hpp"
#include "hooks.hpp"
#include "indexer.hpp"
#include "server.hpp"
#include "store.hpp"

using namespace hx;

namespace {

constexpr const char* kPipelineId = HXAST_PIPELINE_ID;

const char* kUsage = R"(hxast v0: an AST index of a git repository that updates itself on every commit.

usage: hxast [-C <repo>] <command> [options]

commands:
  update          Index a commit (default HEAD). Only files whose content has no stored
                  AST yet are parsed. Also available as 'index'.
  show <path>     Print the AST of a file at an indexed commit as an outline.
  status          Show what is indexed.
  verify          Parse every file again from scratch and check it matches the index.
  serve           Start the web UI and the repository bot on http://127.0.0.1 (see below).
  install-hook    Install git hooks (post-commit, post-merge, post-rewrite) that run
                  'update' automatically.

options:
  -C <dir>        Run as if started in <dir>.
  --rev <rev>     Commit to use (default HEAD).
  -j <n>          Parser threads (default: number of cores, at most 8).
  --force         update: index again even if the commit is already indexed.
                  install-hook: overwrite hooks that were not written by hxast.
  --json          show: print the raw JSON instead of the outline.
  --port <n>      serve: port to listen on (default 8787, 0 = any free port).
  --open          serve: open the UI in your browser.

Languages: Python (.py .pyi) and C/C++ (.c .h .cc .cpp .cxx .hh .hpp .hxx).
The index lives in <git dir>/hxast/ and is never committed.

serve: the UI asks you for a repository. The bot needs a key in the environment:
  GEMINI_API_KEY      free tier from https://aistudio.google.com/apikey (default model gemini-3.8-flash)
  ANTHROPIC_API_KEY   Claude (default model claude-opus-5-5)
Optional: HXAST_PROVIDER (anthropic|gemini), HXAST_MODEL, HXAST_EFFORT (Claude only).
The key stays on the server and is never sent to the browser.
)";

struct Options {
  fs::path repo_dir = ".";
  std::string command;
  std::vector<std::string> args;
  std::string rev = "HEAD";
  unsigned jobs = 0;
  bool force = false;
  bool json = false;
  int port = 8787;
  bool open_browser = false;
};

unsigned default_jobs() {
  unsigned n = std::thread::hardware_concurrency();
  return std::clamp(n == 0 ? 4u : n, 1u, 8u);
}

Options parse_args(int argc, char** argv) {
  Options o;
  o.jobs = default_jobs();
  auto value = [&](int& i, const char* flag) -> std::string {
    if (i + 1 >= argc) throw std::runtime_error(std::string("missing value for ") + flag);
    return argv[++i];
  };
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "-C") o.repo_dir = value(i, "-C");
    else if (a == "--rev") o.rev = value(i, "--rev");
    else if (a == "-j") {
      int n = std::stoi(value(i, "-j"));
      if (n < 1) throw std::runtime_error("-j must be at least 1");
      o.jobs = static_cast<unsigned>(n);
    }
    else if (a == "--force") o.force = true;
    else if (a == "--json") o.json = true;
    else if (a == "--port") o.port = std::stoi(value(i, "--port"));
    else if (a == "--open") o.open_browser = true;
    else if (a == "-h" || a == "--help") o.command = "help";
    else if (!a.empty() && a[0] == '-') throw std::runtime_error("unknown option: " + a);
    else if (o.command.empty()) o.command = a;
    else o.args.push_back(a);
  }
  return o;
}

std::string short_id(const std::string& id) { return id.substr(0, 7); }

// ------------------------------------------------------------------- update

int cmd_update(const Repo& repo, const Options& o) {
  Store store(repo.git_dir / "hxast", kPipelineId);
  if (store.was_reset()) std::cerr << "hxast: parser versions changed since the last run; the old index was dropped\n";
  UpdateStats s = update(repo, store, o.rev, o.jobs, o.force);
  if (s.already_indexed) {
    std::cout << "hxast: " << short_id(s.commit) << "  already indexed (" << s.files << " files)\n";
    return 0;
  }
  std::cout << "hxast: " << short_id(s.commit) << "  files=" << s.files << "  parsed=" << s.parsed
            << "  reused=" << s.reused << "  changed=" << s.changed << "  removed=" << s.removed;
  if (s.skipped) std::cout << "  skipped=" << s.skipped;
  if (s.unsupported) std::cout << "  ignored=" << s.unsupported;
  std::cout << "  " << static_cast<long>(s.ms + 0.5) << " ms\n";
  return 0;
}

// --------------------------------------------------------------------- show

void print_outline(const nlohmann::json& n, int depth) {
  std::string line(static_cast<size_t>(depth) * 2, ' ');
  if (n.contains("f")) line += n["f"].get<std::string>() + ": ";
  line += n["t"].get<std::string>();
  if (n.contains("x")) line += " " + nlohmann::json(n["x"].get<std::string>()).dump();
  if (n.value("err", false)) line += "   <-- syntax error";
  if (n.value("trunc", false)) line += "   ...";
  std::cout << line << "\n";
  if (n.contains("c")) {
    for (const auto& c : n["c"]) print_outline(c, depth + 1);
  }
}

int cmd_show(const Repo& repo, const Options& o) {
  if (o.args.size() != 1) throw std::runtime_error("usage: hxast show <path> [--rev <rev>] [--json]");
  Store store(repo.git_dir / "hxast", kPipelineId);
  std::string commit = repo.resolve(o.rev);
  if (!store.has_snapshot(commit)) {
    throw std::runtime_error("commit " + short_id(commit) + " is not indexed; run 'hxast update --rev " + o.rev + "'");
  }
  Snapshot snap = store.get_snapshot(commit);
  auto it = std::lower_bound(snap.files.begin(), snap.files.end(), o.args[0],
                             [](const SnapshotFile& f, const std::string& p) { return f.path < p; });
  if (it == snap.files.end() || it->path != o.args[0]) {
    throw std::runtime_error("'" + o.args[0] + "' is not an indexed file in " + short_id(commit) +
                             " (unsupported language, or the path is wrong)");
  }
  std::string json = store.get_ast(it->lang, it->oid);
  if (o.json) {
    std::cout << json << "\n";
    return 0;
  }
  nlohmann::json doc = nlohmann::json::parse(json);
  if (doc.contains("skipped")) {
    std::cout << o.args[0] << ": not parsed (" << doc["skipped"].get<std::string>() << ")\n";
    return 0;
  }
  std::cout << o.args[0] << "  [" << doc["lang"].get<std::string>() << ", " << doc["bytes"].get<size_t>() << " bytes"
            << (doc["error"].get<bool>() ? ", has syntax errors" : "") << "]\n";
  print_outline(doc["root"], 0);
  return 0;
}

// ------------------------------------------------------------------- status

int cmd_status(const Repo& repo, const Options& o) {
  Store store(repo.git_dir / "hxast", kPipelineId);
  std::cout << "repository:   " << repo.root.string() << "\n";
  std::cout << "index:        " << store.dir().string() << "\n";
  try {
    std::string head = repo.resolve(o.rev);
    std::cout << o.rev << ":         " << short_id(head) << (store.has_snapshot(head) ? "  (indexed)" : "  (not indexed)") << "\n";
  } catch (const std::exception&) {
    std::cout << o.rev << ":         no commits yet\n";
  }
  if (auto last = store.last_commit()) std::cout << "last indexed: " << short_id(*last) << "\n";
  std::cout << "snapshots:    " << store.count_snapshots() << "\n";
  std::cout << "ASTs stored:  " << store.count_asts() << "\n";
  nlohmann::json u = store.last_update();
  if (!u.is_null()) {
    std::cout << "last update:  files=" << u.value("files", 0) << " parsed=" << u.value("parsed", 0)
              << " reused=" << u.value("reused", 0) << " changed=" << u.value("changed", 0) << " removed=" << u.value("removed", 0)
              << " (" << static_cast<long>(u.value("ms", 0.0) + 0.5) << " ms)\n";
  }
  return 0;
}

// ------------------------------------------------------------------- verify

int cmd_verify(const Repo& repo, const Options& o) {
  Store store(repo.git_dir / "hxast", kPipelineId);
  VerifyStats v = verify(repo, store, o.rev, o.jobs);
  std::cout << "hxast verify: " << short_id(v.commit) << "  checked=" << v.checked << "  mismatched=" << v.mismatched
            << "  missing=" << v.missing << "\n";
  if (v.mismatched || v.missing) {
    std::cout << "FAIL: the index does not match a fresh parse\n";
    return 1;
  }
  std::cout << "OK: the incremental index equals a fresh parse\n";
  return 0;
}

// --------------------------------------------------------------------- hook

int cmd_install_hook(const Repo& repo, const Options& o) {
  for (const std::string& p : install_hooks(repo, o.force)) std::cout << "installed " << p << "\n";
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGPIPE, SIG_IGN);  // writing to an exited git process must not kill us
  try {
    Options o = parse_args(argc, argv);
    if (o.command.empty() || o.command == "help") {
      std::cout << kUsage;
      return o.command.empty() ? 2 : 0;
    }
    if (o.command == "serve") {
      ServerOptions so;
      so.port = o.port;
      so.open_browser = o.open_browser;
      so.jobs = o.jobs;
      return run_server(so);
    }
    Repo repo = Repo::open(o.repo_dir);
    if (o.command == "update" || o.command == "index") return cmd_update(repo, o);
    if (o.command == "show") return cmd_show(repo, o);
    if (o.command == "status") return cmd_status(repo, o);
    if (o.command == "verify") return cmd_verify(repo, o);
    if (o.command == "install-hook") return cmd_install_hook(repo, o);
    std::cerr << "hxast: unknown command '" << o.command << "'\n\n" << kUsage;
    return 2;
  } catch (const std::exception& e) {
    std::cerr << "hxast: error: " << e.what() << "\n";
    return 2;
  }
}
