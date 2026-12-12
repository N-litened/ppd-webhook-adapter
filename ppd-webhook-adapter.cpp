// ppd-webhook-adapter
//
// Connects to a Pippodrome trading server as a manager — JSON-RPC 2.0 over a
// WebSocket at /api/manager — and forwards what changes there as webhook
// events: one HTTP POST per event, signed as Standard Webhooks are, repeated
// until the endpoint answers 2xx. Events of one type are delivered strictly
// one after another; the types are delivered side by side.
//
// The whole program is this file. It is laid out top to bottom as it runs:
//
//   1. Small utilities          time, text, Base64, random bytes, hashing
//   2. Logging
//   3. Stopping
//   4. Configuration            the TOML file
//   5. Transport                a WebSocket and an HTTP POST: cpp-httplib over
//                               OpenSSL, or WinHTTP on Windows
//   6. Signing                  HMAC-SHA256 as Standard Webhooks prescribe
//   7. The server connection    login, resume, subscribe, ping, calls
//   8. Event sources            how each event type learns what changed
//   9. Streams                  one per event type: state, outbox, delivery
//  10. The application
//  11. Entry points             the command line and the Windows service
//
// To add an event type, add a source to `event_types()` in section 8.
//
// SPDX-License-Identifier: MIT

#define ADAPTER_NAME "ppd-webhook-adapter"
#define ADAPTER_VERSION "1.0.0"

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <winhttp.h>
#  include <bcrypt.h>
#else
#  define CPPHTTPLIB_OPENSSL_SUPPORT
#  include "third_party/httplib.h"
#  include <openssl/evp.h>
#  include <openssl/hmac.h>
#  include <openssl/rand.h>
#  include <csignal>
#  include <fcntl.h>
#  include <sys/file.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

#include "third_party/json.hpp"
#include "third_party/toml.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using Headers = std::vector<std::pair<std::string, std::string>>;

// ---------------------------------------------------------------------------
// 1. Small utilities
// ---------------------------------------------------------------------------

static int64_t unix_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// UTC, ISO 8601, to the millisecond: 2026-12-12T15:49:55.916Z
static std::string iso_time(int64_t ms) {
  std::time_t seconds = static_cast<std::time_t>(ms / 1000);
  std::tm tm{};
#if defined(_WIN32)
  gmtime_s(&tm, &seconds);
#else
  gmtime_r(&seconds, &tm);
#endif
  char text[80];
  std::snprintf(text, sizeof text, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900,
                tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
                static_cast<int>(ms % 1000));
  return text;
}

static std::string lower(std::string text) {
  for (char& c : text) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return text;
}

static bool starts_with(const std::string& text, const std::string& prefix) {
  return text.compare(0, prefix.size(), prefix) == 0;
}

// A number of seconds as people read it: "0.5 s", "12 s", "5 min".
static std::string seconds_text(double seconds) {
  char text[32];
  if (seconds >= 120) {
    std::snprintf(text, sizeof text, "%.0f min", seconds / 60);
  } else if (seconds >= 10) {
    std::snprintf(text, sizeof text, "%.0f s", seconds);
  } else {
    std::snprintf(text, sizeof text, "%.1f s", seconds);
  }
  return text;
}

static const char base64_alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static std::string base64_encode(const std::string& bytes) {
  std::string text;
  text.reserve((bytes.size() + 2) / 3 * 4);
  for (size_t i = 0; i < bytes.size(); i += 3) {
    uint32_t chunk = static_cast<unsigned char>(bytes[i]) << 16;
    if (i + 1 < bytes.size()) chunk |= static_cast<unsigned char>(bytes[i + 1]) << 8;
    if (i + 2 < bytes.size()) chunk |= static_cast<unsigned char>(bytes[i + 2]);
    text += base64_alphabet[(chunk >> 18) & 63];
    text += base64_alphabet[(chunk >> 12) & 63];
    text += i + 1 < bytes.size() ? base64_alphabet[(chunk >> 6) & 63] : '=';
    text += i + 2 < bytes.size() ? base64_alphabet[chunk & 63] : '=';
  }
  return text;
}

// Nothing when the text is not Base64.
static std::optional<std::string> base64_decode(const std::string& text) {
  std::string bytes;
  uint32_t chunk = 0;
  int bits = 0;
  size_t padding = 0;
  for (char c : text) {
    if (c == '=') {
      ++padding;
      continue;
    }
    const char* found = padding == 0 ? std::strchr(base64_alphabet, c) : nullptr;
    if (found == nullptr || c == '\0') return std::nullopt;
    chunk = (chunk << 6) | static_cast<uint32_t>(found - base64_alphabet);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      bytes += static_cast<char>((chunk >> bits) & 0xFF);
    }
  }
  if (padding > 2 || (text.size() % 4 != 0)) return std::nullopt;
  return bytes;
}

// Bytes from the operating system's cryptographic generator.
static std::string random_bytes(size_t count) {
  std::string bytes(count, '\0');
#if defined(_WIN32)
  NTSTATUS status = BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(bytes.data()),
                                    static_cast<ULONG>(count), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
  if (status < 0) throw std::runtime_error("the system random generator failed");
#else
  if (RAND_bytes(reinterpret_cast<unsigned char*>(bytes.data()), static_cast<int>(count)) != 1) {
    throw std::runtime_error("the system random generator failed");
  }
#endif
  return bytes;
}

// An event's identifier: "evt_" and a ULID in lowercase — 48 bits of time,
// then 80 random bits — so identifiers sort by the time they were made.
static std::string new_event_id() {
  static const char alphabet[] = "0123456789abcdefghjkmnpqrstvwxyz";
  std::string id(26, '0');
  uint64_t time = static_cast<uint64_t>(unix_ms());
  for (int i = 9; i >= 0; --i) {
    id[static_cast<size_t>(i)] = alphabet[time & 31];
    time >>= 5;
  }
  std::string random = random_bytes(16);
  for (size_t i = 0; i < 16; ++i) {
    id[10 + i] = alphabet[static_cast<unsigned char>(random[i]) & 31];
  }
  return "evt_" + id;
}

// FNV-1a, 64 bits, in hex: tells a changed record from an unchanged one.
// Not a cryptographic hash, and not used as one.
static std::string fingerprint(const std::string& text) {
  uint64_t hash = 14695981039346656037ull;
  for (char c : text) {
    hash ^= static_cast<unsigned char>(c);
    hash *= 1099511628211ull;
  }
  char hex[17];
  std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(hash));
  return hex;
}

// A path written in UTF-8, on Windows too.
static fs::path path_from_utf8(const std::string& text) {
#if defined(_WIN32)
  int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  std::wstring wide(static_cast<size_t>(length), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
  return fs::path(wide);
#else
  return fs::path(text);
#endif
}

static std::string path_text(const fs::path& path) {
#if defined(_WIN32)
  std::wstring wide = path.wstring();
  int length = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr,
                                   0, nullptr, nullptr);
  std::string text(static_cast<size_t>(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), text.data(), length,
                      nullptr, nullptr);
  return text;
#else
  return path.string();
#endif
}

static std::optional<std::string> read_file(const fs::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) return std::nullopt;
  std::ostringstream text;
  text << file.rdbuf();
  return text.str();
}

// Writes a file so that a reader sees the old content or the new, never a
// part: the text goes to a temporary file beside it, which then takes its
// name. With `durable` the bytes are on the disk before the rename.
static void write_file(const fs::path& path, const std::string& text, bool durable) {
  fs::path temporary = path;
  temporary += ".tmp";
#if defined(_WIN32)
  HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    throw std::runtime_error("cannot write " + path_text(temporary));
  }
  size_t written = 0;
  bool ok = true;
  while (ok && written < text.size()) {
    DWORD count = 0;
    DWORD chunk = static_cast<DWORD>(std::min<size_t>(text.size() - written, 1u << 30));
    ok = WriteFile(file, text.data() + written, chunk, &count, nullptr) != 0;
    written += count;
  }
  if (ok && durable) FlushFileBuffers(file);
  CloseHandle(file);
  if (!ok || !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    throw std::runtime_error("cannot write " + path_text(path));
  }
#else
  int file = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (file < 0) throw std::runtime_error("cannot write " + path_text(temporary));
  size_t written = 0;
  bool ok = true;
  while (ok && written < text.size()) {
    ssize_t count = ::write(file, text.data() + written, text.size() - written);
    if (count < 0 && errno == EINTR) continue;
    ok = count > 0;
    if (ok) written += static_cast<size_t>(count);
  }
  if (ok && durable) ok = ::fsync(file) == 0;
  ::close(file);
  if (!ok || ::rename(temporary.c_str(), path.c_str()) != 0) {
    throw std::runtime_error("cannot write " + path_text(path));
  }
#endif
}

// The folder this program's file is in.
static fs::path executable_directory() {
#if defined(_WIN32)
  std::wstring name(32768, L'\0');
  DWORD length = GetModuleFileNameW(nullptr, name.data(), static_cast<DWORD>(name.size()));
  name.resize(length);
  return fs::path(name).parent_path();
#else
  std::error_code error;
  fs::path self = fs::read_symlink("/proc/self/exe", error);
  return error ? fs::current_path() : self.parent_path();
#endif
}

static std::optional<std::string> environment(const char* name) {
#if defined(_WIN32)
  wchar_t wide_name[128];
  MultiByteToWideChar(CP_UTF8, 0, name, -1, wide_name, 128);
  std::wstring value(32768, L'\0');
  DWORD length = GetEnvironmentVariableW(wide_name, value.data(), static_cast<DWORD>(value.size()));
  if (length == 0) return std::nullopt;
  value.resize(length);
  return path_text(fs::path(value));
#else
  const char* value = std::getenv(name);
  if (value == nullptr || *value == '\0') return std::nullopt;
  return std::string(value);
#endif
}

// ---------------------------------------------------------------------------
// 2. Logging
// ---------------------------------------------------------------------------
//
// One line per message, to standard error and, when the configuration names
// one, to a file that is set aside as `<file>.1` when it passes ten megabytes.
// Under systemd the journal stamps and ranks the lines itself.

enum class Level { debug, info, warn, error };

class Log {
 public:
  static Log& get() {
    static Log log;
    return log;
  }

  void configure(Level level, const std::optional<fs::path>& file) {
    std::lock_guard<std::mutex> lock(mutex_);
    level_ = level;
    file_path_ = file;
    if (file_.is_open()) file_.close();
    if (file) {
      std::error_code ignored;
      fs::create_directories(file->parent_path(), ignored);
      file_.open(*file, std::ios::app | std::ios::binary);
      if (!file_) std::cerr << "cannot open the log file " << path_text(*file) << std::endl;
    }
  }

  bool enabled(Level level) const { return level >= level_; }

