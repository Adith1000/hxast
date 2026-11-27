// ChatSession for the Claude Messages API.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <iostream>

#include "llm.hpp"

namespace hx {
namespace {

using nlohmann::json;

// Turned off for the rest of the process if the API rejects them, so one bad guess costs one request.
std::atomic<bool> g_no_fallbacks{false}, g_no_effort{false}, g_no_cache{false}, g_no_tool_choice{false};

bool contains_any(const std::string& model, std::initializer_list<const char*> needles) {
  for (const char* n : needles) {
    if (model.find(n) != std::string::npos) return true;
  }
  return false;
}

class ClaudeSession : public ChatSession {
 public:
  ClaudeSession(const AnthropicConfig& cfg, std::string system, json tools, json history)
      : client_(cfg), cfg_(cfg), system_(std::move(system)), tools_(std::move(tools)), messages_(std::move(history)) {}

  StepResult step(bool allow_tools) override {
    StepResult r;
    ApiResponse resp;
    for (int attempt = 0; attempt < 4; ++attempt) {
      bool use_fallbacks = cfg_.fallbacks && !g_no_fallbacks &&
                           contains_any(cfg_.model, {"claude-opus-5", "claude-fable", "claude-sonnet-5-5"});
      bool use_effort = !g_no_effort && contains_any(cfg_.model, {"opus-5", "fable", "sonnet-5", "mythos"});
      json req = {{"model", cfg_.model}, {"max_tokens", cfg_.max_tokens}, {"system", system_}, {"messages", messages_}};
      if (!tools_.empty()) req["tools"] = tools_;   // no tools in the "pack" context mode
      const bool no_calls = !allow_tools && !tools_.empty() && !g_no_tool_choice;
      if (no_calls) req["tool_choice"] = {{"type", "none"}};   // tools stay declared, but the model must answer
      if (!g_no_cache) req["cache_control"] = {{"type", "ephemeral"}};
      if (use_effort) req["output_config"] = {{"effort", cfg_.effort}};
      std::vector<std::string> betas;
      if (use_fallbacks) {
        req["fallbacks"] = "default";
        betas.push_back("server-side-fallback-2026-07-01");
      }
      resp = client_.create_message(req, betas);
      if (resp.status != 400) break;
      // The API refused an optional feature: turn it off and try again.
      std::string msg = resp.error_message(), low;
      for (char c : msg) low += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      bool changed = false;
      if (use_fallbacks && low.find("fallback") != std::string::npos) { g_no_fallbacks = true; changed = true; }
      else if (use_effort && (low.find("effort") != std::string::npos || low.find("output_config") != std::string::npos)) { g_no_effort = true; changed = true; }
      else if (!g_no_cache && low.find("cache_control") != std::string::npos) { g_no_cache = true; changed = true; }
      else if (no_calls && low.find("tool_choice") != std::string::npos) { g_no_tool_choice = true; changed = true; }
      if (!changed) break;
      std::cerr << "hxast: the API rejected an optional setting (" << msg << "); continuing without it\n";
    }

    if (resp.status != 200 || !resp.body.is_object()) {
      r.stop = StepResult::Stop::Error;
      r.error = resp.status == 401 ? "The API key was rejected (401). Check ANTHROPIC_API_KEY." : resp.error_message();
      return r;
    }
    if (resp.body.contains("usage")) {
      r.input_tokens = resp.body["usage"].value("input_tokens", 0L);
      r.output_tokens = resp.body["usage"].value("output_tokens", 0L);
      r.cached_tokens = resp.body["usage"].value("cache_read_input_tokens", 0L);
    }
    const json content = resp.body.value("content", json::array());
    const std::string stop = resp.body.value("stop_reason", "");
    for (const json& block : content) {
      std::string type = block.value("type", "");
      if (type == "text" && !block.value("text", "").empty()) r.texts.push_back(block["text"]);
      else if (type == "tool_use") {
        r.calls.push_back({block.value("id", ""), block.value("name", ""), block.value("input", json::object()), true});
      }
    }
    // The assistant turn goes back exactly as received, including any thinking blocks.
    messages_.push_back({{"role", "assistant"}, {"content", content}});

    if (stop == "tool_use") r.stop = StepResult::Stop::ToolUse;
    else if (stop == "pause_turn") r.stop = StepResult::Stop::Paused;
    else if (stop == "refusal") r.stop = StepResult::Stop::Refusal;
    else if (stop == "max_tokens") r.stop = StepResult::Stop::Truncated;
    else r.stop = StepResult::Stop::Done;
    return r;
  }

  void submit_tool_results(const std::vector<ToolOutput>& results, const std::string& note) override {
    json blocks = json::array();
    for (const ToolOutput& t : results) {
      json item = {{"type", "tool_result"}, {"tool_use_id", t.call.id}, {"content", t.text}};
      if (!t.ok) item["is_error"] = true;
      blocks.push_back(std::move(item));
    }
    if (!note.empty()) blocks.push_back({{"type", "text"}, {"text", note}});   // text goes after the results
    // All results of one turn go back in a single user message.
    messages_.push_back({{"role", "user"}, {"content", blocks}});
  }

 private:
  AnthropicClient client_;
  AnthropicConfig cfg_;
  std::string system_;
  json tools_, messages_;
};

}  // namespace

std::unique_ptr<ChatSession> make_claude_session(const AnthropicConfig& cfg, const std::string& system, const json& tools,
                                                 const json& history) {
  return std::make_unique<ClaudeSession>(cfg, system, tools, history);
}

}  // namespace hx
