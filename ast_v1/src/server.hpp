#pragma once
// `hxast serve`: a local web UI and JSON API over one or more repositories.
#include <string>

namespace hx {

struct ServerOptions {
  int port = 8787;          // 0 picks a free port
  bool open_browser = false;
  unsigned jobs = 4;        // parser threads used when indexing
};

// Blocks until the process is stopped. Binds to 127.0.0.1 only.
int run_server(const ServerOptions& options);

}  // namespace hx
