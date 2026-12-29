#pragma once

#include <kj/common.h>
#include <string>

namespace kj {

class String {
public:
  String() = default;
  explicit String(std::string s) : s_(std::move(s)) {}
  operator StringPtr() const { return {s_.c_str(), s_.size()}; }
  const char *cStr() const { return s_.c_str(); }
  size_t size() const { return s_.size(); }
  const char *begin() const { return s_.data(); }
  const char *end() const { return s_.data() + s_.size(); }

private:
  std::string s_;
};

// How kj::str() formats things. Other types can add overloads, found by argument-dependent lookup.
inline void stringify(std::string &out, StringPtr s) { out.append(s.begin(), s.size()); }
inline void stringify(std::string &out, const String &s) { out.append(s.begin(), s.size()); }
inline void stringify(std::string &out, const char *s) { out += s; }
inline void stringify(std::string &out, char c) { out += c; }
inline void stringify(std::string &out, bool b) { out += b ? "true" : "false"; }
void stringify(std::string &out, float v);
void stringify(std::string &out, double v);
template <typename T> std::enable_if_t<std::is_integral_v<T>> stringify(std::string &out, T v) { out += std::to_string(v); }

template <typename... T> String str(const T &...args) {
  std::string out;
  (stringify(out, args), ...);
  return String(std::move(out));
}

}  // namespace kj
