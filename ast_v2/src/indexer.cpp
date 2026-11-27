#include "indexer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ast.hpp"
#include "symbols.hpp"
// The Helios DAG engine (../include): Task, sanitize_dag, run_scheduler, ThreadPool.
#include "scheduler.hpp"
#include "task.hpp"
#include "thread_pool.hpp"

namespace hx {
namespace {

constexpr int kMaxSnapshotDepth = 32;   // a full snapshot at least every 32 commits

std::mutex& helios_mutex() {
  static std::mutex m;
  return m;
}

constexpr size_t kMaxFileBytes = 1u << 20;  // files above 1 MiB are not parsed
constexpr size_t kBinarySniffBytes = 8000;

// One unit of work: a distinct (language, file content) pair.
struct Item {
  const Language* lang;
  std::string oid;
};

struct Parsed {
  std::string ast;
  std::string symbols;
};

// The AST and symbols (or skip markers) for one file content. Used by both update and verify,
// so "verify" checks exactly what "update" would have stored.
Parsed parse_blob(BlobReader& reader, AstBuilder& builder, const Language& lang, const std::string& oid) {
  std::string data;
  BlobReader::Result r = reader.read(oid, kMaxFileBytes, data);
  if (!r.found) throw std::runtime_error("file content not found in git: " + oid);
  if (r.too_large) return {skipped_ast_json("too_large"), empty_symbols_json()};
  if (std::memchr(data.data(), 0, std::min(data.size(), kBinarySniffBytes))) {
    return {skipped_ast_json("binary"), empty_symbols_json()};
  }
  Parsed p;
  p.ast = builder.build(lang, data);
  nlohmann::json doc = nlohmann::json::parse(p.ast);
  p.symbols = extract_symbols(doc["root"], data, lang.name);
  return p;
}

// Runs fn(reader, builder, item) over all items on several threads.
// Each thread has its own git reader and parser; items are split by index, so no queue is needed.
template <class Fn>
void for_each_parallel(const Repo& repo, const std::vector<Item>& items, unsigned threads, Fn&& fn) {
  if (items.empty()) return;
  unsigned n = std::max(1u, std::min<unsigned>(threads, static_cast<unsigned>(items.size())));

  // Start the git processes from this thread before any worker thread exists.
  std::vector<std::unique_ptr<BlobReader>> readers;
  for (unsigned t = 0; t < n; ++t) readers.push_back(std::make_unique<BlobReader>(repo));

  std::atomic<size_t> errors{0};
  std::mutex mu;
  std::string first_error;
  std::vector<std::thread> pool;
  for (unsigned t = 0; t < n; ++t) {
    pool.emplace_back([&, t] {
      AstBuilder builder;
      for (size_t i = t; i < items.size(); i += n) {
        try {
          fn(*readers[t], builder, items[i]);
        } catch (const std::exception& e) {
          ++errors;
          std::lock_guard<std::mutex> lock(mu);
          if (first_error.empty()) first_error = e.what();
        }
      }
    });
  }
  for (auto& th : pool) th.join();
  if (errors) {
    throw std::runtime_error(std::to_string(errors.load()) + " file(s) failed; first error: " + first_error);
  }
}

std::string key_of(const std::string& lang, const std::string& oid) { return lang + "/" + oid; }

}  // namespace

UpdatePlan plan_update(const Repo& repo, const Store& store, const std::string& rev, bool force) {
  UpdatePlan plan;
  plan.commit = repo.resolve(rev);
  plan.snapshot.commit = plan.commit;
  if (!force && store.has_snapshot(plan.commit)) {
    plan.already_indexed = true;
    return plan;
  }

  // 1. The file list. From the last indexed commit plus `git diff-tree` (work follows the change), else in full.
  std::optional<std::string> last = store.last_commit();
  if (!force && last && *last != plan.commit && store.has_snapshot(*last)) {
    try {
      Snapshot base = store.get_snapshot(*last);
      std::string out = run_git(repo.root, {"diff-tree", "-r", "-z", "--raw", "--no-renames", "--no-abbrev", *last, plan.commit});
      std::map<std::string, SnapshotFile> files;
      for (SnapshotFile& f : base.files) files[f.path] = std::move(f);
      size_t ignored = base.ignored;
      size_t i = 0;
      while (i < out.size()) {
        size_t meta_end = out.find('\0', i);
        if (meta_end == std::string::npos) break;
        std::string meta = out.substr(i, meta_end - i);   // ":100644 100644 <old> <new> M"
        size_t path_end = out.find('\0', meta_end + 1);
        if (path_end == std::string::npos) path_end = out.size();
        std::string path = out.substr(meta_end + 1, path_end - meta_end - 1);
        i = path_end + 1;
        if (meta.size() < 2 || meta[0] != ':') continue;
        std::istringstream ms(meta.substr(1));
        std::string old_mode, new_mode, old_oid, new_oid, status;
        ms >> old_mode >> new_mode >> old_oid >> new_oid >> status;
        const Language* lang = language_for_path(path);
        bool was_file = old_mode != "000000" && old_mode != "120000" && old_mode != "160000";
        bool is_file = new_mode != "000000" && new_mode != "120000" && new_mode != "160000";
        if (!lang) {
          if (is_file && !was_file) ++ignored;
          if (was_file && !is_file && ignored > 0) --ignored;
          continue;
        }
        if (!is_file) {
          if (files.erase(path)) {
            plan.removed_paths.push_back(path);
            ++plan.removed;
          }
          continue;
        }
        auto had = files.find(path);
        if (had != files.end() && had->second.oid == new_oid) continue;   // only the mode changed
        SnapshotFile f{path, new_oid, lang->name};
        files[path] = f;
        plan.set.push_back(f);
        ++plan.changed;
      }
      for (auto& kv : files) plan.snapshot.files.push_back(std::move(kv.second));
      plan.snapshot.ignored = ignored;
      plan.delta = true;
      plan.base = *last;
      plan.base_depth = store.snapshot_depth(*last);
    } catch (const std::exception&) {
      plan = UpdatePlan{};
      plan.commit = repo.resolve(rev);
      plan.snapshot.commit = plan.commit;
    }
  }
  if (!plan.delta) {
    for (const TreeEntry& e : repo.list_files(plan.commit)) {
      const Language* lang = language_for_path(e.path);
      if (!lang) {
        ++plan.snapshot.ignored;
        continue;
      }
      plan.snapshot.files.push_back({e.path, e.oid, lang->name});
    }
    std::sort(plan.snapshot.files.begin(), plan.snapshot.files.end(),
              [](const SnapshotFile& a, const SnapshotFile& b) { return a.path < b.path; });
    // How it differs from the last indexed commit (reporting only).
    std::unordered_map<std::string, std::string> before;
    if (last && store.has_snapshot(*last)) {
      for (const SnapshotFile& f : store.get_snapshot(*last).files) before[f.path] = f.oid;
    }
    for (const SnapshotFile& f : plan.snapshot.files) {
      auto it = before.find(f.path);
      if (it == before.end() || it->second != f.oid) ++plan.changed;
      if (it != before.end()) before.erase(it);
    }
    plan.removed = before.size();
  }

  // 2. The only work: file contents with no stored AST yet (in a delta, only the changed paths can be new).
  std::unordered_set<std::string> queued;
  for (const SnapshotFile& f : plan.delta ? plan.set : plan.snapshot.files) {
    if (store.has_ast(f.lang, f.oid)) continue;
    if (queued.insert(key_of(f.lang, f.oid)).second) plan.work.emplace_back(f.lang, f.oid);
  }
  return plan;
}

UpdateStats publish_update(const Store& store, const UpdatePlan& plan, size_t parsed, size_t skipped, double ms) {
  UpdateStats st;
  st.commit = plan.commit;
  st.files = plan.snapshot.files.size();
  st.parsed = parsed;
  st.skipped = skipped;
  st.reused = st.files >= parsed + skipped ? st.files - parsed - skipped : 0;
  st.changed = plan.changed;
  st.removed = plan.removed;
  st.unsupported = plan.snapshot.ignored;
  // Every AST must exist before the snapshot that points at it.
  for (const SnapshotFile& f : plan.delta ? plan.set : plan.snapshot.files) {
    if (!store.has_ast(f.lang, f.oid)) throw std::runtime_error("cannot publish: no stored AST for " + f.path);
  }
  // Store the changes against the base while they are small and the chain is short; else the full list.
  const size_t edits = plan.set.size() + plan.removed_paths.size();
  if (plan.delta && plan.base_depth < kMaxSnapshotDepth - 1 && edits <= std::max<size_t>(64, st.files / 4)) {
    store.put_snapshot_delta(plan.commit, plan.base, plan.set, plan.removed_paths, plan.snapshot.ignored, plan.base_depth + 1);
  } else {
    store.put_snapshot(plan.snapshot);
  }
  store.set_last_commit(plan.commit);
  st.ms = ms;
  store.set_last_update({{"commit", st.commit}, {"files", st.files}, {"parsed", st.parsed}, {"reused", st.reused},
                         {"skipped", st.skipped}, {"changed", st.changed}, {"removed", st.removed},
                         {"ignored", st.unsupported}, {"ms", st.ms}, {"delta", plan.delta}});
  return st;
}

UpdateStats update(const Repo& repo, Store& store, const std::string& rev, unsigned jobs, bool force) {
  auto t0 = std::chrono::steady_clock::now();
  auto elapsed = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); };
  UpdatePlan plan = plan_update(repo, store, rev, force);
  if (plan.already_indexed) {
    UpdateStats st;
    st.commit = plan.commit;
    st.already_indexed = true;
    st.files = st.reused = store.get_snapshot(plan.commit).files.size();
    store.set_last_commit(plan.commit);
    st.ms = elapsed();
    return st;
  }

  // The work runs as a DAG on the Helios engine: N parse batches, then "publish", which depends on all of them.
  // Helios removes cycles (none here), orders by priority (bigger batches first) and runs ready tasks on its
  // thread pool as their dependencies finish.
  std::vector<Item> work;
  for (const auto& [lang, oid] : plan.work) work.push_back({language_by_name(lang), oid});
  const size_t batches = work.empty() ? 0 : std::min<size_t>(work.size(), std::max(1u, jobs) * 4u);
  std::vector<Task> tasks;
  for (size_t b = 0; b < batches; ++b) {
    Task t;
    t.id = "parse-" + std::to_string(b);
    t.priority = static_cast<int>((work.size() - b + batches - 1) / batches);   // items in this batch
    tasks.push_back(std::move(t));
  }
  Task publish;
  publish.id = "publish";
  publish.priority = 0;
  for (const Task& t : tasks) publish.deps.push_back(t.id);
  tasks.push_back(std::move(publish));

  std::atomic<size_t> parsed{0}, skipped{0}, errors{0};
  std::mutex err_mu;
  std::string first_error;
  UpdateStats st;
  // One git reader and one parser per thread, started here before any worker thread runs; a parse task
  // borrows a free pair (at most `jobs` tasks run at once, so one is always free).
  struct Worker {
    std::unique_ptr<BlobReader> reader;
    AstBuilder builder;
  };
  const size_t nworkers = std::min<size_t>(std::max(1u, jobs), batches);
  std::vector<std::unique_ptr<Worker>> workers;
  for (size_t w = 0; w < nworkers; ++w) {
    workers.push_back(std::make_unique<Worker>());
    workers.back()->reader = std::make_unique<BlobReader>(repo);
  }
  std::vector<Worker*> free_workers;
  for (auto& w : workers) free_workers.push_back(w.get());
  std::mutex free_mu;
  std::condition_variable free_cv;
  {
    std::lock_guard<std::mutex> one_dag_at_a_time(helios_mutex());   // Helios has one thread pool per process
    sanitize_dag(tasks);
    ThreadPool pool;
    pool.start(std::max(1u, jobs));
    run_scheduler(tasks, [&](const Task& t, TaskCallback done) {
      pool.enqueue([&, id = t.id, done] {
        try {
          if (id == "publish") {
            if (errors == 0) st = publish_update(store, plan, parsed, skipped, elapsed());
          } else {
            const size_t b = std::stoul(id.substr(6));
            Worker* w = nullptr;
            {
              std::unique_lock<std::mutex> lock(free_mu);
              free_cv.wait(lock, [&] { return !free_workers.empty(); });
              w = free_workers.back();
              free_workers.pop_back();
            }
            struct Return {   // hand the pair back even if parsing throws
              std::mutex& mu;
              std::condition_variable& cv;
              std::vector<Worker*>& list;
              Worker* w;
              ~Return() {
                { std::lock_guard<std::mutex> lock(mu); list.push_back(w); }
                cv.notify_one();
              }
            } give_back{free_mu, free_cv, free_workers, w};
            for (size_t i = b; i < work.size(); i += batches) {
              Parsed p = parse_blob(*w->reader, w->builder, *work[i].lang, work[i].oid);
              store.put_parsed(work[i].lang->name, work[i].oid, p.ast, p.symbols);
              (is_skipped_ast(p.ast) ? skipped : parsed)++;
            }
          }
        } catch (const std::exception& e) {
          ++errors;
          std::lock_guard<std::mutex> lock(err_mu);
          if (first_error.empty()) first_error = e.what();
        }
        done();   // always: the scheduler waits for every task
      });
    });
    pool.shutdown();
  }
  if (errors) throw std::runtime_error(std::to_string(errors.load()) + " task(s) failed; first error: " + first_error);
  st.ms = elapsed();
  return st;
}

