#include "netio/base/config.h"

#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <utility>

namespace netio {

namespace {

std::string Trim(std::string_view s) {
  std::size_t begin = 0;
  std::size_t end = s.size();
  while (begin < end &&
         (s[begin] == ' ' || s[begin] == '\t' || s[begin] == '\r' || s[begin] == '\n')) {
    ++begin;
  }
  while (end > begin &&
         (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
    --end;
  }
  return std::string(s.substr(begin, end - begin));
}

std::string StripQuotes(const std::string& v) {
  if (v.size() >= 2 &&
      ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\''))) {
    return v.substr(1, v.size() - 2);
  }
  return v;
}

std::string ToLowerAscii(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return s;
}

}  // namespace

Result<void> Config::LoadText(std::string_view text) {
  std::string section;
  std::string line;
  std::istringstream stream{std::string(text)};
  while (std::getline(stream, line)) {
    const std::string trimmed = Trim(line);
    if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';') {
      continue;
    }
    if (trimmed.front() == '[' && trimmed.back() == ']') {
      section = Trim(std::string_view(trimmed).substr(1, trimmed.size() - 2));
      continue;
    }
    const std::size_t eq = trimmed.find('=');
    if (eq == std::string::npos) {
      return Error{ErrorCode::kInvalidArgument, 0, "Config: line without '='"};
    }
    const std::string key = Trim(std::string_view(trimmed).substr(0, eq));
    const std::string value = StripQuotes(Trim(std::string_view(trimmed).substr(eq + 1)));
    if (key.empty()) {
      return Error{ErrorCode::kInvalidArgument, 0, "Config: empty key"};
    }
    std::string full_key = key;
    if (!section.empty()) {
      full_key = std::string(section);
      full_key += '.';
      full_key += key;
    }
    std::lock_guard<std::mutex> lock(mu_);
    file_values_[full_key] = value;
  }
  return Result<void>();
}

Result<void> Config::LoadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return Error{ErrorCode::kSystemError, errno != 0 ? errno : ENOENT, "Config: cannot open file"};
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return LoadText(ss.str());
}

void Config::Set(std::string key, std::string value) {
  std::lock_guard<std::mutex> lock(mu_);
  explicit_values_[std::move(key)] = std::move(value);
}

std::string Config::EnvNameOf(std::string_view key) {
  std::string name = "NETIO_";
  for (char c : key) {
    if (c == '.') {
      name.push_back('_');
    } else if (c >= 'a' && c <= 'z') {
      name.push_back(static_cast<char>(c - 'a' + 'A'));
    } else {
      name.push_back(c);
    }
  }
  return name;
}

Result<std::string> Config::Lookup(std::string_view key) const {
  const std::string k(key);
  {
    std::lock_guard<std::mutex> lock(mu_);
    const auto eit = explicit_values_.find(k);
    if (eit != explicit_values_.end()) {
      return Result<std::string>(eit->second);
    }
    if (env_overrides_) {
      const std::string env_name = EnvNameOf(k);
      const char* const env_val = std::getenv(env_name.c_str());
      if (env_val != nullptr) {
        return Result<std::string>(std::string(env_val));
      }
    }
    const auto fit = file_values_.find(k);
    if (fit != file_values_.end()) {
      return Result<std::string>(fit->second);
    }
  }
  return Error{ErrorCode::kInvalidArgument, 0, "Config: key not found"};
}

Result<std::string> Config::GetString(std::string_view key) const {
  return Lookup(key);
}

Result<std::int64_t> Config::GetInt(std::string_view key) const {
  auto raw = Lookup(key);
  if (!raw.ok()) {
    return raw.error();
  }
  const std::string& s = raw.value();
  std::int64_t value = 0;
  const char* const begin = s.data();
  const char* const end = s.data() + s.size();
  const auto parsed = std::from_chars(begin, end, value);
  if (parsed.ec != std::errc() || parsed.ptr != end) {
    return Error{ErrorCode::kInvalidArgument, 0, "Config: not an integer"};
  }
  return Result<std::int64_t>(value);
}

Result<double> Config::GetDouble(std::string_view key) const {
  auto raw = Lookup(key);
  if (!raw.ok()) {
    return raw.error();
  }
  const std::string& s = raw.value();
  if (s.empty()) {
    return Error{ErrorCode::kInvalidArgument, 0, "Config: not a number"};
  }
  char* end = nullptr;
  errno = 0;
  const double value = std::strtod(s.c_str(), &end);
  if (errno != 0 || end != s.c_str() + s.size()) {
    return Error{ErrorCode::kInvalidArgument, 0, "Config: not a number"};
  }
  return Result<double>(value);
}

Result<bool> Config::GetBool(std::string_view key) const {
  auto raw = Lookup(key);
  if (!raw.ok()) {
    return raw.error();
  }
  const std::string s = ToLowerAscii(raw.value());
  if (s == "true" || s == "1" || s == "yes" || s == "on") {
    return Result<bool>(true);
  }
  if (s == "false" || s == "0" || s == "no" || s == "off") {
    return Result<bool>(false);
  }
  return Error{ErrorCode::kInvalidArgument, 0, "Config: not a bool"};
}

bool Config::Contains(std::string_view key) const {
  const auto r = Lookup(key);
  return r.ok();
}

void Config::Update(const std::string& key, const std::string& value) {
  std::vector<std::function<void(const std::string&)>> cbs;
  {
    std::lock_guard<std::mutex> lock(mu_);
    explicit_values_[key] = value;
    const auto it = watchers_.find(key);
    if (it != watchers_.end()) {
      cbs = it->second;
    }
  }
  for (auto& cb : cbs) {
    if (cb) {
      cb(value);
    }
  }
}

void Config::Watch(std::string key, std::function<void(const std::string&)> cb) {
  std::lock_guard<std::mutex> lock(mu_);
  watchers_[std::move(key)].push_back(std::move(cb));
}

std::size_t Config::size() const {
  std::lock_guard<std::mutex> lock(mu_);
  return file_values_.size() + explicit_values_.size();
}

}  // namespace netio
