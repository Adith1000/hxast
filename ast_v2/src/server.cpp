#include "server.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <regex>
#include <sstream>

#include <csignal>

#include <httplib.h>
#include <termios.h>
#include <unistd.h>

#include "bot.hpp"
#include "llm.hpp"
#include "repo_service.hpp"
#include "ui_html.hpp"

namespace hx {
namespace {

using httplib::Request;
using httplib::Response;

std::string dump(const json& j) { return j.dump(-1, ' ', false, json::error_handler_t::replace); }

std::string random_token() {
  std::random_device rd;
  std::ostringstream ss;
  for (int i = 0; i < 4; ++i) {
    unsigned v = rd();
    char buf[9];
    std::snprintf(buf, sizeof buf, "%08x", v);
    ss << buf;
  }
  return ss.str();
}

std::string fnv_hex(const std::string& s) {
  unsigned long long h = 1469598103934665603ull;
  for (unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ull;
  }
  char buf[17];
  std::snprintf(buf, sizeof buf, "%016llx", h);
  return buf;
}

fs::path home_dir() {
  if (const char* h = std::getenv("HXAST_HOME"); h && *h) return h;
  const char* home = std::getenv("HOME");
  return fs::path(home && *home ? home : ".") / ".hxast";
}

std::string expand_tilde(const std::string& p) {
  if (!p.empty() && p[0] == '~') {
    const char* home = std::getenv("HOME");
    if (home) return std::string(home) + p.substr(1);
  }
  return p;
}

// ---------------------------------------------------------------- repositories

class Registry {
 public:
  Registry(unsigned jobs) : jobs_(jobs) {}

  // `source` is a local path or an https:// git URL.
  std::shared_ptr<RepoService> open(std::string source) {
    while (!source.empty() && std::isspace(static_cast<unsigned char>(source.back()))) source.pop_back();
    size_t b = source.find_first_not_of(" \t");
    source = b == std::string::npos ? "" : source.substr(b);
    if (source.empty()) throw BadRequest("enter a folder path or an https:// git URL");

    fs::path path;
    if (source.rfind("https://", 0) == 0) {
      path = fetch_remote(source);
    } else if (source.find("://") != std::string::npos || source.rfind("git@", 0) == 0) {
      throw BadRequest("only local folders and https:// URLs are supported");
    } else {
      path = expand_tilde(source);
      std::error_code ec;
      if (!fs::is_directory(path, ec)) throw BadRequest("not a folder: " + source);
    }
    Repo repo;
    try {
      repo = Repo::open(path);
    } catch (const std::exception& e) {
      throw BadRequest(e.what());   // e.g. "not a git repository: <path>"
    }
    std::string id = fnv_hex(repo.root.string());
    std::lock_guard<std::mutex> lock(mu_);
    auto it = repos_.find(id);
    if (it != repos_.end()) return it->second;
    std::string name = repo.root.filename().string();
    if (name.empty()) name = "repository";
    auto svc = std::make_shared<RepoService>(repo, name, HXAST_PIPELINE_ID, jobs_);
    ids_[svc.get()] = id;
    repos_[id] = svc;
    return svc;
  }

  std::shared_ptr<RepoService> get(const std::string& id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = repos_.find(id);
    if (it == repos_.end()) throw NotFound("unknown repository; open it first");
    return it->second;
  }

  std::string id_of(const std::shared_ptr<RepoService>& s) {
    std::lock_guard<std::mutex> lock(mu_);
    return ids_[s.get()];
  }