nlohmann::json plan_to_json(const UpdatePlan& plan) {
  auto files = [](const std::vector<SnapshotFile>& v) {
    nlohmann::json a = nlohmann::json::array();
    for (const SnapshotFile& f : v) a.push_back({f.path, f.oid, f.lang});
    return a;
  };
  nlohmann::json work = nlohmann::json::array();
  for (const auto& [l, o] : plan.work) work.push_back({l, o});
  return {{"commit", plan.commit}, {"files", files(plan.snapshot.files)}, {"ignored", plan.snapshot.ignored},
          {"delta", plan.delta}, {"base", plan.base}, {"base_depth", plan.base_depth}, {"set", files(plan.set)},
          {"removed_paths", plan.removed_paths}, {"work", work}, {"changed", plan.changed}, {"removed", plan.removed}};
}

UpdatePlan plan_from_json(const nlohmann::json& j) {
  auto files = [](const nlohmann::json& a) {
    std::vector<SnapshotFile> v;
    for (const auto& f : a) v.push_back({f.at(0).get<std::string>(), f.at(1).get<std::string>(), f.at(2).get<std::string>()});
    return v;
  };
  UpdatePlan p;
  p.commit = j.at("commit").get<std::string>();
  p.snapshot.commit = p.commit;
  p.snapshot.files = files(j.at("files"));
  p.snapshot.ignored = j.value("ignored", static_cast<size_t>(0));
  p.delta = j.value("delta", false);
  p.base = j.value("base", "");
  p.base_depth = j.value("base_depth", 0);
  p.set = files(j.value("set", nlohmann::json::array()));
  p.removed_paths = j.value("removed_paths", std::vector<std::string>{});
  for (const auto& w : j.value("work", nlohmann::json::array())) p.work.emplace_back(w.at(0).get<std::string>(), w.at(1).get<std::string>());
  p.changed = j.value("changed", static_cast<size_t>(0));
  p.removed = j.value("removed", static_cast<size_t>(0));
  return p;
}