  void write(Level level, const std::string& message) {
    static const char* names[] = {"DEBUG", "INFO ", "WARN ", "ERROR"};
    static const char* journal[] = {"<7>", "<6>", "<4>", "<3>"};
    size_t index = static_cast<size_t>(level);
    std::string line = iso_time(unix_ms()) + " " + names[index] + " " + message + "\n";
    std::lock_guard<std::mutex> lock(mutex_);
    if (journal_) {
      std::cerr << journal[index] << message << std::endl;
    } else {
      std::cerr << line << std::flush;
    }
    if (file_.is_open()) {
      file_ << line << std::flush;
      if (file_.tellp() > 10 * 1024 * 1024) rotate();
    }
  }

 private:
  Log() {
#if !defined(_WIN32)
    // systemd names the journal's stream as "<device>:<inode>"; a program
    // started from a shell inherits the variable but not the stream.
    struct stat status {};
    const char* stream = std::getenv("JOURNAL_STREAM");
    if (stream != nullptr && fstat(STDERR_FILENO, &status) == 0) {
      journal_ = stream == std::to_string(status.st_dev) + ":" + std::to_string(status.st_ino);
    }
#endif
  }

  void rotate() {
    file_.close();
    fs::path older = *file_path_;
    older += ".1";
    std::error_code ignored;
    fs::rename(*file_path_, older, ignored);
    file_.open(*file_path_, std::ios::app | std::ios::binary);
  }

  std::mutex mutex_;
  std::atomic<Level> level_{Level::info};
  std::optional<fs::path> file_path_;
  std::ofstream file_;
  bool journal_ = false;
};

// A line in the making: LOG(info) << "text" << value; written when the
// statement ends, and never put together when its level is switched off.
class LogLine {
 public:
  explicit LogLine(Level level) : level_(level) {
    if (Log::get().enabled(level)) text_.emplace();
  }
  ~LogLine() {
    if (text_) Log::get().write(level_, text_->str());
  }
  template <class T>
  LogLine& operator<<(const T& value) {
    if (text_) *text_ << value;
    return *this;
  }

 private:
  Level level_;
  std::optional<std::ostringstream> text_;
};

#define LOG(level) LogLine(Level::level)

// ---------------------------------------------------------------------------
// 3. Stopping
// ---------------------------------------------------------------------------
//
// Ctrl+C, SIGTERM and the service manager all ask the one `g_stop`. Every
// wait in the program is on it or wakes when it is asked.

class Stop {
 public:
  void request() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      requested_ = true;
    }
    changed_.notify_all();
  }

  bool requested() const { return requested_; }

  // Waits; true when the program was asked to stop meanwhile.
  bool wait_for(double seconds) {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, std::chrono::duration<double>(seconds),
                             [this] { return requested_.load(); });
  }

  void wait() {
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait(lock, [this] { return requested_.load(); });
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::atomic<bool> requested_{false};
};

static Stop g_stop;

// ---------------------------------------------------------------------------
// 4. Configuration
// ---------------------------------------------------------------------------

class ConfigError : public std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct Url {
  std::string scheme;
  std::string host;
  int port = 0;
  std::string target = "/";  // the path and the query

  bool secure() const { return scheme == "https" || scheme == "wss"; }
  // An IPv6 address goes in brackets wherever a port may follow it.
  std::string bracketed_host() const {
    return host.find(':') == std::string::npos ? host : "[" + host + "]";
  }
  std::string origin() const {
    return scheme + "://" + bracketed_host() + ":" + std::to_string(port);
  }
  std::string text() const { return origin() + target; }
};

static Url parse_url(const std::string& text, const std::string& what,
                     const std::set<std::string>& schemes) {
  auto fail = [&](const std::string& why) -> ConfigError {
    return ConfigError(what + " \"" + text + "\" " + why);
  };
  size_t separator = text.find("://");
  if (separator == std::string::npos) throw fail("must begin with a scheme, as in https://");
  Url url;
  url.scheme = lower(text.substr(0, separator));
  if (schemes.count(url.scheme) == 0) throw fail("has a scheme this setting does not take");
  size_t start = separator + 3;
  size_t end = text.find_first_of("/?#", start);
  std::string authority = text.substr(start, end == std::string::npos ? end : end - start);
  if (end != std::string::npos) {
    url.target = text.substr(end, text.find('#', end) - end);
    if (url.target.empty() || url.target[0] != '/') url.target = "/" + url.target;
  }
  if (authority.find('@') != std::string::npos) throw fail("must not carry a user name");
  std::string port;
  if (!authority.empty() && authority[0] == '[') {
    size_t close = authority.find(']');
    if (close == std::string::npos) throw fail("has an unclosed [");
    url.host = authority.substr(1, close - 1);
    if (close + 1 < authority.size()) {
      if (authority[close + 1] != ':') throw fail("has text after ]");
      port = authority.substr(close + 2);
    }
  } else {
    size_t colon = authority.rfind(':');
    url.host = authority.substr(0, colon);
    if (colon != std::string::npos) port = authority.substr(colon + 1);
  }
  if (url.host.empty()) throw fail("names no host");
  if (port.empty()) {
    url.port = url.secure() ? 443 : 80;
  } else {
    if (port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos) {
      throw fail("has a port that is not a number");
    }
    url.port = std::stoi(port);
    if (url.port < 1 || url.port > 65535) throw fail("has a port outside 1 to 65535");
  }
  return url;
}

struct TlsOptions {
  bool verify = true;
  std::string ca_file;  // OpenSSL builds alone; Windows asks its certificate store
};

struct ServerConfig {
  Url url;
  std::string login;
  std::string password;
  TlsOptions tls;
  double ping_interval_s = 20;
  double request_timeout_s = 120;
};

enum class Start { now, beginning };

struct EventConfig {
  bool enabled = false;
  Start start = Start::now;
  Url url;                      // where this type's events go
  double min_interval_s = 1.0;  // between two whole reads of a compared type
};

struct WebhookConfig {
  std::string key;  // the signing key's bytes; empty when events go unsigned
  Headers headers;
  double timeout_s = 30;
  double retry_min_s = 1;
  double retry_max_s = 300;
  std::optional<double> give_up_after_s;
  TlsOptions tls;
};

struct Config {
  ServerConfig server;
  WebhookConfig webhook;
  std::map<std::string, EventConfig> events;
  fs::path state_directory;
  Level log_level = Level::info;
  std::optional<fs::path> log_file;
};

// One table of the file. Every key read is ticked off, so `done` can refuse
// the keys nobody read: a misspelt setting is an error, never a silent default.
class Section {
 public:
  Section(const toml::table* table, std::string name) : table_(table), name_(std::move(name)) {}

  bool present() const { return table_ != nullptr; }

  std::optional<std::string> text(const char* key) {
    const toml::node* node = find(key);
    if (node == nullptr) return std::nullopt;
    if (!node->is_string()) throw wrong(key, "must be a string in quotes");
    return node->as_string()->get();
  }

  // A login is a number, which people write with quotes or without.
  std::optional<std::string> text_or_integer(const char* key) {
    const toml::node* node = find(key);
    if (node != nullptr && node->is_integer()) return std::to_string(node->as_integer()->get());
    return text(key);
  }

  std::optional<bool> flag(const char* key) {
    const toml::node* node = find(key);
    if (node == nullptr) return std::nullopt;
    if (!node->is_boolean()) throw wrong(key, "must be true or false");
    return node->as_boolean()->get();
  }

  std::optional<double> seconds(const char* key, double least) {
    const toml::node* node = find(key);
    if (node == nullptr) return std::nullopt;
    double value = 0;
    if (node->is_integer()) {
      value = static_cast<double>(node->as_integer()->get());
    } else if (node->is_floating_point()) {
      value = node->as_floating_point()->get();
    } else {
      throw wrong(key, "must be a number of seconds");
    }
    if (!(value >= least) || value > 86400.0 * 365) {
      std::ostringstream why;
      why << "must be at least " << least << " seconds";
      throw wrong(key, why.str());
    }
    return value;
  }

  Section section(const char* key) {
    const toml::node* node = find(key);
    if (node == nullptr) return Section(nullptr, path(key));
    if (!node->is_table()) throw wrong(key, "must be a table");
    return Section(node->as_table(), path(key));
  }

  std::vector<std::string> keys() const {
    std::vector<std::string> names;
    if (table_ != nullptr) {
      for (auto&& [key, value] : *table_) {
        (void)value;
        names.emplace_back(key.str());
      }
    }
    return names;
  }

  ConfigError wrong(const std::string& key, const std::string& why) const {
    return ConfigError(path(key) + " " + why);
  }

  ConfigError missing(const std::string& key) const {
    return ConfigError(path(key) + " is required");
  }

  void done() const {
    for (const std::string& key : keys()) {
      if (read_.count(key) == 0) throw ConfigError(path(key) + " is not a setting");
    }
  }

 private:
  const toml::node* find(const char* key) {
    read_.insert(key);
    return table_ == nullptr ? nullptr : table_->get(key);
  }

  std::string path(const std::string& key) const { return name_.empty() ? key : name_ + "." + key; }

  const toml::table* table_;
  std::string name_;
  std::set<std::string> read_;
};

static TlsOptions read_tls(Section& section, const fs::path& base) {
  TlsOptions tls;
  tls.verify = section.flag("tls-verify").value_or(true);
  if (auto file = section.text("ca-file")) {
#if defined(_WIN32)
    (void)base;
    throw section.wrong("ca-file",
                        "is not read on Windows, which trusts the certificates of its own "
                        "certificate store: import the authority there");
#else
    tls.ca_file = path_text(base / path_from_utf8(*file));
    if (!fs::exists(tls.ca_file)) throw section.wrong("ca-file", "names a file that does not exist");
#endif
  }
  return tls;
}

// The signing secret as Standard Webhooks write one: "whsec_" and the key in
// Base64, twenty-four bytes at least.
static std::string parse_secret(const std::string& secret) {
  const std::string prefix = "whsec_";
  std::optional<std::string> key;
  if (starts_with(secret, prefix)) key = base64_decode(secret.substr(prefix.size()));
  if (!key || key->size() < 24) {
    throw ConfigError("webhook.secret must be \"whsec_\" followed by at least 24 bytes in "
                      "Base64; `" ADAPTER_NAME " --generate-secret` prints a fresh one");
  }
  return *key;
}

// The names of the event types this version forwards, in section 8.
static std::vector<std::string> event_type_names();