 private:
  // Clones into ~/.hxast/repos (or pulls if it is already there). Only https is allowed.
  fs::path fetch_remote(const std::string& url) {
    static const std::regex ok(R"(^https://[A-Za-z0-9._~:@%/+-]+(\?[A-Za-z0-9._~%=&-]*)?$)");
    if (url.size() > 300 || !std::regex_match(url, ok)) throw BadRequest("that does not look like a plain https:// git URL");
    std::string base = url;
    while (!base.empty() && base.back() == '/') base.pop_back();
    std::string name = base.substr(base.find_last_of('/') + 1);
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".git") == 0) name.resize(name.size() - 4);
    if (name.empty()) name = "repository";
    fs::path dest = home_dir() / "repos" / (name + "-" + fnv_hex(url).substr(0, 8));
    std::lock_guard<std::mutex> lock(clone_mu_);
    if (fs::exists(dest / ".git")) {
      // A slow network must not hang "Open": give up when less than 1 KB/s arrives for 15 s.
      Subprocess p({"git", "-c", "http.lowSpeedLimit=1000", "-c", "http.lowSpeedTime=15", "-C", dest.string(), "pull",
                    "--ff-only", "--quiet"});
      p.close_stdin();
      p.read_all();
      p.wait();  // a failed pull just leaves the existing copy
      return dest;
    }
    fs::create_directories(dest.parent_path());
    Subprocess p({"git", "-c", "protocol.allow=never", "-c", "protocol.https.allow=always", "-c", "http.lowSpeedLimit=1000",
                  "-c", "http.lowSpeedTime=15", "clone", "--quiet", "--", url, dest.string()});
    p.close_stdin();
    p.read_all();
    if (p.wait() != 0) {
      std::error_code ec;
      fs::remove_all(dest, ec);
      throw BadRequest("git could not clone " + url);
    }
    return dest;
  }

  unsigned jobs_;
  std::mutex mu_, clone_mu_;
  std::map<std::string, std::shared_ptr<RepoService>> repos_;
  std::map<const RepoService*, std::string> ids_;
};

// ------------------------------------------------------------------- plumbing

void send_json(Response& res, int status, const json& j) {
  res.status = status;
  res.set_content(dump(j), "application/json; charset=utf-8");
  res.set_header("Cache-Control", "no-store");
}

void send_error(Response& res, int status, const std::string& message) {
  send_json(res, status, {{"error", message}});
}

json parse_body(const Request& req) {
  json j = json::parse(req.body, nullptr, false);
  if (j.is_discarded() || !j.is_object()) throw BadRequest("the request body must be a JSON object");
  return j;
}

// Runs a handler and turns exceptions into JSON errors.
template <class Fn>
auto guarded(Fn fn) {
  return [fn](const Request& req, Response& res) {
    try {
      send_json(res, 200, fn(req));
    } catch (const BadRequest& e) {
      send_error(res, 400, e.what());
    } catch (const NotFound& e) {
      send_error(res, 404, e.what());
    } catch (const NotIndexed& e) {
      send_error(res, 409, e.what());
    } catch (const std::exception& e) {
      std::cerr << "hxast: " << req.method << " " << req.path << ": " << e.what() << "\n";
      send_error(res, 500, e.what());
    }
  };
}

json validate_history(const json& body) {
  auto it = body.find("messages");
  if (it == body.end() || !it->is_array() || it->empty()) throw BadRequest("messages must be a non-empty array");
  if (it->size() > 40) throw BadRequest("the conversation is too long; start a new one");
  json out = json::array();
  size_t total = 0;
  for (const json& m : *it) {
    std::string role = m.value("role", "");
    if ((role != "user" && role != "assistant") || !m.contains("content") || !m["content"].is_string()) {
      throw BadRequest("each message needs a role (user or assistant) and a text content");
    }
    total += m["content"].get<std::string>().size();
    out.push_back({{"role", role}, {"content", m["content"]}});
  }
  if (total > 100000) throw BadRequest("the conversation is too long; start a new one");
  if (out.front()["role"] != "user" || out.back()["role"] != "user") {
    throw BadRequest("the conversation must start and end with a user message");
  }
  return out;
}

