#include "hooks.hpp"

#include <fstream>
#include <sstream>
#include <stdexcept>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace hx {
namespace {

std::string shell_quote(const std::string& s) {
  std::string out = "'";
  for (char c : s) out += (c == '\'') ? std::string("'\\''") : std::string(1, c);
  return out + "'";
}

std::string read_text(const fs::path& p) {
  std::ifstream in(p);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

const char* const kHookNames[] = {"post-commit", "post-merge", "post-rewrite"};

}  // namespace

std::string exe_path() {
#ifdef __APPLE__
  uint32_t n = 0;
  _NSGetExecutablePath(nullptr, &n);
  std::string buf(n, '\0');
  if (_NSGetExecutablePath(buf.data(), &n) != 0) throw std::runtime_error("cannot find the hxast executable");
  return fs::weakly_canonical(fs::path(buf.c_str())).string();
#else
  return fs::read_symlink("/proc/self/exe").string();
#endif
}

std::vector<std::string> install_hooks(const Repo& repo, bool force) {
  fs::path hooks = repo.git_dir / "hooks";
  fs::create_directories(hooks);
  std::string script =
      "#!/bin/sh\n"
      "# Installed by hxast: keeps the AST index up to date.\n" +
      shell_quote(exe_path()) + " -C \"$(git rev-parse --show-toplevel)\" update || true\n";
  std::vector<std::string> written;
  for (const char* name : kHookNames) {
    fs::path p = hooks / name;
    if (fs::exists(p) && read_text(p).find("hxast") == std::string::npos && !force) {
      throw std::runtime_error(p.string() + " already exists and was not written by hxast (use --force to overwrite)");
    }
    std::ofstream out(p, std::ios::trunc);
    out << script;
    out.close();
    fs::permissions(p, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                           fs::perms::others_read | fs::perms::others_exec,
                    fs::perm_options::replace);
    written.push_back(p.string());
  }
  return written;
}

bool hooks_installed(const Repo& repo) {
  fs::path p = repo.git_dir / "hooks" / "post-commit";
  std::error_code ec;
  return fs::exists(p, ec) && read_text(p).find("hxast") != std::string::npos;
}

}  // namespace hx
