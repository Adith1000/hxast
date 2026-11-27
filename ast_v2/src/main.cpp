// hxast v2: keep an AST index of a git repository up to date, parsing only what changed (on the Helios DAG
// engine), and use it to give the repository bot, the web UI and MCP clients the right code for each question.
#include <algorithm>
#include <chrono>
#include <cctype>
#include <csignal>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>

#include <sys/resource.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include "ast.hpp"
#include "context.hpp"
#include "git.hpp"
#include "hooks.hpp"
#include "indexer.hpp"
#include "llm.hpp"
#include "mcp.hpp"
#include "repo_service.hpp"
#include "server.hpp"
#include "store.hpp"

using namespace hx;

namespace {

constexpr const char* kPipelineId = HXAST_PIPELINE_ID;

const char* kUsage = R"(hxast v2: an AST index of a git repository that updates itself on every commit.

usage: hxast [-C <repo>] <command> [options]

index
  update          Index a commit (default HEAD). Only file contents with no stored AST are parsed; the
                  work runs as a Helios DAG (parse batches, then publish). Also available as 'index'.
  status          Show what is indexed.
  verify          Parse every file again from scratch and check it matches the index.
  install-hook    Install git hooks (post-commit, post-merge, post-rewrite) that run 'update' automatically.
  bench           Measure this repository on a scratch index: cold index, each of the last --commits
                  commits (default 10), a no-op update, storage, loading for the bot, one context pack.

read the index
  show <path>     Print the AST of a file at an indexed commit as an outline.
  changes         Functions, classes and fields that a commit (--rev, default HEAD) added, removed,
                  modified, renamed or moved, with small diffs.
  history <path> <name>
                  The commits that changed one definition (e.g. history shop/pricing.py bulk_discount).
  errors          Files whose syntax tree has errors.
  context <question>
                  Print the code the bot would get for a question, picked from the AST index.
                  No model and no network are needed.

serve it
  serve           Start the web UI and the repository bot on http://127.0.0.1 (see below).
  mcp             Serve the index to an MCP client (Claude Code, Claude Desktop, IDEs) on stdin/stdout:
                  get_context plus the bot's 13 read-only tools. New commits are indexed on demand.
                    claude mcp add hxast -- /path/to/hxast -C /path/to/repo mcp
  doctor [folder ...]
                  Check what the bot and the index need: git, the settings, the model key, the network, the
                  model name (with one tiny test question), and that each given repository indexes and verifies.

run on a Helios cluster
  plan-helios <folder>
                  Write the indexing job of a commit for an unmodified Helios master and workers: tasks.json
                  (parse batches, then publish) and one script per task. Workers need the repository and
                  hxast at the same paths (a shared disk).
  parse-batch <file>
                  Parse one batch of a plan (what each Helios task runs).
  publish <plan.json>
                  Publish a planned commit once its batches are parsed (the last Helios task).

options:
  -C <dir>        Run as if started in <dir>.
  --rev <rev>     Commit to use (default HEAD).
  -j <n>          Parser threads (default: number of cores, at most 8).
  --force         update: index again even if the commit is already indexed.
                  install-hook: overwrite hooks that were not written by hxast.
  --json          show: print the raw JSON instead of the outline. context, changes, history: print JSON.
  --port <n>      serve: port to listen on (default 8787, 0 = any free port).
  --bind <addr>   serve: address to listen on (default 127.0.0.1; 0.0.0.0 in a container).
  --open          serve: open the UI in your browser.
  --focus <path[:line[-line]]>
                  context: act as if this code were selected in the UI.
  --budget <n>    context: token budget of the pack (default 6000).
  --batches <n>   plan-helios: number of parse tasks (default: about 200 file contents each).
  --commits <n>   bench: commits to replay after the cold index (default 10).

Languages: Python (.py .pyi), C/C++ (.c .h .cc .cpp .cxx .hh .hpp .hxx), JavaScript (.js .mjs .cjs .jsx),
TypeScript (.ts .mts .cts .tsx), Java (.java) and Go (.go).
The index lives in <git dir>/hxast/ and is never committed.

serve: the UI asks you for a repository. The bot needs a key in the environment:
  GEMINI_API_KEY      free tier from https://aistudio.google.com/apikey (default model gemini-3.8-flash)
  ANTHROPIC_API_KEY   Claude (default model claude-opus-5-5)
Optional: HXAST_PROVIDER (anthropic|gemini), HXAST_MODEL, HXAST_EFFORT (Claude only),
HXAST_MAX_CALLS (model calls per question, 1-12, default 2; the last one may not use tools).
With no key set, 'serve' asks for one at the terminal.
The key stays on the server and is never sent to the browser.
Context for each question (picked from the AST index):
  HXAST_CONTEXT         hybrid (default: context + tools), pack (context only), tools (tools only, as in v0)
  HXAST_CONTEXT_TOKENS  budget of one context pack (default 6000)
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
  std::string focus;    // context: path[:line[-line]]
  size_t budget = 6000; // context: token budget
  size_t batches = 0;   // plan-helios: number of parse tasks (0 = about 200 files each)
  size_t commits = 10;  // bench: commits to replay
  std::string bind = "127.0.0.1";   // serve: address to listen on
};

