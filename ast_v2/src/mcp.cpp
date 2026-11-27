#include "mcp.hpp"

#include <algorithm>
#include <iostream>
#include <mutex>
#include <string>

#include <nlohmann/json.hpp>

#include "bot.hpp"
#include "context.hpp"
#include "indexer.hpp"
#include "repo_service.hpp"
#include "store.hpp"

namespace hx {
namespace {

using json = nlohmann::json;

constexpr const char* kVersion = "2.0";
const char* const kProtocolVersions[] = {"2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"};
constexpr const char* kDefaultProtocol = "2025-06-18";

json rpc_result(const json& id, json result) { return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}}; }
json rpc_error(const json& id, int code, const std::string& message) {
  return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
}

json context_tool_spec() {
  return {{"name", "get_context"},
          {"description",
           "The code a question is about, picked from the repository's syntax trees within a token budget: the "
           "definitions the question names (or the selected file/lines), what they use and what uses them (following "
           "imports), and the git history of a definition when the question asks about changes. Call this first for "
           "any question about the code; then use the other tools for anything it does not cover."},
          {"input_schema",
           {{"type", "object"},
            {"properties",
             {{"question", {{"type", "string"}, {"description", "The question, in plain words."}}},
              {"path", {{"type", "string"}, {"description", "Optional: a file the question is about."}}},
              {"start_line", {{"type", "integer"}, {"description", "Optional: first line of the selection in path."}}},
              {"end_line", {{"type", "integer"}, {"description", "Optional: last line of the selection in path."}}},
              {"budget", {{"type", "integer"}, {"description", "Rough token budget (default 6000, 500 to 50000)."}}}}},
            {"required", json::array({"question"})},
            {"additionalProperties", false}}}};
}

class McpServer {
 public:
  McpServer(const Repo& repo, std::string rev, unsigned jobs, const std::string& pipeline_id)
      : repo_(repo), rev_(std::move(rev)), jobs_(jobs), pipeline_(pipeline_id),
        svc_(repo, repo.root.filename().string(), pipeline_id, jobs) {}

  // Returns the reply, or null for a notification.
  json handle(const json& msg) {
    if (!msg.is_object() || msg.value("jsonrpc", "") != "2.0" || !msg.contains("method") || !msg["method"].is_string()) {
      return rpc_error(msg.is_object() && msg.contains("id") ? msg["id"] : json(nullptr), -32600, "invalid request");
    }
    const std::string method = msg["method"].get<std::string>();
    const bool is_request = msg.contains("id") && !msg["id"].is_null();
    const json id = is_request ? msg["id"] : json(nullptr);
    const json params = msg.value("params", json::object());
    if (!is_request) return nullptr;   // notifications (initialized, cancelled, ...) need no reply
    try {
      if (method == "initialize") return rpc_result(id, initialize(params));
      if (method == "ping") return rpc_result(id, json::object());
      if (method == "tools/list") return rpc_result(id, {{"tools", tools()}});
      if (method == "tools/call") return rpc_result(id, call(params));
      if (method == "resources/list") return rpc_result(id, {{"resources", json::array()}});
      if (method == "prompts/list") return rpc_result(id, {{"prompts", json::array()}});
      return rpc_error(id, -32601, "method not found: " + method);
    } catch (const BadRequest& e) {
      return rpc_error(id, -32602, e.what());
    } catch (const std::exception& e) {
      return rpc_error(id, -32603, e.what());
    }
  }

 private:
  json initialize(const json& params) {
    std::string asked = params.value("protocolVersion", "");
    std::string version = kDefaultProtocol;
    for (const char* v : kProtocolVersions) {
      if (asked == v) version = v;
    }
    return {{"protocolVersion", version},
            {"capabilities", {{"tools", {{"listChanged", false}}}}},
            {"serverInfo", {{"name", "hxast"}, {"version", kVersion}}},
            {"instructions",
             "hxast indexes the git repository " + repo_.root.filename().string() +
                 " into syntax trees at its latest commit (uncommitted edits are not included). Start with get_context "
                 "for a question; use find_symbol, find_users, file_overview, read_file and search_text to look further, "
                 "and commit_changes / symbol_history for what changed and when."}};
  }

