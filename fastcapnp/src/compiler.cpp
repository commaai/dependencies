#include "compiler.h"

#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <deque>
#include <memory>
#include <set>
#include <tuple>
#include <utility>

namespace schema {
namespace {

const int MAX_NESTING = 64;           // blocks, expressions and types
const int MAX_RECURSION = 256;        // aliases of aliases, constants of constants
const size_t MAX_ARENA = 1 << 26;     // bytes, for one declaration
const size_t MAX_STEPS = 1000000000;  // about a nanosecond each, of anything that can take more than linear time, for one declaration
const size_t MAX_MESSAGE = 1 << 20;   // words

template <typename T> T load(const void* p) { T v; memcpy(&v, p, sizeof(T)); return v; }
template <typename T> void store(void* p, T v) { memcpy(p, &v, sizeof(T)); }

// ***** memory *****

size_t allocated, steps;  // see Budget

void step(size_t n = 1) {
  if ((steps += n) > MAX_STEPS) throw "schema is too large";
}

class Arena {
 public:
  template <typename T> T* make() { return new (bytes(sizeof(T))) T(); }
  char* bytes(size_t n) {
    n = (n + 7) & ~size_t(7);
    if (n > left_) {
      size_t size = std::max<size_t>(n, 1 << 14);
      if ((allocated += size) > MAX_ARENA) throw "schema is too large";
      chunks_.emplace_back(new char[size]);
      cur_ = chunks_.back().get();
      left_ = size;
    }
    cur_ += n;
    left_ -= n;
    return cur_ - n;
  }
  sv copy(sv s) {
    char* p = bytes(s.size());
    memcpy(p, s.data(), s.size());
    return {p, s.size()};
  }

 private:
  std::vector<std::unique_ptr<char[]>> chunks_;
  char* cur_ = nullptr;
  size_t left_ = 0;
};

class NameTable {  // (scope, name) -> declaration
 public:
  explicit NameTable(size_t size = 256) : slots_(size) {}
  Decl* find(const Decl* scope, sv name) const { return slots_[slot(scope, name)]; }
  Decl* insert(Decl* d) {  // returns the previous holder of the name, if any
    if (++count_ * 2 > slots_.size()) {
      NameTable bigger(slots_.size() * 2);
      for (Decl* o : slots_) if (o) bigger.slots_[bigger.slot(o->scope, o->name)] = o;  // may fail
      slots_.swap(bigger.slots_);
    }
    Decl*& s = slots_[slot(d->scope, d->name)];
    if (s) return s;
    s = d;
    return nullptr;
  }

 private:
  size_t slot(const Decl* scope, sv name) const {
    size_t h = reinterpret_cast<uintptr_t>(scope) >> 3;
    for (char c : name) h = h * 31 + (uint8_t)c;
    h = (h * 0x9e3779b97f4a7c15ull) >> 32;
    while (true) {
      step(4);
      h &= slots_.size() - 1;
      const Decl* d = slots_[h];
      if (!d || (d->scope == scope && d->name == name)) return h;
      h++;
    }
  }
  std::vector<Decl*> slots_;
  size_t count_ = 0;
};

}  // namespace

struct File {
  struct Import { sv target; File* file; };
  std::string path, display;
  std::unique_ptr<char[]> text;  // ends in '\0'
  size_t size;
  struct stat st;
  bool fresh;                   // could have been changed again without a new time stamp
  std::vector<std::string> importPaths;
  std::vector<Import> imports;  // and embedded files
  Decl* root;                   // null: embedded
  uint32_t visited;             // by the walk with this number
  uint32_t checked;             // up to date in the load with this number
  Arena arena;
  NameTable names;