fs::path g_self;   // this program, for the scripts that plan-helios writes

fs::path find_self(const char* argv0) {
  std::string a = argv0 ? argv0 : "hxast";
  std::error_code ec;
  if (a.find('/') != std::string::npos) return fs::canonical(a, ec);
  const char* path = std::getenv("PATH");
  std::istringstream ps(path ? path : "");
  for (std::string dir; std::getline(ps, dir, ':');) {
    fs::path c = fs::path(dir.empty() ? "." : dir) / a;
    if (fs::is_regular_file(c, ec)) return fs::canonical(c, ec);
  }
  return a;
}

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
    else if (a == "--focus") o.focus = value(i, "--focus");
    else if (a == "--budget") {
      long n = std::stol(value(i, "--budget"));
      if (n < 100 || n > 200000) throw std::runtime_error("--budget must be between 100 and 200000");
      o.budget = static_cast<size_t>(n);
    }
    else if (a == "--batches") {
      long n = std::stol(value(i, "--batches"));
      if (n < 1 || n > 10000) throw std::runtime_error("--batches must be between 1 and 10000");
      o.batches = static_cast<size_t>(n);
    }
    else if (a == "--commits") {
      long n = std::stol(value(i, "--commits"));
      if (n < 0 || n > 1000) throw std::runtime_error("--commits must be between 0 and 1000");
      o.commits = static_cast<size_t>(n);
    }
    else if (a == "--bind") o.bind = value(i, "--bind");
    else if (a == "-h" || a == "--help") o.command = "help";
    else if (!a.empty() && a[0] == '-') throw std::runtime_error("unknown option: " + a);
    else if (o.command.empty()) o.command = a;
    else o.args.push_back(a);
  }
  return o;
}

std::string short_id(const std::string& id) { return id.substr(0, 7); }

// ------------------------------------------------------------------- update

void print_update(const UpdateStats& s);

