#pragma once
// The context builder: uses the syntax-tree index to pick the code a question is about and packs it
// into a token budget, so the model starts with the right code instead of searching for it.
// The model gets source code, never tree JSON: the full text of what the question is about, the
// signatures of what that code uses, the lines where it is used, and only names for the rest.
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "repo_service.hpp"

namespace hx {

struct ContextSettings {
  std::string mode = "hybrid";   // HXAST_CONTEXT: tools (v0: tools only) | pack (context only) | hybrid (both)
  size_t budget = 6000;          // HXAST_CONTEXT_TOKENS: rough token budget of one context pack

  static ContextSettings from_env();   // throws on a bad value
  bool packs() const { return mode != "tools"; }
  bool tools() const { return mode != "pack"; }
};

struct ContextRequest {
  std::string commit;              // full id of an indexed commit
  std::string question;
  std::string focus_path;          // optional: what the user selected in the UI
  int focus_start = 0;             // 1-based lines; 0 = the whole file
  int focus_end = 0;
  size_t budget = 6000;
  bool tools_available = true;     // changes the closing line of the pack
};

struct ContextItem {
  std::string section;   // focus | uses | used_by | related | also
  std::string level;     // full | partial | signature | usage | lines | outline | name
  std::string path, name, kind, reason;
  int line = 0, end_line = 0;
  size_t tokens = 0;
};

struct ContextPack {
  std::string text;                  // what goes to the model; empty if nothing matched
  std::vector<ContextItem> items;
  std::vector<std::string> anchors;  // what the question was matched to, e.g. "bulk_discount (shop/pricing.py:13)"
  size_t tokens = 0;
  size_t budget = 0;
  nlohmann::json to_json(bool with_text) const;
};

ContextPack build_context(RepoService& repo, const ContextRequest& req);

// Rough token count: about 4 bytes per token for code and English.
size_t estimate_tokens(const std::string& text);

}  // namespace hx
