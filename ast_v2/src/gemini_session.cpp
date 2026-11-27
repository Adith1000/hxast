// ChatSession for the Gemini API (models.generateContent), including the free tier.
//   POST {base}/v1beta/models/{model}:generateContent        header: x-goog-api-key
// The conversation is a list of "contents" with roles user and model. A tool call is a part
// {"functionCall": {...}}; its result goes back in a user content as {"functionResponse": {...}}.
// Gemini 3 attaches a "thoughtSignature" to the part that holds a call. The model's content is
// therefore stored and sent back exactly as received.
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <thread>

#include "http_json.hpp"
#include "llm.hpp"

namespace hx {
namespace {

using nlohmann::json;

constexpr double kMaxRateLimitWaitSeconds = 65;   // longer than this means the quota is used up, not a burst
constexpr double kMaxBusyWaitSeconds = 30;        // one wait when Gemini is overloaded (503), at most

// "retryDelay": "34s" inside error.details, as sent with a 429.
double retry_delay_seconds(const json& body) {
  if (!body.is_object() || !body.contains("error") || !body["error"].contains("details")) return -1;
  for (const json& d : body["error"]["details"]) {
    if (d.is_object() && d.contains("retryDelay") && d["retryDelay"].is_string()) {
      return std::atof(d["retryDelay"].get<std::string>().c_str());
    }
  }
  return -1;
}

// Gemini takes an OpenAPI-style subset of JSON Schema. Drop what it does not know.
json to_gemini_schema(json schema) {
  if (schema.is_object()) {
    schema.erase("additionalProperties");
    if (schema.contains("required") && schema["required"].is_array() && schema["required"].empty()) schema.erase("required");
    for (auto& kv : schema.items()) kv.value() = to_gemini_schema(kv.value());
  } else if (schema.is_array()) {
    for (auto& v : schema) v = to_gemini_schema(v);
  }
  return schema;
}

json function_declarations(const json& tools) {
  json decls = json::array();
  for (const json& t : tools) {
    json d = {{"name", t["name"]}, {"description", t["description"]}};
    json params = to_gemini_schema(t["input_schema"]);
    // A function with no parameters must omit the schema, not send an empty one.
    if (params.contains("properties") && !params["properties"].empty()) d["parameters"] = params;
    decls.push_back(std::move(d));
  }
  if (decls.empty()) return json::array();   // no tools in the "pack" context mode
  return json::array({{{"functionDeclarations", decls}}});
}

class GeminiSession : public ChatSession {
 public:
  GeminiSession(const GeminiConfig& cfg, std::string system, const json& tools, const json& history)
      : cfg_(cfg), system_(std::move(system)), tools_(function_declarations(tools)) {
    for (const json& m : history) {
      contents_.push_back({{"role", m["role"] == "assistant" ? "model" : "user"},
                           {"parts", json::array({{{"text", m["content"]}}})}});
    }
  }

