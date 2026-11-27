#pragma once
// Everything the UI and the bot can ask about one repository, answered from git and the index.
// Methods return JSON (or text) ready to send; errors are thrown as the exceptions below.
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "git.hpp"
#include "indexer.hpp"
#include "store.hpp"

namespace hx {

using json = nlohmann::json;

struct BadRequest : std::runtime_error { using std::runtime_error::runtime_error; };   // -> 400
struct NotFound : std::runtime_error { using std::runtime_error::runtime_error; };     // -> 404
struct NotIndexed : std::runtime_error { using std::runtime_error::runtime_error; };   // -> 409

// Every definition and import of one commit, built once from the stored symbol files and cached.
struct SymEntry {
  std::string path, lang, name, lname, kind, sig, doc;   // lname = lower-case name
  int line = 0, end_line = 0;
  std::vector<std::string> uses;                   // names used in the body (functions and methods)
};
struct ImportEntry {
  std::string path, module, lmodule;
  int line = 0;
};
struct CommitIndex {
  std::vector<SymEntry> syms;
  std::vector<ImportEntry> imports;
  std::unordered_map<std::string, std::vector<size_t>> by_name;   // lower-case last name part -> syms
  std::unordered_map<std::string, std::vector<size_t>> by_path;   // path -> syms of that file, by position
  std::unordered_map<std::string, std::vector<size_t>> users;     // a name -> syms whose body uses it
  std::unordered_map<std::string, std::vector<size_t>> by_word;   // a word of a name ("discount") -> syms
};

// The last part of a qualified name: "record" for "Ledger::record".
std::string last_name_part(const std::string& name);
// Lower-case words of an identifier, 3+ letters: "bulk_discount" -> bulk, discount; "getUserName" -> get, user, name.
std::vector<std::string> name_words(const std::string& name);

class RepoService {
 public:
  RepoService(Repo repo, std::string name, const std::string& pipeline_id, unsigned jobs);

  const Repo& repo() const { return repo_; }
  const std::string& name() const { return name_; }

  // ---- overview and history
  json info();                                  // name, HEAD, whether it is indexed, counts, hook state
  json head();                                  // {sha, short, subject, indexed}
  json commits(size_t limit);                   // newest first, each marked indexed or not
  json changed_files(const std::string& rev);   // files touched by one commit (git's view)
  json diff(const std::string& from, const std::string& to);  // between two indexed commits
  json index(const std::string& rev, bool force);             // runs update; returns the numbers
  json install_hooks_now(bool force);

  // ---- the indexed code at a commit
  json tree(const std::string& rev);            // {commit, files:[{path, lang}]}
  json file(const std::string& rev, const std::string& path);    // source text + metadata
  std::string ast_json(const std::string& rev, const std::string& path);   // raw stored AST
  json symbols_of(const std::string& rev, const std::string& path);        // {symbols, imports}
  json find_symbols(const std::string& rev, const std::string& query, const std::string& kind, size_t limit);
  json find_importers(const std::string& rev, const std::string& module, size_t limit);
  // The innermost definition that contains `line` of `path`, or null.
  json symbol_at(const std::string& rev, const std::string& path, int line);
  // Functions and methods whose body uses `name` (matched by name, so callers in a rough sense).
  json users_of(const std::string& rev, const std::string& name, size_t limit);

  // ---- text views used by the bot
  std::string outline_text(const std::string& rev, const std::string& path, int max_depth, size_t max_lines);
  std::string read_lines(const std::string& rev, const std::string& path, int start, int end, size_t max_lines);
  json search_text(const std::string& rev, const std::string& query, size_t limit, bool ignore_case = false);
  json list_files(const std::string& rev, const std::string& prefix, const std::string& lang, size_t limit);
  std::string summary_for_prompt(const std::string& rev);

  // ---- building blocks for the context builder (context.cpp); `commit` must be a full, indexed id
  std::shared_ptr<const CommitIndex> symbol_index(const std::string& commit) { return commit_index(commit); }
  std::shared_ptr<const Snapshot> indexed_snapshot(const std::string& commit) { return snapshot(commit); }
  // Lines of any text file at a commit (without the '\n'). Throws for missing, binary or > 1 MiB files.
  std::vector<std::string> file_lines(const std::string& commit, const std::string& path);
  // Every file path of a commit (all file types), sorted.
  std::vector<std::string> file_paths(const std::string& commit);

  static void validate_path(const std::string& path);   // throws BadRequest for absolute paths, "..", etc.
  std::string resolve_rev(const std::string& rev);   // validated rev (default HEAD) -> full commit id
  bool is_indexed(const std::string& commit) const { return store_.has_snapshot(commit); }

 private:
  struct CommitFiles {
    std::vector<TreeEntry> files;
    std::unordered_map<std::string, size_t> by_path;
  };

  std::shared_ptr<const Snapshot> snapshot(const std::string& commit);
  std::shared_ptr<const CommitFiles> commit_files(const std::string& commit);
  std::shared_ptr<const CommitIndex> commit_index(const std::string& commit);
  const SnapshotFile& indexed_file(const Snapshot& snap, const std::string& path);
  std::string blob_text(const std::string& oid, size_t max_bytes);

  Repo repo_;
  std::string name_;
  Store store_;
  unsigned jobs_;
  std::mutex index_mu_;   // one update at a time
  std::mutex cache_mu_;
  std::map<std::string, std::shared_ptr<const Snapshot>> snapshots_;
  std::map<std::string, std::shared_ptr<const CommitFiles>> files_;
  std::map<std::string, std::shared_ptr<const CommitIndex>> indexes_;
};

}  // namespace hx