int cmd_update(const Repo& repo, const Options& o) {
  Store store(repo.git_dir / "hxast", kPipelineId);
  if (store.was_reset()) std::cerr << "hxast: parser versions changed since the last run; the old index was dropped\n";
  UpdateStats s = update(repo, store, o.rev, o.jobs, o.force);
  if (s.already_indexed) {
    std::cout << "hxast: " << short_id(s.commit) << "  already indexed (" << s.files << " files)\n";
    return 0;
  }
  print_update(s);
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

// ------------------------------------------------------- changes, history, errors

int cmd_changes(const Repo& repo, const Options& o) {
  RepoService svc(repo, repo.root.filename().string(), kPipelineId, o.jobs);
  nlohmann::json c = svc.symbol_changes(o.rev);
  if (o.json) {
    std::cout << c.dump(2) << "\n";
    return 0;
  }
  std::cout << c["short"].get<std::string>() << "  " << c["subject"].get<std::string>() << "\n";
  for (const auto& f : c["files"]) {
    std::cout << "  " << f["status"].get<std::string>() << " " << f["path"].get<std::string>();
    if (f.contains("old_path")) std::cout << "  (from " << f["old_path"].get<std::string>() << ")";
    std::cout << "\n";
    for (const auto& s : f["symbols"]) {
      std::cout << "      " << s["change"].get<std::string>() << " " << s["kind"].get<std::string>() << " "
                << s["q"].get<std::string>() << "  (line " << s["line"].get<int>() << ")";
      if (s.contains("from")) std::cout << "  from " << s["from"].get<std::string>();
      std::cout << "\n";
      if (s.contains("diff")) {
        std::istringstream d(s["diff"].get<std::string>());
        for (std::string line; std::getline(d, line);) std::cout << "          " << line << "\n";
      }
    }
  }
  if (c["files"].empty()) std::cout << "  no changes to Python, C/C++, JavaScript/TypeScript, Java or Go files\n";
  return 0;
}

int cmd_history(const Repo& repo, const Options& o) {
  if (o.args.size() != 2) throw std::runtime_error("usage: hxast history <path> <name> [--rev R]");
  RepoService svc(repo, repo.root.filename().string(), kPipelineId, o.jobs);
  nlohmann::json h = svc.symbol_history(o.rev, o.args[0], o.args[1], 20);
  if (o.json) {
    std::cout << h.dump(2) << "\n";
    return 0;
  }
  std::cout << h["kind"].get<std::string>() << " " << h["q"].get<std::string>() << "  " << h["path"].get<std::string>()
            << ":" << h["line"].get<int>() << "\n";
  for (const auto& e : h["events"]) {
    std::cout << "  " << e["short"].get<std::string>() << "  " << e["date"].get<std::string>().substr(0, 10) << "  "
              << e["change"].get<std::string>() << "  " << e["subject"].get<std::string>() << "  (" << e["author"].get<std::string>() << ")\n";
    if (e.contains("diff")) {
      std::istringstream d(e["diff"].get<std::string>());
      for (std::string line; std::getline(d, line);) std::cout << "        " << line << "\n";
    }
  }
  if (h["events"].empty()) std::cout << "  no change found in the last " << h["commits_scanned"].get<size_t>() << " commits of the file\n";
  return 0;
}

int cmd_errors(const Repo& repo, const Options& o) {
  RepoService svc(repo, repo.root.filename().string(), kPipelineId, o.jobs);
  std::string commit = svc.resolve_rev(o.rev);
  if (!svc.is_indexed(commit)) throw std::runtime_error("commit " + short_id(commit) + " is not indexed; run 'hxast update'");
  nlohmann::json e = svc.files_with_errors(o.rev, 200);
  for (const auto& f : e["files"]) {
    std::cout << f["path"].get<std::string>() << ":" << f["lines"][0].get<int>();
    if (f.contains("text")) std::cout << "  " << f["text"].get<std::string>();
    std::cout << "\n";
  }
  std::cout << e["total"].get<size_t>() << " file(s) with syntax errors\n";
  return 0;
}

// ------------------------------------------------------------------ context

int cmd_context(const Repo& repo, const Options& o) {
  if (o.args.empty()) throw std::runtime_error("usage: hxast context \"<question>\" [--focus path[:line[-line]]] [--budget n]");
  RepoService svc(repo, repo.root.filename().string(), kPipelineId, o.jobs);
  ContextRequest req;
  req.commit = svc.resolve_rev(o.rev);
  if (!svc.is_indexed(req.commit)) {
    throw std::runtime_error("commit " + short_id(req.commit) + " is not indexed; run 'hxast update --rev " + o.rev + "'");
  }
  for (const std::string& a : o.args) req.question += (req.question.empty() ? "" : " ") + a;
  if (!o.focus.empty()) {
    // path, path:line or path:line-line
    std::string f = o.focus;
    size_t colon = f.rfind(':');
    if (colon != std::string::npos && colon + 1 < f.size() && std::isdigit(static_cast<unsigned char>(f[colon + 1]))) {
      std::string lines = f.substr(colon + 1);
      f = f.substr(0, colon);
      size_t dash = lines.find('-');
      req.focus_start = std::stoi(lines.substr(0, dash));
      req.focus_end = dash == std::string::npos ? req.focus_start : std::stoi(lines.substr(dash + 1));
    }
    RepoService::validate_path(f);
    req.focus_path = f;
  }
  req.budget = o.budget;
  ContextPack pack = build_context(svc, req);
  if (o.json) {   // the items with their sections, levels and reasons, plus the text
    std::cout << pack.to_json(true).dump(2) << "\n";
    return 0;
  }
  if (pack.text.empty()) {
    std::cout << "Nothing in the index matched this question.\n";
    return 0;
  }
  std::cout << pack.text;
  std::cerr << "\n" << pack.items.size() << " items, " << pack.tokens << " of " << pack.budget << " tokens";
  if (!pack.anchors.empty()) {
    std::cerr << ", about:";
    for (size_t i = 0; i < pack.anchors.size() && i < 5; ++i) std::cerr << (i ? ", " : " ") << pack.anchors[i];
  }
  std::cerr << "\n";
  return 0;
}

// ------------------------------------------------------------------- doctor

// Checks what the bot and the index depend on and says how to fix what fails. Exit code 1 if anything failed.
int cmd_doctor(const Options& o) {
  int failed = 0;
  auto ok = [](const std::string& s) { std::cout << "  ok    " << s << "\n"; };
  auto bad = [&](const std::string& s, const std::string& fix) {
    ++failed;
    std::cout << "  FAIL  " << s << "\n        fix: " << fix << "\n";
  };
  auto warn = [](const std::string& s) { std::cout << "  note  " << s << "\n"; };
  std::cout << "hxast doctor\n";

  // 1. git
  try {
    std::string v = run_git(".", {"--version"});
    while (!v.empty() && v.back() == '\n') v.pop_back();
    ok(v);
  } catch (const std::exception&) {
    bad("git is not installed or not on PATH", "install the Xcode command line tools: xcode-select --install");
  }

  // 2. settings
  LlmSettings llm;
  ContextSettings ctx;
  try {
    llm = llm_settings_from_env();
    ctx = ContextSettings::from_env();
    ok("context: " + ctx.mode + (ctx.mode == "tools" ? "" : ", " + std::to_string(ctx.budget) + " tokens") +
       "; at most " + std::to_string(llm.max_calls) + " model call(s) per question");
  } catch (const std::exception& e) {
    bad(e.what(), "correct or unset that environment variable");
  }

  // 3. the model: key, network, model name, and one tiny question
  if (!llm.enabled()) {
    bad("no model key: the bot would be off", "read -s GEMINI_API_KEY && export GEMINI_API_KEY   (key from https://aistudio.google.com/apikey)");
  } else {
    const char* key_var = llm.provider == "gemini" ? (std::getenv("GEMINI_API_KEY") ? "GEMINI_API_KEY" : "GOOGLE_API_KEY")
                                                   : "ANTHROPIC_API_KEY";
    ok("provider: " + llm.provider + " (key from " + key_var + ")");
    if (llm.provider == "gemini") {
      std::string key = llm.gemini.api_key;
      if (key.rfind("AIza", 0) != 0) warn("Gemini keys from AI Studio usually start with 'AIza'; this one does not");
      ModelCheck mc = check_gemini_model(llm);
      if (!mc.listed) bad(mc.message, "check the key and the internet connection (try a phone hotspot)");
      else if (!mc.available) bad(mc.message, mc.flash_models.empty() ? "create a new key in AI Studio" : "export HXAST_MODEL=" + mc.flash_models.front());
      else {
        ok("model " + mc.chosen + " is available to this key");
        if (!mc.message.empty()) warn(mc.message);
      }
    }
    if (failed == 0) {
      auto t0 = std::chrono::steady_clock::now();
      std::unique_ptr<ChatSession> s = make_session(llm, "You are a connectivity check. Reply with the single word OK.",
                                                    nlohmann::json::array(),
                                                    nlohmann::json::array({{{"role", "user"}, {"content", "Say OK."}}}));
      s->on_notice = [&](const std::string& n) { warn(n); };
      StepResult r = s->step();
      double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      std::string answer;
      for (const std::string& x : r.texts) answer += x;
      if (r.stop == StepResult::Stop::Done && !answer.empty()) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.1f", secs);
        ok(std::string("test question answered by ") + llm.model() + " in " + buf + " s");
      } else {
        bad("the test question failed: " + (r.error.empty() ? std::string("no answer") : r.error),
            "check the key, the model name (HXAST_MODEL) and the network");
      }
    }
  }

  // 4. the repositories given: open, index, verify
  for (const std::string& dir : o.args) {
    try {
      Repo repo = Repo::open(dir);
      Store store(repo.git_dir / "hxast", kPipelineId);
      UpdateStats u = update(repo, store, "HEAD", o.jobs, false);
      VerifyStats v = verify(repo, store, "HEAD", o.jobs);
      if (v.mismatched || v.missing) bad(repo.root.string() + ": the index does not match a fresh parse", "hxast -C <folder> update --force");
      else ok(repo.root.string() + ": " + std::to_string(u.files) + " files indexed at " + short_id(u.commit) + ", verify OK");
    } catch (const std::exception& e) {
      bad(dir + ": " + e.what(), "check the folder path; it must be a git repository with at least one commit");
    }
  }

  std::cout << (failed ? "\n" + std::to_string(failed) + " problem(s) found.\n"
                       : "\nAll checks passed.\n");
  return failed ? 1 : 0;
}