  StepResult step(bool allow_tools) override {
    StepResult r;
    json body = {{"systemInstruction", {{"parts", json::array({{{"text", system_}}})}}},
                 {"contents", contents_},
                 {"generationConfig", {{"maxOutputTokens", cfg_.max_tokens}}}};
    if (!tools_.empty()) body["tools"] = tools_;
    // Tools stay declared (the conversation refers to them) but the model may not call one, so it has to answer.
    if (!allow_tools && !tools_.empty()) body["toolConfig"] = {{"functionCallingConfig", {{"mode", "NONE"}}}};
    const Headers headers = {{"x-goog-api-key", cfg_.api_key}};

    // A busy model (503 "high demand") or a used-up free quota (429) is often limited to that one model: after
    // waiting a little, answer with the next model the key can use. Only before this model has said anything
    // in the conversation, because Gemini's thought signatures belong to the model that wrote them.
    ApiResponse resp;
    std::vector<std::string> tried;
    for (;;) {
      resp = request(body, headers, tried.empty() ? 4 : 2);
      tried.push_back(model_);
      const bool busy = resp.status == 500 || resp.status == 502 || resp.status == 503;
      const bool quota = resp.status == 429;
      if ((busy || quota) && !model_spoke_ && next_fallback_ < cfg_.fallback_models.size()) {
        const std::string next = cfg_.fallback_models[next_fallback_++];
        if (on_notice) {
          on_notice(model_ + (busy ? " is overloaded right now" : " has no free quota left") + "; answering with " + next + " instead.");
        }
        model_ = next;
        continue;
      }
      break;
    }

    if (resp.status != 200 || !resp.body.is_object()) {
      r.stop = StepResult::Stop::Error;
      std::string also;
      for (size_t k = 1; k < tried.size(); ++k) also += (k == 1 ? " and tried " : ", ") + tried[k];
      if (resp.status == 400 || resp.status == 403) {
        std::string m = resp.error_message();
        r.error = (m.find("API key") != std::string::npos || resp.status == 403)
                      ? "Gemini rejected the API key or the request (" + std::to_string(resp.status) + "): " + m
                      : m;
      } else if (resp.status == 429) {
        r.error = "Gemini free-tier quota is used up for now (HTTP 429): " + resp.error_message() + " hxast waited" + also +
                  ". Check your limits at https://aistudio.google.com/rate-limit, wait, or use another model with HXAST_MODEL.";
      } else if (resp.status == 500 || resp.status == 502 || resp.status == 503) {
        r.error = "Gemini is overloaded right now (HTTP " + std::to_string(resp.status) + ": " + resp.error_message() +
                  "). hxast retried for about " + std::to_string(static_cast<int>(waited_ + 0.5)) + " s" + also +
                  ". This usually passes within minutes: ask again shortly, or set HXAST_MODEL to another model.";
      } else if (resp.status == 404) {
        r.error = "Gemini does not know the model '" + model_ + "'. Set HXAST_MODEL to a current model such as gemini-3.8-flash.";
      } else if (resp.status == 0) {
        r.error = "Could not reach Gemini: " + resp.error_message() + " Check the internet connection.";
      } else {
        r.error = resp.error_message();
      }
      return r;
    }

    const json& um = resp.body.value("usageMetadata", json::object());
    r.input_tokens = um.value("promptTokenCount", 0L);
    r.output_tokens = um.value("candidatesTokenCount", 0L) + um.value("thoughtsTokenCount", 0L);
    r.cached_tokens = um.value("cachedContentTokenCount", 0L);

    auto cands = resp.body.find("candidates");
    if (cands == resp.body.end() || !cands->is_array() || cands->empty()) {
      // No answer at all: the prompt itself was blocked.
      r.stop = StepResult::Stop::Refusal;
      std::string why = resp.body.value("promptFeedback", json::object()).value("blockReason", "");
      r.texts.clear();
      r.error = why.empty() ? "Gemini returned no answer." : "Gemini blocked this request (" + why + ").";
      return r;
    }
    const json& cand = (*cands)[0];
    const std::string finish = cand.value("finishReason", "");
    json content = cand.value("content", json::object());
    json parts = content.value("parts", json::array());

    int n = 0;
    for (const json& p : parts) {
      if (p.contains("functionCall") && p["functionCall"].is_object()) {
        const json& fc = p["functionCall"];
        ToolCall c;
        c.name = fc.value("name", "");
        c.input = fc.value("args", json::object());
        c.provider_id = fc.contains("id") && fc["id"].is_string() && !fc["id"].get<std::string>().empty();
        c.id = c.provider_id ? fc["id"].get<std::string>() : "call_" + std::to_string(++n);
        r.calls.push_back(std::move(c));
      } else if (p.contains("text") && !p.value("thought", false) && !p.value("text", "").empty()) {
        r.texts.push_back(p["text"]);
      }
    }
    // The model's turn goes back exactly as received so thought signatures stay attached.
    if (!parts.empty()) {
      if (!content.contains("role")) content["role"] = "model";
      contents_.push_back(content);
      model_spoke_ = true;
    }

    if (!r.calls.empty()) r.stop = StepResult::Stop::ToolUse;   // Gemini reports STOP even for a tool call
    else if (finish == "MAX_TOKENS") r.stop = StepResult::Stop::Truncated;
    else if (finish == "SAFETY" || finish == "RECITATION" || finish == "BLOCKLIST" || finish == "PROHIBITED_CONTENT" || finish == "SPII") {
      r.stop = StepResult::Stop::Refusal;
    } else if (finish == "MALFORMED_FUNCTION_CALL") {
      r.stop = StepResult::Stop::Error;
      r.error = "The model produced an invalid tool call. Try asking again.";
    } else if (r.texts.empty() && parts.empty()) {
      r.stop = StepResult::Stop::Error;
      r.error = "Gemini returned an empty answer" + (finish.empty() ? std::string() : " (" + finish + ")") + ".";
    } else {
      r.stop = StepResult::Stop::Done;
    }
    return r;
  }

  void submit_tool_results(const std::vector<ToolOutput>& results, const std::string& note) override {
    json parts = json::array();
    for (const ToolOutput& t : results) {
      json fr = {{"name", t.call.name}, {"response", t.ok ? json{{"result", t.text}} : json{{"error", t.text}}}};
      if (t.call.provider_id) fr["id"] = t.call.id;   // echo the id Gemini gave; never invent one
      parts.push_back({{"functionResponse", std::move(fr)}});
    }
    if (!note.empty()) parts.push_back({{"text", note}});
    contents_.push_back({{"role", "user"}, {"parts", parts}});
  }

