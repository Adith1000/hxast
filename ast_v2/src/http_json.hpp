#pragma once
// One JSON POST over http or https, shared by the model providers. Keys are passed in headers by the
// caller and are never logged.
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace hx {

struct ApiResponse {
  int status = 0;                 // HTTP status; 0 if the request never completed
  nlohmann::json body;            // parsed JSON body (null if it was not JSON)
  std::string transport_error;    // set when status == 0
  // The API's error text ({"error":{"message":...}} in both the Claude and Gemini APIs).
  std::string error_message() const;
};

using Headers = std::vector<std::pair<std::string, std::string>>;

ApiResponse post_json(const std::string& base_url, const std::string& path, const Headers& headers,
                      const nlohmann::json& body, int read_timeout_seconds = 300);

// One GET that returns JSON (used to list the models a key can use).
ApiResponse get_json(const std::string& base_url, const std::string& path, const Headers& headers,
                     int read_timeout_seconds = 20);

}  // namespace hx
