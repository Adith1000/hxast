#pragma once
// `hxast serve`: a local web UI and JSON API over one or more repositories.
#include <string>

namespace hx {

struct ServerOptions {
  int port = 8787;          // 0 picks a free port
  bool open_browser = false;
  unsigned jobs = 4;        // parser threads used when indexing
  // Address to listen on. Only this machine by default; another address (0.0.0.0 in a container) lets other
  // machines in, so every API call still needs the per-run token in the printed URL.
  std::string bind = "127.0.0.1";
};

// Blocks until the process is stopped.
int run_server(const ServerOptions& options);

}  // namespace hx
