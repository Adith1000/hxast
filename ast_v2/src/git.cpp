#include "git.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <stdexcept>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace hx {

// ---------------------------------------------------------------- Subprocess

namespace {
// Starting children is serialised. Between pipe() and the parent closing the child's ends, another thread's
// fork would copy these pipe ends into its own child: a long-lived `git cat-file` could then hold this child's
// stdin (or stdout) open, so a close would never reach EOF and both sides could wait forever.
std::mutex& spawn_mutex() {
  static std::mutex m;
  return m;
}
}  // namespace

Subprocess::Subprocess(const std::vector<std::string>& argv) {
  std::vector<std::string> storage = argv;
  std::vector<char*> cargv;
  for (auto& s : storage) cargv.push_back(s.data());
  cargv.push_back(nullptr);

  std::lock_guard<std::mutex> lock(spawn_mutex());
  int to_child[2], from_child[2];
  if (pipe(to_child) != 0) throw std::runtime_error("pipe() failed");
  if (pipe(from_child) != 0) {
    close(to_child[0]);
    close(to_child[1]);
    throw std::runtime_error("pipe() failed");
  }
  // The parent's ends must not leak into later children, or a closed stdin
  // would never reach EOF in the child that should see it.
  fcntl(to_child[1], F_SETFD, FD_CLOEXEC);
  fcntl(from_child[0], F_SETFD, FD_CLOEXEC);

  pid_ = fork();
  if (pid_ < 0) throw std::runtime_error("fork() failed");
  if (pid_ == 0) {
    dup2(to_child[0], 0);
    dup2(from_child[1], 1);
    close(to_child[0]);
    close(from_child[1]);
    execvp(cargv[0], cargv.data());
    _exit(127);
  }
  close(to_child[0]);
  close(from_child[1]);
  in_fd_ = to_child[1];
  out_fd_ = from_child[0];
}

Subprocess::~Subprocess() {
  if (in_fd_ >= 0) close(in_fd_);
  if (out_fd_ >= 0) close(out_fd_);
  if (pid_ > 0 && !waited_) waitpid(pid_, &status_, 0);
}

void Subprocess::write_all(std::string_view data) {
  while (!data.empty()) {
    ssize_t n = ::write(in_fd_, data.data(), data.size());
    if (n < 0) {
      if (errno == EINTR) continue;
      throw std::runtime_error(std::string("write to child failed: ") + std::strerror(errno));
    }
    data.remove_prefix(static_cast<size_t>(n));
  }
}

void Subprocess::close_stdin() {
  if (in_fd_ >= 0) {
    close(in_fd_);
    in_fd_ = -1;
  }
}

bool Subprocess::fill() {
  if (pos_ > (1u << 20)) {  // drop consumed bytes now and then
    buf_.erase(0, pos_);
    pos_ = 0;
  }
  char tmp[65536];
  ssize_t n;
  do {
    n = ::read(out_fd_, tmp, sizeof tmp);
  } while (n < 0 && errno == EINTR);
  if (n <= 0) return false;
  buf_.append(tmp, static_cast<size_t>(n));
  return true;
}

bool Subprocess::read_line(std::string& line) {
  size_t from = pos_;
  while (true) {
    size_t nl = buf_.find('\n', from);
    if (nl != std::string::npos) {
      line.assign(buf_, pos_, nl - pos_);
      pos_ = nl + 1;
      return true;
    }
    from = buf_.size();
    if (!fill()) return false;
  }
}

bool Subprocess::read_exact(std::string& out, size_t n) {
  while (buf_.size() - pos_ < n) {
    if (!fill()) return false;
  }
  out.assign(buf_, pos_, n);
  pos_ += n;
  return true;
}

bool Subprocess::skip(size_t n) {
  while (n > 0) {
    if (pos_ == buf_.size()) {
      buf_.clear();
      pos_ = 0;
      if (!fill()) return false;
    }
    size_t take = std::min(n, buf_.size() - pos_);
    pos_ += take;
    n -= take;
  }
  return true;
}

std::string Subprocess::read_all() {
  while (fill()) {
  }
  std::string out = buf_.substr(pos_);
  buf_.clear();
  pos_ = 0;
  return out;
}

int Subprocess::wait() {
  close_stdin();
  if (!waited_) {
    waitpid(pid_, &status_, 0);
    waited_ = true;
  }
  if (WIFEXITED(status_)) return WEXITSTATUS(status_);
  if (WIFSIGNALED(status_)) return 128 + WTERMSIG(status_);
  return -1;
}

