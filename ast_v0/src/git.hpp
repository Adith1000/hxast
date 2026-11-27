#pragma once
// Everything v0 needs from git, done by running the `git` program.
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>
#include <sys/types.h>

namespace hx {
namespace fs = std::filesystem;

// A child process with piped stdin and stdout (stderr is inherited).
// Arguments are passed as an array; no shell is ever involved.
class Subprocess {
 public:
  explicit Subprocess(const std::vector<std::string>& argv);
  ~Subprocess();
  Subprocess(const Subprocess&) = delete;
  Subprocess& operator=(const Subprocess&) = delete;

  void write_all(std::string_view data);
  void close_stdin();
  bool read_line(std::string& line);            // strips the '\n'; false at EOF
  bool read_exact(std::string& out, size_t n);  // false if EOF comes first
  bool skip(size_t n);
  std::string read_all();
  int wait();                                   // exit code

 private:
  bool fill();
  pid_t pid_ = -1;
  int in_fd_ = -1;
  int out_fd_ = -1;
  std::string buf_;
  size_t pos_ = 0;
  bool waited_ = false;
  int status_ = 0;
};

// One regular file in a commit.
struct TreeEntry {
  std::string path;
  std::string oid;  // git's id for the file's content; our change fingerprint
};

struct Repo {
  fs::path root;     // working tree
  fs::path git_dir;  // absolute path of the .git directory

  static Repo open(const fs::path& start);
  std::string resolve(const std::string& rev) const;                  // full commit id
  std::vector<TreeEntry> list_files(const std::string& commit) const;  // blobs only, no symlinks
};

// `git -C <dir>` with the settings that could run programs from a repository's config switched off.
std::vector<std::string> git_command(const fs::path& dir);

// Runs `git -C <dir> <args...>` and returns its stdout. Throws on a non-zero exit.
std::string run_git(const fs::path& dir, const std::vector<std::string>& args);

// Reads file contents by id through one long-lived `git cat-file --batch` process.
// Not thread-safe: use one reader per thread.
class BlobReader {
 public:
  explicit BlobReader(const Repo& repo);
  struct Result {
    bool found = false;
    bool too_large = false;  // bigger than max_bytes; `data` is left empty
    size_t size = 0;
  };
  Result read(const std::string& oid, size_t max_bytes, std::string& data);

 private:
  Subprocess proc_;
};

}  // namespace hx