size_t ensure_parsed(const Repo& repo, const Store& store, const std::vector<std::pair<std::string, std::string>>& items) {
  std::unique_ptr<BlobReader> reader;
  std::unique_ptr<AstBuilder> builder;
  size_t parsed = 0;
  for (const auto& [lang_name, oid] : items) {
    if (store.has_ast(lang_name, oid)) continue;
    const Language* lang = language_by_name(lang_name);
    if (!lang) continue;
    if (!reader) reader = std::make_unique<BlobReader>(repo);
    if (!builder) builder = std::make_unique<AstBuilder>();
    Parsed p = parse_blob(*reader, *builder, *lang, oid);
    store.put_parsed(lang_name, oid, p.ast, p.symbols);
    ++parsed;
  }
  return parsed;
}

VerifyStats verify(const Repo& repo, const Store& store, const std::string& rev, unsigned jobs) {
  VerifyStats vs;
  vs.commit = repo.resolve(rev);
  if (!store.has_snapshot(vs.commit)) {
    throw std::runtime_error("commit " + vs.commit.substr(0, 7) + " is not indexed; run 'hxast update --rev " + rev + "'");
  }
  std::vector<Item> work;
  std::unordered_set<std::string> seen;
  for (const SnapshotFile& f : store.get_snapshot(vs.commit).files) {
    if (seen.insert(key_of(f.lang, f.oid)).second) work.push_back({language_by_name(f.lang), f.oid});
  }
  std::atomic<size_t> mismatched{0}, missing{0};
  for_each_parallel(repo, work, jobs, [&](BlobReader& reader, AstBuilder& builder, const Item& it) {
    Parsed fresh = parse_blob(reader, builder, *it.lang, it.oid);
    if (!store.has_ast(it.lang->name, it.oid)) {
      ++missing;
    } else {
      bool same = false;
      try {   // a damaged compressed file is a mismatch, not a crash
        same = store.get_ast(it.lang->name, it.oid) == fresh.ast && store.get_symbols(it.lang->name, it.oid) == fresh.symbols;
      } catch (const std::exception&) {
      }
      if (!same) ++mismatched;
    }
  });
  vs.checked = work.size();
  vs.mismatched = mismatched;
  vs.missing = missing;
  return vs;
}

}  // namespace hx
