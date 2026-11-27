#include "anthropic.hpp"

#include <chrono>
#include <thread>

namespace hx {

ApiResponse AnthropicClient::create_message(const nlohmann::json& request, const std::vector<std::string>& betas) const {
  Headers headers = {{"x-api-key", cfg_.api_key}, {"anthropic-version", "2023-06-01"}};
  if (!betas.empty()) {
    std::string joined;
    for (const auto& b : betas) joined += (joined.empty() ? "" : ",") + b;
    headers.emplace_back("anthropic-beta", joined);
  }
  ApiResponse out;
  for (int attempt = 0; attempt < 3; ++attempt) {
    out = post_json(cfg_.base_url, "/v1/messages", headers, request);
    bool retry = out.status == 0 || out.status == 429 || out.status == 500 || out.status == 502 || out.status == 503 ||
                 out.status == 529;
    if (!retry) return out;
    if (attempt < 2) std::this_thread::sleep_for(std::chrono::seconds(1 << attempt));
  }
  return out;
}

}  // namespace hx
