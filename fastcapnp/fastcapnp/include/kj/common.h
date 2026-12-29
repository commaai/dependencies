// The few kj:: types openpilot uses. API follows capnproto's kj library (MIT), implementation is our own.
#pragma once

#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <type_traits>
#include <utility>

#define LITE_INLINE inline __attribute__((always_inline))
#define LITE_COLD __attribute__((noinline, cold))
#define LITE_LIKELY(x) __builtin_expect(!!(x), 1)

namespace kj {

typedef unsigned char byte;
typedef unsigned int uint;

template <typename T> constexpr std::remove_reference_t<T> &&mv(T &&t) noexcept { return static_cast<std::remove_reference_t<T> &&>(t); }
template <typename T> constexpr T &&fwd(std::remove_reference_t<T> &t) noexcept { return static_cast<T &&>(t); }

// Converts to the limit of whatever integer type it's assigned to
struct MaxValue_ {
  template <typename T> constexpr operator T() const { return std::is_signed_v<T> ? T((uint64_t(1) << (sizeof(T) * 8 - 1)) - 1) : T(~T(0)); }
};
inline constexpr MaxValue_ maxValue{};

[[noreturn]] LITE_COLD void failIndex();  // throws kj::Exception

template <typename T>
class ArrayPtr {
public:
  constexpr ArrayPtr() = default;
  constexpr ArrayPtr(std::nullptr_t) {}
  constexpr ArrayPtr(T *ptr, size_t size) : ptr_(ptr), size_(size) {}
  constexpr ArrayPtr(T *begin, T *end) : ptr_(begin), size_(end - begin) {}
  constexpr ArrayPtr(std::initializer_list<std::remove_const_t<T>> l) : ptr_(l.begin()), size_(l.size()) {}
  template <size_t n> constexpr ArrayPtr(T (&a)[n]) : ptr_(a), size_(n) {}

  operator ArrayPtr<const T>() const { return {ptr_, size_}; }

  constexpr size_t size() const { return size_; }
  constexpr T *begin() const { return ptr_; }
  constexpr T *end() const { return ptr_ + size_; }
  T &operator[](size_t i) const {
    if (!LITE_LIKELY(i < size_)) failIndex();
    return ptr_[i];
  }
  ArrayPtr slice(size_t start, size_t end) const {
    if (!LITE_LIKELY(start <= end && end <= size_)) failIndex();
    return {ptr_ + start, end - start};
  }
  auto asBytes() const {
    using V = std::conditional_t<std::is_const_v<T>, const byte, byte>;
    return ArrayPtr<V>(reinterpret_cast<V *>(ptr_), size_ * sizeof(T));
  }

  bool operator==(std::nullptr_t) const { return size_ == 0; }
  bool operator!=(std::nullptr_t) const { return size_ != 0; }
  bool operator==(const ArrayPtr &o) const {
    if (size_ != o.size_) return false;
    for (size_t i = 0; i < size_; i++) if (!(ptr_[i] == o.ptr_[i])) return false;
    return true;
  }
  bool operator!=(const ArrayPtr &o) const { return !(*this == o); }

private:
  T *ptr_ = nullptr;
  size_t size_ = 0;
};
template <typename T> ArrayPtr(T *, size_t) -> ArrayPtr<T>;
template <typename T> constexpr ArrayPtr<T> arrayPtr(T *ptr, size_t size) { return {ptr, size}; }
template <typename T> constexpr ArrayPtr<T> arrayPtr(T *begin, T *end) { return {begin, end}; }

// Owned heap array. Elements of trivial types are left uninitialized, like kj.
template <typename T>
class Array {
public:
  Array() = default;
  Array(std::nullptr_t) {}
  Array(T *owned, size_t size) : ptr_(owned), size_(size) {}
  Array(Array &&o) noexcept : ptr_(o.ptr_), size_(o.size_) { o.ptr_ = nullptr; o.size_ = 0; }
  Array &operator=(Array &&o) noexcept { std::swap(ptr_, o.ptr_); std::swap(size_, o.size_); return *this; }
  ~Array() { delete[] ptr_; }