static Config load_config(const fs::path& path) {
  std::optional<std::string> text = read_file(path);
  if (!text) throw ConfigError("cannot read the configuration file " + path_text(path));
  toml::table root;
  try {
    root = toml::parse(*text, path_text(path));
  } catch (const toml::parse_error& error) {
    std::ostringstream why;
    why << path_text(path) << ", line " << error.source().begin.line << ": " << error.description();
    throw ConfigError(why.str());
  }
  // A relative path in the file is relative to the file.
  fs::path base = fs::absolute(path).parent_path();
  Config config;
  Section top(&root, "");

  Section server = top.section("server");
  std::optional<std::string> server_url = server.text("url");
  if (!server_url) throw server.missing("url");
  config.server.url = parse_url(*server_url, "server.url", {"ws", "wss", "http", "https"});
  // The manager endpoint in full; an address with no path means the same.
  if (config.server.url.scheme == "http") config.server.url.scheme = "ws";
  if (config.server.url.scheme == "https") config.server.url.scheme = "wss";
  if (config.server.url.target == "/") config.server.url.target = "/api/manager";
  std::optional<std::string> login = server.text_or_integer("login");
  if (!login) throw server.missing("login");
  config.server.login = *login;
  config.server.password = server.text("password").value_or("");
  if (auto password = environment("PPD_WEBHOOK_ADAPTER_SERVER_PASSWORD")) {
    config.server.password = *password;
  }
  if (config.server.password.empty()) {
    throw ConfigError("server.password is required, in the file or in the environment variable "
                      "PPD_WEBHOOK_ADAPTER_SERVER_PASSWORD");
  }
  config.server.tls = read_tls(server, base);
  config.server.ping_interval_s = server.seconds("ping-interval-seconds", 1).value_or(20);
  config.server.request_timeout_s = server.seconds("request-timeout-seconds", 1).value_or(120);
  server.done();

  Section webhook = top.section("webhook");
  std::optional<std::string> webhook_url = webhook.text("url");
  std::optional<std::string> secret = webhook.text("secret");
  if (auto from_environment = environment("PPD_WEBHOOK_ADAPTER_WEBHOOK_SECRET")) {
    secret = from_environment;
  }
  if (secret && !secret->empty()) config.webhook.key = parse_secret(*secret);
  config.webhook.timeout_s = webhook.seconds("timeout-seconds", 1).value_or(30);
  config.webhook.retry_min_s = webhook.seconds("retry-min-seconds", 0.1).value_or(1);
  config.webhook.retry_max_s =
      webhook.seconds("retry-max-seconds", config.webhook.retry_min_s).value_or(
          std::max(300.0, config.webhook.retry_min_s));
  config.webhook.give_up_after_s = webhook.seconds("give-up-after-seconds", 1);
  config.webhook.tls = read_tls(webhook, base);
  Section headers = webhook.section("headers");
  for (const std::string& name : headers.keys()) {
    std::string value = headers.text(name.c_str()).value_or("");
    if (name.find_first_of(": \r\n") != std::string::npos ||
        value.find_first_of("\r\n") != std::string::npos) {
      throw headers.wrong(name, "is not a header a request can carry");
    }
    if (starts_with(lower(name), "webhook-") || lower(name) == "content-type") {
      throw headers.wrong(name, "is a header the adapter sets itself");
    }
    config.webhook.headers.emplace_back(name, value);
  }
  webhook.done();

  Section events = top.section("events");
  std::vector<std::string> known = event_type_names();
  for (const std::string& name : events.keys()) {
    if (std::find(known.begin(), known.end(), name) == known.end()) {
      std::string list;
      for (const std::string& type : known) list += (list.empty() ? "" : ", ") + type;
      throw ConfigError("events." + name + " is not an event type; this version forwards " + list);
    }
    Section section = events.section(name.c_str());
    EventConfig event;
    event.enabled = section.flag("enabled").value_or(true);
    std::string start = section.text("start").value_or("now");
    if (start != "now" && start != "beginning") {
      throw section.wrong("start", "must be \"now\" or \"beginning\"");
    }
    event.start = start == "now" ? Start::now : Start::beginning;
    event.min_interval_s = section.seconds("min-interval-seconds", 0).value_or(1.0);
    std::optional<std::string> url = section.text("url");
    if (!url) url = webhook_url;
    if (!url) {
      throw ConfigError("webhook.url is required, or a url of its own for events." + name);
    }
    event.url = parse_url(*url, url == webhook_url ? "webhook.url" : "events." + name + ".url",
                          {"http", "https"});
    section.done();
    if (event.enabled) config.events[name] = event;
  }
  if (config.events.empty()) {
    throw ConfigError("no event type is enabled: add a table such as [events.trades]");
  }

  // Where the state lives: the setting, or what systemd's StateDirectory=
  // made for the service, or a folder beside the configuration file.
  Section state = top.section("state");
  if (auto directory = state.text("directory")) {
    config.state_directory = base / path_from_utf8(*directory);
  } else if (auto from_systemd = environment("STATE_DIRECTORY")) {
    config.state_directory = path_from_utf8(*from_systemd);
  } else {
    config.state_directory = base / "state";
  }
  state.done();

  Section log = top.section("log");
  std::string level = log.text("level").value_or("info");
  const std::map<std::string, Level> levels = {
      {"debug", Level::debug}, {"info", Level::info}, {"warn", Level::warn}, {"error", Level::error}};
  if (levels.count(level) == 0) throw log.wrong("level", "must be debug, info, warn or error");
  config.log_level = levels.at(level);
  if (auto file = log.text("file")) config.log_file = base / path_from_utf8(*file);
  log.done();

  top.done();
  return config;
}

// ---------------------------------------------------------------------------
// 5. Transport
// ---------------------------------------------------------------------------
//
// Two things reach the network: a WebSocket to the trading server and an HTTP
// POST to the webhook endpoint. On Windows both are WinHTTP's, so TLS, the
// trusted certificates and the proxy are the operating system's and nothing
// is installed to build or run; everywhere else both are cpp-httplib's, over
// the system's OpenSSL.
//
//   WebSocket   connect() once; then read() on one thread, send() and abort()
//               on any.
//   HttpSender  post() on one thread; keeps its connection between posts.

struct HttpResult {
  int status = 0;                       // the HTTP status, when an answer came
  std::string error;                    // why none came
  std::optional<double> retry_after_s;  // the answer's Retry-After, in seconds
};

static const size_t largest_message = size_t{1} << 30;

static std::optional<double> parse_retry_after(const std::string& value) {
  if (value.empty() || value.size() > 9 || value.find_first_not_of("0123456789") != std::string::npos) {
    return std::nullopt;  // an HTTP date, or nothing: the back-off decides
  }
  return static_cast<double>(std::stol(value));
}

#if defined(_WIN32)

static std::wstring widen(const std::string& text) {
  int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  std::wstring wide(static_cast<size_t>(length), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
  return wide;
}

static std::string winhttp_error(const char* step) {
  DWORD code = GetLastError();
  std::string text;
  wchar_t* message = nullptr;
  DWORD length = FormatMessageW(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_FROM_SYSTEM |
          FORMAT_MESSAGE_IGNORE_INSERTS,
      GetModuleHandleW(L"winhttp.dll"), code, 0, reinterpret_cast<LPWSTR>(&message), 0, nullptr);
  if (length > 0 && message != nullptr) {
    text = path_text(fs::path(std::wstring(message, length)));
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ' ||
                             text.back() == '.')) {
      text.pop_back();
    }
  }
  if (message != nullptr) LocalFree(message);
  if (text.empty()) text = "error";
  return std::string(step) + ": " + text + " (" + std::to_string(code) + ")";
}

static void apply_tls(HINTERNET request, const Url& url, const TlsOptions& tls) {
  if (url.secure() && !tls.verify) {
    DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                  SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
    WinHttpSetOption(request, WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof flags);
  }
}

static DWORD winhttp_status(HINTERNET request) {
  DWORD status = 0;
  DWORD size = sizeof status;
  WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                      WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
  return status;
}

class WebSocket {
 public:
  WebSocket(const Url& url, const TlsOptions& tls) : url_(url), tls_(tls) {}

  ~WebSocket() {
    abort();
    if (connection_ != nullptr) WinHttpCloseHandle(connection_);
    if (session_ != nullptr) WinHttpCloseHandle(session_);
  }

  WebSocket(const WebSocket&) = delete;
  WebSocket& operator=(const WebSocket&) = delete;

  // Empty when the socket is open; otherwise why it is not.
  std::string connect() {
    session_ = WinHttpOpen(L"" ADAPTER_NAME "/" ADAPTER_VERSION, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                           WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (session_ == nullptr) return winhttp_error("WinHttpOpen");
    WinHttpSetTimeouts(session_, 15000, 15000, 30000, 30000);
    connection_ = WinHttpConnect(session_, widen(url_.bracketed_host()).c_str(),
                                 static_cast<INTERNET_PORT>(url_.port), 0);
    if (connection_ == nullptr) return winhttp_error("WinHttpConnect");
    HINTERNET request =
        WinHttpOpenRequest(connection_, L"GET", widen(url_.target).c_str(), nullptr, WINHTTP_NO_REFERER,
                           WINHTTP_DEFAULT_ACCEPT_TYPES, url_.secure() ? WINHTTP_FLAG_SECURE : 0);
    if (request == nullptr) return winhttp_error("WinHttpOpenRequest");
    apply_tls(request, url_, tls_);
    std::string error;
    if (!WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0)) {
      error = winhttp_error("WebSocket upgrade");
    } else if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA,
                                   0, 0, 0)) {
      error = winhttp_error("connecting");
    } else if (!WinHttpReceiveResponse(request, nullptr)) {
      error = winhttp_error("WebSocket handshake");
    } else if (DWORD status = winhttp_status(request); status != 101) {
      error = "the server answered HTTP " + std::to_string(status) + " to the WebSocket handshake";
    } else {
      socket_ = WinHttpWebSocketCompleteUpgrade(request, 0);
      if (socket_ == nullptr) error = winhttp_error("WebSocket upgrade");
    }
    WinHttpCloseHandle(request);
    if (!error.empty()) return error;
    // The server is pinged every few seconds, so a healthy socket is never
    // this quiet: one that is has lost its peer.
    DWORD quiet = 120000;
    WinHttpSetOption(socket_, WINHTTP_OPTION_RECEIVE_TIMEOUT, &quiet, sizeof quiet);
    open_ = true;
    return "";
  }

  bool send(const std::string& text) {
    std::lock_guard<std::mutex> lock(send_mutex_);
    if (!open_ || aborted_) return false;
    return WinHttpWebSocketSend(socket_, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                const_cast<char*>(text.data()),
                                static_cast<DWORD>(text.size())) == NO_ERROR;
  }

  // The next whole message; false once the socket is closed, lost or aborted.
  bool read(std::string& message) {
    message.clear();
    std::vector<char> buffer(64 * 1024);
    while (open_ && !aborted_) {
      DWORD length = 0;
      WINHTTP_WEB_SOCKET_BUFFER_TYPE type = WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE;
      DWORD error = WinHttpWebSocketReceive(socket_, buffer.data(),
                                            static_cast<DWORD>(buffer.size()), &length, &type);
      if (error != NO_ERROR || type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) return false;
      message.append(buffer.data(), length);
      if (message.size() > largest_message) return false;
      if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
          type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
        return true;
      }
    }
    return false;
  }

  // Ends the socket from any thread: a read waiting on it returns false.
  // The server is told first, so that it closes its end and the read ends
  // even where closing the handle does not cancel it; closing the handle is
  // how WinHTTP cancels a call in progress, whatever the peer does.
  void abort() {
    if (aborted_.exchange(true)) return;
    if (socket_ == nullptr) return;
    if (std::unique_lock<std::mutex> lock(send_mutex_, std::try_to_lock); lock.owns_lock()) {
      WinHttpWebSocketShutdown(socket_, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
    }
    WinHttpCloseHandle(socket_);
  }

 private:
  Url url_;
  TlsOptions tls_;
  HINTERNET session_ = nullptr;
  HINTERNET connection_ = nullptr;
  HINTERNET socket_ = nullptr;
  std::atomic<bool> open_{false};
  std::atomic<bool> aborted_{false};
  std::mutex send_mutex_;
};

