#include "http_json.hpp"

#include <cstdlib>
#include <filesystem>

#include <httplib.h>

namespace hx {
namespace {

// Where the system keeps its trusted certificate authorities.
std::string find_ca_bundle() {
  if (const char* f = std::getenv("SSL_CERT_FILE"); f && *f) return f;
  for (const char* p : {"/etc/ssl/cert.pem", "/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
                        "/opt/homebrew/etc/openssl@3/cert.pem", "/usr/local/etc/openssl@3/cert.pem"}) {
    if (std::filesystem::exists(p)) return p;
  }
  return {};
}

}  // namespace

std::string ApiResponse::error_message() const {
  if (status == 0) return transport_error;
  if (body.is_object() && body.contains("error") && body["error"].is_object()) {
    return body["error"].value("message", "request failed (HTTP " + std::to_string(status) + ")");
  }
  return "request failed (HTTP " + std::to_string(status) + ")";
}

namespace {

// Sends one request with the shared settings (timeouts, certificate checks, no redirects).
template <class Send>
ApiResponse request(const std::string& base_url, const Headers& headers, int read_timeout_seconds, Send send) {
  ApiResponse out;
  const bool https = base_url.rfind("https://", 0) == 0;
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
  if (https) {
    out.transport_error = "this build has no TLS support; rebuild with OpenSSL or use an http:// base URL";
    return out;
  }
#endif
  httplib::Headers h;
  for (const auto& kv : headers) h.emplace(kv.first, kv.second);

  httplib::Client cli(base_url);
  cli.set_connection_timeout(15);
  cli.set_read_timeout(read_timeout_seconds);   // a long answer can take minutes
  cli.set_write_timeout(30);
  cli.set_follow_location(false);
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
  if (https) {
    std::string ca = find_ca_bundle();
    if (ca.empty()) {
      out.transport_error = "cannot find the system certificate bundle; set SSL_CERT_FILE";
      return out;
    }
    cli.set_ca_cert_path(ca);
    cli.enable_server_certificate_verification(true);
  }
#endif
  auto res = send(cli, h);
  if (!res) {
    out.transport_error = "could not reach " + base_url + " (" + httplib::to_string(res.error()) + ")";
    return out;
  }
  out.status = res->status;
  out.body = nlohmann::json::parse(res->body, nullptr, false);
  if (out.body.is_discarded()) out.body = nullptr;
  return out;
}

}  // namespace

ApiResponse post_json(const std::string& base_url, const std::string& path, const Headers& headers,
                      const nlohmann::json& body, int read_timeout_seconds) {
  const std::string payload = body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  return request(base_url, headers, read_timeout_seconds, [&](httplib::Client& cli, const httplib::Headers& h) {
    return cli.Post(path, h, payload, "application/json");
  });
}

ApiResponse get_json(const std::string& base_url, const std::string& path, const Headers& headers,
                     int read_timeout_seconds) {
  return request(base_url, headers, read_timeout_seconds, [&](httplib::Client& cli, const httplib::Headers& h) {
    return cli.Get(path, h);
  });
}

}  // namespace hx