// {"focus": {"path": "...", "start_line": 13, "end_line": 17}} (optional): what the user selected in the UI.
ChatFocus parse_focus(const json& body) {
  ChatFocus f;
  auto it = body.find("focus");
  if (it == body.end() || it->is_null()) return f;
  if (!it->is_object() || !it->contains("path") || !(*it)["path"].is_string()) {
    throw BadRequest("focus must be an object with a path");
  }
  f.path = (*it)["path"].get<std::string>();
  RepoService::validate_path(f.path);
  auto line = [&](const char* key) {
    auto v = it->find(key);
    if (v == it->end() || v->is_null()) return 0;
    if (!v->is_number_integer() || v->get<int>() < 0) throw BadRequest(std::string("focus.") + key + " must be a line number");
    return v->get<int>();
  };
  f.start_line = line("start_line");
  f.end_line = std::max(f.start_line, line("end_line"));
  return f;
}

// Ctrl+C while the key is being typed must not leave the terminal without echo.
termios g_saved_tty{};
void restore_tty_and_exit(int) {
  tcsetattr(STDIN_FILENO, TCSANOW, &g_saved_tty);
  _exit(130);
}

// No key in the environment, and a person at the terminal: ask for one (the typing is not shown). The key is
// put in this process's environment only; it is never written anywhere.
void ask_for_key_if_missing() {
  for (const char* v : {"ANTHROPIC_API_KEY", "GEMINI_API_KEY", "GOOGLE_API_KEY"}) {
    const char* x = std::getenv(v);
    if (x && *x) return;
  }
  if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return;
  std::cout << "No model key is set, so the bot would be off.\n"
               "Paste a Gemini API key (free at https://aistudio.google.com/apikey) or a Claude API key and press\n"
               "Enter, or press Enter alone to start without the bot. What you paste is not shown.\nkey: "
            << std::flush;
  bool hidden = tcgetattr(STDIN_FILENO, &g_saved_tty) == 0;
  if (hidden) {
    std::signal(SIGINT, restore_tty_and_exit);
    termios quiet = g_saved_tty;
    quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
    tcsetattr(STDIN_FILENO, TCSANOW, &quiet);
  }
  std::string key;
  std::getline(std::cin, key);
  if (hidden) {
    tcsetattr(STDIN_FILENO, TCSANOW, &g_saved_tty);
    std::signal(SIGINT, SIG_DFL);
  }
  std::cout << "\n";
  key.erase(0, key.find_first_not_of(" \t\r\n"));
  key.erase(key.find_last_not_of(" \t\r\n") + 1);
  if (key.empty()) return;
  setenv(key.rfind("sk-ant-", 0) == 0 ? "ANTHROPIC_API_KEY" : "GEMINI_API_KEY", key.c_str(), 1);
}

void open_in_browser(const std::string& url) {
#ifdef __APPLE__
  Subprocess p({"open", url});
#else
  Subprocess p({"xdg-open", url});
#endif
  p.close_stdin();
  p.wait();
}

}  // namespace

