#pragma once
// The incremental part: bring the index up to date with a commit, parsing only what is new.
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "git.hpp"
#include "store.hpp"

namespace hx {

struct UpdateStats {
  std::string commit;
  bool already_indexed = false;
  size_t files = 0;        // supported source files in the commit
  size_t parsed = 0;       // ASTs built in this run
  size_t skipped = 0;      // files stored as "too large" or "binary" in this run
  size_t reused = 0;       // files whose AST already existed (unchanged, renamed, reverted)
  size_t changed = 0;      // paths that differ from the previously indexed commit
  size_t removed = 0;      // paths that were in the previous commit and are gone now
  size_t unsupported = 0;  // files in other languages, ignored
  double ms = 0;
};

// What indexing one commit takes, worked out without parsing anything.
// The file list comes from `git diff-tree` against the last indexed commit when there is one (the cost then
// follows the size of the change), else from listing the whole commit.
struct UpdatePlan {
  std::string commit;
  bool already_indexed = false;
  Snapshot snapshot;                       // the commit's full file list
  bool delta = false;                      // computed from (and storable against) `base`
  std::string base;
  int base_depth = 0;
  std::vector<SnapshotFile> set;           // delta: paths with new content
  std::vector<std::string> removed_paths;  // delta: paths that are gone
  std::vector<std::pair<std::string, std::string>> work;   // (language, blob id) without a stored AST
  size_t changed = 0, removed = 0;
};
UpdatePlan plan_update(const Repo& repo, const Store& store, const std::string& rev, bool force);

// Writes the snapshot (as changes when that is small), "last" and last_update.json. Every AST the snapshot
// refers to must be stored first. `parsed`/`skipped` are this run's numbers (for the report).
UpdateStats publish_update(const Store& store, const UpdatePlan& plan, size_t parsed, size_t skipped, double ms);

// Indexes `rev`: plan, parse the new file contents as a Helios DAG (parse batches -> publish) on `jobs`
// threads, publish. Only file contents without a stored AST are read and parsed.
UpdateStats update(const Repo& repo, Store& store, const std::string& rev, unsigned jobs, bool force);

// The plan in a file, so a Helios cluster can run it (hxast plan-helios / parse-batch / publish).
nlohmann::json plan_to_json(const UpdatePlan& plan);
UpdatePlan plan_from_json(const nlohmann::json& j);

struct VerifyStats {
  std::string commit;
  size_t checked = 0;
  size_t mismatched = 0;
  size_t missing = 0;
};

// Parses every file of an indexed commit again from scratch and compares with what is stored.
VerifyStats verify(const Repo& repo, const Store& store, const std::string& rev, unsigned jobs);

// Makes sure each (language, blob id) has a stored tree and symbols, parsing the missing ones now. Used for
// file versions that no indexed commit contains yet (history). Returns how many were parsed.
size_t ensure_parsed(const Repo& repo, const Store& store, const std::vector<std::pair<std::string, std::string>>& items);

}  // namespace hx