// ------------------------------------------------ Helios cluster: plan, parse-batch, publish

std::string sh_quote(const std::string& s) {
  std::string out = "'";
  for (char c : s) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
  return out + "'";
}

void print_update(const UpdateStats& s) {
  std::cout << "hxast: " << short_id(s.commit) << "  files=" << s.files << "  parsed=" << s.parsed
            << "  reused=" << s.reused << "  changed=" << s.changed << "  removed=" << s.removed;
  if (s.skipped) std::cout << "  skipped=" << s.skipped;
  if (s.unsupported) std::cout << "  ignored=" << s.unsupported;
  std::cout << "  " << static_cast<long>(s.ms + 0.5) << " ms\n";
}

// Writes what indexing a commit takes as a Helios job: tasks.json (parse batches, then "publish", which
// depends on all of them) and one shell script per task, for an unmodified Helios master and workers.
int cmd_plan_helios(const Repo& repo, const Options& o) {
  if (o.args.size() != 1) throw std::runtime_error("usage: hxast plan-helios <folder> [--rev R] [--batches N]");
  Store store(repo.git_dir / "hxast", kPipelineId);
  UpdatePlan plan = plan_update(repo, store, o.rev, o.force);
  if (plan.already_indexed) {
    std::cout << "hxast: " << short_id(plan.commit) << "  already indexed; nothing to plan\n";
    return 0;
  }
  fs::path dir = fs::absolute(o.args[0]);
  fs::create_directories(dir / "batches");
  fs::create_directories(dir / "scripts");
  for (const fs::path& sub : {dir / "batches", dir / "scripts"}) {   // a previous plan's files
    for (const auto& e : fs::directory_iterator(sub)) {
      std::string n = e.path().filename().string();
      if (n.rfind("parse-", 0) == 0 || n == "publish.sh") fs::remove(e.path());
    }
  }
  const size_t n = plan.work.empty() ? 0
                   : std::min(plan.work.size(), o.batches ? o.batches : (plan.work.size() + 199) / 200);
  const std::string hx = sh_quote(g_self.string()), root = sh_quote(repo.root.string());
  nlohmann::json tasks = nlohmann::json::array();
  std::vector<std::string> ids;
  for (size_t b = 0; b < n; ++b) {
    char name[32];
    std::snprintf(name, sizeof name, "parse-%04zu", b);
    std::ofstream list(dir / "batches" / (std::string(name) + ".txt"));
    size_t count = 0;
    for (size_t i = b; i < plan.work.size(); i += n, ++count) list << plan.work[i].first << " " << plan.work[i].second << "\n";
    std::ofstream sh(dir / "scripts" / (std::string(name) + ".sh"));
    sh << "#!/bin/sh\n# hxast: parse " << count << " file contents of " << short_id(plan.commit) << " (written by plan-helios)\n"
       << "exec " << hx << " -C " << root << " parse-batch " << sh_quote((dir / "batches" / (std::string(name) + ".txt")).string()) << "\n";
    tasks.push_back({{"id", name}, {"priority", static_cast<int>(count)}, {"runtime", "sh"}, {"script_name", std::string(name) + ".sh"}});
    ids.push_back(name);
  }
  {
    std::ofstream pj(dir / "plan.json");
    pj << plan_to_json(plan).dump() << "\n";
    std::ofstream sh(dir / "scripts" / "publish.sh");
    sh << "#!/bin/sh\n# hxast: publish the index of " << short_id(plan.commit) << " once every batch is parsed\n"
       << "exec " << hx << " -C " << root << " publish " << sh_quote((dir / "plan.json").string()) << "\n";
  }
  tasks.push_back({{"id", "publish"}, {"priority", 0}, {"deps", ids}, {"runtime", "sh"}, {"script_name", "publish.sh"}});
  std::ofstream(dir / "tasks.json") << tasks.dump(2) << "\n";

  std::cout << "hxast: plan for " << short_id(plan.commit) << ": " << plan.snapshot.files.size() << " files, "
            << plan.work.size() << " file contents to parse in " << n << " batch(es), then publish"
            << (plan.delta ? " (changes since " + short_id(plan.base) + ")" : "") << "\n"
            << "wrote " << (dir / "tasks.json").string() << " and " << n + 1 << " script(s)\n\n"
            << "run it on Helios (the workers need this repository and hxast at the same paths, e.g. a shared disk):\n"
            << "  SCRIPTS_DIR=" << sh_quote((dir / "scripts").string()) << " master_node " << sh_quote((dir / "tasks.json").string()) << "\n"
            << "  MASTER_IP=<master address> worker_node      # on each worker\n";
  return 0;
}

