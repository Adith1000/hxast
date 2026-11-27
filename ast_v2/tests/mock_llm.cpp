// A stand-in for the Claude API (POST /v1/messages, key "test-key") and the Gemini API
// (POST /v1beta/models/<m>:generateContent, key "test-gemini-key") used by the tests. It speaks just
// enough of each protocol to drive the bot's tool loop: the first request gets a tool call, the
// follow-up gets a final answer. Both check the request shape the way the real APIs would.
//   mock_llm <port|0>              prints "PORT=<n>" once listening
//   MOCK_LOG=<file>                every request body is appended to this file, one per line
//   Question text steers it: REFUSE -> a refusal / blocked prompt, NOFALLBACK -> Claude rejects the
//   `fallbacks` field, RATELIMIT -> Gemini answers 429 with a retry delay once, OVERLOAD -> gemini-3.8-flash
//   answers 503 "high demand" (other models answer), OVERLOADALL -> every model answers 503, LOOP -> the same tool call
//   every turn until tool calls are switched off (tool_choice none / toolConfig NONE), then a final answer.
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <iostream>

#include <httplib.h>
#include <nlohmann/json.hpp>

using nlohmann::json;

namespace {

json error(const char* type, const std::string& message) {
  return {{"type", "error"}, {"error", {{"type", type}, {"message", message}}}};
}

// True if any object in the tree has the given key (Gemini rejects JSON-Schema keywords it does not know).
bool has_key(const json& j, const std::string& key) {
  if (j.is_object()) {
    if (j.contains(key)) return true;
    for (const auto& kv : j.items()) if (has_key(kv.value(), key)) return true;
  } else if (j.is_array()) {
    for (const json& v : j) if (has_key(v, key)) return true;
  }
  return false;
}

json gemini_error(int code, const std::string& status, const std::string& message, json details = nullptr) {
  json e = {{"code", code}, {"message", message}, {"status", status}};
  if (!details.is_null()) e["details"] = details;
  return {{"error", e}};
}

std::string first_user_text(const json& messages) {
  for (const json& m : messages) {
    if (m["role"] == "user" && m["content"].is_string()) return m["content"].get<std::string>();
  }
  return {};
}

}  // namespace