class HttpSender {
 public:
  HttpSender(const Url& url, const TlsOptions& tls, double timeout_s)
      : url_(url), tls_(tls), timeout_ms_(static_cast<int>(timeout_s * 1000)) {}

  ~HttpSender() { close(); }

  HttpSender(const HttpSender&) = delete;
  HttpSender& operator=(const HttpSender&) = delete;

  HttpResult post(const Headers& headers, const std::string& body) {
    HttpResult result;
    if (session_ == nullptr) {
      session_ = WinHttpOpen(L"" ADAPTER_NAME "/" ADAPTER_VERSION, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                             WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
      if (session_ == nullptr) {
        result.error = winhttp_error("WinHttpOpen");
        return result;
      }
      WinHttpSetTimeouts(session_, timeout_ms_, timeout_ms_, timeout_ms_, timeout_ms_);
      connection_ = WinHttpConnect(session_, widen(url_.bracketed_host()).c_str(),
                                   static_cast<INTERNET_PORT>(url_.port), 0);
      if (connection_ == nullptr) {
        result.error = winhttp_error("WinHttpConnect");
        close();
        return result;
      }
    }
    HINTERNET request =
        WinHttpOpenRequest(connection_, L"POST", widen(url_.target).c_str(), nullptr, WINHTTP_NO_REFERER,
                           WINHTTP_DEFAULT_ACCEPT_TYPES, url_.secure() ? WINHTTP_FLAG_SECURE : 0);
    if (request == nullptr) {
      result.error = winhttp_error("WinHttpOpenRequest");
      close();
      return result;
    }
    // A redirect is a failure like any other answer that is not 2xx.
    DWORD disabled = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof disabled);
    apply_tls(request, url_, tls_);
    std::wstring lines;
    for (const auto& header : headers) lines += widen(header.first + ": " + header.second + "\r\n");
    if (!WinHttpSendRequest(request, lines.c_str(), static_cast<DWORD>(lines.size()),
                            const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
                            static_cast<DWORD>(body.size()), 0) ||
        !WinHttpReceiveResponse(request, nullptr)) {
      result.error = winhttp_error("sending");
      WinHttpCloseHandle(request);
      close();  // the next post connects again
      return result;
    }
    result.status = static_cast<int>(winhttp_status(request));
    wchar_t retry_after[64];
    DWORD size = sizeof retry_after;
    if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CUSTOM, L"Retry-After", retry_after, &size,
                            WINHTTP_NO_HEADER_INDEX)) {
      result.retry_after_s = parse_retry_after(path_text(fs::path(std::wstring(retry_after))));
    }
    // The answer's body is read to its end so the connection can be kept.
    char discarded[4096];
    DWORD count = 0;
    size_t total = 0;
    while (WinHttpReadData(request, discarded, sizeof discarded, &count) && count > 0) {
      total += count;
      if (total > 1024 * 1024) {
        close_after_ = true;
        break;
      }
    }
    WinHttpCloseHandle(request);
    if (close_after_) close();
    return result;
  }

 private:
  void close() {
    if (connection_ != nullptr) WinHttpCloseHandle(connection_);
    if (session_ != nullptr) WinHttpCloseHandle(session_);
    connection_ = nullptr;
    session_ = nullptr;
    close_after_ = false;
  }

  Url url_;
  TlsOptions tls_;
  int timeout_ms_;
  HINTERNET session_ = nullptr;
  HINTERNET connection_ = nullptr;
  bool close_after_ = false;
};

#else  // cpp-httplib over OpenSSL

class WebSocket {
 public:
  WebSocket(const Url& url, const TlsOptions& tls) : client_(url.text()) {
    client_.set_connection_timeout(std::chrono::seconds(15));
    client_.set_read_timeout(std::chrono::seconds(30));  // bounds the handshakes
    client_.set_write_timeout(std::chrono::seconds(30));
    client_.set_websocket_max_message_length(largest_message);
    if (url.secure()) {
      client_.enable_server_certificate_verification(tls.verify);
      if (!tls.ca_file.empty()) client_.set_ca_cert_path(tls.ca_file);
    }
  }

  WebSocket(const WebSocket&) = delete;
  WebSocket& operator=(const WebSocket&) = delete;

  // Empty when the socket is open; otherwise why it is not.
  std::string connect() {
    if (!client_.is_valid()) return "the address is not one a WebSocket can open";
    httplib::ws::Result result = client_.connect();
    if (!result) {
      std::string error = httplib::to_string(result.error());
      if (result.status() != -1) {
        error = "the server answered HTTP " + std::to_string(result.status()) +
                " to the WebSocket handshake";
      }
      return error;
    }
    // A short timeout from here on, so a read notices an abort promptly.
    client_.set_read_timeout(std::chrono::milliseconds(250));
    open_ = true;
    return "";
  }

  bool send(const std::string& text) { return open_ && !aborted_ && client_.send(text); }

  // The next whole message; false once the socket is closed, lost or aborted.
  bool read(std::string& message) {
    while (open_ && !aborted_) {
      httplib::ws::ReadResult result = client_.read(message);
      if (result == httplib::ws::Timeout) continue;
      if (result == httplib::ws::Fail) return false;
      return true;
    }
    if (open_.exchange(false)) client_.close();
    return false;
  }

  // Ends the socket from any thread: a read waiting on it returns false.
  void abort() { aborted_ = true; }

 private:
  httplib::ws::WebSocketClient client_;
  std::atomic<bool> open_{false};
  std::atomic<bool> aborted_{false};
};

class HttpSender {
 public:
  HttpSender(const Url& url, const TlsOptions& tls, double timeout_s)
      : client_(url.origin()), target_(url.target) {
    auto timeout = std::chrono::milliseconds(static_cast<int64_t>(timeout_s * 1000));
    client_.set_connection_timeout(timeout);
    client_.set_read_timeout(timeout);
    client_.set_write_timeout(timeout);
    client_.set_max_timeout(timeout);  // the whole request, however slowly it trickles
    client_.set_keep_alive(true);
    client_.set_tcp_nodelay(true);  // a request is two small writes: do not hold the second back
    client_.set_follow_location(false);  // a redirect is a failure like any other non-2xx
    if (url.secure()) {
      client_.enable_server_certificate_verification(tls.verify);
      if (!tls.ca_file.empty()) client_.set_ca_cert_path(tls.ca_file);
    }
  }

  HttpResult post(const Headers& headers, const std::string& body) {
    HttpResult result;
    httplib::Headers sent;
    std::string content_type = "application/json";
    for (const auto& header : headers) {
      if (lower(header.first) == "content-type") {
        content_type = header.second;
      } else {
        sent.emplace(header.first, header.second);
      }
    }
    httplib::Result answer = client_.Post(target_, sent, body, content_type);
    if (!answer) {
      result.error = httplib::to_string(answer.error());
      return result;
    }
    result.status = answer->status;
    result.retry_after_s = parse_retry_after(answer->get_header_value("Retry-After"));
    return result;
  }

 private:
  httplib::Client client_;
  std::string target_;
};

#endif

// ---------------------------------------------------------------------------
// 6. Signing
// ---------------------------------------------------------------------------
//
// Standard Webhooks (https://www.standardwebhooks.com): the signature is
// HMAC-SHA256, keyed with the secret, over "<id>.<timestamp>.<body>", in
// Base64 after "v1,".

static std::string hmac_sha256(const std::string& key, const std::string& message) {
  std::string digest(32, '\0');
#if defined(_WIN32)
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  BCRYPT_HASH_HANDLE hash = nullptr;
  bool ok = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr,
                                        BCRYPT_ALG_HANDLE_HMAC_FLAG) >= 0 &&
            BCryptCreateHash(algorithm, &hash, nullptr, 0,
                             reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())),
                             static_cast<ULONG>(key.size()), 0) >= 0 &&
            BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(message.data())),
                           static_cast<ULONG>(message.size()), 0) >= 0 &&
            BCryptFinishHash(hash, reinterpret_cast<PUCHAR>(digest.data()), 32, 0) >= 0;
  if (hash != nullptr) BCryptDestroyHash(hash);
  if (algorithm != nullptr) BCryptCloseAlgorithmProvider(algorithm, 0);
  if (!ok) throw std::runtime_error("HMAC-SHA256 failed");
#else
  unsigned int length = 0;
  if (HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
           reinterpret_cast<const unsigned char*>(message.data()), message.size(),
           reinterpret_cast<unsigned char*>(digest.data()), &length) == nullptr ||
      length != 32) {
    throw std::runtime_error("HMAC-SHA256 failed");
  }
#endif
  return digest;
}

static std::string webhook_signature(const std::string& key, const std::string& id,
                                     const std::string& timestamp, const std::string& body) {
  return "v1," + base64_encode(hmac_sha256(key, id + "." + timestamp + "." + body));
}

// ---------------------------------------------------------------------------
// 7. The server connection
// ---------------------------------------------------------------------------
//
// One WebSocket to the manager endpoint, kept open, logged in and subscribed
// for as long as the program runs:
//
//   - the reader thread connects, reads every message, and connects again
//     with a growing pause when the socket is lost;
//   - the session thread logs in on each new socket — resuming the session it
//     had, with the password only when that session is gone — subscribes to
//     the topics of the enabled event types, then pings.
//
// Any thread calls a method with `call`. A refusal comes back as `RpcError`;
// a lost or silent connection as `Disconnected`, after which `wait_ready`
// waits for the next session.

struct RpcError : std::runtime_error {
  RpcError(int code_, std::string domain_code_, const std::string& message)
      : std::runtime_error(message), code(code_), domain_code(std::move(domain_code_)) {}
  int code;                 // the class of the refusal: -32001 permission-denied, ...
  std::string domain_code;  // error.data.code, when the refusal names one
  json details;             // error.data.details
};