int cmd_parse_batch(const Repo& repo, const Options& o) {
  if (o.args.size() != 1) throw std::runtime_error("usage: hxast parse-batch <file with one 'language blob-id' per line>");
  Store store(repo.git_dir / "hxast", kPipelineId);
  std::ifstream in(o.args[0]);
  if (!in) throw std::runtime_error("cannot read " + o.args[0]);
  std::vector<std::pair<std::string, std::string>> items;
  for (std::string lang, oid; in >> lang >> oid;) {
    if (!language_by_name(lang)) throw std::runtime_error("unknown language in batch: " + lang);
    items.emplace_back(lang, oid);
  }
  size_t parsed = ensure_parsed(repo, store, items);
  std::cout << "hxast: parsed " << parsed << " of " << items.size() << " (the rest were stored already)\n";
  return 0;
}

int cmd_publish(const Repo& repo, const Options& o) {
  if (o.args.size() != 1) throw std::runtime_error("usage: hxast publish <plan.json>");
  Store store(repo.git_dir / "hxast", kPipelineId);
  std::ifstream in(o.args[0]);
  if (!in) throw std::runtime_error("cannot read " + o.args[0]);
  UpdatePlan plan = plan_from_json(nlohmann::json::parse(in));
  if (repo.resolve(plan.commit) != plan.commit) throw std::runtime_error("the plan's commit is not in this repository");
  if (plan.delta && !store.has_snapshot(plan.base)) throw std::runtime_error("the plan's base commit is no longer indexed; plan again");
  print_update(publish_update(store, plan, plan.work.size(), 0, 0));
  return 0;
}

