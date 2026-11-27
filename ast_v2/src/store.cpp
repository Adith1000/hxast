#include "store.hpp"

#include <fstream>
#include <map>
#include <functional>
#include <sstream>
#include <stdexcept>
#include <thread>

#include <unistd.h>
#include <zlib.h>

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

// Compressed file: 8 bytes of original size (little-endian), then the zlib stream.
std::string deflate_text(const std::string& data) {
  uLongf cap = compressBound(static_cast<uLong>(data.size()));
  std::string out(8 + cap, '\0');
  uint64_t n = data.size();
  for (int i = 0; i < 8; ++i) out[static_cast<size_t>(i)] = static_cast<char>((n >> (8 * i)) & 0xff);
  if (compress2(reinterpret_cast<Bytef*>(&out[8]), &cap, reinterpret_cast<const Bytef*>(data.data()),
                static_cast<uLong>(data.size()), 6) != Z_OK) {
    throw std::runtime_error("compression failed");
  }
  out.resize(8 + cap);
  return out;
}

std::string inflate_text(const std::string& packed, const fs::path& where) {
  if (packed.size() < 8) throw std::runtime_error("corrupt compressed file: " + where.string());
  uint64_t n = 0;
  for (int i = 0; i < 8; ++i) n |= static_cast<uint64_t>(static_cast<unsigned char>(packed[static_cast<size_t>(i)])) << (8 * i);
  if (n > (1ull << 32)) throw std::runtime_error("corrupt compressed file: " + where.string());
  std::string out(n, '\0');
  uLongf len = static_cast<uLongf>(n);
  if (uncompress(reinterpret_cast<Bytef*>(out.data()), &len, reinterpret_cast<const Bytef*>(packed.data() + 8),
                 static_cast<uLong>(packed.size() - 8)) != Z_OK || len != n) {
    throw std::runtime_error("corrupt compressed file: " + where.string());
  }
  return out;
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
  return dir_ / "asts" / lang / oid.substr(0, 2) / (oid + ".jz");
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
  write_atomic(ast_path(lang, oid), deflate_text(ast_json));
}

std::string Store::get_symbols(const std::string& lang, const std::string& oid) const {
  return read_file(sym_path(lang, oid));
}

std::string Store::get_ast(const std::string& lang, const std::string& oid) const {
  fs::path p = ast_path(lang, oid);
  return inflate_text(read_file(p), p);
}

bool Store::has_snapshot(const std::string& commit) const {
  std::error_code ec;
  return fs::exists(dir_ / "snapshots" / (commit + ".json"), ec);
}

Snapshot Store::get_snapshot(const std::string& commit) const {
  // Follow the chain of bases down to a full snapshot, then apply the changes back up.
  std::vector<nlohmann::json> chain;
  std::string at = commit;
  for (int guard = 0;; ++guard) {
    if (guard > 64) throw std::runtime_error("snapshot chain too long at " + commit);
    chain.push_back(nlohmann::json::parse(read_file(dir_ / "snapshots" / (at + ".json"))));
    if (!chain.back().contains("base")) break;
    at = chain.back()["base"].get<std::string>();
  }
  std::map<std::string, SnapshotFile> files;
  for (const auto& f : chain.back().at("files")) {
    std::string p = f.at(0).get<std::string>();
    files[p] = {p, f.at(1).get<std::string>(), f.at(2).get<std::string>()};
  }
  for (size_t k = chain.size() - 1; k-- > 0;) {
    for (const auto& p : chain[k].value("del", nlohmann::json::array())) files.erase(p.get<std::string>());
    for (const auto& f : chain[k].value("set", nlohmann::json::array())) {
      std::string p = f.at(0).get<std::string>();
      files[p] = {p, f.at(1).get<std::string>(), f.at(2).get<std::string>()};
    }
  }
  Snapshot s;
  s.commit = chain.front().at("commit").get<std::string>();
  s.ignored = chain.front().value("ignored", static_cast<size_t>(0));
  s.files.reserve(files.size());
  for (auto& kv : files) s.files.push_back(std::move(kv.second));   // the map keeps them sorted by path
  return s;
}

void Store::put_snapshot(const Snapshot& snap) const {
  nlohmann::json files = nlohmann::json::array();
  for (const auto& f : snap.files) files.push_back(nlohmann::json::array({f.path, f.oid, f.lang}));
  nlohmann::json j = {{"commit", snap.commit}, {"files", std::move(files)}, {"ignored", snap.ignored}};
  write_atomic(dir_ / "snapshots" / (snap.commit + ".json"), dump(j));
}

void Store::put_snapshot_delta(const std::string& commit, const std::string& base, const std::vector<SnapshotFile>& set,
                               const std::vector<std::string>& removed, size_t ignored, int depth) const {
  nlohmann::json s = nlohmann::json::array();
  for (const auto& f : set) s.push_back(nlohmann::json::array({f.path, f.oid, f.lang}));
  nlohmann::json j = {{"commit", commit}, {"base", base}, {"set", std::move(s)}, {"del", removed},
                      {"ignored", ignored}, {"depth", depth}};
  write_atomic(dir_ / "snapshots" / (commit + ".json"), dump(j));
}

int Store::snapshot_depth(const std::string& commit) const {
  nlohmann::json j = nlohmann::json::parse(read_file_or_empty(dir_ / "snapshots" / (commit + ".json")), nullptr, false);
  return j.is_object() ? j.value("depth", 0) : 0;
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
    if (e.is_regular_file() && e.path().extension() == ".jz") ++n;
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