struct Disconnected : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// The error classes of the protocol this program tells apart.
static const int rpc_unauthenticated = -32000;
static const int rpc_permission_denied = -32001;
static const int rpc_throttled = -32005;
static const int rpc_invalid_credentials = -32007;
static const int rpc_method_not_found = -32601;

class Server {
 public:
  Server(const ServerConfig& config, std::vector<std::string> topics)
      : config_(config), topics_(std::move(topics)) {}

  // A subscribed topic changed on the server.
  std::function<void(const std::string& topic)> on_topic;
  // A session was established: whatever changed while there was none was
  // announced to nobody, so every topic may have changed.
  std::function<void()> on_ready;

  void start() {
    reader_ = std::thread([this] { read_loop(); });
    session_ = std::thread([this] { session_loop(); });
  }

  // After g_stop was asked: ends the socket and wakes whoever waits here.
  void stop() {
    std::shared_ptr<WebSocket> socket;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      socket = socket_;
    }
    if (socket) socket->abort();
    changed_.notify_all();  // after the lock above, so no waiter misses it
  }

  void join() {
    if (reader_.joinable()) reader_.join();
    if (session_.joinable()) session_.join();
  }

  // Waits for a logged-in, subscribed session; false when the program stops.
  bool wait_ready() {
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait(lock, [this] { return ready_ || g_stop.requested(); });
    return !g_stop.requested();
  }

  bool wait_ready_for(double seconds) {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, std::chrono::duration<double>(seconds),
                             [this] { return ready_ || g_stop.requested(); }) &&
           ready_;
  }

  // The highest value of the server's change counter the current session has
  // been told: by its login, its pings, its deltas and its answers.
  int64_t revision() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ready_) throw Disconnected("no session");
    return revision_;
  }

  // Which connection the session is on, counted from one.
  uint64_t session() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ready_) throw Disconnected("no session");
    return generation_;
  }

  // The principal the session answered: the login and the manager's rights.
  json principal() {
    std::lock_guard<std::mutex> lock(mutex_);
    return principal_;
  }

  // Calls a method within the session.
  json call(const std::string& method, json params = json::object()) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!ready_) throw Disconnected("no session");
    }
    try {
      return request(method, std::move(params), config_.request_timeout_s);
    } catch (const RpcError& error) {
      if (error.code != rpc_unauthenticated) throw;
      // The session ended under this call: the socket is dropped, and the
      // next one logs in again.
      drop("the session has ended");
      throw Disconnected("the session has ended");
    }
  }

 private:
  json request(const std::string& method, json params, double timeout_s) {
    std::shared_ptr<WebSocket> socket;
    std::future<json> answer;
    int64_t id = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!socket_) throw Disconnected("not connected");
      socket = socket_;
      id = next_id_++;
      answer = pending_[id].get_future();
    }
    json message = {{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}};
    bool sent = socket->send(message.dump());
    if (!sent || answer.wait_for(std::chrono::duration<double>(timeout_s)) != std::future_status::ready) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_.erase(id);
      }
      std::string why = sent ? "no answer to " + method + " in " + seconds_text(timeout_s)
                             : "the connection is lost";
      drop(why);
      throw Disconnected(why);
    }
    json reply = answer.get();  // throws Disconnected when the socket was lost meanwhile
    if (reply.contains("error")) {
      const json& error = reply["error"];
      RpcError refusal(error.value("code", 0),
                       error.contains("data") ? error["data"].value("code", "") : "",
                       error.value("message", "refused"));
      if (error.contains("data")) refusal.details = error["data"].value("details", json::object());
      throw refusal;
    }
    return reply.value("result", json());
  }

  void saw_revision(const json& carrier) {
    if (!carrier.is_object() || !carrier.contains("revision") || !carrier["revision"].is_number_integer()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    revision_ = std::max(revision_, carrier["revision"].get<int64_t>());
  }

  // Gives up the current socket; the reader connects again.
  void drop(const std::string& why) {
    std::shared_ptr<WebSocket> socket;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      socket = socket_;
      ready_ = false;
    }
    if (socket) {
      LOG(warn) << "server: dropping the connection: " << why;
      socket->abort();
    }
  }

  void read_loop() {
    double pause = 1;
    int failures = 0;
    while (!g_stop.requested()) {
      auto socket = std::make_shared<WebSocket>(config_.url, config_.tls);
      std::string error = socket->connect();
      if (!error.empty()) {
        // Every failure while the pause grows, then one line in ten: a
        // server that is away for a day is not a day of lines.
        if (pause < 60 || failures % 10 == 0) {
          LOG(warn) << "server: cannot connect to " << config_.url.text() << ": " << error
                    << "; trying again in " << seconds_text(pause);
        }
        ++failures;
        if (g_stop.wait_for(pause)) break;
        pause = std::min(pause * 2, 60.0);
        continue;
      }
      LOG(info) << "server: connected to " << config_.url.text();
      failures = 0;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        socket_ = socket;
        ready_ = false;
        revision_ = 0;  // a new connection learns the counter anew
        ++generation_;
      }
      changed_.notify_all();

      std::string text;
      while (socket->read(text)) dispatch(text);

      bool had_session = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        had_session = ready_;
        socket_.reset();
        ready_ = false;
        for (auto& waiting : pending_) {
          waiting.second.set_exception(std::make_exception_ptr(Disconnected("the connection is lost")));
        }
        pending_.clear();
      }
      changed_.notify_all();
      if (g_stop.requested()) break;
      // A socket that carried a session was a good one: connect again at
      // once. One that never did backs off, so a refused login is not a storm.
      if (had_session) pause = 1;
      LOG(warn) << "server: the connection is lost; connecting again in " << seconds_text(pause);
      if (g_stop.wait_for(pause)) break;
      pause = std::min(pause * 2, 60.0);
    }
  }

  void dispatch(const std::string& text) {
    json message = json::parse(text, nullptr, false);
    if (!message.is_object()) {
      LOG(warn) << "server: a message that is not a JSON object was ignored";
      return;
    }
    if (message.contains("id") && (message.contains("result") || message.contains("error"))) {
      if (!message["id"].is_number_integer()) return;
      if (message.contains("result")) saw_revision(message["result"]);
      std::lock_guard<std::mutex> lock(mutex_);
      auto waiting = pending_.find(message["id"].get<int64_t>());
      if (waiting == pending_.end()) return;
      waiting->second.set_value(std::move(message));
      pending_.erase(waiting);
      return;
    }
    std::string method = message.value("method", "");
    const json params = message.value("params", json::object());
    saw_revision(params);
    if (method == "delta") {
      for (const json& topic : params.value("topics", json::array())) {
        if (topic.is_string() && on_topic) on_topic(topic.get<std::string>());
      }
    } else if (method == "session-ended") {
      LOG(warn) << "server: the session has ended (" << params.value("reason", "no reason given") << ")";
      std::lock_guard<std::mutex> lock(mutex_);
      token_.clear();
    }
  }

  void session_loop() {
    uint64_t generation = 0;
    for (;;) {
      {
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait(lock, [&] { return g_stop.requested() || (socket_ && generation_ != generation); });
        if (g_stop.requested()) return;
        generation = generation_;
      }
      if (establish(generation)) keep_alive(generation);
    }
  }

  bool current(uint64_t generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    return socket_ && generation_ == generation && !g_stop.requested();
  }

  // Waits, but no longer than the socket lasts; true when it still does.
  bool wait_on_socket(uint64_t generation, double seconds) {
    std::unique_lock<std::mutex> lock(mutex_);
    auto over = [&] { return g_stop.requested() || !socket_ || generation_ != generation; };
    return !changed_.wait_for(lock, std::chrono::duration<double>(seconds), over);
  }

  // Logs in on a new socket and subscribes. False when the socket went away
  // first; a refusal is waited out and tried again on the same socket.
  bool establish(uint64_t generation) {
    while (current(generation)) {
      double wait = 15;
      try {
        json session;
        std::string token;
        {
          std::lock_guard<std::mutex> lock(mutex_);
          token = token_;
        }
        if (!token.empty()) {
          try {
            session = request("resume", {{"token", token}}, config_.request_timeout_s);
          } catch (const RpcError& error) {
            if (error.code != rpc_unauthenticated) throw;
            LOG(info) << "server: the session is gone; logging in again";
          }
        }
        bool resumed = !session.is_null();
        if (!resumed) {
          session = request("login", {{"login", config_.login}, {"password", config_.password}},
                            config_.request_timeout_s);
        }
        request("subscribe", {{"topics", topics_}}, config_.request_timeout_s);
        json principal = session.value("principal", json::object());
        {
          std::lock_guard<std::mutex> lock(mutex_);
          if (!socket_ || generation_ != generation) return false;
          token_ = session.value("token", token);
          principal_ = principal;
          ready_ = true;
        }
        LOG(info) << "server: " << (resumed ? "session resumed" : "logged in") << " as manager "
                  << principal.value("login", config_.login) << ", accounts pattern \""
                  << principal.value("manager", json::object()).value("accounts-pattern", "") << "\"";
        if (on_ready) on_ready();
        changed_.notify_all();
        return true;
      } catch (const Disconnected&) {
        return false;
      } catch (const RpcError& error) {
        if (error.code == rpc_throttled) {
          wait = error.details.value("retry-after-ms", 60000.0) / 1000.0 + 1;
        } else if (error.code == rpc_invalid_credentials) {
          wait = 60;  // well inside the five failures a minute the server allows a login
        }
        LOG(error) << "server: the login was refused: " << error.what()
                   << (error.domain_code.empty() ? "" : " (" + error.domain_code + ")")
                   << "; trying again in " << seconds_text(wait);
      }
      if (!wait_on_socket(generation, wait)) return false;
    }
    return false;
  }

  // Pings while the socket lasts: a ping keeps the connection open through
  // proxies and finds a dead one, and a `bootstrap` now and then keeps the
  // session, which a ping does not.
  void keep_alive(uint64_t generation) {
    auto next_bootstrap = Clock::now() + std::chrono::minutes(15);
    while (wait_on_socket(generation, config_.ping_interval_s)) {
      try {
        request("ping", json::object(), std::max(30.0, config_.ping_interval_s));
        if (Clock::now() >= next_bootstrap) {
          call("bootstrap");
          next_bootstrap = Clock::now() + std::chrono::minutes(15);
        }
      } catch (const Disconnected&) {
        return;
      } catch (const RpcError& error) {
        LOG(warn) << "server: keeping the session alive was refused: " << error.what();
      }
    }
  }

  ServerConfig config_;
  std::vector<std::string> topics_;
  std::thread reader_;
  std::thread session_;

  std::mutex mutex_;
  std::condition_variable changed_;
  std::shared_ptr<WebSocket> socket_;  // while connected
  uint64_t generation_ = 0;            // counts the sockets
  bool ready_ = false;                 // logged in and subscribed on the current socket
  std::map<int64_t, std::promise<json>> pending_;
  int64_t next_id_ = 1;
  std::string token_;
  int64_t revision_ = 0;
  json principal_;
};