// -------------------------------------------------------------------- bench

// Measures this repository on a scratch index (the real one is not touched): a cold index of an older
// commit, every commit after it one by one, a no-op update, storage, loading the index for the bot and
// picking the context for one question.
int cmd_bench(const Repo& repo, const Options& o) {
  using clock = std::chrono::steady_clock;
  auto ms_since = [](clock::time_point t) { return std::chrono::duration<double, std::milli>(clock::now() - t).count(); };
  const std::string tip = repo.resolve(o.rev);
  std::vector<std::string> chain;   // oldest first
  {
    std::istringstream rl(run_git(repo.root, {"rev-list", "--first-parent", "--max-count=" + std::to_string(o.commits + 1), tip}));
    for (std::string c; std::getline(rl, c);) if (!c.empty()) chain.insert(chain.begin(), c);
  }
  fs::path dir = repo.git_dir / ("hxast-bench-" + std::to_string(::getpid()));
  struct Cleanup {
    fs::path p;
    ~Cleanup() { std::error_code ec; fs::remove_all(p, ec); }
  } cleanup{dir};
  Store store(dir, kPipelineId);

  std::cout << "hxast bench: " << repo.root.filename().string() << " at " << short_id(tip) << ", " << o.jobs << " thread(s)\n";
  auto t = clock::now();
  UpdateStats cold = update(repo, store, chain.front(), o.jobs, false);
  double cold_ms = ms_since(t);
  std::cout << "  cold index      " << cold.files << " files (" << cold.parsed << " parsed) in "
            << static_cast<long>(cold_ms + 0.5) << " ms";
  if (cold_ms > 0 && cold.parsed) std::cout << "  = " << static_cast<long>(cold.parsed * 1000.0 / cold_ms) << " files/s";
  std::cout << "   [" << short_id(chain.front()) << "]\n";

  std::vector<double> inc;
  size_t inc_parsed = 0;
  for (size_t i = 1; i < chain.size(); ++i) {
    t = clock::now();
    UpdateStats s = update(repo, store, chain[i], o.jobs, false);
    inc.push_back(ms_since(t));
    inc_parsed += s.parsed;
  }
  if (!inc.empty()) {
    std::vector<double> sorted = inc;
    std::sort(sorted.begin(), sorted.end());
    std::cout << "  each commit     " << inc.size() << " commits: median " << static_cast<long>(sorted[sorted.size() / 2] + 0.5)
              << " ms, slowest " << static_cast<long>(sorted.back() + 0.5) << " ms, " << inc_parsed << " file contents parsed in all\n";
  }
  t = clock::now();
  update(repo, store, tip, o.jobs, false);
  std::cout << "  no-op update    " << static_cast<long>(ms_since(t) + 0.5) << " ms\n";

  uintmax_t jz = 0, raw = 0, sym = 0, snap = 0;
  size_t asts = 0, full = 0, deltas = 0;
  for (const auto& e : fs::recursive_directory_iterator(dir / "asts")) {
    if (!e.is_regular_file()) continue;
    std::string n = e.path().filename().string();
    if (n.size() > 3 && n.compare(n.size() - 3, 3, ".jz") == 0) {
      ++asts;
      jz += e.file_size();
      std::ifstream f(e.path(), std::ios::binary);
      unsigned char h[8] = {};
      f.read(reinterpret_cast<char*>(h), 8);
      uint64_t size = 0;
      for (int k = 7; k >= 0; --k) size = (size << 8) | h[k];
      raw += size;
    } else if (n.find(".sym.json") != std::string::npos) {
      sym += e.file_size();
    }
  }
  for (const auto& e : fs::directory_iterator(dir / "snapshots")) {
    snap += e.file_size();
    std::ifstream f(e.path());
    std::string head(200, '\0');
    f.read(head.data(), 200);
    (head.find("\"base\"") != std::string::npos ? deltas : full)++;
  }
  auto mb = [](uintmax_t b) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.1f MB", b / 1048576.0);
    return std::string(buf);
  };
  std::cout << "  storage         " << asts << " ASTs: " << mb(jz) << " compressed (" << mb(raw) << " as JSON), symbols "
            << mb(sym) << ", snapshots " << mb(snap) << " (" << full << " full, " << deltas << " as changes)\n";

  RepoService svc(repo, repo.root.filename().string(), kPipelineId, o.jobs, dir);
  t = clock::now();
  svc.find_symbols(tip, "main", "", 5);
  std::cout << "  load for bot    " << static_cast<long>(ms_since(t) + 0.5) << " ms (symbols and links of every file)\n";
  ContextRequest req;
  req.commit = tip;
  req.question = "How is this repository organised, and where does the main work happen?";
  t = clock::now();
  ContextPack pack = build_context(svc, req);
  std::cout << "  context pack    " << static_cast<long>(ms_since(t) + 0.5) << " ms, " << pack.tokens << " tokens for one question\n";

  struct rusage ru {};
  getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
  double rss = ru.ru_maxrss / 1048576.0;   // bytes
