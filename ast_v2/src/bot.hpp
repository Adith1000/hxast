#pragma once
// The repository bot: a language model (Claude or Gemini) answers questions about one repository.
// Before the first model call, the context builder (context.hpp) attaches the code the question is
// about; the model can then call read-only tools over the AST index and git for anything else.
// Everything is limited to the commit being viewed.
#include <functional>
#include <string>

#include <nlohmann/json.hpp>

#include "context.hpp"
#include "llm.hpp"
#include "repo_service.hpp"

namespace hx {

// What the user selected in the UI when asking (optional).
struct ChatFocus {
  std::string path;
  int start_line = 0;   // 0 = the whole file
  int end_line = 0;
};

class Bot {
 public:
  // Events are JSON objects the UI renders as they arrive:
  //   {"type":"start","model":...,"provider":...,"context":"hybrid"}
  //   {"type":"context","tokens":N,"budget":N,"anchors":[...],"items":[...]}   code attached to the question
  //   {"type":"text","text":...}                       model text (may come before tool calls)
  //   {"type":"tool","id":...,"name":...,"input":{}}   a tool call is starting
  //   {"type":"tool_result","id":...,"ok":true,"summary":...,"chars":N}
  //   {"type":"notice","text":...}                     refusal, truncation, round limit, rate-limit wait
  //   {"type":"error","message":...}
  //   {"type":"done","usage":{...},"rounds":N}
  // The callback returns false when the client has gone away; the run then stops.
  using Emit = std::function<bool(const nlohmann::json&)>;

  Bot(const LlmSettings& llm, const ContextSettings& ctx, RepoService& repo) : llm_(llm), ctx_(ctx), repo_(repo) {}

  // `history` is a list of {"role":"user"|"assistant","content":"text"}, ending with a user message.
  void run(const std::string& rev, const nlohmann::json& history, const ChatFocus& focus, const Emit& emit);

  // The tool definitions sent to the model, and a direct way to run one (used by tests).
  static nlohmann::json tool_specs();
  struct ToolResult {
    std::string text;
    bool ok = true;
  };
  ToolResult run_tool(const std::string& rev, const std::string& name, const nlohmann::json& input);
  // The same tools without a model (hxast mcp).
  static ToolResult run_tool_on(RepoService& repo, const std::string& rev, const std::string& name, const nlohmann::json& input);

 private:
  const LlmSettings& llm_;
  const ContextSettings& ctx_;
  RepoService& repo_;
};

}  // namespace hx
