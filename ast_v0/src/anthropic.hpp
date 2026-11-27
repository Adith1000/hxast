#pragma once
// A small client for the Claude Messages API over plain HTTPS (there is no official C++ SDK).
// The API key is read from the environment and only ever sent to the API host.
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "http_json.hpp"

namespace hx {

struct AnthropicConfig {
  std::string api_key;                                   // ANTHROPIC_API_KEY
  std::string base_url = "https://api.anthropic.com";   // ANTHROPIC_BASE_URL (tests point this at a mock)
  std::string model = "claude-opus-5-5";                 // HXAST_MODEL
  std::string effort = "medium";                         // HXAST_EFFORT: low | medium | high | xhigh | max
  bool fallbacks = true;                                 // HXAST_FALLBACKS=0 turns server-side fallbacks off
  int max_tokens = 16000;
};

class AnthropicClient {
 public:
  explicit AnthropicClient(AnthropicConfig cfg) : cfg_(std::move(cfg)) {}
  const AnthropicConfig& config() const { return cfg_; }

  // POST /v1/messages. Retries rate limits and server errors a couple of times.
  ApiResponse create_message(const nlohmann::json& request, const std::vector<std::string>& betas) const;

 private:
  AnthropicConfig cfg_;
};

}  // namespace hx