#else
  double rss = ru.ru_maxrss / 1024.0;      // kilobytes
#endif
  std::cout << "  peak memory     " << static_cast<long>(rss + 0.5) << " MB\n";
  if (cold.parsed < 200) {
    std::cout << "  projection      not shown: " << cold.parsed << " files are too few (fixed costs would dominate)\n";
  } else {
    double per_file = cold_ms / cold.parsed;
    std::cout << "  projection      at this speed, a cold index of 10,000 files takes about "
              << static_cast<long>(per_file * 10000 / 1000 + 0.5) << " s and 100,000 files about "
              << static_cast<long>(per_file * 100000 / 1000 + 0.5) << " s; a commit costs what it changes\n";
  }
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
    g_self = find_self(argc > 0 ? argv[0] : nullptr);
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
      so.bind = o.bind;
      return run_server(so);
    }
    if (o.command == "doctor") return cmd_doctor(o);
    Repo repo = Repo::open(o.repo_dir);
    if (o.command == "update" || o.command == "index") return cmd_update(repo, o);
    if (o.command == "show") return cmd_show(repo, o);
    if (o.command == "context") return cmd_context(repo, o);
    if (o.command == "changes") return cmd_changes(repo, o);
    if (o.command == "history") return cmd_history(repo, o);
    if (o.command == "errors") return cmd_errors(repo, o);
    if (o.command == "status") return cmd_status(repo, o);
    if (o.command == "verify") return cmd_verify(repo, o);
    if (o.command == "install-hook") return cmd_install_hook(repo, o);
    if (o.command == "plan-helios") return cmd_plan_helios(repo, o);
    if (o.command == "parse-batch") return cmd_parse_batch(repo, o);
    if (o.command == "publish") return cmd_publish(repo, o);
    if (o.command == "bench") return cmd_bench(repo, o);
    if (o.command == "mcp") return run_mcp(repo, o.rev, o.jobs, kPipelineId, std::cin, std::cout);
    std::cerr << "hxast: unknown command '" << o.command << "'\n\n" << kUsage;
    return 2;
  } catch (const std::exception& e) {
    std::cerr << "hxast: error: " << e.what() << "\n";
    return 2;
  }
}