// ---------------------------------------------------------------------------
// 8. Event sources
// ---------------------------------------------------------------------------
//
// A source knows how one event type learns what changed on the server. It is
// asked `read` with the position its last answer returned — null the first
// time — and answers the events since, with the position to ask from next.
// The stream stores both together before it delivers anything, so an event
// is made once however often the program restarts.
//
// The manager API offers two ways to follow a collection, and `Records`
// knows both:
//
//   the change feed  `orders-changed`, `clients-changed`, `accounts-changed`,
//                    asked from a revision: the server itself answers what
//                    was written since. The position is that revision.
//   the whole read   the collection read whole and compared with the
//                    fingerprints of the records read before. The position
//                    is those fingerprints. It is how a server that has no
//                    feed of a collection yet is followed, and a collection
//                    a manager sees part of: a record that leaves a
//                    manager's scope was not written, so no feed names it,
//                    while a whole read simply no longer holds it.

struct Event {
  std::string id;
  std::string type;
  std::string body;  // the JSON text that is posted
};

static Event make_event(const std::string& type, json data) {
  Event event;
  event.id = new_event_id();
  event.type = type;
  json body = {{"id", event.id}, {"type", type}, {"timestamp", iso_time(unix_ms())}, {"data", std::move(data)}};
  event.body = body.dump(-1, ' ', false, json::error_handler_t::replace);
  return event;
}

struct Batch {
  std::vector<Event> events;
  json position;
  bool more = false;  // the server holds more: read again at once
};

class Source {
 public:
  virtual ~Source() = default;
  // The topic whose `delta` says this type may have changed.
  virtual std::string topic() const = 0;
  // The right a manager needs for it, empty when every manager may read it.
  virtual std::string right() const = 0;
  // Whether the last read cost a whole collection, and so is worth spacing out.
  virtual bool reads_whole_collection() const = 0;
  virtual Batch read(Server& server, const json& position, Start start) = 0;
};

class Records : public Source {
 public:
  struct Kind {
    std::string topic;    // the delta topic
    std::string right;    // the right the reads take
    std::string entity;   // the event types are <entity>.updated, .deleted, .reset
    std::string key;      // the integer field that identifies a record
    std::string changed;  // the method that answers what changed since a revision
    // The whole read, where the API has one: the method that answers the
    // collection as an array, and the record inside one element of it.
    std::string all;
    std::function<json(const json& element)> record;
    // Whether a manager's accounts pattern bounds the collection.
    bool scoped = false;
  };

  explicit Records(Kind kind) : kind_(std::move(kind)) {}

  std::string topic() const override { return kind_.topic; }
  std::string right() const override { return kind_.right; }
  bool reads_whole_collection() const override { return whole_; }

  Batch read(Server& server, const json& position, Start start) override {
    if (follows_feed(server)) {
      try {
        Batch batch = read_changes(server, position, start);
        whole_ = false;
        return batch;
      } catch (const RpcError& error) {
        if (error.code != rpc_method_not_found || kind_.all.empty()) throw;
        // A server of an earlier release. It is asked again once the
        // connection is a new one: an upgrade restarts the server.
        feedless_session_ = server.session();
        LOG(info) << kind_.topic << ": this server has no " << kind_.changed
                  << " yet, so the whole collection is read and compared";
      }
    }
    Batch batch = read_whole(server, position, start);
    whole_ = true;
    return batch;
  }

 private:
  bool follows_feed(Server& server) {
    if (kind_.changed.empty()) return false;
    if (kind_.all.empty()) return true;
    if (feedless_session_ == server.session()) return false;
    if (!kind_.scoped) return true;
    json manager = server.principal().value("manager", json::object());
    return manager.value("admin", false) || manager.value("accounts-pattern", "") == "*";
  }

  Batch read_changes(Server& server, const json& position, Start start) {
    json params = {{"max-count", 1000}};
    int64_t server_revision = server.revision();
    if (position.is_null()) {
      // From now on: the revision the session has been told is the moment
      // to start from. From the beginning: no revision, and the answer is
      // whole.
      if (start == Start::now) params["since-revision"] = server_revision;
    } else if (!position.contains("revision")) {
      // Followed by whole reads until now. The feed is asked where it
      // stands first and the collection compared once more after, so
      // nothing written in between is missed.
      params["since-revision"] = server_revision;
      json answer = server.call(kind_.changed, params);
      Batch batch = read_whole(server, position, start);
      batch.position = {{"revision", answer.at("revision")}};
      return batch;
    } else if (position["revision"].get<int64_t>() > server_revision) {
      // The server counts below what it answered before: it was restored
      // from a backup, and what was read after that backup may be gone. Only
      // reading everything again makes the receiver's copy right.
      LOG(warn) << kind_.topic << ": the server's revision went back from " << position["revision"] << " to "
                << server_revision << "; it was restored from a backup, so every record is read again";
    } else {
      params["since-revision"] = position["revision"];
    }
    json answer = server.call(kind_.changed, params);
    Batch batch;
    if (answer.value("whole", false)) {
      // The receiver drops what it holds, so what was deleted before says nothing.
      batch.events.push_back(make_event(kind_.entity + ".reset", json::object()));
    } else {
      for (const json& key : answer.value("removed", json::array())) {
        batch.events.push_back(make_event(kind_.entity + ".deleted", {{kind_.key, key}}));
      }
    }
    for (const json& record : answer.value("records", json::array())) {
      batch.events.push_back(make_event(kind_.entity + ".updated", record));
    }
    batch.position = {{"revision", answer.at("revision")}};
    batch.more = answer.contains("truncated");
    return batch;
  }

  Batch read_whole(Server& server, const json& position, Start start) {
    json answer = server.call(kind_.all);
    std::map<int64_t, json> records;
    for (const json& element : answer) {
      json record = kind_.record(element);
      if (record.is_object() && record.contains(kind_.key) && record[kind_.key].is_number_integer()) {
        int64_t key = record[kind_.key].get<int64_t>();
        records[key] = std::move(record);
      }
    }
    Batch batch;
    json fingerprints = json::object();
    bool first = position.is_null();
    // A position of the change feed holds no fingerprint to compare with:
    // the receiver starts over, as on a first read from the beginning.
    bool over = !first && !position.contains("records");
    const json known = first || over ? json::object() : position["records"];
    // A first read from the beginning sends everything, after telling the
    // receiver to forget what it held; a first read from now sends nothing.
    bool announce = !first || start == Start::beginning;
    if ((first && announce) || over) {
      batch.events.push_back(make_event(kind_.entity + ".reset", json::object()));
    }
    for (auto&& [key, print] : known.items()) {
      (void)print;
      int64_t number = std::stoll(key);
      if (records.count(number) == 0) {
        batch.events.push_back(make_event(kind_.entity + ".deleted", {{kind_.key, number}}));
      }
    }
    for (auto& [key, record] : records) {
      std::string name = std::to_string(key);
      std::string print = fingerprint(record.dump(-1, ' ', false, json::error_handler_t::replace));
      if (announce && known.value(name, "") != print) {
        batch.events.push_back(make_event(kind_.entity + ".updated", std::move(record)));
      }
      fingerprints[name] = std::move(print);
    }
    batch.position = {{"records", std::move(fingerprints)}};
    return batch;
  }

  Kind kind_;
  bool whole_ = false;             // how the last read was made
  uint64_t feedless_session_ = 0;  // the connection that refused `changed` as unknown
};

// Every event type this program forwards, by the name its configuration
// table carries. A new type is a new entry here: a collection the manager
// API has a `-changed` method for names it, one it only answers whole names
// that read, and one with both is followed by the feed wherever it can be.
static const std::map<std::string, std::function<std::unique_ptr<Source>()>>& event_types() {
  static const std::map<std::string, std::function<std::unique_ptr<Source>()>> types = {
      {"trades",
       [] {
         Records::Kind kind;
         kind.topic = "trades";
         kind.right = "see-trades";
         kind.entity = "trade";
         kind.key = "ticket";
         kind.changed = "orders-changed";
         kind.scoped = true;
         return std::unique_ptr<Source>(new Records(std::move(kind)));
       }},
      {"clients",
       [] {
         Records::Kind kind;
         kind.topic = "clients";
         kind.right = "user-details";
         kind.entity = "client";
         kind.key = "client";
         kind.changed = "clients-changed";
         kind.all = "clients-all";
         // The count of a person's accounts is no part of the person: it
         // moves when an account does, which the account's own event says.
         kind.record = [](const json& element) {
           json record = element;
           if (record.is_object()) record.erase("account-count");
           return record;
         };
         return std::unique_ptr<Source>(new Records(std::move(kind)));
       }},
      {"accounts",
       [] {
         Records::Kind kind;
         kind.topic = "accounts";
         kind.entity = "account";
         kind.key = "account";
         kind.changed = "accounts-changed";
         kind.all = "clients-all-users";
         // Each element joins an account to the person behind it; the
         // person travels in the client events.
         kind.record = [](const json& element) { return element.value("account-record", json()); };
         kind.scoped = true;
         return std::unique_ptr<Source>(new Records(std::move(kind)));
       }},
  };
  return types;
}

static std::vector<std::string> event_type_names() {
  std::vector<std::string> names;
  for (const auto& type : event_types()) names.push_back(type.first);
  return names;
}

// ---------------------------------------------------------------------------
// 9. Streams
// ---------------------------------------------------------------------------
//
// One stream per enabled event type, each on a thread of its own, so the
// types are delivered side by side and one type's events strictly in order:
// the next event is not sent until the endpoint has answered 2xx to this one.
//
// A stream keeps two files in the state directory:
//
//   <type>.json      the source's position and the events read at it but not
//                    yet all delivered — written once per read, before the
//                    first of those events is sent;
//   <type>.progress  how many of those events have been delivered.
//
// So a restart, a crash or a power cut loses no event and makes none twice:
// what was not confirmed delivered is sent again under the identifier it had.

class Stream {
 public:
  Stream(std::string name, const Config& config, Server& server)
      : name_(std::move(name)),
        event_(config.events.at(name_)),
        webhook_(config.webhook),
        identity_({{"server", config.server.url.text()}, {"login", config.server.login}}),
        server_(server),
        source_(event_types().at(name_)()),
        sender_(event_.url, config.webhook.tls, config.webhook.timeout_s),
        state_file_(config.state_directory / path_from_utf8(name_ + ".json")),
        progress_file_(config.state_directory / path_from_utf8(name_ + ".progress")),
        dead_letter_file_(config.state_directory / path_from_utf8(name_ + ".dead-letter.jsonl")) {}

