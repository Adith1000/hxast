#pragma once
// Git hooks that keep the index current: post-commit, post-merge, post-rewrite.
#include <string>
#include <vector>

#include "git.hpp"

namespace hx {

// Absolute path of the running hxast executable.
std::string exe_path();

// Writes the three hooks. If a hook exists that was not written by hxast, an error is thrown,
// unless `force` is set (then it is overwritten). Returns the paths written.
std::vector<std::string> install_hooks(const Repo& repo, bool force);

bool hooks_installed(const Repo& repo);

}  // namespace hx