int run_server(const ServerOptions& opt) {
  setenv("GIT_TERMINAL_PROMPT", "0", 1);  // never wait for a password on a clone
  ask_for_key_if_missing();
  const std::string token = random_token();
  Registry registry(opt.jobs);
  LlmSettings llm;
  ContextSettings ctx;
  try {
    llm = llm_settings_from_env();
    ctx = ContextSettings::from_env();
  } catch (const std::exception& e) {
    std::cerr << "hxast: " << e.what() << "\n";
    return 2;
  }

  httplib::Server svr;
  svr.set_payload_max_length(1 << 20);
  svr.set_read_timeout(30);
  svr.set_write_timeout(120);
  svr.new_task_queue = [] { return new httplib::ThreadPool(8); };

  const bool loopback = opt.bind == "127.0.0.1" || opt.bind == "localhost" || opt.bind == "::1";
  int port = opt.port == 0 ? svr.bind_to_any_port(opt.bind) : (svr.bind_to_port(opt.bind, opt.port) ? opt.port : -1);
  if (port <= 0) {
    std::cerr << "hxast: cannot listen on " << opt.bind << ":" << opt.port << " (is it already in use? try --port 0)\n";
    return 2;
  }
  const std::string host_a = "127.0.0.1:" + std::to_string(port), host_b = "localhost:" + std::to_string(port);

  // Only pages from this server may talk to it: on this machine, check the Host header (DNS rebinding); always
  // require the per-run token on every API call (other websites cannot guess it). With another bind address
  // the Host is whatever name other machines use, so the token alone guards the API.
  svr.set_pre_routing_handler([&](const Request& req, Response& res) {
    std::string host = req.get_header_value("Host");
    if (loopback && host != host_a && host != host_b) {
      send_error(res, 403, "bad Host header");
      return httplib::Server::HandlerResponse::Handled;
    }
    if (req.path.rfind("/api/", 0) == 0 && req.get_header_value("X-HX-Token") != token) {
      send_error(res, 403, "missing or wrong access token; open the URL printed by hxast");
      return httplib::Server::HandlerResponse::Handled;
    }
    return httplib::Server::HandlerResponse::Unhandled;
  });
  svr.set_post_routing_handler([](const Request&, Response& res) {
    res.set_header("X-Content-Type-Options", "nosniff");
    res.set_header("X-Frame-Options", "DENY");
    res.set_header("Referrer-Policy", "no-referrer");
  });

  svr.Get("/", [](const Request&, Response& res) {
    res.set_content(kUiHtml, "text/html; charset=utf-8");
    res.set_header("Cache-Control", "no-store");
    res.set_header("Content-Security-Policy",
                   "default-src 'self'; script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; "
                   "connect-src 'self'; img-src 'self' data:; frame-ancestors 'none'");
  });

  svr.Get("/api/config", guarded([&](const Request&) -> json {
            return {{"botEnabled", llm.enabled()}, {"provider", llm.provider}, {"model", llm.model()}, {"note", llm.note()},
                    {"context", {{"mode", ctx.mode}, {"budget", ctx.budget}}}, {"maxCalls", llm.max_calls},
                    {"botProblem", llm.problem}};
          }));

  svr.Post("/api/repos/open", guarded([&](const Request& req) -> json {
             json body = parse_body(req);
             auto svc = registry.open(body.value("source", ""));
             json info = svc->info();
             info["id"] = registry.id_of(svc);
             return info;
           }));

  const std::string R = R"(/api/repos/([0-9a-f]+))";
  auto repo_of = [&](const Request& req) { return registry.get(req.matches[1]); };
  auto rev_of = [](const Request& req) { return req.has_param("rev") ? req.get_param_value("rev") : std::string(); };
  auto size_param = [](const Request& req, const char* name, size_t fallback) {
    return req.has_param(name) ? static_cast<size_t>(std::max(0, std::atoi(req.get_param_value(name).c_str()))) : fallback;
  };

  svr.Get(R + "/info", guarded([&](const Request& req) { return repo_of(req)->info(); }));
  svr.Get(R + "/head", guarded([&](const Request& req) { return repo_of(req)->head(); }));
  svr.Get(R + "/commits", guarded([&](const Request& req) { return repo_of(req)->commits(size_param(req, "limit", 40)); }));
  // Every changed file (git's view), with the definitions it added, removed, modified, renamed or moved.
  svr.Get(R + "/changes", guarded([&](const Request& req) -> json {
            auto svc = repo_of(req);
            json files = svc->changed_files(rev_of(req));
            json sc = svc->symbol_changes(rev_of(req));
            std::map<std::string, json> by_path;
            for (const json& f : sc["files"]) by_path[f["path"].get<std::string>()] = f["symbols"];
            for (json& f : files["files"]) {
              auto it = by_path.find(f["path"].get<std::string>());
              f["symbols"] = it == by_path.end() ? json::array() : it->second;
            }
            files["subject"] = sc["subject"];
            files["counts"] = sc["counts"];
            return files;
          }));
  svr.Get(R + "/history", guarded([&](const Request& req) {
            return repo_of(req)->symbol_history(rev_of(req), req.get_param_value("path"), req.get_param_value("name"),
                                                size_param(req, "limit", 20));
          }));
  svr.Get(R + "/errors", guarded([&](const Request& req) { return repo_of(req)->files_with_errors(rev_of(req), size_param(req, "limit", 100)); }));
  svr.Get(R + "/diff", guarded([&](const Request& req) {
            return repo_of(req)->diff(req.get_param_value("from"), req.get_param_value("to"));
          }));
  svr.Get(R + "/tree", guarded([&](const Request& req) { return repo_of(req)->tree(rev_of(req)); }));
  svr.Get(R + "/file", guarded([&](const Request& req) { return repo_of(req)->file(rev_of(req), req.get_param_value("path")); }));
  svr.Get(R + "/symbols", guarded([&](const Request& req) -> json {
            auto svc = repo_of(req);
            if (req.has_param("path")) return svc->symbols_of(rev_of(req), req.get_param_value("path"));
            return svc->find_symbols(rev_of(req), req.get_param_value("q"), req.get_param_value("kind"), size_param(req, "limit", 50));
          }));
  svr.Get(R + "/importers", guarded([&](const Request& req) {
            return repo_of(req)->find_importers(rev_of(req), req.get_param_value("module"), size_param(req, "limit", 50));
          }));
  svr.Get(R + "/search", guarded([&](const Request& req) {
            return repo_of(req)->search_text(rev_of(req), req.get_param_value("q"), size_param(req, "limit", 50));
          }));
  // The context pack a question would get, without calling a model (for the UI and for tests).
  svr.Get(R + "/context", guarded([&](const Request& req) -> json {
            auto svc = repo_of(req);
            ContextRequest cr;
            cr.commit = svc->resolve_rev(rev_of(req));
            if (!svc->is_indexed(cr.commit)) throw NotIndexed("index this commit first; the context is read from the index");
            cr.question = req.get_param_value("q");
            if (cr.question.empty() || cr.question.size() > 4000) throw BadRequest("q must be 1-4000 characters");
            if (req.has_param("path")) {
              cr.focus_path = req.get_param_value("path");
              RepoService::validate_path(cr.focus_path);
              cr.focus_start = std::max(0, std::atoi(req.get_param_value("start").c_str()));
              cr.focus_end = std::max(cr.focus_start, std::atoi(req.get_param_value("end").c_str()));
            }
            cr.budget = req.has_param("budget") ? size_param(req, "budget", ctx.budget) : ctx.budget;
            cr.budget = std::clamp<size_t>(cr.budget, 100, 200000);
            cr.tools_available = ctx.tools();
            return build_context(*svc, cr).to_json(true);
          }));

  svr.Post(R + "/index", guarded([&](const Request& req) -> json {
             json body = parse_body(req);
             return repo_of(req)->index(body.value("rev", ""), body.value("force", false));
           }));
  svr.Post(R + "/hooks", guarded([&](const Request& req) -> json {
             json body = parse_body(req);
             return repo_of(req)->install_hooks_now(body.value("force", false));
           }));

  // The AST is already JSON on disk, so send it as stored.
  svr.Get(R + "/ast", [&](const Request& req, Response& res) {
    try {
      res.set_content(repo_of(req)->ast_json(rev_of(req), req.get_param_value("path")), "application/json; charset=utf-8");
      res.set_header("Cache-Control", "no-store");
    } catch (const BadRequest& e) { send_error(res, 400, e.what()); }
    catch (const NotFound& e) { send_error(res, 404, e.what()); }
    catch (const NotIndexed& e) { send_error(res, 409, e.what()); }
    catch (const std::exception& e) { send_error(res, 500, e.what()); }
  });

  // Chat: newline-delimited JSON events, sent as the bot works.
  svr.Post(R + "/chat", [&](const Request& req, Response& res) {
    try {
      auto svc = repo_of(req);
      if (!llm.enabled()) {
        throw BadRequest(llm.problem.empty()
                             ? "The bot is off. Start hxast again and paste a Gemini or Claude API key when it asks."
                             : "The bot is off: " + llm.problem);
      }
      json body = parse_body(req);
      json history = validate_history(body);
      std::string commit = svc->resolve_rev(body.value("rev", ""));
      if (!svc->is_indexed(commit)) throw NotIndexed("index this commit first; the bot reads the index");
      ChatFocus focus = parse_focus(body);
      res.set_header("Cache-Control", "no-store");
      res.set_header("X-Accel-Buffering", "no");
      res.set_chunked_content_provider("application/x-ndjson; charset=utf-8",
                                       [llm, ctx, svc, commit, history, focus](size_t, httplib::DataSink& sink) {
        Bot bot(llm, ctx, *svc);
        // One summary line per question in the server's output, so a slow or failed answer can be explained.
        std::map<std::string, int> tools_used;
        std::string ended = "stopped", context_note;
        int calls = 0;
        bot.run(commit, history, focus, [&](const json& ev) {
          const std::string type = ev.value("type", "");
          if (type == "tool") ++tools_used[ev.value("name", "?")];
          else if (type == "context") context_note = std::to_string(ev.value("tokens", 0)) + " context tokens, ";
          else if (type == "error") ended = "error: " + ev.value("message", "");
          else if (type == "done") {
            calls = ev.value("rounds", 0);
            if (ended == "stopped") ended = "answered";
          }
          std::string line = dump(ev) + "\n";
          return sink.is_writable() && sink.write(line.data(), line.size());
        });
        std::string tools;
        for (const auto& [name, n] : tools_used) tools += (tools.empty() ? "" : ", ") + name + (n > 1 ? " x" + std::to_string(n) : "");
        std::cerr << "hxast chat: " << context_note << calls << " model call(s), tools: " << (tools.empty() ? "none" : tools)
                  << " -> " << ended << "\n";
        sink.done();
        return true;
      });
    } catch (const BadRequest& e) { send_error(res, 400, e.what()); }
    catch (const NotFound& e) { send_error(res, 404, e.what()); }
    catch (const NotIndexed& e) { send_error(res, 409, e.what()); }
    catch (const std::exception& e) { send_error(res, 500, e.what()); }
  });

  const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/?t=" + token;
  std::cout << "hxast UI:  " << url << "\n";
  if (!loopback) {
    std::cout << "listening: " << opt.bind << ":" << port << " (from another machine, use its address with the same ?t= token)\n"
              << "warning:   anyone with this URL can open folders this server can read and use its model key\n";
  }
  if (llm.enabled() && llm.provider == "gemini") {
    // Check the key and the model before anyone asks a question (one small request). A rejected key turns the
    // bot off with the reason, so the page says what is wrong instead of failing on the first question.
    ModelCheck mc = check_gemini_model(llm);
    if (mc.status == 400 || mc.status == 401 || mc.status == 403) {
      std::string why = mc.message.substr(mc.message.find(':') + 1);
      llm.problem = "Gemini rejected the API key (" + why.substr(why.find_first_not_of(' ')) + ")";
    } else if (mc.listed && !mc.available) {
      llm.problem = mc.message;
    } else if (!mc.message.empty()) {
      std::cout << "model:     " << mc.message << "\n";   // switched to another model, or could not check (offline)
    }
  }
  if (llm.enabled()) {
    std::cout << "bot:       on (" << llm.provider << ", " << llm.model() << "), at most " << llm.max_calls
              << " model call" << (llm.max_calls == 1 ? "" : "s") << " per question\n";
    std::cout << "context:   " << ctx.mode
              << (ctx.mode == "tools" ? " (tools only, as in v0)" : " (code picked from the AST, up to " + std::to_string(ctx.budget) + " tokens)")
              << "\n";
    if (!llm.note().empty()) std::cout << "note:      " << llm.note() << "\n";
  } else if (!llm.problem.empty()) {
    std::cout << "bot:       off: " << llm.problem << "\n"
              << "           fix: create a key at https://aistudio.google.com/apikey and start hxast again\n";
  } else {
    std::cout << "bot:       off (no model key; everything else works without it)\n";
  }
  std::cout << std::flush;
  if (opt.open_browser) open_in_browser(url);
  svr.listen_after_bind();
  return 0;
}

}  // namespace hx
