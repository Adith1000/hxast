#pragma once
// The index on disk, under <git dir>/hxast/. Plain files, written atomically.
//
//   pipeline                     version string; a mismatch wipes the store
//   asts/<lang>/<ab>/<oid>.json  one AST per file content (shared by every commit)
//   asts/<lang>/<ab>/<oid>.sym.json  its definitions and imports
//   snapshots/<commit>.json      which file content each path had in that commit
//   last                         the most recently indexed commit
//   last_update.json             numbers from the latest update
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace hx {
namespace fs = std::filesystem;

struct SnapshotFile {
  std::string path;
  std::string oid;
  std::string lang;
};

struct Snapshot {
  std::string commit;
  std::vector<SnapshotFile> files;  // sorted by path
};

class Store {
 public:
  Store(fs::path dir, const std::string& pipeline_id);

  bool was_reset() const { return reset_; }  // the pipeline changed and old data was dropped
  const fs::path& dir() const { return dir_; }

  bool has_ast(const std::string& lang, const std::string& oid) const;
  // Writes the symbols first and the AST last, so an AST that exists always has its symbols.
  void put_parsed(const std::string& lang, const std::string& oid, const std::string& ast_json,
                  const std::string& symbols_json) const;
  std::string get_symbols(const std::string& lang, const std::string& oid) const;
  std::string get_ast(const std::string& lang, const std::string& oid) const;

  bool has_snapshot(const std::string& commit) const;
  Snapshot get_snapshot(const std::string& commit) const;
  void put_snapshot(const Snapshot& snap) const;

  std::optional<std::string> last_commit() const;
  void set_last_commit(const std::string& commit) const;

  nlohmann::json last_update() const;  // null if none yet
  void set_last_update(const nlohmann::json& j) const;

  size_t count_asts() const;
  size_t count_snapshots() const;

  // Derived results worth keeping (for example the function-level changes of a commit), under <dir>/<kind>/.
  // Dropped with everything else when the pipeline changes.
  std::optional<std::string> get_cached(const std::string& kind, const std::string& key) const;
  void put_cached(const std::string& kind, const std::string& key, const std::string& data) const;

 private:
  fs::path ast_path(const std::string& lang, const std::string& oid) const;
  fs::path sym_path(const std::string& lang, const std::string& oid) const;
  fs::path dir_;
  bool reset_ = false;
};

}  // namespace hx