// ----------------------------------------------------------------------- git

std::vector<std::string> git_command(const fs::path& dir) {
  // Repositories can carry their own config. Switch off the settings that make git run programs
  // (a file-system monitor), so reading an untrusted repository cannot execute anything.
  return {"git", "-c", "core.fsmonitor=false", "-c", "core.pager=cat", "-C", dir.string()};
}

std::string run_git(const fs::path& dir, const std::vector<std::string>& args) {
  std::vector<std::string> argv = git_command(dir);
  argv.insert(argv.end(), args.begin(), args.end());
  Subprocess p(argv);
  p.close_stdin();
  std::string out = p.read_all();
  int rc = p.wait();
  if (rc != 0) {
    throw std::runtime_error("git " + (args.empty() ? std::string() : args[0]) +
                             " failed (exit " + std::to_string(rc) + ")");
  }
  return out;
}

Repo Repo::open(const fs::path& start) {
  std::string out;
  try {
    out = run_git(start, {"rev-parse", "--show-toplevel", "--absolute-git-dir"});
  } catch (const std::exception&) {
    throw std::runtime_error("not a git repository: " + start.string());
  }
  size_t nl = out.find('\n');
  if (nl == std::string::npos) throw std::runtime_error("unexpected output from git rev-parse");
  Repo r;
  r.root = out.substr(0, nl);
  std::string rest = out.substr(nl + 1);
  while (!rest.empty() && (rest.back() == '\n' || rest.back() == '\r')) rest.pop_back();
  r.git_dir = rest;
  return r;
}

std::string Repo::resolve(const std::string& rev) const {
  std::string out;
  try {
    out = run_git(root, {"rev-parse", "--verify", "--quiet", rev + "^{commit}"});
  } catch (const std::exception&) {
    throw std::runtime_error("cannot resolve '" + rev + "' to a commit (does the repository have commits?)");
  }
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
  return out;
}

std::vector<TreeEntry> Repo::list_files(const std::string& commit) const {
  std::string out = run_git(root, {"ls-tree", "-r", "-z", "--full-tree", commit});
  std::vector<TreeEntry> files;
  size_t i = 0;
  while (i < out.size()) {
    size_t nul = out.find('\0', i);
    if (nul == std::string::npos) nul = out.size();
    std::string_view rec(out.data() + i, nul - i);
    i = nul + 1;
    // "<mode> <type> <oid>\t<path>"
    size_t tab = rec.find('\t');
    if (tab == std::string_view::npos) continue;
    std::string_view meta = rec.substr(0, tab);
    size_t sp1 = meta.find(' ');
    if (sp1 == std::string_view::npos) continue;
    size_t sp2 = meta.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) continue;
    std::string_view mode = meta.substr(0, sp1);
    std::string_view type = meta.substr(sp1 + 1, sp2 - sp1 - 1);
    std::string_view oid = meta.substr(sp2 + 1);
    if (type != "blob" || mode == "120000") continue;  // skip submodules and symlinks
    files.push_back({std::string(rec.substr(tab + 1)), std::string(oid)});
  }
  return files;
}

// ---------------------------------------------------------------- BlobReader

static std::vector<std::string> cat_file_argv(const Repo& repo) {
  std::vector<std::string> argv = git_command(repo.root);
  argv.push_back("cat-file");
  argv.push_back("--batch");
  return argv;
}

BlobReader::BlobReader(const Repo& repo) : proc_(cat_file_argv(repo)) {}

BlobReader::Result BlobReader::read(const std::string& oid, size_t max_bytes, std::string& data) {
  proc_.write_all(oid + "\n");
  std::string header;
  if (!proc_.read_line(header)) throw std::runtime_error("git cat-file closed unexpectedly");
  Result r;
  // "<oid> <type> <size>" or "<oid> missing"
  if (header.size() >= 8 && header.compare(header.size() - 8, 8, " missing") == 0) return r;
  size_t sp = header.rfind(' ');
  if (sp == std::string::npos) throw std::runtime_error("unexpected git cat-file header: " + header);
  r.found = true;
  r.size = std::stoull(header.substr(sp + 1));
  if (r.size > max_bytes) {
    r.too_large = true;
    data.clear();
    if (!proc_.skip(r.size + 1)) throw std::runtime_error("git cat-file ended mid-object");
    return r;
  }
  if (!proc_.read_exact(data, r.size) || !proc_.skip(1)) {
    throw std::runtime_error("git cat-file ended mid-object");
  }
  return r;
}

}  // namespace hx