  json tools() {
    json out = json::array();
    json specs = Bot::tool_specs();
    specs.insert(specs.begin(), context_tool_spec());
    for (const json& t : specs) {
      out.push_back({{"name", t["name"]},
                     {"description", t["description"]},
                     {"inputSchema", t["input_schema"]},
                     {"annotations", {{"readOnlyHint", true}, {"openWorldHint", false}}}});
    }
    return out;
  }

  // The commit to answer about, indexed (only its changes are parsed).
  std::string ready_commit() {
    std::string commit = repo_.resolve(rev_);
    if (!svc_.is_indexed(commit)) {
      std::lock_guard<std::mutex> lock(index_mu_);
      Store store(repo_.git_dir / "hxast", pipeline_);
      UpdateStats st = update(repo_, store, commit, jobs_, false);
      std::cerr << "hxast mcp: indexed " << commit.substr(0, 7) << " (" << st.parsed << " parsed, " << st.reused
                << " reused, " << static_cast<long>(st.ms + 0.5) << " ms)\n";
    }
    return commit;
  }

  json call(const json& params) {
    if (!params.is_object() || !params.contains("name") || !params["name"].is_string()) throw BadRequest("tools/call needs a tool name");
    const std::string name = params["name"].get<std::string>();
    const json args = params.value("arguments", json::object());
    if (!args.is_object()) throw BadRequest("arguments must be an object");
    bool known = name == "get_context";
    for (const json& t : Bot::tool_specs()) known = known || t["name"] == name;
    if (!known) throw BadRequest("unknown tool: " + name);

    std::string text;
    bool ok = true;
    try {
      const std::string commit = ready_commit();
      if (name == "get_context") {
        text = context_text(commit, args);
      } else {
        Bot::ToolResult r = Bot::run_tool_on(svc_, commit, name, args);
        text = r.text;
        ok = r.ok;
      }
    } catch (const std::exception& e) {   // tool failures are results the model can read, not protocol errors
      text = std::string("error: ") + e.what();
      ok = false;
    }
    return {{"content", json::array({{{"type", "text"}, {"text", text}}})}, {"isError", !ok}};
  }

  std::string context_text(const std::string& commit, const json& args) {
    auto it = args.find("question");
    if (it == args.end() || !it->is_string() || it->get<std::string>().empty()) throw BadRequest("get_context needs a question");
    ContextRequest req;
    req.commit = commit;
    req.question = it->get<std::string>();
    req.budget = static_cast<size_t>(std::clamp(args.value("budget", 6000), 500, 50000));
    if (args.contains("path") && args["path"].is_string() && !args["path"].get<std::string>().empty()) {
      req.focus_path = args["path"].get<std::string>();
      RepoService::validate_path(req.focus_path);
      req.focus_start = std::max(0, args.value("start_line", 0));
      req.focus_end = std::max(req.focus_start, args.value("end_line", req.focus_start));
    }
    req.tools_available = true;
    ContextPack pack = build_context(svc_, req);
    if (pack.text.empty()) return "Nothing in the index matched this question. Try find_symbol or search_text.";
    return pack.text;
  }

  const Repo& repo_;
  std::string rev_;
  unsigned jobs_;
  std::string pipeline_;
  RepoService svc_;
  std::mutex index_mu_;
};

}  // namespace

int run_mcp(const Repo& repo, const std::string& rev, unsigned jobs, const std::string& pipeline_id, std::istream& in,
            std::ostream& out) {
  McpServer server(repo, rev, jobs, pipeline_id);
  std::cerr << "hxast mcp: serving " << repo.root.string() << " on stdin/stdout\n";
  auto send = [&](const json& j) {
    out << j.dump(-1, ' ', false, json::error_handler_t::replace) << "\n";
    out.flush();
  };
  for (std::string line; std::getline(in, line);) {
    if (line.find_first_not_of(" \t\r") == std::string::npos) continue;
    json msg = json::parse(line, nullptr, false);
    if (msg.is_discarded()) {
      send(rpc_error(nullptr, -32700, "parse error"));
      continue;
    }
    if (msg.is_array()) {   // a batch (protocol 2025-03-26)
      json replies = json::array();
      for (const json& m : msg) {
        json r = server.handle(m);
        if (!r.is_null()) replies.push_back(std::move(r));
      }
      if (!replies.empty()) send(replies);
      continue;
    }
    json r = server.handle(msg);
    if (!r.is_null()) send(r);
  }
  return 0;
}

}  // namespace hx
