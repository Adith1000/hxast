#include "llm.hpp"

#include <cstdlib>
#include <stdexcept>

namespace hx {
namespace {

std::string env_or(const char* name, const std::string& fallback = "") {
  const char* v = std::getenv(name);
  return (v && *v) ? v : fallback;
}

}  // namespace

bool LlmSettings::enabled() const {
  if (!problem.empty()) return false;
  if (provider == "anthropic") return !anthropic.api_key.empty();
  if (provider == "gemini") return !gemini.api_key.empty();
  return false;
}

std::string LlmSettings::model() const {
  if (provider == "anthropic") return anthropic.model;
  if (provider == "gemini") return gemini.model;
  return "";
}

std::string LlmSettings::note() const {
  if (provider == "gemini") {
    return "Gemini free tier: Google may use the prompts you send, which include code from this repository, "
           "to improve its products. Use a paid key or the Claude provider for code you cannot share.";
  }
  return "";
}

LlmSettings llm_settings_from_env() {
  LlmSettings s;
  s.anthropic.api_key = env_or("ANTHROPIC_API_KEY");
  s.anthropic.base_url = env_or("ANTHROPIC_BASE_URL", s.anthropic.base_url);
  s.anthropic.effort = env_or("HXAST_EFFORT", s.anthropic.effort);
  s.anthropic.fallbacks = env_or("HXAST_FALLBACKS", "1") != "0";
  s.gemini.api_key = env_or("GEMINI_API_KEY", env_or("GOOGLE_API_KEY"));
  s.gemini.base_url = env_or("GEMINI_BASE_URL", s.gemini.base_url);

  std::string want = env_or("HXAST_PROVIDER");
  if (want == "claude") want = "anthropic";
  if (want.empty()) {
    s.provider = !s.anthropic.api_key.empty() ? "anthropic" : !s.gemini.api_key.empty() ? "gemini" : "";
  } else if (want == "anthropic" || want == "gemini") {
    s.provider = want;
  } else {
    throw std::runtime_error("HXAST_PROVIDER must be 'anthropic' or 'gemini'");
  }
  std::string calls = env_or("HXAST_MAX_CALLS");
  if (!calls.empty()) {
    int n = std::atoi(calls.c_str());
    if (n < 1 || n > 12) throw std::runtime_error("HXAST_MAX_CALLS must be a number from 1 to 12");
    s.max_calls = n;
  }
  std::string model = env_or("HXAST_MODEL");
  s.model_explicit = !model.empty();
  if (!model.empty()) {
    if (s.provider == "gemini") s.gemini.model = model;
    else s.anthropic.model = model;
  }
  // With no key at all, report the Claude default so the UI can still show a model name.
  if (s.provider.empty()) s.provider = "";
  return s;
}

std::unique_ptr<ChatSession> make_session(const LlmSettings& s, const std::string& system, const nlohmann::json& tools,
                                          const nlohmann::json& history) {
  if (s.provider == "gemini") return make_gemini_session(s.gemini, system, tools, history);
  if (s.provider == "anthropic") return make_claude_session(s.anthropic, system, tools, history);
  throw std::runtime_error("no model provider is configured");
}

}  // namespace hx