  const std::string& name() const { return name_; }
  std::string topic() const { return source_->topic(); }
  std::string right() const { return source_->right(); }

  // Reads what an earlier run left. Refuses a state made against another
  // server or login: its positions mean nothing here.
  void load() {
    std::optional<std::string> text = read_file(state_file_);
    if (!text) return;
    json state = json::parse(*text, nullptr, false);
    if (!state.is_object() || state.value("format", 0) != 1) {
      throw ConfigError("the state file " + path_text(state_file_) +
                        " cannot be read; move it away to start this event type over");
    }
    if (state.value("identity", json::object()) != identity_) {
      throw ConfigError("the state in " + path_text(state_file_.parent_path()) +
                        " was made for " + state.value("identity", json::object()).dump() +
                        ", not for " + identity_.dump() +
                        "; give this server a state directory of its own");
    }
    batch_ = state.value("batch", uint64_t{0});
    position_ = state.value("position", json());
    for (const json& stored : state.value("events", json::array())) {
      Event event;
      event.id = stored.value("id", "");
      event.type = stored.value("type", "");
      event.body = stored.dump(-1, ' ', false, json::error_handler_t::replace);
      events_.push_back(std::move(event));
    }
    json progress = json::parse(read_file(progress_file_).value_or(""), nullptr, false);
    if (progress.is_object() && progress.value("batch", uint64_t{0}) == batch_) {
      delivered_ = std::min<size_t>(progress.value("delivered", size_t{0}), events_.size());
    }
    if (delivered_ < events_.size()) {
      LOG(info) << name_ << ": " << events_.size() - delivered_ << " event(s) of the last run to deliver";
    }
  }

  void start() {
    thread_ = std::thread([this] {
      try {
        run();
      } catch (const std::exception& error) {
        // Nothing here knows how to go on, so the program ends and whatever
        // supervises it starts it again from the state on disk.
        LOG(error) << name_ << ": " << error.what() << "; stopping";
        failed_ = true;
        g_stop.request();
      }
    });
  }

  void join() {
    if (thread_.joinable()) thread_.join();
  }

  bool failed() const { return failed_; }

  // The server says this type changed, or may have.
  void mark_changed() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      changed_ = true;
    }
    wake_.notify_all();
  }

  // After g_stop was asked. The lock makes sure the thread is either before
  // its check of g_stop or already waiting, so the wake is never missed.
  void wake() {
    { std::lock_guard<std::mutex> lock(mutex_); }
    wake_.notify_all();
  }

 private:
  void run() {
    while (!g_stop.requested()) {
      if (delivered_ < events_.size()) {
        if (!deliver(events_[delivered_])) break;
        ++delivered_;
        save_progress(delivered_ == events_.size());
        continue;
      }
      {
        std::unique_lock<std::mutex> lock(mutex_);
        wake_.wait(lock, [this] { return changed_ || g_stop.requested(); });
      }
      if (g_stop.requested()) break;
      // A whole collection is read at most once in `min-interval-seconds`,
      // however many changes are announced meanwhile: one read sees them all.
      if (source_->reads_whole_collection() && last_read_) {
        double since = std::chrono::duration<double>(Clock::now() - *last_read_).count();
        if (since < event_.min_interval_s && g_stop.wait_for(event_.min_interval_s - since)) break;
      }
      if (!server_.wait_ready()) break;
      read();
    }
    save_progress(true);
  }

  // Asks the source what changed and stores its answer.
  void read() {
    {
      // Cleared before the read: a change announced during it asks for another.
      std::lock_guard<std::mutex> lock(mutex_);
      changed_ = false;
    }
    try {
      Batch batch = source_->read(server_, position_, event_.start);
      last_read_ = Clock::now();
      if (batch.more) mark_changed();
      if (batch.events.empty() && batch.position == position_) return;
      position_ = std::move(batch.position);
      events_ = std::move(batch.events);
      delivered_ = 0;
      ++batch_;
      save_state();
      if (!events_.empty()) LOG(info) << name_ << ": " << events_.size() << " event(s) to deliver";
    } catch (const Disconnected&) {
      mark_changed();  // read again once a session is back
    } catch (const RpcError& error) {
      double wait = error.code == rpc_permission_denied ? 60 : 15;
      LOG(error) << name_ << ": the server refused the read: " << error.what()
                 << (error.code == rpc_permission_denied && !right().empty()
                         ? " — the manager needs the right \"" + right() + "\""
                         : "")
                 << "; trying again in " << seconds_text(wait);
      mark_changed();
      g_stop.wait_for(wait);
    }
  }

  // Posts one event until the endpoint answers 2xx. False when the program
  // stops first; true once it is delivered, or given up on and set aside.
  bool deliver(const Event& event) {
    int failures = 0;
    Clock::time_point first_failure;
    for (;;) {
      if (g_stop.requested()) return false;
      // Signed anew on every attempt: a receiver refuses an old timestamp.
      std::string timestamp = std::to_string(unix_ms() / 1000);
      Headers headers = webhook_.headers;
      headers.emplace_back("Content-Type", "application/json");
      headers.emplace_back("User-Agent", ADAPTER_NAME "/" ADAPTER_VERSION);
      headers.emplace_back("webhook-id", event.id);
      headers.emplace_back("webhook-timestamp", timestamp);
      if (!webhook_.key.empty()) {
        headers.emplace_back("webhook-signature",
                             webhook_signature(webhook_.key, event.id, timestamp, event.body));
      }
      HttpResult result = sender_.post(headers, event.body);
      if (result.status >= 200 && result.status < 300) {
        if (failures > 0) {
          LOG(info) << name_ << ": " << event.type << " " << event.id << " delivered after " << failures
                    << " failed attempt(s)";
        } else {
          LOG(debug) << name_ << ": " << event.type << " " << event.id << " delivered";
        }
        return true;
      }
      if (failures++ == 0) first_failure = Clock::now();
      std::string why = result.status != 0 ? "HTTP " + std::to_string(result.status) : result.error;
      double failing_for = std::chrono::duration<double>(Clock::now() - first_failure).count();
      if (webhook_.give_up_after_s && failing_for >= *webhook_.give_up_after_s) {
        set_aside(event, why);
        return true;
      }
      // Exponential back-off with jitter: half the step is fixed and half
      // random, so many senders failing together do not return together. An
      // endpoint that names its own wait in Retry-After is given it.
      double step = std::min(webhook_.retry_max_s, webhook_.retry_min_s * std::pow(2.0, std::min(failures - 1, 30)));
      double random = static_cast<unsigned char>(random_bytes(1)[0]) / 255.0;
      double wait = step * (0.5 + 0.5 * random);
      if (result.retry_after_s) wait = std::max(wait, std::min(*result.retry_after_s, 3600.0));
      LOG(warn) << name_ << ": " << event.type << " " << event.id << " was not delivered to "
                << event_.url.text() << " (" << why << "), attempt " << failures << "; trying again in "
                << seconds_text(wait);
      if (g_stop.wait_for(wait)) return false;
    }
  }

  // An event the endpoint refused for longer than `give-up-after-seconds`
  // is appended to the type's dead-letter file, and the stream goes on.
  void set_aside(const Event& event, const std::string& why) {
    LOG(error) << name_ << ": giving up on " << event.type << " " << event.id << " (" << why
               << "); it is kept in " << path_text(dead_letter_file_);
    std::ofstream file(dead_letter_file_, std::ios::app | std::ios::binary);
    file << "{\"given-up\":\"" << iso_time(unix_ms()) << "\",\"reason\":" << json(why).dump()
         << ",\"event\":" << event.body << "}\n";
  }

  void save_state() {
    std::string text = "{\"format\":1,\"identity\":" + identity_.dump() + ",\"batch\":" +
                       std::to_string(batch_) + ",\"position\":" + position_.dump() + ",\"events\":[";
    for (size_t i = 0; i < events_.size(); ++i) {
      if (i > 0) text += ",";
      text += events_[i].body;
    }
    text += "]}\n";
    write_file(state_file_, text, true);
    progress_saved_ = Clock::now();
  }

  // Written at most five times a second while a batch is being delivered,
  // and always at its end: a crash repeats at most the events of a moment,
  // under the identifiers they had.
  void save_progress(bool now) {
    if (events_.empty()) return;
    if (!now && Clock::now() - progress_saved_ < std::chrono::milliseconds(200)) return;
    json progress = {{"batch", batch_}, {"delivered", delivered_}};
    write_file(progress_file_, progress.dump() + "\n", false);
    progress_saved_ = Clock::now();
    if (delivered_ == events_.size()) {
      events_.clear();
      delivered_ = 0;
    }
  }

  std::string name_;
  EventConfig event_;
  WebhookConfig webhook_;
  json identity_;
  Server& server_;
  std::unique_ptr<Source> source_;
  HttpSender sender_;
  fs::path state_file_;
  fs::path progress_file_;
  fs::path dead_letter_file_;

  std::thread thread_;
  std::atomic<bool> failed_{false};
  std::mutex mutex_;
  std::condition_variable wake_;
  bool changed_ = false;  // under mutex_

  // The stream thread's own.
  json position_;
  uint64_t batch_ = 0;
  std::vector<Event> events_;
  size_t delivered_ = 0;
  Clock::time_point progress_saved_ = Clock::now();
  std::optional<Clock::time_point> last_read_;
};

// ---------------------------------------------------------------------------
// 10. The application
// ---------------------------------------------------------------------------

// One program per state directory: a second one would send every event twice.
class DirectoryLock {
 public:
  explicit DirectoryLock(const fs::path& directory) {
    fs::path file = directory / "lock";
#if defined(_WIN32)
    handle_ = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    bool locked = handle_ != INVALID_HANDLE_VALUE;
#else
    handle_ = ::open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    bool locked = handle_ >= 0 && ::flock(handle_, LOCK_EX | LOCK_NB) == 0;
#endif
    if (!locked) {
      throw std::runtime_error("the state directory " + path_text(directory) +
                               " is in use by another " ADAPTER_NAME ", or cannot be written");
    }
  }

  ~DirectoryLock() {
#if defined(_WIN32)
    if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
#else
    if (handle_ >= 0) ::close(handle_);
#endif
  }

  DirectoryLock(const DirectoryLock&) = delete;
  DirectoryLock& operator=(const DirectoryLock&) = delete;

 private:
#if defined(_WIN32)
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
  int handle_ = -1;
#endif
};

static std::vector<std::string> topics_of(const Config& config) {
  std::vector<std::string> topics;
  for (const auto& event : config.events) topics.push_back(event_types().at(event.first)()->topic());
  return topics;
}

