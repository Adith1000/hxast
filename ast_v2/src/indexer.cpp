#include "indexer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ast.hpp"
#include "symbols.hpp"

namespace hx {
namespace {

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

UpdateStats update(const Repo& repo, Store& store, const std::string& rev, unsigned jobs, bool force) {
  auto t0 = std::chrono::steady_clock::now();
  auto finish = [&](UpdateStats& s) {
    s.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  };

  UpdateStats st;
  st.commit = repo.resolve(rev);

  if (!force && store.has_snapshot(st.commit)) {
    st.already_indexed = true;
    st.files = st.reused = store.get_snapshot(st.commit).files.size();
    store.set_last_commit(st.commit);
    finish(st);
    return st;
  }

  // 1. What does this commit contain? Git lists every file with the id of its content.
  Snapshot snap;
  snap.commit = st.commit;
  for (const TreeEntry& e : repo.list_files(st.commit)) {
    const Language* lang = language_for_path(e.path);
    if (!lang) {
      ++st.unsupported;
      continue;
    }
    snap.files.push_back({e.path, e.oid, lang->name});
  }
  std::sort(snap.files.begin(), snap.files.end(),
            [](const SnapshotFile& a, const SnapshotFile& b) { return a.path < b.path; });
  st.files = snap.files.size();

  // 2. How does it differ from the last indexed commit? (Reporting only.)
  std::unordered_map<std::string, std::string> before;
  if (auto last = store.last_commit(); last && store.has_snapshot(*last)) {
    for (const SnapshotFile& f : store.get_snapshot(*last).files) before[f.path] = f.oid;
  }
  for (const SnapshotFile& f : snap.files) {
    auto it = before.find(f.path);
    if (it == before.end() || it->second != f.oid) ++st.changed;
    if (it != before.end()) before.erase(it);
  }
  st.removed = before.size();

  // 3. The only files that need work are those whose content has no stored AST yet.
  std::vector<Item> work;
  std::unordered_set<std::string> queued;
  for (const SnapshotFile& f : snap.files) {
    if (store.has_ast(f.lang, f.oid)) continue;
    if (queued.insert(key_of(f.lang, f.oid)).second) work.push_back({language_by_name(f.lang), f.oid});
  }

  // 4. Parse them in parallel and store the results.
  std::atomic<size_t> parsed{0}, skipped{0};
  for_each_parallel(repo, work, jobs, [&](BlobReader& reader, AstBuilder& builder, const Item& it) {
    Parsed p = parse_blob(reader, builder, *it.lang, it.oid);
    store.put_parsed(it.lang->name, it.oid, p.ast, p.symbols);
    (is_skipped_ast(p.ast) ? skipped : parsed)++;
  });
  st.parsed = parsed;
  st.skipped = skipped;
  st.reused = st.files - st.parsed - st.skipped;

  // 5. Publish: the snapshot is written last, after every AST it refers to.
  store.put_snapshot(snap);
  store.set_last_commit(st.commit);
  finish(st);
  store.set_last_update({{"commit", st.commit}, {"files", st.files}, {"parsed", st.parsed},
                         {"reused", st.reused}, {"skipped", st.skipped}, {"changed", st.changed},
                         {"removed", st.removed}, {"ms", st.ms}});
  return st;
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
    } else if (store.get_ast(it.lang->name, it.oid) != fresh.ast ||
               store.get_symbols(it.lang->name, it.oid) != fresh.symbols) {
      ++mismatched;
    }
  });
  vs.checked = work.size();
  vs.mismatched = mismatched;
  vs.missing = missing;
  return vs;
}

}  // namespace hx
