#pragma once
// The bot talks to a language model through ChatSession, so the tool loop in bot.cpp does not care
// whether the model is Claude or Gemini. A session owns the conversation in its provider's own format.
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "anthropic.hpp"

namespace hx {

struct ToolCall {
  std::string id;      // the provider's id for the call (generated if the provider gives none)
  std::string name;
  nlohmann::json input;
  bool provider_id = true;   // false when `id` was made up here and must not be sent back
};

struct ToolOutput {
  ToolCall call;
  std::string text;
  bool ok = true;
};

struct StepResult {
  enum class Stop { Done, ToolUse, Refusal, Truncated, Paused, Error };
  Stop stop = Stop::Done;
  std::vector<std::string> texts;   // text the model wrote in this step
  std::vector<ToolCall> calls;      // tools it wants run (when stop == ToolUse)
  std::string error;                // when stop == Error
  long input_tokens = 0, output_tokens = 0, cached_tokens = 0;
};

class ChatSession {
 public:
  virtual ~ChatSession() = default;
  // Calls the model once with the conversation so far. With allow_tools = false the tools stay declared
  // (the conversation refers to them) but the model may not call one, so it has to answer.
  virtual StepResult step(bool allow_tools = true) = 0;
  // Adds the results of the tools requested by the last step; all results of one step go together.
  // `note` (optional) is added after them as text, e.g. "this was your last tool call".
  virtual void submit_tool_results(const std::vector<ToolOutput>& results, const std::string& note = "") = 0;
  // Lets a session say something while it waits (for example "rate limited, retrying in 20 s").
  std::function<void(const std::string&)> on_notice;
};

// ------------------------------------------------------------------ providers

struct GeminiConfig {
  std::string api_key;                                                    // GEMINI_API_KEY or GOOGLE_API_KEY
  std::string base_url = "https://generativelanguage.googleapis.com";    // GEMINI_BASE_URL (tests point this at a mock)
  std::string model = "gemini-3.8-flash";                                 // HXAST_MODEL
  int max_tokens = 16384;   // Gemini counts its thinking in this too; too low a value can leave no room for the answer
  // Models to answer with when `model` stays overloaded or out of free quota, best first. Filled from the key's
  // model list at startup (check_gemini_model), and left empty when HXAST_MODEL is set.
  std::vector<std::string> fallback_models;
};

struct LlmSettings {
  std::string provider;    // "anthropic", "gemini" or "" when no key is set
  AnthropicConfig anthropic;
  GeminiConfig gemini;
  int max_calls = 2;           // HXAST_MAX_CALLS (1-12): model calls per question; the last one may not use tools
  std::string problem;         // set when the key was checked and rejected: the bot is then off, with this reason
  bool model_explicit = false; // HXAST_MODEL was set (then the model is never switched automatically)

  bool enabled() const;
  std::string model() const;
  // Something the user should know about this provider (shown in the UI), or empty.
  std::string note() const;
};

// Gemini only: is the configured model available to this key? Lists the key's models (one GET request).
// If the model is missing and HXAST_MODEL was not set, switches `settings` to the newest available Flash
// model, so a renamed or retired default does not break the bot.
struct ModelCheck {
  int status = 0;                          // HTTP status of the list request (0: no answer, e.g. offline)
  bool listed = false;                     // the model list could be read (key and network work)
  bool available = false;                  // the configured model is in it
  std::string chosen;                      // the model in use after the check
  std::string message;                     // what to tell the user ("" if there is nothing to say)
  std::vector<std::string> flash_models;   // usable Flash models, best first
};
ModelCheck check_gemini_model(LlmSettings& settings);

// Picks the provider from the environment: HXAST_PROVIDER if set, otherwise whichever key is present
// (Claude first). HXAST_MODEL applies to the provider in use.
LlmSettings llm_settings_from_env();

// `tools` use the Claude layout ({name, description, input_schema}); Gemini converts them.
// `history` is [{"role":"user"|"assistant","content":"text"}, ...] ending with a user message.
std::unique_ptr<ChatSession> make_session(const LlmSettings& settings, const std::string& system,
                                          const nlohmann::json& tools, const nlohmann::json& history);

std::unique_ptr<ChatSession> make_claude_session(const AnthropicConfig& cfg, const std::string& system,
                                                 const nlohmann::json& tools, const nlohmann::json& history);
std::unique_ptr<ChatSession> make_gemini_session(const GeminiConfig& cfg, const std::string& system,
                                                 const nlohmann::json& tools, const nlohmann::json& history);

}  // namespace hx
