#include "store.hpp"

#include <fstream>
#include <functional>
#include <sstream>
#include <stdexcept>
#include <thread>

#include <unistd.h>

namespace hx {
namespace {

std::string read_file(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) throw std::runtime_error("cannot read " + p.string());
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::string read_file_or_empty(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) return {};
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// Write to a temporary name, then rename: readers never see a half-written file.
void write_atomic(const fs::path& p, const std::string& data) {
  fs::create_directories(p.parent_path());
  fs::path tmp = p;
  tmp += ".tmp." + std::to_string(::getpid()) + "." +
         std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id()));
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("cannot write " + tmp.string());
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    if (!out) throw std::runtime_error("write failed: " + tmp.string());
  }
  fs::rename(tmp, p);
}

std::string trim(std::string s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
  return s;
}

std::string dump(const nlohmann::json& j) {
  // Paths that are not valid UTF-8 are written with replacement characters instead of failing.
  return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

}  // namespace

Store::Store(fs::path dir, const std::string& pipeline_id) : dir_(std::move(dir)) {
  fs::create_directories(dir_);
  std::string existing = trim(read_file_or_empty(dir_ / "pipeline"));
  if (!existing.empty() && existing != pipeline_id) {
    std::vector<fs::path> old_entries;
    for (const auto& e : fs::directory_iterator(dir_)) old_entries.push_back(e.path());
    for (const auto& p : old_entries) fs::remove_all(p);
    reset_ = true;
  }
  fs::create_directories(dir_ / "asts");
  fs::create_directories(dir_ / "snapshots");
  if (existing != pipeline_id) write_atomic(dir_ / "pipeline", pipeline_id + "\n");
}

fs::path Store::ast_path(const std::string& lang, const std::string& oid) const {
  return dir_ / "asts" / lang / oid.substr(0, 2) / (oid + ".json");
}

fs::path Store::sym_path(const std::string& lang, const std::string& oid) const {
  return dir_ / "asts" / lang / oid.substr(0, 2) / (oid + ".sym.json");
}

bool Store::has_ast(const std::string& lang, const std::string& oid) const {
  std::error_code ec;
  return fs::exists(ast_path(lang, oid), ec);
}

void Store::put_parsed(const std::string& lang, const std::string& oid, const std::string& ast_json,
                       const std::string& symbols_json) const {
  write_atomic(sym_path(lang, oid), symbols_json);
  write_atomic(ast_path(lang, oid), ast_json);
}

std::string Store::get_symbols(const std::string& lang, const std::string& oid) const {
  return read_file(sym_path(lang, oid));
}

std::string Store::get_ast(const std::string& lang, const std::string& oid) const {
  return read_file(ast_path(lang, oid));
}

bool Store::has_snapshot(const std::string& commit) const {
  std::error_code ec;
  return fs::exists(dir_ / "snapshots" / (commit + ".json"), ec);
}

Snapshot Store::get_snapshot(const std::string& commit) const {
  nlohmann::json j = nlohmann::json::parse(read_file(dir_ / "snapshots" / (commit + ".json")));
  Snapshot s;
  s.commit = j.at("commit").get<std::string>();
  for (const auto& f : j.at("files")) {
    s.files.push_back({f.at(0).get<std::string>(), f.at(1).get<std::string>(), f.at(2).get<std::string>()});
  }
  return s;
}

void Store::put_snapshot(const Snapshot& snap) const {
  nlohmann::json files = nlohmann::json::array();
  for (const auto& f : snap.files) files.push_back(nlohmann::json::array({f.path, f.oid, f.lang}));
  nlohmann::json j = {{"commit", snap.commit}, {"files", std::move(files)}};
  write_atomic(dir_ / "snapshots" / (snap.commit + ".json"), dump(j));
}

std::optional<std::string> Store::last_commit() const {
  std::string s = trim(read_file_or_empty(dir_ / "last"));
  if (s.empty()) return std::nullopt;
  return s;
}

void Store::set_last_commit(const std::string& commit) const { write_atomic(dir_ / "last", commit + "\n"); }

nlohmann::json Store::last_update() const {
  std::string s = read_file_or_empty(dir_ / "last_update.json");
  if (s.empty()) return nullptr;
  return nlohmann::json::parse(s, nullptr, false);
}

void Store::set_last_update(const nlohmann::json& j) const { write_atomic(dir_ / "last_update.json", dump(j)); }

std::optional<std::string> Store::get_cached(const std::string& kind, const std::string& key) const {
  std::string s = read_file_or_empty(dir_ / kind / (key + ".json"));
  if (s.empty()) return std::nullopt;
  return s;
}

void Store::put_cached(const std::string& kind, const std::string& key, const std::string& data) const {
  write_atomic(dir_ / kind / (key + ".json"), data);
}

size_t Store::count_asts() const {
  size_t n = 0;
  for (const auto& e : fs::recursive_directory_iterator(dir_ / "asts")) {
    if (e.is_regular_file() && e.path().extension() == ".json" && e.path().string().find(".sym.json") == std::string::npos) ++n;
  }
  return n;
}

size_t Store::count_snapshots() const {
  size_t n = 0;
  for (const auto& e : fs::directory_iterator(dir_ / "snapshots")) {
    if (e.is_regular_file() && e.path().extension() == ".json") ++n;
  }
  return n;
}

}  // namespace hx