// Says which enabled event types the logged-in manager may not read.
static bool check_rights(const Config& config, const json& principal) {
  bool all = true;
  const json manager = principal.value("manager", json::object());
  for (const auto& event : config.events) {
    std::string right = event_types().at(event.first)()->right();
    if (!right.empty() && !manager.value(right, false) && !manager.value("admin", false)) {
      LOG(error) << event.first << ": manager " << principal.value("login", "") << " lacks the right \""
                 << right << "\", so the server will refuse to answer this event type";
      all = false;
    }
  }
  return all;
}

// Runs until asked to stop, calling `started` once everything is under way.
// The exit code: 0 after a clean stop.
static int run(const Config& config, const std::function<void()>& started) {
  fs::create_directories(config.state_directory);
  DirectoryLock lock(config.state_directory);

  Server server(config.server, topics_of(config));
  std::vector<std::unique_ptr<Stream>> streams;
  for (const auto& event : config.events) {
    streams.push_back(std::make_unique<Stream>(event.first, config, server));
    streams.back()->load();
    LOG(info) << event.first << ": events go to " << event.second.url.text()
              << (config.webhook.key.empty() ? ", unsigned" : ", signed");
  }
  server.on_topic = [&](const std::string& topic) {
    for (auto& stream : streams) {
      if (stream->topic() == topic) stream->mark_changed();
    }
  };
  server.on_ready = [&] {
    check_rights(config, server.principal());
    for (auto& stream : streams) stream->mark_changed();
  };

  if (config.webhook.key.empty()) {
    LOG(warn) << "no webhook.secret is set, so the events are not signed: right only for an endpoint "
                 "nobody else can reach";
  }
  LOG(info) << ADAPTER_NAME " " ADAPTER_VERSION " started; state in " << path_text(config.state_directory);
  server.start();
  for (auto& stream : streams) stream->start();
  started();

  g_stop.wait();
  LOG(info) << "stopping";
  server.stop();
  for (auto& stream : streams) stream->wake();
  for (auto& stream : streams) stream->join();
  server.join();
  bool failed = false;
  for (auto& stream : streams) failed = failed || stream->failed();
  LOG(info) << "stopped";
  return failed ? 1 : 0;
}

// `--check`: logs in, names the rights the enabled event types lack, and
// posts one `adapter.test` event to each endpoint, once. Changes no state.
static int check(const Config& config) {
  bool ok = true;
  Server server(config.server, topics_of(config));
  server.start();
  if (server.wait_ready_for(30)) {
    ok = check_rights(config, server.principal());
  } else {
    LOG(error) << "no session with " << config.server.url.text() << " in 30 s";
    ok = false;
  }
  g_stop.request();
  server.stop();
  server.join();

  std::set<std::string> posted;
  for (const auto& event : config.events) {
    const Url& url = event.second.url;
    if (!posted.insert(url.text()).second) continue;
    Event test = make_event("adapter.test", {{"message", "A test event of " ADAPTER_NAME " --check"}});
    std::string timestamp = std::to_string(unix_ms() / 1000);
    Headers headers = config.webhook.headers;
    headers.emplace_back("Content-Type", "application/json");
    headers.emplace_back("User-Agent", ADAPTER_NAME "/" ADAPTER_VERSION);
    headers.emplace_back("webhook-id", test.id);
    headers.emplace_back("webhook-timestamp", timestamp);
    if (!config.webhook.key.empty()) {
      headers.emplace_back("webhook-signature",
                           webhook_signature(config.webhook.key, test.id, timestamp, test.body));
    }
    HttpSender sender(url, config.webhook.tls, config.webhook.timeout_s);
    HttpResult result = sender.post(headers, test.body);
    if (result.status >= 200 && result.status < 300) {
      LOG(info) << url.text() << " answered HTTP " << result.status << " to a test event";
    } else {
      LOG(error) << url.text() << " did not take a test event: "
                 << (result.status != 0 ? "HTTP " + std::to_string(result.status) : result.error);
      ok = false;
    }
  }
  LOG(info) << (ok ? "check passed" : "check failed");
  return ok ? 0 : 1;
}

// ---------------------------------------------------------------------------
// 11. Entry points
// ---------------------------------------------------------------------------

static const int exit_usage = 2;
static const int exit_configuration = 78;  // EX_CONFIG: restarting will not help

static const char usage[] =
    "Usage: " ADAPTER_NAME " [--config <file>] [--check]\n"
    "       " ADAPTER_NAME " --generate-secret | --version | --help\n"
    "\n"
    "Forwards what changes on a Pippodrome trading server as webhook events.\n"
    "\n"
    "  --config <file>    The configuration file. Without it: " ADAPTER_NAME ".toml\n"
    "                     in the current folder, then beside this program.\n"
    "  --check            Log in to the server, post one test event to each\n"
    "                     endpoint, report, and exit.\n"
    "  --generate-secret  Print a fresh signing secret for webhook.secret.\n"
    "  --version          Print the version.\n"
#if defined(_WIN32)
    "  --service          Run under the Windows service manager (install.cmd\n"
    "                     registers the service with this).\n"
#endif
    "\n"
    "Without --check it runs until stopped: Ctrl+C, or its service manager.\n";

struct Arguments {
  std::optional<fs::path> config;
  bool check = false;
  bool service = false;
};

// Loads the configuration and runs. Everything that can go wrong before the
// program runs is reported here, in the log too, so a service leaves a trace.
static int run_configured(const Arguments& arguments, const std::function<void()>& started = [] {}) {
  fs::path file;
  if (arguments.config) {
    file = *arguments.config;
  } else if (fs::exists(ADAPTER_NAME ".toml")) {
    file = ADAPTER_NAME ".toml";
  } else {
    file = executable_directory() / (ADAPTER_NAME ".toml");
  }
  // A service has no console: until the configuration names a log file, its
  // lines go to one beside the configuration.
  std::optional<fs::path> service_log;
  if (arguments.service) {
    service_log = fs::absolute(file).parent_path() / (ADAPTER_NAME ".log");
    Log::get().configure(Level::info, service_log);
  }
  try {
    Config config = load_config(file);
    Log::get().configure(config.log_level, config.log_file ? config.log_file : service_log);
    return arguments.check ? check(config) : run(config, started);
  } catch (const ConfigError& error) {
    LOG(error) << error.what();
    return exit_configuration;
  } catch (const std::exception& error) {
    LOG(error) << error.what();
    return 1;
  }
}

#if defined(_WIN32)

static SERVICE_STATUS_HANDLE g_service_handle = nullptr;
static Arguments g_service_arguments;

static void report_service(DWORD state, DWORD exit_code = 0) {
  SERVICE_STATUS status{};
  status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
  status.dwCurrentState = state;
  status.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
  status.dwWin32ExitCode = exit_code == 0 ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR;
  status.dwServiceSpecificExitCode = exit_code;
  // A delivery in flight is given its timeout before the stop is overdue.
  status.dwWaitHint = state == SERVICE_STOP_PENDING ? 60000 : state == SERVICE_START_PENDING ? 10000 : 0;
  SetServiceStatus(g_service_handle, &status);
}

static DWORD WINAPI service_control(DWORD control, DWORD, LPVOID, LPVOID) {
  if (control == SERVICE_CONTROL_STOP || control == SERVICE_CONTROL_SHUTDOWN) {
    report_service(SERVICE_STOP_PENDING);
    g_stop.request();
  }
  return NO_ERROR;
}

static void WINAPI service_main(DWORD, LPWSTR*) {
  g_service_handle = RegisterServiceCtrlHandlerExW(L"" ADAPTER_NAME, service_control, nullptr);
  if (g_service_handle == nullptr) return;
  report_service(SERVICE_START_PENDING);
  int code = run_configured(g_service_arguments, [] { report_service(SERVICE_RUNNING); });
  // A clean stop and a configuration nobody can run are reported as they
  // are. Any other end leaves without a word, which the service manager
  // takes for a failure and answers with the recovery install.cmd set: it
  // starts the service again, from the state on disk.
  if (code != 0 && code != exit_configuration) ExitProcess(static_cast<UINT>(code));
  report_service(SERVICE_STOPPED, static_cast<DWORD>(code));
}

static BOOL WINAPI console_control(DWORD control) {
  g_stop.request();
  // Windows ends the process when this returns for a closed console, a
  // logoff or a shutdown, so those wait here while the main thread finishes.
  if (control != CTRL_C_EVENT && control != CTRL_BREAK_EVENT) Sleep(INFINITE);
  return TRUE;
}

#endif

static int adapter_main(const std::vector<std::string>& words) {
  Arguments arguments;
  for (size_t i = 0; i < words.size(); ++i) {
    const std::string& word = words[i];
    if (word == "--help" || word == "-h") {
      std::cout << usage;
      return 0;
    } else if (word == "--version") {
      std::cout << ADAPTER_NAME " " ADAPTER_VERSION << std::endl;
      return 0;
    } else if (word == "--generate-secret") {
      std::cout << "whsec_" << base64_encode(random_bytes(32)) << std::endl;
      return 0;
    } else if (word == "--check") {
      arguments.check = true;
    } else if (word == "--service") {
      arguments.service = true;
    } else if ((word == "--config" || word == "-c") && i + 1 < words.size()) {
      arguments.config = path_from_utf8(words[++i]);
    } else if (starts_with(word, "--config=")) {
      arguments.config = path_from_utf8(word.substr(9));
    } else {
      std::cerr << "Unknown argument: " << word << "\n\n" << usage;
      return exit_usage;
    }
  }

#if defined(_WIN32)
  SetConsoleOutputCP(CP_UTF8);
  if (arguments.service) {
    g_service_arguments = arguments;
    wchar_t name[] = L"" ADAPTER_NAME;
    SERVICE_TABLE_ENTRYW table[] = {{name, service_main}, {nullptr, nullptr}};
    if (!StartServiceCtrlDispatcherW(table)) {
      std::cerr << "--service is for the Windows service manager; run install.cmd, then start.cmd\n";
      return exit_usage;
    }
    return 0;
  }
  SetConsoleCtrlHandler(console_control, TRUE);
  return run_configured(arguments);
#else
  if (arguments.service) {
    std::cerr << "--service is for Windows; under systemd the program runs as it does on a command line\n";
    return exit_usage;
  }
  // SIGINT and SIGTERM are taken by a thread that only waits for them, so
  // no code runs inside a signal handler.
  std::signal(SIGPIPE, SIG_IGN);
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  sigaddset(&signals, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &signals, nullptr);
  std::thread([signals] {
    int signal = 0;
    sigwait(&signals, &signal);
    g_stop.request();
  }).detach();
  return run_configured(arguments);
#endif
}

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv) {
  std::vector<std::string> words;
  for (int i = 1; i < argc; ++i) words.push_back(path_text(fs::path(argv[i])));
  return adapter_main(words);
}
#else
int main(int argc, char** argv) {
  return adapter_main(std::vector<std::string>(argv + 1, argv + argc));
}
#endif
