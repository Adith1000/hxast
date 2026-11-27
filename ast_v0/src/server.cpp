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

#include <httplib.h>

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
      Subprocess p({"git", "-C", dest.string(), "pull", "--ff-only", "--quiet"});
      p.close_stdin();
      p.read_all();
      p.wait();  // a failed pull just leaves the existing copy
      return dest;
    }
    fs::create_directories(dest.parent_path());
    Subprocess p({"git", "-c", "protocol.allow=never", "-c", "protocol.https.allow=always", "clone", "--quiet", "--", url,
                  dest.string()});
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
  const std::string token = random_token();
  Registry registry(opt.jobs);
  LlmSettings llm;
  try {
    llm = llm_settings_from_env();
  } catch (const std::exception& e) {
    std::cerr << "hxast: " << e.what() << "\n";
    return 2;
  }

  httplib::Server svr;
  svr.set_payload_max_length(1 << 20);
  svr.set_read_timeout(30);
  svr.set_write_timeout(120);
  svr.new_task_queue = [] { return new httplib::ThreadPool(8); };

  int port = opt.port == 0 ? svr.bind_to_any_port("127.0.0.1") : (svr.bind_to_port("127.0.0.1", opt.port) ? opt.port : -1);
  if (port <= 0) {
    std::cerr << "hxast: cannot listen on 127.0.0.1:" << opt.port << " (is it already in use? try --port 0)\n";
    return 2;
  }
  const std::string host_a = "127.0.0.1:" + std::to_string(port), host_b = "localhost:" + std::to_string(port);

  // Only this machine's own pages may talk to the server: check the Host header (DNS rebinding) and
  // require the per-run token on every API call (other websites cannot guess it).
  svr.set_pre_routing_handler([&](const Request& req, Response& res) {
    std::string host = req.get_header_value("Host");
    if (host != host_a && host != host_b) {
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
            return {{"botEnabled", llm.enabled()}, {"provider", llm.provider}, {"model", llm.model()}, {"note", llm.note()}};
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
  svr.Get(R + "/changes", guarded([&](const Request& req) { return repo_of(req)->changed_files(rev_of(req)); }));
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
      if (!llm.enabled()) throw BadRequest("The bot is off. Start hxast with ANTHROPIC_API_KEY or GEMINI_API_KEY set in the environment.");
      json body = parse_body(req);
      json history = validate_history(body);
      std::string commit = svc->resolve_rev(body.value("rev", ""));
      if (!svc->is_indexed(commit)) throw NotIndexed("index this commit first; the bot reads the index");
      res.set_header("Cache-Control", "no-store");
      res.set_header("X-Accel-Buffering", "no");
      res.set_chunked_content_provider("application/x-ndjson; charset=utf-8", [llm, svc, commit, history](size_t, httplib::DataSink& sink) {
        Bot bot(llm, *svc);
        bot.run(commit, history, [&](const json& ev) {
          std::string line = dump(ev) + "\n";
          return sink.is_writable() && sink.write(line.data(), line.size());
        });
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
  if (llm.enabled()) {
    std::cout << "bot:       on (" << llm.provider << ", " << llm.model() << ")\n";
    if (!llm.note().empty()) std::cout << "note:      " << llm.note() << "\n";
  } else {
    std::cout << "bot:       off (set GEMINI_API_KEY for the free Gemini tier, or ANTHROPIC_API_KEY; everything else works without it)\n";
  }
  std::cout << std::flush;
  if (opt.open_browser) open_in_browser(url);
  svr.listen_after_bind();
  return 0;
}

}  // namespace hx
