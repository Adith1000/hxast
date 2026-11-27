#pragma once
// The incremental part: bring the index up to date with a commit, parsing only what is new.
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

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

// Indexes `rev`. Only file contents without a stored AST are read and parsed.
UpdateStats update(const Repo& repo, Store& store, const std::string& rev, unsigned jobs, bool force);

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