 private:
  // One model, with waits: a 429 waits the delay Gemini asks for (if it is short); a 500/502/503 waits the
  // delay Gemini gives, else 2, 4, 8 s; no answer at all (offline) waits 1, 2, 4 s.
  ApiResponse request(const json& body, const Headers& headers, int attempts) {
    const std::string path = "/v1beta/models/" + model_ + ":generateContent";
    ApiResponse resp;
    for (int attempt = 0; attempt < attempts; ++attempt) {
      resp = post_json(cfg_.base_url, path, headers, body);
      const bool last = attempt + 1 == attempts;
      if (resp.status == 429) {
        double wait = retry_delay_seconds(resp.body);
        if (wait < 0) wait = 5.0 * (attempt + 1);
        if (wait > kMaxRateLimitWaitSeconds || last) break;
        if (on_notice) on_notice("Gemini rate limit reached; retrying in " + std::to_string(static_cast<int>(wait + 0.99)) + " s.");
        pause(wait + 0.5);
        continue;
      }
      if (resp.status == 500 || resp.status == 502 || resp.status == 503) {
        if (last) break;
        double wait = retry_delay_seconds(resp.body);
        if (wait < 0) wait = 2.0 * (1 << attempt);
        wait = std::min(wait, kMaxBusyWaitSeconds);
        if (on_notice) on_notice("Gemini (" + model_ + ") is busy; retrying in " + std::to_string(static_cast<int>(wait + 0.99)) + " s.");
        pause(wait);
        continue;
      }
      if (resp.status == 0) {
        if (last) break;
        pause(static_cast<double>(1 << attempt));
        continue;
      }
      break;
    }
    return resp;
  }

  void pause(double seconds) {
    waited_ += seconds;
    std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<long>(seconds * 1000)));
  }

  GeminiConfig cfg_;
  std::string system_;
  json tools_;
  json contents_ = json::array();
  std::string model_ = cfg_.model;   // switches to a fallback model when this one is overloaded
  size_t next_fallback_ = 0;
  bool model_spoke_ = false;         // a model turn is in contents_ (no switching after that)
  double waited_ = 0;
};

// "gemini-3.8-flash-lite" -> 3.8
double gemini_version(const std::string& id) {
  size_t p = id.find("gemini-");
  if (p == std::string::npos) return 0;
  return std::atof(id.c_str() + p + 7);
}

}  // namespace

ModelCheck check_gemini_model(LlmSettings& s) {
  ModelCheck mc;
  mc.chosen = s.gemini.model;
  ApiResponse resp = get_json(s.gemini.base_url, "/v1beta/models?pageSize=1000", {{"x-goog-api-key", s.gemini.api_key}});
  mc.status = resp.status;
  if (resp.status != 200 || !resp.body.is_object()) {
    mc.message = "could not list the models for this key: " + resp.error_message();
    return mc;
  }
  mc.listed = true;
  struct Cand { std::string id; double version; bool preview, lite; };
  std::vector<Cand> cands;
  for (const json& m : resp.body.value("models", json::array())) {
    std::string id = m.value("name", "");
    if (id.rfind("models/", 0) == 0) id = id.substr(7);
    bool generates = false;
    for (const json& g : m.value("supportedGenerationMethods", json::array())) generates = generates || g == "generateContent";
    if (!generates) continue;
    if (id == s.gemini.model) mc.available = true;
    if (id.find("gemini") == std::string::npos || id.find("flash") == std::string::npos) continue;
    bool special = false;
    for (const char* w : {"image", "tts", "audio", "live", "embed", "native", "learnlm", "robotics", "computer"}) {
      special = special || id.find(w) != std::string::npos;
    }
    if (special) continue;
    cands.push_back({id, gemini_version(id), id.find("preview") != std::string::npos || id.find("exp") != std::string::npos,
                     id.find("lite") != std::string::npos});
  }
  // Best first: stable before preview, full before lite, newer before older, shorter (plain) names first.
  std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
    if (a.preview != b.preview) return !a.preview;
    if (a.lite != b.lite) return !a.lite;
    if (a.version != b.version) return a.version > b.version;
    return a.id.size() < b.id.size();
  });
  for (const Cand& c : cands) mc.flash_models.push_back(c.id);
  // When the chosen model is busy or out of free quota, answer with the next best ones (not when the user picked one).
  auto set_fallbacks = [&] {
    s.gemini.fallback_models.clear();
    if (s.model_explicit) return;
    for (const Cand& c : cands) {
      if (c.id != s.gemini.model && s.gemini.fallback_models.size() < 2) s.gemini.fallback_models.push_back(c.id);
    }
  };
  if (mc.available) {
    set_fallbacks();
    return mc;
  }
  if (s.model_explicit) {
    mc.message = "HXAST_MODEL=" + s.gemini.model + " is not available to this key" +
                 (cands.empty() ? std::string(".") : "; try HXAST_MODEL=" + cands.front().id + ".");
  } else if (!cands.empty()) {
    mc.message = "the default model " + s.gemini.model + " is not available to this key; using " + cands.front().id + " instead";
    s.gemini.model = cands.front().id;
    mc.chosen = s.gemini.model;
    mc.available = true;
    set_fallbacks();
  } else {
    mc.message = "no Gemini Flash model is available to this key";
  }
  return mc;
}

std::unique_ptr<ChatSession> make_gemini_session(const GeminiConfig& cfg, const std::string& system, const json& tools,
                                                 const json& history) {
  return std::make_unique<GeminiSession>(cfg, system, tools, history);
}

}  // namespace hx