int main(int argc, char** argv) {
  int port = argc > 1 ? std::atoi(argv[1]) : 0;
  const char* log_path = std::getenv("MOCK_LOG");
  httplib::Server svr;

  svr.Post("/v1/messages", [&](const httplib::Request& req, httplib::Response& res) {
    auto reply = [&](int status, const json& j) { res.status = status; res.set_content(j.dump(), "application/json"); };
    if (log_path) std::ofstream(log_path, std::ios::app) << req.body << "\n";

    if (req.get_header_value("x-api-key") != "test-key") return reply(401, error("authentication_error", "invalid x-api-key"));
    if (req.get_header_value("anthropic-version") != "2023-06-01") return reply(400, error("invalid_request_error", "missing anthropic-version"));
    json b = json::parse(req.body, nullptr, false);
    if (b.is_discarded() || !b.contains("model") || !b.contains("max_tokens") || !b.contains("messages") ||
        !b["messages"].is_array() || b["messages"].empty()) {
      return reply(400, error("invalid_request_error", "bad body"));
    }
    // Tools are optional (the "pack" context mode sends none), but if present they must be a non-empty list.
    const bool has_tools = b.contains("tools");
    if (has_tools && (!b["tools"].is_array() || b["tools"].empty())) return reply(400, error("invalid_request_error", "tools must be a non-empty list"));
    if (!b.contains("system") || !b["system"].is_string()) return reply(400, error("invalid_request_error", "system missing"));

    const json& last = b["messages"].back();
    const std::string question = first_user_text(b["messages"]);
    json usage = {{"input_tokens", 100}, {"output_tokens", 20}, {"cache_read_input_tokens", 0}};

    if (question.find("NOFALLBACK") != std::string::npos && b.contains("fallbacks")) {
      return reply(400, error("invalid_request_error", "fallbacks: this account cannot use server-side fallbacks"));
    }
    if (question.find("REFUSE") != std::string::npos) {
      return reply(200, {{"type", "message"}, {"role", "assistant"}, {"model", b["model"]}, {"content", json::array()},
                         {"stop_reason", "refusal"}, {"usage", usage}});
    }
    if (!has_tools) {   // context only: answer straight away
      std::string seen = question.find("[Context from the hxast index") != std::string::npos ? "a context pack" : "no context";
      json content = json::array({{{"type", "text"}, {"text", "Mock answer without tools. It saw " + seen + "."}}});
      return reply(200, {{"type", "message"}, {"role", "assistant"}, {"model", b["model"]}, {"content", content},
                         {"stop_reason", "end_turn"}, {"usage", usage}});
    }
    // LOOP: keep asking for the same tool until tool calls are switched off, then answer.
    if (question.find("LOOP") != std::string::npos) {
      if (b.contains("tool_choice") && b["tool_choice"].value("type", "") == "none") {
        bool note = last["content"].is_array() && last["content"].back().value("type", "") == "text" &&
                    last["content"].back().value("text", "").find("used all your tool calls") != std::string::npos;
        json content = json::array({{{"type", "text"}, {"text", std::string("Mock final answer, written ") +
                                                                    (note ? "after" : "without") + " the last-call note."}}});
        return reply(200, {{"type", "message"}, {"role", "assistant"}, {"model", b["model"]}, {"content", content},
                           {"stop_reason", "end_turn"}, {"usage", usage}});
      }
      json content = json::array({{{"type", "tool_use"}, {"id", "toolu_loop" + std::to_string(b["messages"].size())},
                                   {"name", "find_symbol"}, {"input", {{"name", "add"}}}}});
      return reply(200, {{"type", "message"}, {"role", "assistant"}, {"model", b["model"]}, {"content", content},
                         {"stop_reason", "tool_use"}, {"usage", usage}});
    }
    if (last["content"].is_string()) {
      // First turn: look something up. A thinking block is included to check it is echoed back untouched.
      json content = json::array({
          {{"type", "thinking"}, {"thinking", ""}, {"signature", "sig-123"}},
          {{"type", "text"}, {"text", "Let me look that up."}},
          {{"type", "tool_use"}, {"id", "toolu_mock1"}, {"name", "find_symbol"}, {"input", {{"name", "add"}}}},
      });
      return reply(200, {{"type", "message"}, {"role", "assistant"}, {"model", b["model"]}, {"content", content},
                         {"stop_reason", "tool_use"}, {"usage", usage}});
    }
    // Follow-up: the last message must be the tool results; answer from them.
    std::string seen;
    for (const json& item : last["content"]) {
      if (item.value("type", "") == "tool_result" && item.value("tool_use_id", "") == "toolu_mock1") {
        seen = item["content"].get<std::string>();
      }
    }
    if (seen.empty()) return reply(400, error("invalid_request_error", "expected a tool_result for toolu_mock1"));
    json content = json::array({{{"type", "text"}, {"text", "Mock answer. The tool said: " + seen.substr(0, 200)}}});
    return reply(200, {{"type", "message"}, {"role", "assistant"}, {"model", b["model"]}, {"content", content},
                       {"stop_reason", "end_turn"}, {"usage", usage}});
  });

  std::atomic<int> rate_limited{0};
  svr.Post(R"(/v1beta/models/([^:]+):generateContent)", [&](const httplib::Request& req, httplib::Response& res) {
    auto reply = [&](int status, const json& j) { res.status = status; res.set_content(j.dump(), "application/json"); };
    if (log_path) std::ofstream(log_path, std::ios::app) << req.body << "\n";
    if (req.get_header_value("x-goog-api-key").rfind("test-gemini-key", 0) != 0) {
      return reply(400, gemini_error(400, "INVALID_ARGUMENT", "API key not valid. Please pass a valid API key."));
    }
    json b = json::parse(req.body, nullptr, false);
    if (b.is_discarded() || !b.contains("contents") || !b["contents"].is_array() || b["contents"].empty()) {
      return reply(400, gemini_error(400, "INVALID_ARGUMENT", "contents is required"));
    }
    const bool has_tools = b.contains("tools");
    if (has_tools && (b["tools"].empty() || !b["tools"][0].contains("functionDeclarations") ||
                      b["tools"][0]["functionDeclarations"].empty())) {
      return reply(400, gemini_error(400, "INVALID_ARGUMENT", "tools[0].functionDeclarations is required"));
    }
    if (has_tools && has_key(b["tools"], "additionalProperties")) {
      return reply(400, gemini_error(400, "INVALID_ARGUMENT", "Unknown name \"additionalProperties\" at 'tools[0].function_declarations'"));
    }
    if (!b.contains("systemInstruction") || !b["systemInstruction"]["parts"][0]["text"].is_string()) {
      return reply(400, gemini_error(400, "INVALID_ARGUMENT", "systemInstruction missing"));
    }
    const std::string model = req.matches[1];
    json usage = {{"promptTokenCount", 100}, {"candidatesTokenCount", 20}, {"totalTokenCount", 120}};
    const json& contents = b["contents"];
    std::string question;
    for (const json& c : contents) {
      if (c["role"] == "user" && c["parts"][0].contains("text")) { question = c["parts"][0]["text"].get<std::string>(); break; }
    }
    if (question.find("RATELIMIT") != std::string::npos && rate_limited++ == 0) {
      return reply(429, gemini_error(429, "RESOURCE_EXHAUSTED", "Quota exceeded for this minute.",
                                     json::array({{{"@type", "type.googleapis.com/google.rpc.RetryInfo"}, {"retryDelay", "1s"}}})));
    }
    if (question.find("OVERLOADALL") != std::string::npos ||
        (question.find("OVERLOAD") != std::string::npos && model == "gemini-3.8-flash")) {
      // A short retry delay keeps the test fast; the real API often sends none (hxast then waits 2, 4, 8 s).
      return reply(503, gemini_error(503, "UNAVAILABLE",
                                     "This model is currently experiencing high demand. Spikes in demand are usually temporary. Please try again later.",
                                     json::array({{{"@type", "type.googleapis.com/google.rpc.RetryInfo"}, {"retryDelay", "0.1s"}}})));
    }
    if (question.find("REFUSE") != std::string::npos) {
      return reply(200, {{"promptFeedback", {{"blockReason", "SAFETY"}}}, {"usageMetadata", usage}});
    }
    if (!has_tools) {   // context only: answer straight away
      std::string seen = question.find("[Context from the hxast index") != std::string::npos ? "a context pack" : "no context";
      json parts = json::array({{{"text", "Mock Gemini answer without tools. It saw " + seen + "."}}});
      return reply(200, {{"candidates", json::array({{{"content", {{"role", "model"}, {"parts", parts}}}, {"finishReason", "STOP"}, {"index", 0}}})},
                         {"usageMetadata", usage}, {"modelVersion", model}});
    }
    const json& last = contents.back();
    if (question.find("LOOP") != std::string::npos) {   // same as for Claude: loop until calls are switched off
      bool no_calls = b.contains("toolConfig") && b["toolConfig"]["functionCallingConfig"].value("mode", "") == "NONE";
      if (no_calls) {
        json parts = json::array({{{"text", "Mock Gemini final answer."}}});
        return reply(200, {{"candidates", json::array({{{"content", {{"role", "model"}, {"parts", parts}}}, {"finishReason", "STOP"}, {"index", 0}}})},
                           {"usageMetadata", usage}, {"modelVersion", model}});
      }
      json parts = json::array({{{"functionCall", {{"name", "find_symbol"}, {"id", "call_loop" + std::to_string(contents.size())}, {"args", {{"name", "add"}}}}}}});
      return reply(200, {{"candidates", json::array({{{"content", {{"role", "model"}, {"parts", parts}}}, {"finishReason", "STOP"}, {"index", 0}}})},
                         {"usageMetadata", usage}, {"modelVersion", model}});
    }
    if (last["role"] == "user" && last["parts"][0].contains("text")) {
      // First turn: look something up. The call carries a thought signature, as Gemini 3 sends.
      json parts = json::array({
          {{"text", "Let me look that up."}},
          {{"functionCall", {{"name", "find_symbol"}, {"id", "call_1"}, {"args", {{"name", "add"}}}}}, {"thoughtSignature", "sig-abc"}},
      });
      return reply(200, {{"candidates", json::array({{{"content", {{"role", "model"}, {"parts", parts}}}, {"finishReason", "STOP"}, {"index", 0}}})},
                         {"usageMetadata", usage}, {"modelVersion", model}});
    }
    // Follow-up: the model's own turn must come back untouched (signature included), then our results.
    const json& model_turn = contents[contents.size() - 2];
    bool signature_kept = false;
    for (const json& p : model_turn["parts"]) signature_kept = signature_kept || p.value("thoughtSignature", "") == "sig-abc";
    if (model_turn["role"] != "model" || !signature_kept) {
      return reply(400, gemini_error(400, "INVALID_ARGUMENT", "Function call is missing its thought_signature"));
    }
    std::string seen;
    for (const json& p : last["parts"]) {
      if (p.contains("functionResponse") && p["functionResponse"].value("name", "") == "find_symbol" &&
          p["functionResponse"].value("id", "") == "call_1") {
        seen = p["functionResponse"]["response"].value("result", "");
      }
    }
    if (seen.empty()) return reply(400, gemini_error(400, "INVALID_ARGUMENT", "expected a functionResponse for call_1"));
    json parts = json::array({{{"text", "Mock Gemini answer. The tool said: " + seen.substr(0, 200)}}});
    return reply(200, {{"candidates", json::array({{{"content", {{"role", "model"}, {"parts", parts}}}, {"finishReason", "STOP"}, {"index", 0}}})},
                       {"usageMetadata", usage}, {"modelVersion", model}});
  });

  // ListModels. The key "test-gemini-key-oldmodels" sees a list without the default model, to test the fallback.
  svr.Get("/v1beta/models", [&](const httplib::Request& req, httplib::Response& res) {
    auto reply = [&](int status, const json& j) { res.status = status; res.set_content(j.dump(), "application/json"); };
    std::string key = req.get_header_value("x-goog-api-key");
    if (key.rfind("test-gemini-key", 0) != 0) {
      return reply(400, gemini_error(400, "INVALID_ARGUMENT", "API key not valid. Please pass a valid API key."));
    }
    std::vector<std::string> names = key == "test-gemini-key-oldmodels"
        ? std::vector<std::string>{"gemini-4.0-flash-preview", "gemini-3.5-flash-lite", "gemini-3.5-flash", "gemini-2.5-flash-image"}
        : std::vector<std::string>{"gemini-3.8-flash", "gemini-3.8-flash-lite", "gemini-3.5-flash"};
    json models = json::array();
    for (const auto& n : names) models.push_back({{"name", "models/" + n}, {"supportedGenerationMethods", {"generateContent", "countTokens"}}});
    models.push_back({{"name", "models/text-embedding-005"}, {"supportedGenerationMethods", {"embedContent"}}});
    reply(200, {{"models", models}});
  });

  int actual = port == 0 ? svr.bind_to_any_port("127.0.0.1") : (svr.bind_to_port("127.0.0.1", port) ? port : -1);
  if (actual <= 0) return 2;
  std::cout << "PORT=" << actual << std::endl;
  svr.listen_after_bind();
  return 0;
}