  bool contains(Pos p) const { return (uintptr_t)p - (uintptr_t)text.get() <= size; }
};

enum ExprKind : uint8_t { E_INT, E_NEGATIVE, E_FLOAT, E_STRING, E_DATA, E_LIST, E_TUPLE, E_NAME, E_ABSOLUTE, E_IMPORT, E_EMBED, E_MEMBER, E_APPLY };

struct Expr {
  ExprKind kind;
  Pos pos;
  sv text;       // name, or decoded string
  uint64_t num;
  double real;
  File* file;    // E_IMPORT
  Expr* base;    // E_MEMBER, E_APPLY
  Expr* args;    // E_LIST, E_TUPLE, E_APPLY, linked through `next`
  Expr* next;
  sv label;      // `label = value` in an argument list
};

struct Annotation {
  Expr *name, *value;
  Annotation* next;
};

namespace {

enum : uint8_t { R_FILE = 32, R_CONST, R_ANNOTATION };  // continues Kind for names that aren't types
enum State : uint8_t { RAW, DONE, FAILED };
const char* const TARGETS[] = {"file", "const", "enum", "enumerant", "struct", "field", "union", "group", "interface", "method", "param", "annotation"};

// ***** ids *****

// First 8 bytes of MD5(message), big endian. Used by the ids of nodes that do not declare one.
uint64_t md5Id(std::string m) {
  static const uint32_t K[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1,
    0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453,
    0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942,
    0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
    0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d,
    0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
  static const uint8_t SHIFT[16] = {7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};
  uint64_t bits = m.size() * 8;
  m += '\x80';
  m.resize((m.size() + 8 + 63) / 64 * 64);
  store(&m[m.size() - 8], bits);
  uint32_t h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
  for (size_t off = 0; off < m.size(); off += 64) {
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    for (uint32_t i = 0; i < 64; i++) {
      uint32_t f, g;
      switch (i / 16) {
        case 0: f = (b & c) | (~b & d); g = i; break;
        case 1: f = (d & b) | (~d & c); g = 5 * i + 1; break;
        case 2: f = b ^ c ^ d; g = 3 * i + 5; break;
        default: f = c ^ (b | ~d); g = 7 * i; break;
      }
      f += a + K[i] + load<uint32_t>(&m[off + g % 16 * 4]);
      uint32_t s = SHIFT[i / 16 * 4 + i % 4];
      a = d; d = c; c = b;
      b += f << s | f >> (32 - s);
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
  }
  return uint64_t(__builtin_bswap32(h[0])) << 32 | __builtin_bswap32(h[1]);
}

// ***** struct layout *****

// Sizes are the log2 of the number of bits, offsets are multiples of the size. The result is part of the wire format, so this follows
// capnproto's compiler (MIT) to the letter.

struct Holes {  // The unused parts of a word: at most one per size. An offset of 0 means none.
  uint32_t at[6] = {};

  int smallest(uint32_t lg) const {  // that is at least that large
    for (; lg < 6; lg++) if (at[lg]) return lg;
    return -1;
  }
  int take(uint32_t lg) {
    int i = smallest(lg);
    if (i < 0) return -1;
    uint32_t off = at[i];
    at[i] = 0;
    while (i > (int)lg) {
      off *= 2;
      at[--i] = off + 1;
    }
    return off;
  }
  void add(uint32_t lg, uint32_t off, uint32_t limit) {
    for (; lg < limit; lg++, off = (off + 1) / 2) at[lg] = off;
  }
  bool expand(uint32_t lg, uint32_t off, uint32_t factor) {
    if (!factor) return true;
    if (lg >= 6 || at[lg] != off + 1 || !expand(lg + 1, off >> 1, factor - 1)) return false;
    at[lg] = 0;
    return true;
  }
};

}  // namespace

struct Space {
  virtual void addVoid() = 0;
  virtual uint32_t addData(uint32_t lg) = 0;
  virtual uint32_t addPointer() = 0;
  virtual bool expand(uint32_t lg, uint32_t off, uint32_t factor) = 0;  // grow a value to 2^factor times its size, in place

 protected:
  ~Space() = default;
};

struct Union {
  struct Slot { uint32_t lg, off; };
  Space& parent;
  uint32_t members = 0;
  int discOffset = -1;
  std::vector<Slot> data;
  std::vector<uint32_t> pointers;

  explicit Union(Space& parent) : parent(parent) {}
  bool addDiscriminant() {
    if (discOffset >= 0) return false;
    discOffset = parent.addData(4);
    return true;
  }
  bool expand(Slot& s, uint32_t lg) {
    if (lg <= s.lg) return true;
    if (!parent.expand(s.lg, s.off, lg - s.lg)) return false;
    s.off >>= lg - s.lg;
    s.lg = lg;
    return true;
  }
};

namespace {

struct Top final : Space {
  uint32_t words = 0, pointers = 0;
  Holes holes;

  void addVoid() override {}
  uint32_t addData(uint32_t lg) override {
    int hole = holes.take(lg);
    if (hole >= 0) return hole;
    uint32_t off = words++ << (6 - lg);
    holes.add(lg, off + 1, 6);
    return off;
  }
  uint32_t addPointer() override { return pointers++; }
  bool expand(uint32_t lg, uint32_t off, uint32_t factor) override { return holes.expand(lg, off, factor); }
};

// One member of a union. It shares the union's slots with the other members.
struct Member final : Space {
  struct Usage {
    int lg = -1;  // of the used first part of the slot, -1: unused
    Holes holes;
  };
  Union& un;
  std::vector<Usage> usage;  // parallel to un.data
  uint32_t pointers = 0;
  bool used = false;

  explicit Member(Union& un) : un(un) {}

  void use() {
    if (used) return;
    used = true;
    if (++un.members == 2) un.addDiscriminant();
  }
  void addVoid() override {
    use();
    un.parent.addVoid();
  }
  uint32_t addPointer() override {
    use();
    if (pointers == un.pointers.size()) un.pointers.push_back(un.parent.addPointer());
    return un.pointers[pointers++];
  }

  // Size of the hole that a value of size lg would go to, -1 if there is none
  static int fit(const Usage& u, const Union::Slot& s, int lg) {
    if (u.lg < 0) return lg <= (int)s.lg ? (int)s.lg : -1;
    if (lg >= u.lg) return lg < (int)s.lg ? lg : -1;
    int hole = u.holes.smallest(lg);
    return hole >= 0 ? hole : u.lg < (int)s.lg ? u.lg : -1;
  }
  static uint32_t allocate(Usage& u, const Union::Slot& s, int lg) {
    uint32_t off;
    if (u.lg < 0) {
      off = 0;
      u.lg = lg;
    } else if (lg >= u.lg) {
      u.holes.add(u.lg, 1, lg);
      u.lg = lg + 1;
      off = 1;
    } else {
      int hole = u.holes.take(lg);
      if (hole >= 0) {
        off = hole;
      } else {
        off = 1 << (u.lg - lg);
        u.holes.add(lg, off + 1, u.lg);
        u.lg++;
      }
    }
    return (s.off << (s.lg - lg)) + off;
  }
  int allocateExpanding(Usage& u, Union::Slot& s, int lg) {
    if (u.lg < 0) {
      if (!un.expand(s, lg)) return -1;
      u.lg = lg;
      return s.off << (s.lg - lg);
    }
    int want = std::max(u.lg, lg) + 1;
    if (!un.expand(s, want)) return -1;
    u.holes.add(u.lg, 1, want);
    u.lg = want;
    return (s.off << (s.lg - lg)) + u.holes.take(lg);
  }

  uint32_t addData(uint32_t lg) override {
    use();
    step(un.data.size() + (un.data.size() - usage.size()) * 100);  // the latter for memory
    usage.resize(un.data.size());
    int best = -1, bestSize = 99;
    for (size_t i = 0; i < usage.size(); i++) {
      int size = fit(usage[i], un.data[i], lg);
      if (size >= 0 && size < bestSize) {
        best = i;
        bestSize = size;
      }
    }
    if (best >= 0) return allocate(usage[best], un.data[best], lg);
    for (size_t i = 0; i < usage.size(); i++) {
      int off = allocateExpanding(usage[i], un.data[i], lg);
      if (off >= 0) return off;
    }
    uint32_t off = un.parent.addData(lg);
    un.data.push_back({lg, off});
    usage.emplace_back();
    usage.back().lg = lg;
    return off;
  }

  bool expand(uint32_t lg, uint32_t off, uint32_t factor) override {
    bool impossible = lg + factor > 6 || (off & ((1 << factor) - 1));
    step(usage.size() + 1);
    for (size_t i = 0; i < usage.size(); i++) {
      Union::Slot& s = un.data[i];
      if (s.lg < lg || off >> (s.lg - lg) != s.off) continue;
      Usage& u = usage[i];
      uint32_t local = off - (s.off << (s.lg - lg));
      bool whole = local == 0 && u.lg == (int)lg;
      bool ok = whole ? un.expand(s, lg + factor) : u.holes.expand(lg, local, factor);
      // Upstream refuses these: its old versions got them wrong.
      if (ok && (impossible || whole)) throw "the layout of this field would be affected by https://github.com/capnproto/capnproto/issues/344";
      return ok;
    }
    return false;
  }
};

// ***** output *****

// A segment that is written in place. Positions are word numbers, 0 is the root pointer.
class Segment {
 public:
  std::vector<uint64_t> words = std::vector<uint64_t>(1);

  template <typename T> void set(uint32_t word, uint32_t index, T value) { store((char*)&words[word] + index * sizeof(T), value); }
  void setBits(uint32_t word, int lg, uint32_t index, uint64_t bits) {
    char* p = (char*)&words[word];
    switch (lg) {
      case 0: p[index / 8] = (p[index / 8] & ~(1 << index % 8)) | (bits & 1) << index % 8; break;
      case 3: store<uint8_t>(p + index, bits); break;
      case 4: store<uint16_t>(p + index * 2, bits); break;
      case 5: store<uint32_t>(p + index * 4, bits); break;
      case 6: store<uint64_t>(p + index * 8, bits); break;
    }
  }

  uint32_t newStruct(uint32_t ptr, uint32_t data, uint32_t pointers) {
    if (!data && !pointers) {
      words[ptr] = 0xfffffffc;
      return ptr;
    }
    uint32_t at = allocate(data + pointers);
    words[ptr] = uint64_t(pointers) << 48 | uint64_t(data) << 32 | (at - ptr - 1) << 2;
    return at;
  }
  uint32_t newList(uint32_t ptr, uint32_t sizeCode, uint32_t count, size_t size) {
    if (count >= 1u << 29) throw "schema is too large";
    uint32_t at = allocate(size);
    words[ptr] = uint64_t(count) << 35 | uint64_t(sizeCode) << 32 | (at - ptr - 1) << 2 | 1;
    return at;
  }
  uint32_t newStructList(uint32_t ptr, uint32_t count, uint32_t data, uint32_t pointers) {
    size_t size = size_t(count) * (data + pointers);
    uint32_t at = newList(ptr, 7, std::min<size_t>(size, 1 << 29), size + 1);
    words[at] = uint64_t(pointers) << 48 | uint64_t(data) << 32 | uint64_t(count) << 2;
    return at + 1;
  }
  void blob(uint32_t ptr, sv s, bool text) {
    uint32_t at = newList(ptr, 2, std::min<size_t>(s.size() + text, 1 << 29), (s.size() + text + 7) / 8);
    if (!s.empty()) memcpy(&words[at], s.data(), s.size());
  }

 private:
  uint32_t allocate(size_t n) {
    size_t at = words.size();
    if (n > MAX_MESSAGE || at + n > MAX_MESSAGE) throw "schema is too large";
    words.resize(at + n);
    return at;
  }
};

// ***** characters *****

bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isLetter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool isSpace(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
bool isOperator(char c) { return c && strchr("!$%&*+-./:<=>?@^|~", c); }
int hexDigit(char c) { return isDigit(c) ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

// Resolves "." and ".." without looking at the file system. False if the path leaves its root.
bool normalize(sv path, std::string* out) {
  std::vector<sv> parts;
  while (!path.empty()) {
    sv part = path.substr(0, path.find('/'));
    path.remove_prefix(std::min(part.size() + 1, path.size()));
    if (part == "..") {
      if (parts.empty()) return false;
      parts.pop_back();
    } else if (!part.empty() && part != ".") {
      parts.push_back(part);
    }
  }
  out->clear();
  for (sv part : parts) out->append(out->empty() ? "" : "/").append(part);
  return true;
}

sv directory(const std::string& path) { return sv(path).substr(0, path.rfind('/') + 1); }  // npos + 1 == 0

const sv BUILTINS[] = {"Void", "Bool", "Int8", "Int16", "Int32", "Int64", "UInt8", "UInt16", "UInt32", "UInt64", "Float32", "Float64",
                       "Text", "Data", "List", "AnyPointer", "AnyStruct", "AnyList", "Capability"};  // as in Kind, then the ANY_* ones

struct Value {
  uint8_t kind;  // VOID, BOOL, INT64 (< 0), UINT64, FLOAT64, ENUM or a pointer type
  uint64_t bits;
  double real;
  Type* type;    // ENUM, LIST, STRUCT
  Expr* expr;
  Decl* scope;   // of a constant that `expr` is the value of, null if `expr` is a literal
};

std::string quote(sv s) { return "'" + std::string(s) + "'"; }

// ***** files and errors *****

std::vector<std::unique_ptr<File>> files;
uint32_t visit;    // number of the last walk through imports
uint32_t loads;    // number of the last load
bool loading;
Pos lastPos;       // for code that doesn't know where it is

[[noreturn]] void fail(Pos pos, sv message) {
  for (auto& f : files) {
    if (!f->contains(pos)) continue;
    Pos begin = f->text.get(), bol = pos;
    size_t line = 1 + std::count(begin, pos, '\n');
    while (bol > begin && bol[-1] != '\n') bol--;
    throw Error((f->path + ":" + std::to_string(line) + ":" + std::to_string(pos - bol + 1) + ": error: ").append(message));
  }
  throw Error(std::string(message));
}

// Runs something that may throw a string
template <typename F> auto located(F f) {
  try {
    return f();
  } catch (const char* message) {
    fail(lastPos, message);
  }
}

struct Nested {
  static inline int depth;
  Nested(Pos pos, int limit) {
    lastPos = pos;
    if (depth >= limit) fail(pos, limit == MAX_NESTING ? "nested too deeply" : "declaration recursively depends on itself");
    depth++;
  }
  ~Nested() { depth--; }
};

// Every declaration has limits of its own, so that what was compiled before it, or needs it, makes no difference.
struct Budget {
  size_t allocatedBefore = std::exchange(allocated, 0), stepsBefore = std::exchange(steps, 0);
  int depthBefore = std::exchange(Nested::depth, 0);
  ~Budget() { allocated = allocatedBefore, steps = stepsBefore, Nested::depth = depthBefore; }
};

template <typename F> auto call(F f) {  // one of the public functions
  Budget budget;
  return located(f);
}

// Runs f, which gets d from RAW to DONE. A failure is final, even if memory ran out: f may have done half of its work.
template <typename F> void once(uint8_t& state, Decl* d, F f) {
  if (__builtin_expect(state == DONE, 1)) return;
  if (state == FAILED) throw Error(d->error);
  state = FAILED;
  d->error = "out of memory";
  Budget budget;
  try {
    located(f);
  } catch (const Error& e) {
    allocated = 0;  // it can be about this limit
    d->error = d->file->arena.copy({e.what(), strlen(e.what()) + 1}).data();
    throw;
  }
  state = DONE;
}

struct Fd { int fd; ~Fd() { if (fd >= 0) close(fd); } };

size_t readAll(int fd, char* out, size_t size) {
  size_t done = 0;
  while (done < size) {
    ssize_t n = read(fd, out + done, size - done);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    done += n;
  }
  return done;
}

// Whether the file at `path` is still the one that was loaded
bool unchanged(const File& f, const std::string& path, const struct stat& now) {
  const struct stat &a = f.st, &b = now;
#ifdef __APPLE__
  const timespec &x = a.st_mtimespec, &y = b.st_mtimespec;
#else
  const timespec &x = a.st_mtim, &y = b.st_mtim;
#endif
  if (a.st_dev != b.st_dev || a.st_ino != b.st_ino || a.st_size != b.st_size || x.tv_sec != y.tv_sec || x.tv_nsec != y.tv_nsec) return false;
  if (!f.fresh) return true;
  Fd in{::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
  std::string text(f.size + 1, 0);
  return in.fd >= 0 && readAll(in.fd, text.data(), text.size()) == f.size && !memcmp(text.data(), f.text.get(), f.size);
}

// Where an import may be, in the order of preference
std::vector<std::string> candidates(const std::string& from, const std::vector<std::string>& importPaths, sv target) {
  std::vector<std::string> out;
  if (target.find('\0') != sv::npos) return out;
  if (target.empty() || target[0] != '/') return {std::string(directory(from)).append(target)};
  std::string relative;
  if (normalize(target, &relative)) for (const std::string& dir : importPaths) out.push_back(dir + "/" + relative);
  return out;
}

// Whether a file that was loaded with other import paths, from another path or a while ago, would be the same now with all that it imports
bool upToDate(File* file, const std::string& path, const std::vector<std::string>& importPaths) {
  std::vector<std::pair<File*, std::string>> todo;
  std::set<std::tuple<File*, dev_t, ino_t>> seen;
  auto add = [&](File* f, const std::string& from) {
    struct stat dir = {};  // through a link, imports are relative to another directory
    if (from != f->path && stat(std::string(directory(from)).append(".").c_str(), &dir)) return false;
    if (seen.emplace(f, dir.st_dev, dir.st_ino).second) todo.emplace_back(f, from);
    return true;
  };
  if (!add(file, path)) return false;
  for (size_t n = 0; n < todo.size(); n++) {
    auto [f, from] = todo[n];
    if (f->checked == loads && from == f->path) continue;
    for (File::Import& i : f->imports) {
      bool same = false;
      for (const std::string& target : candidates(from, importPaths, i.target)) {
        struct stat st;
        if (stat(target.c_str(), &st) || !S_ISREG(st.st_mode)) continue;
        same = unchanged(*i.file, target, st) && add(i.file, target);
        break;
      }
      if (!same) return false;
    }
  }
  for (auto& [f, from] : todo) if (from == f->path) f->checked = loads;
  return true;
}

File* open(const std::string& path, const std::string& display, const std::vector<std::string>& importPaths, bool embed) {
  Fd in{::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
  struct stat st;
  if (in.fd < 0 || fstat(in.fd, &st) || !S_ISREG(st.st_mode) || st.st_size >= 1 << 28) return nullptr;
  for (auto& f : files) {
    if (!f->root == embed && unchanged(*f, path, st) && upToDate(f.get(), path, importPaths)) return f.get();
  }
  auto f = std::make_unique<File>();
  f->text.reset(new char[st.st_size + 1]);
  f->size = readAll(in.fd, f->text.get(), st.st_size);
  if (f->size != (size_t)st.st_size) return nullptr;  // an error, or it's changing
  f->text[f->size] = 0;
  f->st = st;
  f->fresh = st.st_mtime + 2 >= time(nullptr);
  f->path = path;
  f->display = display;
  f->checked = loads;
  f->importPaths = importPaths;
  if (!embed) {
    Decl* root = f->root = f->arena.make<Decl>();
    root->kind = FILE_;
    root->file = f.get();
    root->pos = root->body = f->text.get();
    root->ordinal = -1;
  }
  files.push_back(std::move(f));
  return files.back().get();
}

File* import(File& from, sv target, Pos pos, bool embed) {
  for (File::Import& i : from.imports) if (i.target == target && !i.file->root == embed) return i.file;
  if (!loading) fail(pos, "Import failed: not found by load()");  // see Parser::openImport
  std::string display;
  if (!normalize(target[0] == '/' ? std::string(target) : std::string(directory(from.display)).append(target), &display)) {
    normalize(std::string(directory(from.path)).append(target), &display);
  }
  for (const std::string& path : candidates(from.path, from.importPaths, target)) {
    if (File* f = open(path, display, from.importPaths, embed)) {
      from.imports.push_back({from.arena.copy(target), f});
      return f;
    }
  }
  fail(pos, (embed ? "Embed failed: " : "Import failed: ") + std::string(target));
}

// ***** parser *****

class Parser {
 public:
  explicit Parser(Decl* d) : file_(*d->file), p_(d->body), end_(file_.text.get() + file_.size), body_(d) {
    next();
    if (d->kind == FILE_) {
      while (!at(T_END)) statement(d);
      if (!d->id) fail(d->pos, "File does not declare an ID.");
    } else {
      while (!accept('}')) statement(d);
    }
  }

 private:
  // T_OPERATOR is a maximal run of operator characters. Brackets, ',' and ';' are their own token types.
  enum : char { T_END, T_NAME, T_INT, T_FLOAT, T_STRING, T_LINE, T_DATA, T_OPERATOR };
  struct Token {
    char type;
    sv text;
  };

  void next() {
    while (true) {  // *end_ is '\0', which none of the loops in here accept
      if (isSpace(*p_)) {
        p_++;
      } else if (*p_ == '#') {
        p_ = lineEnd(p_);
      } else if (*p_ == '\xef' && p_[1] == '\xbb' && p_[2] == '\xbf') {
        p_ += 3;
      } else {
        break;
      }
    }
    Pos start = p_;
    char c = *p_;
    if (p_ == end_) {
      tok_ = {T_END, sv(p_, 0)};
      return;
    }
    char type = c;
    if (isLetter(c)) {
      type = T_NAME;
      while (isLetter(*p_) || isDigit(*p_)) p_++;
    } else if (isDigit(c)) {
      type = number();
    } else if (c == '"') {
      type = T_STRING;
      p_ = stringEnd(p_);
    } else if (c == '`') {
      type = T_LINE;
      while (p_ < end_ && *p_ != '\n' && *p_ != '\r') p_++;
    } else if (isOperator(c)) {
      type = T_OPERATOR;
      while (isOperator(*p_)) p_++;
    } else if (c && strchr("()[]{},;", c)) {
      p_++;
    } else {
      fail(p_, "unexpected character");
    }
    tok_ = {type, sv(start, p_ - start)};
  }

  Pos lineEnd(Pos p) const {
    p = (Pos)memchr(p, '\n', end_ - p);
    return p ? p : end_;
  }
  Pos stringEnd(Pos start) const {
    Pos p = start + 1;
    for (; *p != '"'; p++) {
      if (*p == '\\' && p + 1 < end_) p++;
      if (p >= end_ || *p == '\n') fail(start, "unterminated string");
    }
    return p + 1;
  }

  char number() {
    Pos start = p_;
    char type = T_INT;
    if (*p_ == '0' && p_[1] == 'x' && p_[2] == '"') {
      for (p_ += 3; *p_ != '"'; p_++) if (hexDigit(*p_) < 0 && !isSpace(*p_)) fail(p_, "bad hex data");
      p_++;
      return T_DATA;
    }
    if (*p_ == '0' && p_[1] == 'x' && hexDigit(p_[2]) >= 0) {
      for (p_ += 2; hexDigit(*p_) >= 0;) p_++;
    } else {
      while (isDigit(*p_)) p_++;
      if (*p_ == '.') {
        type = T_FLOAT;
        for (p_++; isDigit(*p_);) p_++;
      }
      if (*p_ == 'e' || *p_ == 'E') {
        type = T_FLOAT;
        p_++;
        if (*p_ == '+' || *p_ == '-') p_++;
        while (isDigit(*p_)) p_++;
      }
    }
    if (isLetter(*p_) || isDigit(*p_) || *p_ == '.') fail(start, "bad number");
    return type;
  }

  // Skips the rest of a block, up to the matching bracket. The current token is the first one in it.
  void skipBlock(Pos open) {
    static const struct Special {
      bool is[256] = {};
      Special() { for (char c : {'{', '}', '#', '"', '`', '\0'}) is[(uint8_t)c] = true; }
    } special;
    Pos p = open + 1;
    for (int depth = 1; depth;) {
      Pos start = p;  // after the last special token
      while (!special.is[(uint8_t)*p]) p++;
      switch (*p) {
        case '{': depth++; p++; break;
        case '}': depth--; p++; break;
        case '#': p = afterImport(start, p) ? openImport(p) : lineEnd(p); break;
        case '`': while (p < end_ && *p != '\n' && *p != '\r') p++; break;
        case '"':
          if (p - start >= 2 && p[-1] == 'x' && p[-2] == '0') {  // data, may have line breaks
            p = (Pos)memchr(p + 1, '"', end_ - p - 1);
            if (!p) fail(open, "'{' without '}'");
            p++;
          } else {
            p = afterImport(start, p) ? openImport(p) : stringEnd(p);
          }
          break;
        default:
          if (p == end_) fail(open, "'{' without '}'");
          p++;
      }
    }
    p_ = p;
    next();
  }

  static bool afterImport(Pos start, Pos p) {  // whether the last word in [start, p) is one of the two
    while (p > start && (isSpace(p[-1]) || (uint8_t)p[-1] >= 0x80)) p--;  // the latter are byte order marks, which are skipped too
    Pos end = p;
    while (p > start && (isLetter(p[-1]) || isDigit(p[-1]))) p--;
    sv word(p, end - p);
    return word == "import" || word == "embed";
  }

  // Everything is read at once, so that files that change later, for example in an update, don't mix.
  Pos openImport(Pos p) {
    Pos word = p;
    p_ = p;
    next();
    if (!at(T_STRING)) return tok_.text.data();  // the parser will see
    while (*word != 'd' && *word != 't') word--;
    Pos start = tok_.text.data();
    sv target = string();
    if (!target.empty()) import(file_, target, start, *word == 'd');
    return tok_.text.data();
  }

  bool at(char type) const { return tok_.type == type; }
  bool atOp(sv text) const { return tok_.type == T_OPERATOR && tok_.text == text; }
  bool accept(char type) { return at(type) && (next(), true); }
  bool acceptOp(sv text) { return atOp(text) && (next(), true); }
  bool acceptName(sv text) { return at(T_NAME) && tok_.text == text && (next(), true); }
  [[noreturn]] void expected(sv what) {
    fail(tok_.text.data(), "Parse error: expected " + std::string(what) + (at(T_END) ? " before end of file" : ", got " + quote(tok_.text.substr(0, 40))));
  }
  void expect(char type) { if (!accept(type)) expected(quote(sv(&type, 1))); }
  void expectOp(sv text) { if (!acceptOp(text)) expected(quote(text)); }
  sv expectName() {
    sv name = tok_.text;
    if (!accept(T_NAME)) expected("a name");
    return name;
  }

  uint64_t integer(sv s) {
    Pos pos = s.data();
    uint32_t base = s[0] != '0' ? 10 : s.size() > 1 && s[1] == 'x' ? 16 : 8;
    if (base == 16) s.remove_prefix(2);
    uint64_t v = 0;
    for (char c : s) {
      uint32_t digit = hexDigit(c);
      if (digit >= base) fail(pos, "bad octal number");
      if (v > (~0ull - digit) / base) fail(pos, "Integer is too large.");
      v = v * base + digit;
    }
    return v;
  }
  double real(sv s) {
    std::string text(s);
    size_t point = text.find('.');
    if (point != text.npos) text.replace(point, 1, localeconv()->decimal_point);
    char* end;
    double v = strtod(text.c_str(), &end);  // out of range is infinity or 0, as upstream
    if (*end || text.empty()) fail(s.data(), "bad number");
    return v;
  }

  // Appends the value of a T_STRING, T_LINE or T_DATA token.
  void decode(Token t, std::string* out) {
    sv s = t.text;
    if (t.type == T_LINE) {
      out->append(s.substr(1)).push_back('\n');
      return;
    }
    s = s.substr(t.type == T_DATA ? 3 : 1);
    s.remove_suffix(1);
    if (t.type == T_DATA) {
      size_t before = out->size();
      for (size_t i = 0; i < s.size(); i++) {
        if (isSpace(s[i])) continue;
        if (i + 1 == s.size() || isSpace(s[i + 1])) fail(&s[i], "bad hex data");
        out->push_back(hexDigit(s[i]) << 4 | hexDigit(s[i + 1]));
        i++;
      }
      if (out->size() == before) fail(t.text.data(), "bad hex data");
      return;
    }
    for (size_t i = 0; i < s.size(); i++) {
      if (s[i] != '\\') {
        out->push_back(s[i]);
        continue;
      }
      Pos pos = &s[i];
      char c = s[++i];  // the lexer made sure that there is one
      static const char NAMES[] = "abfnrtv'\"\\?", VALUES[] = "\a\b\f\n\r\t\v'\"\\?";
      const char* simple = c ? strchr(NAMES, c) : nullptr;
      if (simple) {
        out->push_back(VALUES[simple - NAMES]);
      } else if (c == 'x' && i + 2 < s.size() && hexDigit(s[i + 1]) >= 0 && hexDigit(s[i + 2]) >= 0) {
        out->push_back(hexDigit(s[i + 1]) << 4 | hexDigit(s[i + 2]));
        i += 2;
      } else if (c >= '0' && c <= '7') {
        int v = c - '0';
        for (int n = 0; n < 2 && i + 1 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '7'; n++) v = v * 8 + s[++i] - '0';
        out->push_back(v);
      } else {
        fail(pos, "bad escape sequence");
      }
    }
  }

  Expr* newExpr(ExprKind kind, Pos pos) {
    Expr* e = file_.arena.make<Expr>();
    e->kind = kind;
    e->pos = pos;
    return e;
  }

  // Comma separated expressions up to `close`, optionally with labels
  Expr* arguments(char close, bool labels) {
    Expr *first = nullptr, **tail = &first;
    while (!accept(close)) {
      sv label;
      if (labels && at(T_NAME)) {
        Token name = tok_;
        Pos p = p_;
        next();
        if (acceptOp("=")) {
          label = name.text;
        } else {
          tok_ = name;
          p_ = p;
        }
      }
      *tail = expression();
      (*tail)->label = label;
      tail = &(*tail)->next;
      if (!at(close)) expect(',');
    }
    return first;
  }

  Expr* expression() {
    Nested guard(tok_.text.data(), MAX_NESTING);
    Token t = tok_;
    Pos pos = t.text.data();
    Expr* e;
    if (acceptOp("-")) {
      Token v = tok_;
      e = newExpr(at(T_INT) ? E_NEGATIVE : E_FLOAT, pos);
      if (accept(T_INT)) e->num = integer(v.text);
      else if (accept(T_FLOAT)) e->real = -real(v.text);
      else if (acceptName("inf")) e->real = -HUGE_VAL;
      else expected("a number");
    } else if (acceptOp(".")) {
      e = newExpr(E_ABSOLUTE, pos);
      e->text = expectName();
    } else if (accept(T_INT)) {
      e = newExpr(E_INT, pos);
      e->num = integer(t.text);
    } else if (accept(T_FLOAT)) {
      e = newExpr(E_FLOAT, pos);
      e->real = real(t.text);
    } else if (at(T_STRING) || at(T_LINE)) {
      e = newExpr(E_STRING, pos);
      e->text = string();
    } else if (accept(T_DATA)) {
      e = newExpr(E_DATA, pos);
      std::string s;
      decode(t, &s);
      e->text = file_.arena.copy(s);
    } else if (accept('[')) {
      e = newExpr(E_LIST, pos);
      e->args = arguments(']', false);
    } else if (accept('(')) {
      Expr* args = arguments(')', true);
      if (args && !args->next && args->label.empty()) {
        e = args;
      } else {
        e = newExpr(E_TUPLE, pos);
        e->args = args;
      }
    } else {
      e = newExpr(E_NAME, pos);
      e->text = expectName();
      bool embed = e->text == "embed";
      if (at(T_STRING) && (embed || e->text == "import")) {
        Pos at = tok_.text.data();
        sv target = string();
        if (target.empty()) fail(at, "expected the name of a file");
        e->file = import(file_, target, at, embed);
        e->kind = embed ? E_EMBED : E_IMPORT;
        if (embed) e->text = sv(e->file->text.get(), e->file->size);
      }
    }
    for (int n = 0; atOp(".") || at('('); n++) {
      if (n == MAX_NESTING) fail(pos, "nested too deeply");
      Expr* outer = newExpr(at('(') ? E_APPLY : E_MEMBER, pos);
      outer->base = e;
      if (accept('(')) {
        outer->args = arguments(')', true);
      } else {
        next();
        outer->text = expectName();
      }
      e = outer;
    }
    return e;
  }

  sv string() {  // adjacent literals are concatenated
    std::string s;
    for (Token t = tok_; accept(T_STRING) || accept(T_LINE); t = tok_) decode(t, &s);
    return file_.arena.copy(s);
  }

  void annotations(Decl* d) {
    if (!atOp("$")) return;
    Annotation** tail = d == body_ && tail_ ? tail_ : &d->annotations;
    while (*tail) tail = &(*tail)->next;
    while (acceptOp("$")) {
      Expr* e = expression();
      Annotation* a = *tail = file_.arena.make<Annotation>();
      tail = &a->next;
      a->name = e;
      if (e->kind != E_APPLY) continue;
      a->name = e->base;
      a->value = e->args;
      if (!e->args || e->args->next || !e->args->label.empty()) {
        e->kind = E_TUPLE;
        a->value = e;
      }
    }
    if (d == body_) tail_ = tail;
  }

  void uniqueId(Decl* d) {
    if (!acceptOp("@")) return;
    Token t = tok_;
    if (!accept(T_INT)) expected("an id");
    uint64_t id = integer(t.text);
    if (id >> 63 == 0) fail(t.text.data(), "Invalid ID.  Please generate a new one with 'capnpc -i'.");
    if (d->id) fail(t.text.data(), "File can only have one ID.");
    d->id = id;
  }

  void ordinal(Decl* d) {
    expectOp("@");
    Token t = tok_;
    if (!accept(T_INT)) expected("an ordinal");
    uint64_t v = integer(t.text);
    if (v > 65535) fail(t.text.data(), "Ordinals cannot be greater than 65535.");
    d->ordinal = v;
    d->ordinalPos = t.text.data();
  }

  void addToScope(Decl* d) {
    char c = d->name.empty() ? 0 : d->name[0];
    char like = d->kind == STRUCT_ || d->kind == ENUM_ ? 'A' : 'a';
    if (d->kind == USING) {
      const Expr* e = d->type;
      while (e->kind == E_APPLY) e = e->base;
      bool named = e->kind == E_NAME || e->kind == E_ABSOLUTE || e->kind == E_MEMBER;
      like = named && e->text[0] >= 'a' && e->text[0] <= 'z' ? 'a' : 'A';
    }
    if (c && like == 'A' && !(c >= 'A' && c <= 'Z')) fail(d->pos, "Type names must begin with a capital letter.");
    if (c && like == 'a' && !(c >= 'a' && c <= 'z')) fail(d->pos, "Non-type names must begin with a lower-case letter.");
    if (d->name.find('_') != sv::npos) fail(d->pos, "Declaration names must not contain underscores.");
    lastPos = d->pos;
    if (file_.names.insert(d)) {
      fail(d->pos, c ? quote(d->name) + " is already defined in this scope." : "An unnamed union is already defined in this scope.");
    }
  }

  void statement(Decl* parent) {
    if (parent->kind == FILE_ && atOp("@")) {
      uniqueId(parent);
      return expect(';');
    }
    if (parent->kind == FILE_ && atOp("$")) {
      annotations(parent);
      return expect(';');
    }

    Decl* d = file_.arena.make<Decl>();
    d->file = &file_;
    d->pos = tok_.text.data();
    d->parent = parent;
    d->scope = parent->kind == UNION && parent->name.empty() ? parent->scope : parent;
    d->ordinal = -1;
    d->depth = parent->depth + 1;
    if (d->depth > MAX_NESTING) fail(d->pos, "nested too deeply");
    d->name = expectName();
    (parent->last ? parent->last->next : parent->first) = d;
    parent->last = d;

    if (parent->kind == ENUM_) {
      d->kind = ENUMERANT;
      ordinal(d);
    } else if (parent->kind != FILE_ && (atOp("@") || atOp(":"))) {
      member(d);
    } else if (d->name == "union" && at('{') && parent->kind != FILE_) {
      if (parent->kind == UNION) fail(d->pos, "Unions cannot contain unnamed unions.");
      d->kind = UNION;
      d->name = sv();
    } else if (parent->isMember()) {
      fail(d->pos, "This kind of declaration doesn't belong here.");
    } else {
      node(d);
    }
    annotations(d);
    addToScope(d);
    d->brand = d->isMember() ? d->scope->brand : d->nparams ? inherited(d) : parent->brand;
    if (d->kind == STRUCT_ || d->kind == ENUM_) {
      d->body = tok_.text.data() + 1;
      if (!at('{')) expect('{');
      skipBlock(d->body - 1);
    } else if (d->kind == UNION || d->kind == GROUP_) {
      expect('{');
      while (!accept('}')) statement(d);
    } else {
      expect(';');
    }
  }

  Brand* inherited(Decl* d) {
    Brand* b = file_.arena.make<Brand>();
    *b = {d, true, nullptr, d->parent->brand, 0};
    return b;
  }

  void member(Decl* d) {
    bool exclaimed = false;
    if (atOp("@")) {
      ordinal(d);
      exclaimed = acceptOp("!");
    }
    expectOp(":");
    if (acceptName("union")) {
      d->kind = UNION;
      if (d->ordinal >= 0 && !exclaimed) fail(d->ordinalPos, "Unions do not need an ordinal. Write '@N!' if this is an old protocol.");
    } else if (acceptName("group")) {
      d->kind = GROUP_;
      if (d->ordinal >= 0) fail(d->ordinalPos, "Groups cannot have an ordinal.");
    } else {
      d->kind = FIELD;
      if (d->ordinal < 0 || exclaimed) fail(d->pos, "Fields must have an ordinal, e.g. 'name @0 :Type'.");
      d->type = expression();
      if (acceptOp("=")) d->value = expression();
    }
  }

  void node(Decl* d) {
    sv keyword = d->name;
    if (keyword == "using") {
      d->kind = USING;
      d->type = expression();
      if (d->type->kind == E_NAME && acceptOp("=")) {
        d->pos = d->type->pos;
        d->name = d->type->text;
        d->type = expression();
      } else if (d->type->kind == E_MEMBER) {
        d->name = d->type->text;
      } else {
        fail(d->pos, "'using' declaration without '=' must specify a named declaration from a different scope.");
      }
      return;
    }
    if (keyword == "struct") d->kind = STRUCT_;
    else if (keyword == "enum") d->kind = ENUM_;
    else if (keyword == "const") d->kind = CONST;
    else if (keyword == "annotation") d->kind = ANNOTATION;
    else if (keyword == "interface") fail(d->pos, "interfaces are not supported");
    else fail(d->pos, "Parse error: expected a declaration, got " + quote(keyword));
    d->pos = tok_.text.data();
    d->name = expectName();
    uniqueId(d);
    if (d->kind == STRUCT_ && accept('(')) {
      Expr** tail = &d->params;
      while (!accept(')')) {
        Expr* e = *tail = newExpr(E_NAME, tok_.text.data());
        e->text = expectName();
        tail = &e->next;
        if (++d->nparams > 65535) fail(e->pos, "Too many generic parameters.");
        if (!at(')')) expect(',');
      }
    } else if (d->kind == ANNOTATION) {
      expect('(');
      while (!accept(')')) {
        Token t = tok_;
        uint32_t mask = acceptOp("*") ? 0xfff : 0;
        if (!mask) expectName();
        for (uint32_t i = 0; i < 12; i++) if (t.text == TARGETS[i]) mask = 1 << i;
        if (!mask) fail(t.text.data(), "Not a valid annotation target.");
        if (d->targets & mask) fail(t.text.data(), "Duplicate target specification.");
        d->targets |= mask;
        if (!at(')')) expect(',');
      }
    }
    if (d->kind == CONST || d->kind == ANNOTATION) {
      expectOp(":");
      d->type = expression();
    }
    if (d->kind == CONST) {
      expectOp("=");
      d->value = expression();
    }
  }

  File& file_;
  Pos p_, end_;
  Token tok_ = {};
  Decl* body_;                  // what's being parsed
  Annotation** tail_ = nullptr;  // the end of its annotations
};

void ensureParsed(Decl* d) {
  if (d->kind != FILE_ && d->kind != STRUCT_ && d->kind != ENUM_) return;
  once(d->parsed, d, [&] { Parser parser(d); });
}

// ***** types *****

Arena types;  // and brands
Type builtins[19];

Brand* newBrand(Brand b) {
  b.depth = b.parent ? b.parent->depth : 0;
  for (uint32_t i = 0; b.args && i < b.scope->nparams; i++) b.depth = std::max(b.depth, b.args[i]->depth);
  return &(*types.make<Brand>() = b);
}

Type* newType(Type t) {
  t.info = nullptr;
  t.depth = 1 + std::max(t.elem ? t.elem->depth : 0, t.brand ? t.brand->depth : 0);
  if (t.depth > MAX_NESTING) throw "type is nested too deeply";
  return &(*types.make<Type>() = t);
}

Brand* popTo(Brand* b, const Decl* scope) {  // drop what does not enclose `scope`
  for (; b; b = b->parent) {
    for (const Decl* s = scope; s; s = s->parent) if (s == b->scope) return b;
  }
  return nullptr;
}

Type* parameter(Decl* scope, uint32_t index, Brand* context) {
  Brand* b = popTo(context, scope);
  if (b && b->scope == scope && !b->inherit) return b->args ? b->args[index] : &builtins[15];
  return newType({ANYPTR, ANY_PARAMETER, (uint16_t)index, scope, nullptr, nullptr, 0, nullptr});
}

Brand* substitute(Brand* b, Brand* context);
Type* substitute(Type* t, Brand* context) {  // see bind()
  if (!context) return t;
  if (t->kind == ANYPTR && t->any == ANY_PARAMETER) return parameter(t->node, t->index, context);
  if (!t->brand && !t->elem) return t;
  Type r = *t;
  if (r.elem) r.elem = substitute(r.elem, context);
  r.brand = substitute(r.brand, context);
  return r.elem == t->elem && r.brand == t->brand ? t : newType(r);
}
Brand* substitute(Brand* b, Brand* context) {
  if (!b) return b;
  Brand r = *b;
  r.parent = substitute(b->parent, context);
  if (b->inherit) {
    Brand* c = popTo(context, b->scope);
    if (c && c->scope == b->scope) {
      r.inherit = c->inherit;
      r.args = c->args;
    }
  } else if (b->args) {
    r.args = (Type**)types.bytes(b->scope->nparams * sizeof(Type*));
    for (uint32_t i = 0; i < b->scope->nparams; i++) r.args[i] = substitute(b->args[i], context);
  }
  return newBrand(r);
}

bool same(const Type* a, const Type* b);
bool same(const Brand* a, const Brand* b) {  // of the same node, so they have the same scopes
  for (; a && b; a = a->parent, b = b->parent) {
    if (a->inherit != b->inherit || !a->args != !b->args) return false;
    for (uint32_t i = 0; a->args && i < a->scope->nparams; i++) if (!same(a->args[i], b->args[i])) return false;
  }
  return true;
}
bool same(const Type* a, const Type* b) {
  if (a == b) return true;
  step(10);
  if (a->kind != b->kind || a->any != b->any || a->index != b->index || a->node != b->node) return false;
  return (!a->elem || same(a->elem, b->elem)) && same(a->brand, b->brand);
}

Type* resolve(Expr* e, Decl* scope);

Type* aliased(Decl* d) {  // what a USING refers to
  if (!d->resolved) d->resolved = resolve(d->type, d->parent);
  return d->resolved;
}

Type* member(Decl* scope, sv name, Brand* context) {
  ensureParsed(scope);
  Decl* d = scope->file->names.find(scope, name);
  if (!d || !(d->isNode() || d->kind == USING)) return nullptr;
  context = popTo(context, scope);
  if (d->kind == USING) return substitute(aliased(d), context);
  uint8_t kind = d->kind == STRUCT_ ? uint8_t(STRUCT) : d->kind == ENUM_ ? uint8_t(ENUM) : d->kind == CONST ? uint8_t(R_CONST) : uint8_t(R_ANNOTATION);
  if (d->nparams) context = newBrand({d, false, nullptr, context, 0});
  return newType({kind, 0, 0, d, context, nullptr, 0, nullptr});
}

Type* lookup(Expr* e, Decl* scope) {
  Decl* node = scope;
  while (!node->isNode()) node = node->parent;
  for (Decl* s = node; s; s = s->parent) {
    if (Type* t = member(s, e->text, node->brand)) return t;
    uint32_t i = 0;
    for (Expr* p = s->params; p; p = p->next, i++) if (p->text == e->text) return parameter(s, i, node->brand);
  }
  for (size_t i = 0; i < sizeof(BUILTINS) / sizeof(*BUILTINS); i++) if (BUILTINS[i] == e->text) return &builtins[i];
  fail(e->pos, "Not defined: " + std::string(e->text));
}

Type* resolveType(Expr* e, Decl* scope) {
  Type* t = resolve(e, scope);
  if (t->kind > ANYPTR) fail(e->pos, "This is not a type.");
  if (t->kind == LIST && !t->elem) fail(e->pos, "'List' requires exactly one parameter.");
  return t;
}

Type* apply(Expr* e, Type* base, Decl* scope) {
  Type r = *base;
  uint32_t want = base->kind == LIST ? 1 : base->kind == STRUCT ? base->node->nparams : 0, n = 0;
  for (Expr* a = e->args; a; a = a->next, n++) if (!a->label.empty()) fail(a->pos, "Named parameter not allowed here.");
  if (!want) fail(e->pos, "Declaration does not accept generic parameters.");
  if (n != want) fail(e->pos, n > want ? "Too many generic parameters." : "Not enough generic parameters.");
  if (base->elem || (base->kind != LIST && base->brand->args)) fail(e->pos, "Double-application of generic parameters.");
  if (base->kind == LIST) {
    r.elem = resolveType(e->args, scope);
    if (r.elem->kind == ANYPTR && (r.elem->any == ANY_KIND || r.elem->any == ANY_STRUCT || r.elem->any == ANY_PARAMETER)) {
      fail(e->pos, "'List(AnyPointer)' and 'List(AnyStruct)' are not supported.");
    }
  } else {
    Type** args = (Type**)types.bytes(n * sizeof(Type*));
    n = 0;
    for (Expr* a = e->args; a; a = a->next) {
      Type* t = args[n++] = resolveType(a, scope);
      if (lgSize(t->kind) != -2 || (t->kind == ANYPTR && t->any != ANY_KIND && t->any != ANY_PARAMETER)) {
        fail(a->pos, "Only pointer types can be used as generic parameters.");
      }
    }
    r.brand = newBrand({base->node, false, args, base->brand->parent, 0});
  }
  return newType(r);
}

Type* resolve(Expr* e, Decl* scope) {
  Nested guard(e->pos, MAX_RECURSION);
  switch (e->kind) {
    case E_NAME:
      return lookup(e, scope);
    case E_ABSOLUTE: {
      Type* t = member(scope->file->root, e->text, nullptr);
      if (!t) fail(e->pos, "Not defined: " + std::string(e->text));
      return t;
    }
    case E_IMPORT:
      return newType({R_FILE, 0, 0, e->file->root, nullptr, nullptr, 0, nullptr});
    case E_MEMBER: {
      Type* base = resolve(e->base, scope);
      Type* t = base->node && base->any != ANY_PARAMETER ? member(base->node, e->text, base->brand) : nullptr;
      if (!t) fail(e->pos, "No member named " + quote(e->text) + ".");
      return t;
    }
    case E_APPLY:
      return apply(e, resolve(e->base, scope), scope);
    default:
      fail(e->pos, "Expected name.");
  }
}

Type* resolved(Decl* d) {
  if (!d->resolved) d->resolved = resolveType(d->type, d->kind == FIELD ? d->parent : d);
  return d->resolved;
}

// ***** structs and enums *****

class Layout {
 public:
  explicit Layout(Decl* d) {
    if (d->kind == ENUM_) {
      uint32_t codeOrder = 0;
      for (Decl* e = d->first; e; e = e->next) {
        e->codeOrder = codeOrder++;
        ordered_.push_back(e);
      }
      sortByOrdinal();
      for (Decl* e : ordered_) append(e, d);
      return;
    }

    groups_.push_back(d);
    uint32_t codeOrder = 0;
    collect(d, d, &top_, &codeOrder);
    sortByOrdinal();
    for (Decl* m : ordered_) {
      place(m);
      if (m->kind == UNION) {
        if (!m->layout->addDiscriminant()) fail(m->ordinalPos, "Union ordinal, if specified, must be greater than no more than one of its member ordinals.");
        continue;
      }
      int lg = lgSize(resolved(m)->kind);
      lastPos = m->pos;
      if (lg == -1) m->space->addVoid();
      else m->offset = lg == -2 ? m->space->addPointer() : m->space->addData(lg);
    }
    for (Decl* g : groups_) {
      if (g->layout) {
        g->layout->addDiscriminant();
        g->discOffset = g->layout->discOffset;
        g->layout = nullptr;
      }
    }
    if (top_.words > 65535 || top_.pointers > 65535) fail(d->pos, "Struct is too large.");
    for (Decl* g : groups_) {
      g->dataWords = top_.words;
      g->pointers = top_.pointers;
      g->laidOut = DONE;
    }
  }

 private:
  // Ordinals must be 0, 1, 2, ...
  void sortByOrdinal() {
    std::vector<Decl*> sorted(ordered_.size());
    Decl* beyond = nullptr;
    for (Decl* d : ordered_) {
      if ((size_t)d->ordinal >= sorted.size()) {
        if (!beyond || d->ordinal < beyond->ordinal) beyond = d;
        continue;
      }
      if (sorted[d->ordinal]) fail(d->ordinalPos, "Duplicate ordinal number.");
      sorted[d->ordinal] = d;
    }
    if (beyond) {
      size_t hole = std::find(sorted.begin(), sorted.end(), nullptr) - sorted.begin();
      fail(beyond->ordinalPos, "Skipped ordinal @" + std::to_string(hole) + ".  Ordinals must be sequential with no holes.");
    }
    ordered_.swap(sorted);
  }

  void append(Decl* d, Decl* to) {
    d->placed = true;
    d->index = to->nfields++;
    (to->lastField ? to->lastField->nextField : to->fields) = d;
    to->lastField = d;
  }

  // Finds the members of `d`, which may be an unnamed union in `into`.
  void collect(Decl* d, Decl* into, Space* space, uint32_t* codeOrder) {
    uint32_t count = 0;
    for (Decl* m = d->first; m; m = m->next) {
      if (!m->isMember()) continue;
      count++;
      Space* s = space;
      if (d->kind == UNION) s = &members_.emplace_back(*into->layout);
      if (m->ordinal >= 0) ordered_.push_back(m);
      if (m->kind == UNION && m->name.empty()) {
        into->layout = &unions_.emplace_back(*s);
        collect(m, into, nullptr, codeOrder);
        continue;
      }
      m->codeOrder = (*codeOrder)++;
      m->space = s;
      if (m->kind == FIELD) continue;
      groups_.push_back(m);
      if (m->kind == UNION) m->layout = &unions_.emplace_back(*s);
      uint32_t subOrder = 0;
      collect(m, m, s, &subOrder);
    }
    if (d->kind == UNION && count < 2) fail(d->pos, "Union must have at least two members.");
    if (d->kind == GROUP_ && !count) fail(d->pos, "Group must have at least one member.");
  }

  // Fields are listed, and their discriminants numbered, by the lowest ordinal in them.
  void place(Decl* m) {
    if (m->placed) return;
    if (m->scope->kind != STRUCT_) place(m->scope);
    m->disc = m->parent->kind == UNION ? m->scope->nunion++ : NO_DISC;
    append(m, m->scope);
  }

  Top top_;
  std::vector<Decl*> ordered_, groups_;
  std::deque<Union> unions_;
  std::deque<Member> members_;
};

void ensureLaidOut(Decl* d) {
  if (d->laidOut == DONE) return;
  while (d->kind == UNION || d->kind == GROUP_) d = d->parent;
  if (d->kind != STRUCT_ && d->kind != ENUM_) return;
  ensureParsed(d);
  once(d->laidOut, d, [&] { Layout layout(d); });
}

// ***** values *****

class Values {
 public:
  explicit Values(Segment& out) : out_(out) {}

  // Writes the value of `e`, which must be of type t: pointers to `ptr`, or for structs to `body` if that is given. Returns the bits of others.
  uint64_t build(Expr* e, Decl* scope, Type* t, uint32_t ptr, uint32_t body = 0) {
    Nested guard(e->pos, MAX_RECURSION);
    step(30);
    if (t->kind == ANYPTR && t->any == ANY_PARAMETER) {
      fail(e->pos, "Cannot interpret value because the type is a generic type parameter which is not yet bound.");
    }
    if (t->node) ensureLaidOut(t->node);
    Decl* outer = scope_;
    Value v = infer(e, scope, t);
    scope_ = scope;
    uint64_t bits = 0;
    Decl* first = t->kind == STRUCT ? t->node->fields : nullptr;
    if (matches(v, t, e->pos)) {
      bits = storeValue(v, t, ptr, body);
    } else if (first) {
      if (!body) body = out_.newStruct(ptr, t->node->dataWords, t->node->pointers);
      fillFirst(v, first, t->brand, body);
    } else {
      fail(e->pos, "Type mismatch.");
    }
    scope_ = outer;
    return bits;
  }

 private:
  // What `e` is, given that a value of type `want` is needed.
  Value infer(Expr* e, Decl* scope, Type* want) {
    switch (e->kind) {
      case E_INT:
        return {UINT64, e->num, 0, nullptr, e, nullptr};
      case E_NEGATIVE:
        if (e->num > 1ull << 63) fail(e->pos, "Integer is too big to be negative.");
        return {uint8_t(e->num ? INT64 : UINT64), 0 - e->num, 0, nullptr, e, nullptr};
      case E_FLOAT:
        return {FLOAT64, 0, e->real, nullptr, e, nullptr};
      case E_STRING:
      case E_EMBED:
        return {uint8_t(want->kind == DATA ? DATA : TEXT), 0, 0, nullptr, e, nullptr};
      case E_DATA:
        return {DATA, 0, 0, nullptr, e, nullptr};
      case E_LIST:
        if (want->kind != LIST) fail(e->pos, "Type mismatch: did not expect a list.");
        return {LIST, 0, 0, want, e, nullptr};
      case E_TUPLE:
        if (want->kind != STRUCT) fail(e->pos, "Type mismatch: did not expect a struct.");
        return {STRUCT, 0, 0, want, e, nullptr};
      case E_NAME:
        if (want->kind == ENUM) {
          if (Decl* d = want->node->file->names.find(want->node, e->text)) return {ENUM, (uint64_t)d->ordinal, 0, want, e, nullptr};
        } else {
          if (e->text == "void") return {VOID, 0, 0, nullptr, e, nullptr};
          if (e->text == "true" || e->text == "false") return {BOOL, e->text == "true", 0, nullptr, e, nullptr};
          if (e->text == "inf") return {FLOAT64, 0, HUGE_VAL, nullptr, e, nullptr};
          if (e->text == "nan") return {FLOAT64, 0, __builtin_nan(""), nullptr, e, nullptr};
        }
        break;
      default:
        break;
    }

    Type* ref = resolve(e, scope);
    if (ref->kind != R_CONST) fail(e->pos, "This does not refer to a constant.");
    if (e->kind == E_NAME) fail(e->pos, "Constant names must be qualified to avoid confusion, e.g. '." + std::string(e->text) + "'.");
    Decl* c = ref->node;
    Type* t = substitute(resolved(c), ref->brand);
    if (lgSize(t->kind) == -2) return {t->kind, 0, 0, t, c->value, c};
    uint64_t bits = build(c->value, c, t, 0);
    switch (t->kind) {
      case FLOAT32: return {FLOAT64, 0, load<float>(&bits), nullptr, e, nullptr};
      case FLOAT64: return {FLOAT64, 0, load<double>(&bits), nullptr, e, nullptr};
      case INT8: case INT16: case INT32: case INT64: return {uint8_t(int64_t(bits) < 0 ? INT64 : UINT64), bits, 0, nullptr, e, nullptr};
      case UINT8: case UINT16: case UINT32: return {UINT64, bits, 0, nullptr, e, nullptr};
      default: return {t->kind, bits, 0, t, e, nullptr};
    }
  }

  bool matches(const Value& v, const Type* t, Pos pos) {
    bool isFloat = t->kind == FLOAT32 || t->kind == FLOAT64;
    switch (v.kind) {
      case INT64:
      case UINT64: {
        if (isFloat) return true;
        if (t->kind < INT8 || t->kind > UINT64) return false;
        bool isSigned = t->kind <= INT64;
        int bits = 1 << lgSize(t->kind);
        bool ok = v.kind == INT64 ? isSigned && int64_t(v.bits) >= INT64_MIN >> (64 - bits) : v.bits <= ~0ull >> (64 - bits + isSigned);
        if (!ok) fail(pos, "Integer value out of range.");
        return true;
      }
      case FLOAT64: return isFloat;
      case LIST: return t->kind == ANYPTR ? t->any == ANY_KIND || t->any == ANY_LIST : same(v.type, t);
      case STRUCT: return t->kind == ANYPTR ? t->any == ANY_KIND || t->any == ANY_STRUCT : same(v.type, t);
      case ENUM: return same(v.type, t);
      case ANYPTR: return false;
      default: return v.kind == t->kind;
    }
  }

  uint64_t storeValue(const Value& v, Type* t, uint32_t ptr, uint32_t body) {  // v matches t
    if (v.scope) return build(v.expr, v.scope, v.type, ptr, body);
    uint64_t bits = v.bits;
    switch (v.kind) {
      case INT64:
      case UINT64:
      case FLOAT64:
        if (t->kind == FLOAT32) {
          float f = v.kind == FLOAT64 ? (float)v.real : v.kind == INT64 ? (float)int64_t(v.bits) : (float)v.bits;
          bits = load<uint32_t>(&f);
        } else if (t->kind == FLOAT64) {
          double f = v.kind == FLOAT64 ? v.real : v.kind == INT64 ? (double)int64_t(v.bits) : (double)v.bits;
          bits = load<uint64_t>(&f);
        }
        return bits;
      case TEXT:
      case DATA:
        out_.blob(ptr, v.expr->text, v.kind == TEXT);
        return 0;
      case LIST:
        buildList(v.expr, t->elem, ptr);
        return 0;
      case STRUCT:
        ensureLaidOut(t->node);
        if (!body) body = out_.newStruct(ptr, t->node->dataWords, t->node->pointers);
        fill(v.expr, scope_, t->node, t->brand, body);
        return 0;
      default:
        return bits;
    }
  }

  void buildList(Expr* list, Type* elem, uint32_t ptr) {
    uint32_t count = 0;
    for (Expr* e = list->args; e; e = e->next) count++;
    int lg = lgSize(elem->kind);
    if (elem->kind == STRUCT) {
      ensureLaidOut(elem->node);
      uint32_t data = elem->node->dataWords, pointers = elem->node->pointers;
      uint32_t at = out_.newStructList(ptr, count, data, pointers);
      for (Expr* e = list->args; e; e = e->next, at += data + pointers) build(e, scope_, elem, 0, at);
    } else if (lg == -2) {
      uint32_t at = out_.newList(ptr, 6, count, count);
      for (Expr* e = list->args; e; e = e->next) build(e, scope_, elem, at++);
    } else {
      uint32_t at = out_.newList(ptr, lg == -1 ? 0 : lg == 0 ? 1 : lg - 1, count, lg == -1 ? 0 : ((size_t(count) << lg) + 63) / 64), i = 0;
      for (Expr* e = list->args; e; e = e->next) {
        uint64_t bits = build(e, scope_, elem, 0);
        if (lg >= 0) out_.setBits(at, lg, i++, bits);
      }
    }
  }

  void setDiscriminant(Decl* f, uint32_t body) {
    if (f->disc != NO_DISC) out_.set<uint16_t>(body, f->scope->discOffset, f->disc);
  }

  void setScalar(Decl* f, uint32_t body, uint64_t bits) {
    int lg = lgSize(f->resolved->kind);
    if (f->value) bits ^= build(f->value, f->parent, f->resolved, 0);
    if (lg >= 0) out_.setBits(body, lg, f->offset, bits);
  }

  // Gives a struct or group, whose `first` field this is, the value of that field.
  void fillFirst(const Value& v, Decl* first, Brand* brand, uint32_t body) {
    Type* t = first->kind == FIELD ? substitute(first->resolved, brand) : nullptr;
    if (!t || !matches(v, t, v.expr->pos)) fail(v.expr->pos, "Type mismatch.");
    setDiscriminant(first, body);
    bool pointer = lgSize(t->kind) == -2;
    uint64_t bits = storeValue(v, t, pointer ? pointerAt(first, body) : 0, 0);
    if (!pointer) setScalar(first, body, bits);
  }

  static uint32_t pointerAt(Decl* f, uint32_t body) { return body + f->scope->dataWords + f->offset; }

  void fill(Expr* tuple, Decl* scope, Decl* node, Brand* brand, uint32_t body) {
    Nested guard(tuple->pos, MAX_RECURSION);
    for (Expr* e = tuple->args; e; e = e->next) {
      if (e->label.empty()) fail(e->pos, "Missing field name.");
      Decl* f = node->file->names.find(node, e->label);
      if (!f || !f->isMember()) fail(e->label.data(), "Struct has no field named " + quote(e->label) + ".");
      setDiscriminant(f, body);
      if (f->kind == FIELD) {
        Type* t = substitute(f->resolved, brand);
        if (lgSize(t->kind) == -2) build(e, scope, t, pointerAt(f, body));
        else setScalar(f, body, build(e, scope, t, 0));
      } else if (e->kind == E_TUPLE) {
        fill(e, scope, f, brand, body);
      } else {
        Type group{GROUP, 0, 0, f, brand, nullptr, 0, nullptr};
        fillFirst(infer(e, scope, &group), f->fields, brand, body);
      }
    }
  }

  Segment& out_;
  Decl* scope_ = nullptr;  // of the value being built
};

// ***** nodes *****

class NodeWriter {
 public:
  Segment out;

  void write(Decl* d) {
    ensureParsed(d);
    ensureLaidOut(d);
    const uint32_t at = out.newStruct(0, 5, 6), ptr = at + 5;
    std::string display = displayName(d);
    out.set<uint64_t>(at, 0, idOf(d));
    out.blob(ptr, display, true);
    out.set<uint32_t>(at, 2, prefixLength(d, display));
    if (d->scope) out.set<uint64_t>(at, 2, idOf(d->scope));
    out.set<uint8_t>(at, 36, d->brand != nullptr);

    if (d->nparams) {
      uint32_t p = out.newStructList(ptr + 5, d->nparams, 0, 1);
      for (Expr* e = d->params; e; e = e->next) out.blob(p++, e->text, true);
    }
    if (d->isNode()) {
      uint32_t count = 0;
      for (Decl* c = d->first; c; c = c->next) count += c->isNode();
      uint32_t n = out.newStructList(ptr + 1, count, 1, 1);
      for (Decl* c = d->first; c; c = c->next) {
        if (!c->isNode()) continue;
        out.set<uint64_t>(n, 0, idOf(c));
        out.blob(n + 1, c->name, true);
        n += 2;
      }
      annotations(ptr + 2, d->annotations, d->kind, d);
    }

    const bool isStruct = d->kind == STRUCT_ || d->kind == GROUP_ || d->kind == UNION;
    out.set<uint16_t>(at, 6, isStruct ? 1 : d->kind == ENUM_ ? 2 : d->kind == CONST ? 4 : d->kind == ANNOTATION ? 5 : 0);
    if (isStruct) {
      out.set<uint16_t>(at, 7, d->dataWords);
      out.set<uint16_t>(at, 12, d->pointers);
      out.set<uint16_t>(at, 13, 7);  // inlineComposite
      out.set<uint8_t>(at, 28, d->kind != STRUCT_);
      out.set<uint16_t>(at, 15, d->nunion);
      out.set<uint32_t>(at, 8, d->discOffset);
      uint32_t f = d->nfields ? out.newStructList(ptr + 3, d->nfields, 3, 4) : 0;
      for (Decl* m = d->fields; m; m = m->nextField, f += 7) field(f, m);
    } else if (d->kind == ENUM_) {
      uint32_t e = out.newStructList(ptr + 3, d->nfields, 1, 2);
      for (Decl* m = d->fields; m; m = m->nextField, e += 3) {
        out.blob(e + 1, m->name, true);
        out.set<uint16_t>(e, 0, m->codeOrder);
        annotations(e + 2, m->annotations, ENUMERANT, d);
      }
    } else if (d->type) {
      if (d->kind == ANNOTATION) out.set<uint16_t>(at, 7, d->targets);
      type(ptr + 3, resolved(d));
      if (d->kind == CONST) value(ptr + 4, d->resolved, d->value, d);
    }
  }

 private:
  static uint32_t prefixLength(const Decl* d, const std::string& display) {
    if (!d->isNode()) return display.size() - d->name.size();
    size_t dot = display.rfind('.'), colon = display.rfind(':');
    return colon != display.npos && (dot == display.npos || colon > dot) ? colon + 1 : dot + 1;  // npos + 1 == 0
  }

  void type(uint32_t ptr, const Type* t) {
    uint32_t at = out.newStruct(ptr, 3, 1);
    out.set<uint16_t>(at, 0, t->kind);
    if (t->kind == LIST) {
      type(at + 3, t->elem);
    } else if (t->kind == ANYPTR) {
      bool param = t->any == ANY_PARAMETER;
      out.set<uint16_t>(at, 4, param);
      out.set<uint16_t>(at, 5, param ? t->index : t->any);
      if (param) out.set<uint64_t>(at, 2, idOf(t->node));
    } else if (t->node) {
      out.set<uint64_t>(at, 1, idOf(t->node));
      brand(at + 3, t->brand);
    }
  }

  void brand(uint32_t ptr, const Brand* first) {
    uint32_t count = 0;
    for (const Brand* b = first; b; b = b->parent) count += b->inherit || b->args;
    if (!count) return;
    uint32_t at = out.newStructList(out.newStruct(ptr, 0, 1), count, 2, 1);
    for (const Brand* b = first; b; b = b->parent) {
      if (!b->inherit && !b->args) continue;
      out.set<uint64_t>(at, 0, idOf(b->scope));
      out.set<uint16_t>(at, 4, b->inherit);
      if (b->args) {
        uint32_t binding = out.newStructList(at + 2, b->scope->nparams, 1, 1);
        for (uint32_t i = 0; i < b->scope->nparams; i++, binding += 2) {
          out.set<uint16_t>(binding, 0, 1);
          type(binding + 1, b->args[i]);
        }
      }
      at += 3;
    }
  }

  void value(uint32_t ptr, Type* t, Expr* e, Decl* scope) {
    uint32_t at = out.newStruct(ptr, 2, 1);
    out.set<uint16_t>(at, 0, t->kind);
    if (!e) return;
    uint64_t bits = Values(out).build(e, scope, t, at + 2);
    int lg = lgSize(t->kind);
    if (lg >= 0) out.setBits(at, lg, lg == 0 ? 16 : lg == 3 ? 2 : 1, bits);
  }

  void annotations(uint32_t ptr, const Annotation* first, DeclKind target, Decl* scope) {
    uint32_t count = 0;
    for (const Annotation* a = first; a; a = a->next) count++;
    if (!count) return;
    uint32_t at = out.newStructList(ptr, count, 1, 2);
    for (const Annotation* a = first; a; a = a->next, at += 3) {
      Type* ref = resolve(a->name, scope);
      if (ref->kind != R_ANNOTATION) fail(a->name->pos, "This is not an annotation.");
      if (!(ref->node->targets >> target & 1)) fail(a->name->pos, "This annotation cannot be applied to this kind of declaration.");
      Type* t = substitute(resolved(ref->node), ref->brand);
      if (!a->value && t->kind != VOID) fail(a->name->pos, "This annotation requires a value.");
      out.set<uint64_t>(at, 0, idOf(ref->node));
      out.newStruct(at + 2, 0, 1);  // upstream always has one here
      brand(at + 2, ref->brand);
      value(at + 1, t, a->value, scope);
    }
  }

  void field(uint32_t at, Decl* f) {
    out.blob(at + 3, f->name, true);
    out.set<uint16_t>(at, 0, f->codeOrder);
    out.set<uint16_t>(at, 1, f->disc ^ NO_DISC);
    annotations(at + 4, f->annotations, f->kind, f->parent);
    if (f->ordinal >= 0) {
      out.set<uint16_t>(at, 5, 1);
      out.set<uint16_t>(at, 6, f->ordinal);
    }
    if (f->kind != FIELD) {
      out.set<uint16_t>(at, 4, 1);
      out.set<uint64_t>(at, 2, idOf(f));
      return;
    }
    out.set<uint32_t>(at, 1, f->offset);
    out.set<uint8_t>(at, 16, f->value != nullptr);
    type(at + 5, f->resolved);
    value(at + 6, f->resolved, f->value, f->parent);
  }
};

void collectNodes(Decl* d, std::vector<Decl*>* out) {
  out->push_back(d);
  if (d->isNode()) {
    ensureParsed(d);
    for (Decl* c = d->first; c; c = c->next) {
      if (c->isNode()) collectNodes(c, out);
      else if (c->kind == USING) aliased(c);
    }
  }
  if (d->kind == ENUM_) return;
  ensureLaidOut(d);
  for (Decl* f = d->fields; f; f = f->nextField) if (f->kind != FIELD) collectNodes(f, out);
}

}  // namespace

// ***** the public functions *****

int lgSize(uint8_t kind) {
  switch (kind) {
    case VOID: return -1;
    case BOOL: return 0;
    case INT8: case UINT8: return 3;
    case INT16: case UINT16: case ENUM: return 4;
    case INT32: case UINT32: case FLOAT32: return 5;
    case INT64: case UINT64: case FLOAT64: return 6;
    default: return -2;
  }
}

uint64_t idOf(Decl* d) {
  if (d->id) return d->id;
  uint64_t parent = idOf(d->scope);
  std::string key((const char*)&parent, 8);
  uint16_t index = d->index;
  if (d->isNode()) key.append(d->name);
  else key.append((const char*)&index, 2);
  return d->id = md5Id(std::move(key)) | 1ull << 63;
}

std::string displayName(const Decl* d) {
  if (d->kind == FILE_) return d->file->display;
  return (displayName(d->scope) + (d->scope->kind == FILE_ ? ':' : '.')).append(d->name);
}

const std::string& pathOf(const Decl* file) { return file->file->path; }
std::vector<std::pair<Decl*, sv>> importsOf(const Decl* file) {
  std::vector<std::pair<Decl*, sv>> out;
  for (const File::Import& i : file->file->imports) if (i.file->root) out.emplace_back(i.file->root, i.target);
  return out;
}

Decl* load(const std::string& path, const std::vector<std::string>& importPaths) {
  for (uint8_t i = 0; i < 19; i++) builtins[i] = {std::min(i, uint8_t(ANYPTR)), 0, 0, nullptr, nullptr, nullptr, 1, nullptr};
  for (uint8_t i = 15; i < 19; i++) builtins[i].kind = ANYPTR, builtins[i].any = i - 15;
  return call([&] {
    size_t first = files.size();
    loads++;
    loading = true;
    struct Loaded { ~Loaded() { loading = false; } } loaded;
    try {
      File* f = open(path, path.substr(path.rfind('/') + 1), importPaths, false);
      if (!f) throw Error(path + ":1:1: error: cannot read file");
      for (size_t i = first; i < files.size(); i++) if (files[i]->root) ensureParsed(files[i]->root);  // this opens the imported files
      return f->root;
    } catch (const char* message) {
      try { fail(lastPos, message); } catch (...) { files.resize(first); throw; }
    } catch (...) {
      files.resize(first);  // nothing refers to them
      throw;
    }
  });
}

void parse(Decl* d) { call([&] { ensureParsed(d); }); }
void layOut(Decl* d) { call([&] { ensureLaidOut(d); }); }

Type* typeOf(Decl* d) { return call([&] { return resolved(d); }); }

uint64_t scalarValue(Decl* d) {
  return call([&] {
    Segment none;
    return Values(none).build(d->value, d->kind == FIELD ? d->parent : d, resolved(d), 0);
  });
}
std::vector<uint64_t> pointerValue(Decl* d) {
  return call([&] {
    Segment out;
    Values(out).build(d->value, d->kind == FIELD ? d->parent : d, resolved(d), 0);
    return std::move(out.words);
  });
}

Type* bind(Type* t, Brand* context) { return call([&] { return substitute(t, context); }); }
bool isUnbound(const Brand* b) {
  for (; b; b = b->parent) {
    for (uint32_t i = 0; b->args && i < b->scope->nparams; i++) if (b->args[i]->kind != ANYPTR) return false;
  }
  return true;
}
bool sameBindings(const Brand* a, const Brand* b) {
  return call([&] { return same(a, b); });
}

std::vector<uint64_t> node(Decl* d) {
  return call([&] {
    NodeWriter w;
    w.write(d);
    return std::move(w.out.words);
  });
}

std::vector<Decl*> allNodes(Decl* file, bool imports) {
  return call([&] {
    std::vector<Decl*> out;
    std::vector<File*> todo = {file->file};
    file->file->visited = ++visit;
    for (size_t i = 0; i < todo.size(); i++) {
      collectNodes(todo[i]->root, &out);
      if (!imports) break;
      for (File::Import& f : todo[i]->imports) {
        if (f.file->root && f.file->visited != visit) todo.push_back(f.file);
        f.file->visited = visit;
      }
    }
    std::vector<Decl*> sorted(out);
    std::sort(sorted.begin(), sorted.end(), [](Decl* a, Decl* b) { return idOf(a) < idOf(b); });
    for (size_t i = 1; i < sorted.size(); i++) {
      if (sorted[i]->id == sorted[i - 1]->id) fail(sorted[i]->pos, "Duplicate ID: " + displayName(sorted[i]) + " and " + displayName(sorted[i - 1]));
    }
    return out;
  });
}

static Decl* findStruct(Decl* scope, uint64_t id) {
  try {
    parse(scope);
  } catch (const Error&) {
    return nullptr;  // the others may be fine
  }
  for (Decl* d = scope->first; d; d = d->next) {
    if (d->kind != STRUCT_) continue;
    if (idOf(d) == id) return d;
    if (Decl* found = findStruct(d, id)) return found;
  }
  return nullptr;
}
Decl* findStruct(uint64_t id) {
  for (size_t i = files.size(); i-- > 0;) {  // the newest version
    if (Decl* found = files[i]->root ? findStruct(files[i]->root, id) : nullptr) return found;
  }
  return nullptr;
}

}  // namespace schema