  operator ArrayPtr<T>() { return {ptr_, size_}; }
  operator ArrayPtr<const T>() const { return {ptr_, size_}; }
  ArrayPtr<T> asPtr() { return {ptr_, size_}; }
  ArrayPtr<const T> asPtr() const { return {ptr_, size_}; }

  size_t size() const { return size_; }
  T *begin() { return ptr_; }
  T *end() { return ptr_ + size_; }
  const T *begin() const { return ptr_; }
  const T *end() const { return ptr_ + size_; }
  T &operator[](size_t i) { return asPtr()[i]; }
  const T &operator[](size_t i) const { return asPtr()[i]; }
  ArrayPtr<T> slice(size_t start, size_t end) { return asPtr().slice(start, end); }
  ArrayPtr<const T> slice(size_t start, size_t end) const { return asPtr().slice(start, end); }
  auto asBytes() { return asPtr().asBytes(); }
  auto asBytes() const { return asPtr().asBytes(); }
  bool operator==(std::nullptr_t) const { return size_ == 0; }
  bool operator!=(std::nullptr_t) const { return size_ != 0; }

private:
  T *ptr_ = nullptr;
  size_t size_ = 0;
};
template <typename T> Array<T> heapArray(size_t size) { return {new T[size], size}; }
template <typename T> Array<std::remove_const_t<T>> heapArray(T *content, size_t size) {
  auto r = heapArray<std::remove_const_t<T>>(size);
  for (size_t i = 0; i < size; i++) r[i] = content[i];
  return r;
}

// NUL-terminated string view; size() excludes the NUL.
class StringPtr {
public:
  StringPtr() = default;
  StringPtr(std::nullptr_t) {}
  StringPtr(const char *s) : ptr_(s), size_(strlen(s)) {}
  StringPtr(const char *s, size_t size) : ptr_(s), size_(size) {}
  StringPtr(const char *begin, const char *end) : ptr_(begin), size_(end - begin) {}
  // interop with std::string and friends, without including <string>
  template <typename T, typename = decltype(std::declval<T>().c_str()), typename = decltype(std::declval<T>().size())>
  StringPtr(const T &t) : StringPtr(t.c_str(), t.size()) {}
  template <typename T, typename = decltype(std::declval<T>().c_str()), typename = decltype(std::declval<T>().size())>
  operator T() const { return {ptr_, size_}; }

  operator ArrayPtr<const char>() const { return {ptr_, size_}; }
  ArrayPtr<const char> asArray() const { return {ptr_, size_}; }
  ArrayPtr<const byte> asBytes() const { return asArray().asBytes(); }
  const char *cStr() const { return ptr_; }
  size_t size() const { return size_; }
  const char *begin() const { return ptr_; }
  const char *end() const { return ptr_ + size_; }
  char operator[](size_t i) const { return i == size_ ? '\0' : asArray()[i]; }

  bool operator==(std::nullptr_t) const { return size_ == 0; }
  bool operator!=(std::nullptr_t) const { return size_ != 0; }
  bool operator==(const StringPtr &o) const { return size_ == o.size_ && memcmp(ptr_, o.ptr_, size_) == 0; }
  bool operator!=(const StringPtr &o) const { return !(*this == o); }

private:
  const char *ptr_ = "";
  size_t size_ = 0;
};

// All errors in this runtime have static messages, so an exception never allocates a description.
class Exception : public std::exception {
public:
  explicit Exception(const char *description) : description_(description) {}
  StringPtr getDescription() const { return description_; }
  const char *what() const noexcept override { return description_; }

private:
  const char *description_;
};
[[noreturn]] LITE_COLD void fail(const char *description);

// Writes into a caller-owned fixed buffer; throws when it doesn't fit.
class ArrayOutputStream {
public:
  explicit ArrayOutputStream(ArrayPtr<byte> array) : array_(array) {}
  void write(const void *src, size_t size) {
    if (size > array_.size() - used_) fail("ArrayOutputStream's backing array was not large enough for the data written.");
    if (size) memcpy(array_.begin() + used_, src, size);
    used_ += size;
  }

private:
  ArrayPtr<byte> array_;
  size_t used_ = 0;
};

}  // namespace kj
