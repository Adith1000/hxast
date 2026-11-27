#pragma once
// The repository bot: a language model (Claude or Gemini) answers questions about one repository by calling tools that read
// the AST index and git. All tools are read-only and limited to the commit being viewed.
#include <functional>
#include <string>

#include <nlohmann/json.hpp>

#include "llm.hpp"
#include "repo_service.hpp"

namespace hx {

class Bot {
 public:
  // Events are JSON objects the UI renders as they arrive:
  //   {"type":"start","model":...}
  //   {"type":"text","text":...}                       model text (may come before tool calls)
  //   {"type":"tool","id":...,"name":...,"input":{}}   a tool call is starting
  //   {"type":"tool_result","id":...,"ok":true,"summary":...,"chars":N}
  //   {"type":"notice","text":...}                     refusal, truncation, round limit, rate-limit wait
  //   {"type":"error","message":...}
  //   {"type":"done","usage":{...},"rounds":N}
  // The callback returns false when the client has gone away; the run then stops.
  using Emit = std::function<bool(const nlohmann::json&)>;

  Bot(const LlmSettings& llm, RepoService& repo) : llm_(llm), repo_(repo) {}

  // `history` is a list of {"role":"user"|"assistant","content":"text"}, ending with a user message.
  void run(const std::string& rev, const nlohmann::json& history, const Emit& emit);

  // The tool definitions sent to the model, and a direct way to run one (used by tests).
  static nlohmann::json tool_specs();
  struct ToolResult {
    std::string text;
    bool ok = true;
  };
  ToolResult run_tool(const std::string& rev, const std::string& name, const nlohmann::json& input);

 private:
  const LlmSettings& llm_;
  RepoService& repo_;
};

}  // namespace hx
