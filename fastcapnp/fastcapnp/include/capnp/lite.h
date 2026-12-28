// Cap'n Proto serialization runtime with the subset of capnproto's C++ API that openpilot uses. The API follows capnproto (MIT license,
// see LICENSE), the implementation is our own.
//
// Readers and builders are plain structs of raw pointers. The common case (pointer to a well-formed
// object in the same segment) is inlined; far pointers, nulls, schema upgrades and errors are handled
// out of line in lite.c++. All readers bounds-check against their segment, all loads allow unaligned input.
#pragma once

#include <kj/common.h>
#include <iterator>

static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "only little endian is supported");

namespace capnp {

using kj::uint;
using byte = kj::byte;
struct word { uint64_t content; };
struct Void { constexpr bool operator==(Void) const { return true; } };
inline constexpr Void VOID{};

template <typename T> struct List;
template <typename T> class Orphan;
namespace _ { struct RawSchema; }  // see raw-schema.h
struct AnyPointer;
struct AnyStruct;

namespace _ {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;

template <typename T> LITE_INLINE T load(const u8 *p) { T v; memcpy(&v, p, sizeof(T)); return v; }
template <typename T> LITE_INLINE void store(u8 *p, T v) { memcpy(p, &v, sizeof(T)); }
// Builders' memory is always aligned. A typed store lets the compiler assume it doesn't alias segment pointers and the like.
template <typename T> LITE_INLINE void storeAligned(u8 *p, T v) { *reinterpret_cast<T *>(p) = v; }
template <typename T, typename U> LITE_INLINE T bitCast(U v) { static_assert(sizeof(T) == sizeof(U)); T r; memcpy(&r, &v, sizeof(T)); return r; }
LITE_INLINE const u8 *at(const u8 *p, int64_t bytes) { return reinterpret_cast<const u8 *>(reinterpret_cast<uintptr_t>(p) + bytes); }

// ***** wire format *****
// A pointer is one little-endian word. Low 2 bits are the kind; for struct/list, bits 2-31 are the signed
// word offset from the end of the pointer to the object, so (int32(w) & ~3) * 2 is that offset in bytes.

enum Kind : u32 { STRUCT = 0, LIST = 1, FAR = 2, OTHER = 3 };
enum ElemSize : u8 { ES_VOID = 0, ES_BIT, ES_1, ES_2, ES_4, ES_8, ES_PTR, ES_STRUCT, ES_ANY /* not on the wire: accept whatever is there */ };
constexpr u8 ES_BYTES[] = {0, 0, 1, 2, 4, 8, 8, 0};

LITE_INLINE Kind kind(u64 w) { return Kind(w & 3); }
LITE_INLINE int64_t offset(u64 w) { return int64_t(int32_t(u32(w) & ~3u)) * 2; }
LITE_INLINE u32 dataWords(u64 w) { return u16(w >> 32); }
LITE_INLINE u32 ptrCount(u64 w) { return u16(w >> 48); }
LITE_INLINE ElemSize elemSize(u64 w) { return ElemSize((w >> 32) & 7); }
LITE_INLINE u32 elemCount(u64 w) { return u32(w >> 35); }
constexpr u64 structTag(u32 dw, u32 pc) { return u64(dw) << 32 | u64(pc) << 48; }
constexpr u64 listTag(ElemSize es, u32 n) { return LIST | u64(es) << 32 | u64(n) << 35; }
constexpr u64 EMPTY_STRUCT = 0xfffffffc;  // offset -1 distinguishes it from null
constexpr u32 MAX_ELEMS = (1u << 29) - 1;

// ***** arenas *****

struct Segment;
struct Arena {
  u64 limit = ~u64(0);  // words that may still be read; bounds the work a message can cause via overlapping pointers
  Segment **segs = nullptr;
  u32 count = 0;

  LITE_INLINE bool charge(u64 words) {
    // relaxed so that concurrent readers of one message aren't a data race; compiles to a plain load/store
    u64 l = __atomic_load_n(&limit, __ATOMIC_RELAXED);
    if (!LITE_LIKELY(l >= words)) return false;  // smaller objects can still be read, like upstream
    __atomic_store_n(&limit, l - words, __ATOMIC_RELAXED);
    return true;
  }
};

struct Segment {
  const u8 *begin = nullptr, *end = nullptr;
  Arena *arena = nullptr;

  LITE_INLINE bool contains(const u8 *p, u64 bytes) const {
    u64 off = reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(begin), size = end - begin;
    return off <= size && size - off >= bytes;  // off is huge if p < begin
  }
};

struct BuilderSegment : Segment {
  u8 *pos = nullptr;  // everything before pos is allocated. null for read-only external segments
  u32 id = 0;

  u64 words() const { return pos ? (pos - begin) / 8 : (end - begin + 7) / 8; }
};

// ***** readers *****

struct StructReader {
  const Segment *seg = nullptr;
  const u8 *data = nullptr;  // the pointer section follows directly
  u32 dataBytes = 0;
  u16 ptrs = 0;
  u16 nest = 0;

  LITE_INLINE const u8 *ptr(u32 i) const { return data + dataBytes + i * 8; }

  // Field accessors for generated code. Fields past the end of a struct from an older schema read as default.
  template <typename T> LITE_INLINE T _g(u32 off) const {
    return LITE_LIKELY(off + sizeof(T) <= dataBytes) ? load<T>(data + off) : T();
  }
  LITE_INLINE bool _bit(u32 bit) const { return LITE_LIKELY(bit / 8 < dataBytes) && ((data[bit / 8] >> (bit % 8)) & 1); }
  LITE_INLINE bool _has(u32 i) const { return i < ptrs && load<u64>(ptr(i)) != 0; }
  template <typename T> LITE_INLINE auto _p(u32 i) const;
  template <typename T, typename D> LITE_INLINE auto _pd(u32 i, const D &def) const;

};

struct ListReader {
  const Segment *seg = nullptr;
  const u8 *ptr = nullptr;
  u32 count = 0;
  u32 step = 0;  // bytes per element, 0 for void and bit lists
  u32 dataBytes = 0;
  u16 ptrs = 0;
  u8 nest = 0;
  u8 es = ES_VOID;

  LITE_INLINE StructReader elem(u32 i) const {
    if (!LITE_LIKELY(nest > 0)) kj::fail("Message is too deeply-nested or contains cycles.  See capnp::ReaderOptions.");
    return {seg, ptr + u64(i) * step, dataBytes, ptrs, u16(nest - 1)};
  }
};

struct Bytes { const u8 *ptr; size_t size; };

// Out-of-line versions that handle everything. `p` may be null, meaning the pointer doesn't exist.
LITE_COLD StructReader readStructSlow(const Segment *seg, const u8 *p, u32 nest);
LITE_COLD Bytes readBytesSlow(const Segment *seg, const u8 *p, bool text);
ListReader readList(const Segment *seg, const u8 *p, u32 nest, ElemSize expected);

LITE_INLINE StructReader readStruct(const Segment *seg, const u8 *p, u32 nest) {
  u64 w = p ? load<u64>(p) : 0;
  if (LITE_LIKELY(w != 0 && kind(w) == STRUCT)) {
    const u8 *t = at(p, 8 + offset(w));
    u32 words = dataWords(w) + ptrCount(w);
    if (LITE_LIKELY(seg->contains(t, words * 8) && nest > 0 && seg->arena->charge(words))) {
      return {seg, t, dataWords(w) * 8, u16(ptrCount(w)), u16(nest - 1)};
    }
  }
  if (w == 0) return {};
  return readStructSlow(seg, p, nest);
}

// text (without NUL) or data
LITE_INLINE Bytes readBytes(const Segment *seg, const u8 *p, bool text) {
  u64 w = p ? load<u64>(p) : 0;
  if (LITE_LIKELY((w & 0x700000003) == listTag(ES_1, 0))) {
    const u8 *t = at(p, 8 + offset(w));
    u32 n = elemCount(w);
    if (LITE_LIKELY(seg->contains(t, n) && seg->arena->charge((u64(n) + 7) / 8))) {
      if (!text) return {t, n};
      if (LITE_LIKELY(n > 0 && t[n - 1] == 0)) return {t, n - 1};
    }
  }
  return readBytesSlow(seg, p, text);
}

LITE_INLINE ListReader readPrimList(const Segment *seg, const u8 *p, u32 nest, ElemSize es) {
  u64 w = p ? load<u64>(p) : 0;
  if (LITE_LIKELY((w & 0x700000003) == listTag(es, 0))) {
    const u8 *t = at(p, 8 + offset(w));
    u32 n = elemCount(w), step = ES_BYTES[es];
    if (LITE_LIKELY(seg->contains(t, u64(n) * step) && nest > 0 && seg->arena->charge((u64(n) * step + 7) / 8))) {
      return {seg, t, n, step, es == ES_PTR ? 0 : step, u16(es == ES_PTR), u8(nest - 1), es};
    }
  }
  return readList(seg, p, nest, es);
}

LITE_INLINE ListReader readStructList(const Segment *seg, const u8 *p, u32 nest) {
  u64 w = p ? load<u64>(p) : 0;
  if (LITE_LIKELY((w & 0x700000003) == listTag(ES_STRUCT, 0))) {
    const u8 *t = at(p, 8 + offset(w));
    u32 words = elemCount(w);
    if (LITE_LIKELY(seg->contains(t, (u64(words) + 1) * 8))) {
      u64 tag = load<u64>(t);
      u32 n = u32(tag) >> 2, size = dataWords(tag) + ptrCount(tag);
      if (LITE_LIKELY(kind(tag) == STRUCT && size > 0 && u64(n) * size <= words && nest > 0 && seg->arena->charge(u64(words) + 1))) {
        return {seg, t + 8, n, size * 8, dataWords(tag) * 8, u16(ptrCount(tag)), u8(nest - 1), ES_STRUCT};
      }
    }
  }
  return readList(seg, p, nest, ES_STRUCT);
}

// ***** builders *****

struct StructBuilder {
  BuilderSegment *seg = nullptr;
  u8 *data = nullptr;
  u32 dataBytes = 0;
  u16 ptrs = 0;

  LITE_INLINE u8 *ptr(u32 i) const { return data + dataBytes + i * 8; }
  // Structs are upgraded to the current schema's size before a typed builder is handed out: no size checks here.
  template <typename T> LITE_INLINE T _g(u32 off) const { return load<T>(data + off); }
  // may_alias: members of a union share their bytes, whatever their types
  template <typename T> LITE_INLINE void _s(u32 off, T v) const { typedef T __attribute__((may_alias)) A; *reinterpret_cast<A *>(data + off) = v; }
  LITE_INLINE bool _bit(u32 bit) const { return (data[bit / 8] >> (bit % 8)) & 1; }
  LITE_INLINE void _setBit(u32 bit, bool v) const { data[bit / 8] = u8((data[bit / 8] & ~(1u << (bit % 8))) | u32(v) << (bit % 8)); }
  LITE_INLINE bool _has(u32 i) const { return load<u64>(ptr(i)) != 0; }
  template <typename T> LITE_INLINE auto _p(u32 i) const;
  template <typename T, typename D> LITE_INLINE auto _pd(u32 i, const D &def) const;
  template <typename T, typename V> LITE_INLINE void _set(u32 i, const V &v) const;
  template <typename T> LITE_INLINE auto _init(u32 i) const;
  template <typename T> LITE_INLINE auto _init(u32 i, u32 n) const;
  template <typename T> LITE_INLINE void _adopt(u32 i, Orphan<T> &&o) const;
  void _clear(u32 i) const;

  LITE_INLINE StructReader _reader() const { return {seg, data, dataBytes, ptrs, 0xff}; }
};

struct ListBuilder {
  BuilderSegment *seg = nullptr;
  u8 *ptr = nullptr;
  u32 count = 0;
  u32 step = 0;
  u32 dataBytes = 0;
  u16 ptrs = 0;
  u8 es = ES_VOID;

  LITE_INLINE StructBuilder elem(u32 i) const { return {seg, ptr + u64(i) * step, dataBytes, ptrs}; }
  LITE_INLINE ListReader reader() const { return {seg, ptr, count, step, dataBytes, ptrs, 0xff, es}; }
};

LITE_COLD void clearPtr(BuilderSegment *seg, u8 *p);
struct Allocation { BuilderSegment *seg; u8 *ptr; };
LITE_COLD Allocation allocSlow(BuilderSegment *seg, u8 *p, u64 words, u64 tag);
LITE_COLD StructBuilder getStructSlow(BuilderSegment *seg, u8 *p, u32 dw, u32 pc);
ListBuilder getList(BuilderSegment *seg, u8 *p, ElemSize es, u32 dw, u32 pc);  // dw, pc: minimum struct size for ES_STRUCT
void setStruct(BuilderSegment *seg, u8 *p, const StructReader &r);
void setList(BuilderSegment *seg, u8 *p, const ListReader &r);
LITE_COLD void checkWritable(const Segment *seg, const u8 *p);

// Allocates an uninitialized object, as close to the pointer `p` as possible, and points `p` to it.
LITE_INLINE u8 *alloc(BuilderSegment *&seg, u8 *p, u64 words, u64 tag) {
  if (!LITE_LIKELY(load<u64>(p) == 0)) clearPtr(seg, p);
  u8 *t = seg->pos;
  if (!LITE_LIKELY(u64(seg->end - t) >= words * 8)) {
    auto [s, far] = allocSlow(seg, p, words, tag);
    seg = s;
    return far;
  }
  seg->pos = t + words * 8;
  storeAligned<u64>(p, tag | u32(u64(t - p - 8) >> 1));  // in the same segment, so t > p
  return t;
}

LITE_INLINE u8 *initBytes(BuilderSegment *seg, u8 *p, size_t n, bool text) {
  if (!LITE_LIKELY(n < MAX_ELEMS)) kj::fail("text or data blob too big");
  u64 words = (n + text + 7) / 8;
  u8 *t = alloc(seg, p, words, listTag(ES_1, u32(n + text)));
  if (text || words) storeAligned<u64>(t + words * 8 - 8, 0);
  return t;
}

LITE_INLINE StructBuilder initStruct(BuilderSegment *seg, u8 *p, u32 dw, u32 pc) {
  u32 words = dw + pc;
  u8 *t = alloc(seg, p, words, structTag(dw, pc));
  if (words == 0) store<u64>(p, EMPTY_STRUCT);
  memset(t, 0, words * 8);
  return {seg, t, dw * 8, u16(pc)};
}

LITE_INLINE StructBuilder getStruct(BuilderSegment *seg, u8 *p, u32 dw, u32 pc) {
  u64 w = load<u64>(p);
  if (LITE_LIKELY(w != 0 && kind(w) == STRUCT && dataWords(w) >= dw && ptrCount(w) >= pc)) {
    return {seg, p + 8 + offset(w), dataWords(w) * 8, u16(ptrCount(w))};
  }
  return getStructSlow(seg, p, dw, pc);
}

LITE_INLINE ListBuilder initList(BuilderSegment *seg, u8 *p, u64 n, ElemSize es, bool zero = true) {
  if (n > MAX_ELEMS) kj::fail("tried to allocate list with too many elements");
  u32 step = ES_BYTES[es];
  u64 words = es == ES_BIT ? (n + 63) / 64 : (n * step + 7) / 8;
  u8 *t = alloc(seg, p, words, listTag(es, n));
  if (zero) memset(t, 0, words * 8);
  else if (words) store<u64>(t + words * 8 - 8, 0);
  return {seg, t, u32(n), step, es == ES_PTR ? 0 : step, u16(es == ES_PTR), es};
}

LITE_INLINE ListBuilder initStructList(BuilderSegment *seg, u8 *p, u64 n, u32 dw, u32 pc) {
  u64 words = n * (dw + pc);
  if (n > MAX_ELEMS || words > MAX_ELEMS) kj::fail("total size of struct list is larger than max segment size");
  u8 *t = alloc(seg, p, words + 1, listTag(ES_STRUCT, words));
  store<u64>(t, u64(n) << 2 | structTag(dw, pc));
  memset(t + 8, 0, words * 8);
  return {seg, t + 8, u32(n), (dw + pc) * 8, dw * 8, u16(pc), ES_STRUCT};
}

// ***** typed lists *****

template <typename L>
struct IndexIter {
  using iterator_category = std::random_access_iterator_tag;
  using value_type = decltype(std::declval<const L &>()._at(0));
  using reference = value_type;
  using pointer = const value_type *;
  using difference_type = std::ptrdiff_t;

  const L *list = nullptr;
  u32 i = 0;

  LITE_INLINE value_type operator*() const { return list->_at(i); }
  struct Arrow { value_type v; value_type *operator->() { return &v; } };
  Arrow operator->() const { return {**this}; }
  value_type operator[](std::ptrdiff_t n) const { return list->_at(i + n); }
  LITE_INLINE IndexIter &operator++() { ++i; return *this; }
  IndexIter &operator--() { --i; return *this; }
  IndexIter operator++(int) { auto r = *this; ++i; return r; }
  IndexIter operator--(int) { auto r = *this; --i; return r; }
  IndexIter &operator+=(std::ptrdiff_t n) { i += n; return *this; }
  IndexIter &operator-=(std::ptrdiff_t n) { i -= n; return *this; }
  IndexIter operator+(std::ptrdiff_t n) const { return {list, u32(i + n)}; }
  IndexIter operator-(std::ptrdiff_t n) const { return {list, u32(i - n)}; }
  std::ptrdiff_t operator-(const IndexIter &o) const { return std::ptrdiff_t(i) - o.i; }
  LITE_INLINE bool operator==(const IndexIter &o) const { return i == o.i; }
  LITE_INLINE bool operator!=(const IndexIter &o) const { return i != o.i; }
  bool operator<(const IndexIter &o) const { return i < o.i; }
  bool operator>(const IndexIter &o) const { return i > o.i; }
  bool operator<=(const IndexIter &o) const { return i <= o.i; }
  bool operator>=(const IndexIter &o) const { return i >= o.i; }
};

// size/[]/begin/end on top of L::_size() and L::_at(i)
template <typename L>
struct ListOps {
  const L &self() const { return static_cast<const L &>(*this); }
  LITE_INLINE uint size() const { return self()._size(); }
  LITE_INLINE auto operator[](uint i) const {
    if (!LITE_LIKELY(i < size())) kj::failIndex();
    return self()._at(i);
  }
  LITE_INLINE IndexIter<L> begin() const { return {&self(), 0}; }
  LITE_INLINE IndexIter<L> end() const { return {&self(), size()}; }
};

template <typename T> constexpr ElemSize elemSizeOf() {
  return std::is_same_v<T, Void> ? ES_VOID : std::is_same_v<T, bool> ? ES_BIT : sizeof(T) == 1 ? ES_1 : sizeof(T) == 2 ? ES_2 : sizeof(T) == 4 ? ES_4 : ES_8;
}

template <typename T> LITE_INLINE T loadElem(const u8 *p, u32 i, u32 step) {
  if constexpr (std::is_same_v<T, Void>) return {};
  else if constexpr (std::is_same_v<T, bool>) return (p[i / 8] >> (i % 8)) & 1;
  else return load<T>(p + u64(i) * step);
}

// Everything the generic code needs to know about a T behind a pointer: readers, builders, and how to get/set/init them.
template <typename T> struct Ptr;

template <typename T>
struct PrimListReader : ListOps<PrimListReader<T>> {
  const u8 *ptr = nullptr;
  u32 count = 0, step = 0;  // step != sizeof(T) if the writer's schema upgraded the list to structs

  PrimListReader() = default;
  PrimListReader(const u8 *p, u32 n, u32 bytes) : ptr(p), count(n), step(bytes) {}
  LITE_INLINE explicit PrimListReader(const ListReader &l) : PrimListReader(l.ptr, l.count, l.step) {}
  LITE_INLINE uint _size() const { return count; }
  LITE_INLINE T _at(uint i) const { return loadElem<T>(ptr, i, step); }
};

template <typename T>
struct PrimListBuilder : ListOps<PrimListBuilder<T>> {
  u8 *ptr = nullptr;
  u32 count = 0, step = 0;

  PrimListBuilder() = default;
  LITE_INLINE explicit PrimListBuilder(const ListBuilder &l) : ptr(l.ptr), count(l.count), step(l.step) {}
  LITE_INLINE uint _size() const { return count; }
  LITE_INLINE T _at(uint i) const { return loadElem<T>(ptr, i, step); }
  LITE_INLINE void set(uint i, T v) {
    if (!LITE_LIKELY(i < count)) kj::failIndex();
    if constexpr (std::is_same_v<T, bool>) StructBuilder{nullptr, ptr, 0, 0}._setBit(i, v);
    else if constexpr (!std::is_same_v<T, Void>) storeAligned<T>(ptr + u64(i) * step, v);
  }
  PrimListReader<T> asReader() const { return {ptr, count, step}; }
  operator PrimListReader<T>() const { return asReader(); }
};

template <typename T>
struct StructListReader : ListOps<StructListReader<T>>, ListReader {
  StructListReader() = default;
  explicit StructListReader(const ListReader &l) : ListReader(l) {}
  LITE_INLINE uint _size() const { return count; }
  LITE_INLINE auto _at(uint i) const { return typename T::Reader(elem(i)); }
};

template <typename T>
struct StructListBuilder : ListOps<StructListBuilder<T>>, ListBuilder {
  StructListBuilder() = default;
  explicit StructListBuilder(const ListBuilder &l) : ListBuilder(l) {}
  LITE_INLINE uint _size() const { return count; }
  LITE_INLINE auto _at(uint i) const { return typename T::Builder(elem(i)); }
  // Copies what fits in this list's element size, as the name says.
  void setWithCaveats(uint i, const typename T::Reader &r);
  StructListReader<T> asReader() const { return StructListReader<T>(reader()); }
  operator StructListReader<T>() const { return asReader(); }
};

// lists of text, data and lists
template <typename T>
struct PtrListReader : ListOps<PtrListReader<T>>, ListReader {
  PtrListReader() = default;
  explicit PtrListReader(const ListReader &l) : ListReader(l) {}
  LITE_INLINE uint _size() const { return count; }
  LITE_INLINE auto _at(uint i) const { return Ptr<T>::get(seg, ptr + u64(i) * step, nest); }
};

template <typename T>
struct PtrListBuilder : ListOps<PtrListBuilder<T>>, ListBuilder {
  PtrListBuilder() = default;
  explicit PtrListBuilder(const ListBuilder &l) : ListBuilder(l) {}
  LITE_INLINE uint _size() const { return count; }
  LITE_INLINE auto _at(uint i) const { return Ptr<T>::get(seg, at(i)); }
  template <typename V> void set(uint i, const V &v) { Ptr<T>::set(seg, at(i), v); }
  void set(uint i, std::initializer_list<typename Ptr<T>::Elem> v) { Ptr<T>::set(seg, at(i), v); }
  auto init(uint i, uint n) { return Ptr<T>::init(seg, at(i), n); }
  PtrListReader<T> asReader() const { return PtrListReader<T>(reader()); }
  operator PtrListReader<T>() const { return asReader(); }

private:
  LITE_INLINE u8 *at(uint i) const {
    if (!LITE_LIKELY(i < count)) kj::failIndex();
    return ptr + u64(i) * step;
  }
};

}  // namespace _

// ***** text and data *****

struct Text {
  class Reader : public kj::StringPtr {
  public:
    using StringPtr::StringPtr;
    Reader() = default;
    Reader(const kj::StringPtr &s) : StringPtr(s) {}
  };
  class Builder : public kj::ArrayPtr<char> {
  public:
    Builder() : ArrayPtr(const_cast<char *>(""), size_t(0)) {}
    Builder(char *ptr, size_t size) : ArrayPtr(ptr, size) {}
    const char *cStr() const { return begin(); }
    Reader asReader() const { return {begin(), size()}; }
    operator Reader() const { return asReader(); }
    operator kj::StringPtr() const { return asReader(); }
  };
};

struct Data {
  class Reader : public kj::ArrayPtr<const byte> {
  public:
    using ArrayPtr::ArrayPtr;
    Reader() = default;
    Reader(const kj::ArrayPtr<const byte> &a) : ArrayPtr(a) {}
    Reader(const kj::ArrayPtr<byte> &a) : ArrayPtr(a) {}
    Reader(const kj::Array<byte> &a) : ArrayPtr(a.begin(), a.size()) {}
  };
  class Builder : public kj::ArrayPtr<byte> {
  public:
    using ArrayPtr::ArrayPtr;
    Builder() = default;
    Reader asReader() const { return {begin(), size()}; }
    operator Reader() const { return asReader(); }
  };
};

namespace _ {

// structs
template <typename T> struct Ptr {
  using Elem = int;
  static constexpr u32 dw = T::_capnpPrivate::dataWordSize, pc = T::_capnpPrivate::pointerCount;
  LITE_INLINE static typename T::Reader get(const Segment *s, const u8 *p, u32 nest) { return typename T::Reader(readStruct(s, p, nest)); }
  LITE_INLINE static typename T::Builder get(BuilderSegment *s, u8 *p) { return typename T::Builder(getStruct(s, p, dw, pc)); }
  LITE_INLINE static typename T::Builder init(BuilderSegment *s, u8 *p) { return typename T::Builder(initStruct(s, p, dw, pc)); }
  static void set(BuilderSegment *s, u8 *p, const typename T::Reader &r) { setStruct(s, p, r); }
};

template <> struct Ptr<Text> {
  using Elem = char;
  LITE_INLINE static Text::Reader get(const Segment *s, const u8 *p, u32) {
    Bytes b = readBytes(s, p, true);
    return {reinterpret_cast<const char *>(b.ptr), b.size};
  }
  static Text::Builder get(BuilderSegment *s, u8 *p) {
    Bytes b = readBytes(s, p, true);
    return {const_cast<char *>(reinterpret_cast<const char *>(b.ptr)), b.size};
  }
  static Text::Builder init(BuilderSegment *s, u8 *p, size_t n) { return {static_cast<char *>(memset(initBytes(s, p, n, true), 0, n)), n}; }
  static void set(BuilderSegment *s, u8 *p, const Text::Reader &r) {
    u8 *t = initBytes(s, p, r.size(), true);
    memcpy(t, r.begin(), r.size());
  }
};

template <> struct Ptr<Data> {
  using Elem = byte;
  LITE_INLINE static Data::Reader get(const Segment *s, const u8 *p, u32) {
    Bytes b = readBytes(s, p, false);
    return {b.ptr, b.size};
  }
  static Data::Builder get(BuilderSegment *s, u8 *p) {
    Bytes b = readBytes(s, p, false);
    if (kind(load<u64>(p)) == FAR) checkWritable(s, p);
    return {const_cast<u8 *>(b.ptr), b.size};
  }
  static Data::Builder init(BuilderSegment *s, u8 *p, size_t n) { return {static_cast<u8 *>(memset(initBytes(s, p, n, false), 0, n)), n}; }
  static void set(BuilderSegment *s, u8 *p, const Data::Reader &r) {
    u8 *t = initBytes(s, p, r.size(), false);
    if (r.size()) memcpy(t, r.begin(), r.size());
  }
};

enum class ElemKind { PRIM, STRUCT, PTR };
template <typename T, typename = void> constexpr ElemKind elemKind = ElemKind::PTR;
template <typename T> constexpr ElemKind elemKind<T, std::enable_if_t<std::is_arithmetic_v<T> || std::is_enum_v<T> || std::is_same_v<T, Void>>> = ElemKind::PRIM;
template <typename T> constexpr ElemKind elemKind<T, std::void_t<typename T::_capnpPrivate>> = ElemKind::STRUCT;

template <typename T, ElemKind = elemKind<T>> struct ListTypes {
  using Reader = PrimListReader<T>;
  using Builder = PrimListBuilder<T>;
};
template <typename T> struct ListTypes<T, ElemKind::STRUCT> {
  using Reader = StructListReader<T>;
  using Builder = StructListBuilder<T>;
};
template <typename T> struct ListTypes<T, ElemKind::PTR> {
  using Reader = PtrListReader<T>;
  using Builder = PtrListBuilder<T>;
};

template <typename T> struct Ptr<List<T>> {
  using Elem = std::conditional_t<elemKind<T> == ElemKind::PRIM, T, std::conditional_t<std::is_same_v<T, Data>, Data::Reader, Text::Reader>>;
  using Reader = typename ListTypes<T>::Reader;
  using Builder = typename ListTypes<T>::Builder;
  static constexpr ElemKind K = elemKind<T>;
  static constexpr ElemSize es() {
    if constexpr (K == ElemKind::PRIM) return elemSizeOf<T>();
    else return K == ElemKind::STRUCT ? ES_STRUCT : ES_PTR;
  }

  LITE_INLINE static Reader get(const Segment *s, const u8 *p, u32 nest) {
    if constexpr (K == ElemKind::STRUCT) return Reader(readStructList(s, p, nest));
    else if constexpr (es() == ES_BIT || es() == ES_VOID) return Reader(readList(s, p, nest, es()));
    else return Reader(readPrimList(s, p, nest, es()));
  }
  static Builder get(BuilderSegment *s, u8 *p) {
    if constexpr (K == ElemKind::STRUCT) return Builder(getList(s, p, ES_STRUCT, Ptr<T>::dw, Ptr<T>::pc));
    else return Builder(getList(s, p, es(), 0, 0));
  }
  LITE_INLINE static Builder init(BuilderSegment *s, u8 *p, size_t n) {
    if constexpr (K == ElemKind::STRUCT) return Builder(initStructList(s, p, n, Ptr<T>::dw, Ptr<T>::pc));
    // The caller knows the size and step, so that loops over the elements don't need to compute or check them again
    else if constexpr (K == ElemKind::PRIM) return Builder(ListBuilder{s, initPrimList(s, p, n), u32(n), ES_BYTES[es()], 0, 0, es()});
    else return Builder(initList(s, p, n, es()));
  }
  LITE_INLINE static u8 *initPrimList(BuilderSegment *s, u8 *p, size_t n) { return initList(s, p, n, es()).ptr; }
  static void set(BuilderSegment *s, u8 *p, const Reader &r) {
    if constexpr (K == ElemKind::PRIM) {
      auto l = initList(s, p, r.count, es(), false);
      if (es() == ES_BIT || r.step == l.step) {
        size_t n = es() == ES_BIT ? (size_t(r.count) + 7) / 8 : size_t(r.count) * l.step;
        if (n) memcpy(l.ptr, r.ptr, n);
      } else {
        for (u32 i = 0; i < r.count; i++) Builder(l).set(i, r[i]);
      }
    } else {
      setList(s, p, r);
    }
  }
  static void set(BuilderSegment *s, u8 *p, const kj::ArrayPtr<const Elem> &v) {
    if constexpr (K == ElemKind::PRIM && es() != ES_BIT && es() != ES_VOID) {
      auto l = initList(s, p, v.size(), es(), false);
      if (v.size()) memcpy(l.ptr, v.begin(), v.size() * sizeof(T));
    } else {
      auto l = init(s, p, v.size());
      for (u32 i = 0; i < v.size(); i++) l.set(i, v[i]);
    }
  }
  static void set(BuilderSegment *s, u8 *p, std::initializer_list<Elem> v) { set(s, p, kj::ArrayPtr<const Elem>(v.begin(), v.size())); }
};

// D is a DefaultValue or DefaultBytes, used when the pointer is null.
template <typename T, typename D> LITE_INLINE auto StructReader::_pd(u32 i, const D &def) const {
  return _has(i) ? _p<T>(i) : def.template get<T>(i < ptrs ? nest : 0xff);
}
template <typename T, typename D> LITE_INLINE auto StructBuilder::_pd(u32 i, const D &def) const {
  if (!_has(i)) _set<T>(i, def.template get<T>());
  return _p<T>(i);
}
template <typename T> LITE_INLINE auto StructReader::_p(u32 i) const { return Ptr<T>::get(seg, LITE_LIKELY(i < ptrs) ? ptr(i) : nullptr, nest); }
template <typename T> LITE_INLINE auto StructBuilder::_p(u32 i) const { return Ptr<T>::get(seg, ptr(i)); }
template <typename T, typename V> LITE_INLINE void StructBuilder::_set(u32 i, const V &v) const { Ptr<T>::set(seg, ptr(i), v); }
template <typename T> LITE_INLINE auto StructBuilder::_init(u32 i) const { return Ptr<T>::init(seg, ptr(i)); }
template <typename T> LITE_INLINE auto StructBuilder::_init(u32 i, u32 n) const { return Ptr<T>::init(seg, ptr(i), n); }
template <typename T> LITE_INLINE void StructBuilder::_adopt(u32 i, Orphan<T> &&o) const { o.adoptInto(seg, ptr(i)); }
inline void StructBuilder::_clear(u32 i) const { if (_has(i)) clearPtr(seg, ptr(i)); }

void copyStruct(const StructBuilder &dst, const StructReader &src);
template <typename T> void StructListBuilder<T>::setWithCaveats(uint i, const typename T::Reader &r) {
  if (!LITE_LIKELY(i < count)) kj::failIndex();
  StructBuilder e = elem(i);
  if (r.data == e.data && r.dataBytes == e.dataBytes && r.ptrs == e.ptrs) return;  // copying onto itself
  copyStruct(e, r);
}

// An encoded struct or list embedded in generated code: W[0] is the root pointer.
template <const u64 *W, size_t n> struct DefaultValue {
  template <typename T> auto get(u32 nest = 0xff) const {
    static Arena arena;
    static const Segment seg{reinterpret_cast<const u8 *>(W), reinterpret_cast<const u8 *>(W + n), &arena};
    return Ptr<T>::get(&seg, seg.begin, nest);
  }
};
struct DefaultBytes {
  const char *ptr;
  size_t size;
  template <typename T> typename T::Reader get(u32 = 0) const { return {reinterpret_cast<decltype(typename T::Reader().begin())>(ptr), size}; }
};

}  // namespace _

template <typename T> struct List {
  using Reader = typename _::ListTypes<T>::Reader;
  using Builder = typename _::ListTypes<T>::Builder;
};

// ***** untyped access *****

struct AnyPointer {
  struct Reader {
    const _::Segment *seg = nullptr;
    const uint8_t *ptr = nullptr;
    uint32_t nest = 0;
    bool isNull() const { return !ptr || _::load<uint64_t>(ptr) == 0; }
    template <typename T> auto getAs() const { return _::Ptr<T>::get(seg, ptr, nest); }
  };
};
template <> struct _::Ptr<AnyPointer> {
  using Elem = int;
  static AnyPointer::Reader get(const Segment *s, const u8 *p, u32 nest) { return {s, p, nest}; }
};

struct AnyStruct {
  struct Reader : _::StructReader {
    using Reads = AnyStruct;
    Reader() = default;
    Reader(const _::StructReader &r) : StructReader(r) {}
    _::PtrListReader<AnyPointer> getPointerSection() const {
      return _::PtrListReader<AnyPointer>(_::ListReader{seg, data + dataBytes, ptrs, 8, 0, 1, uint8_t(nest), _::ES_PTR});
    }
    template <typename T> typename T::Reader as() const { return typename T::Reader(*this); }
  };
};
template <> struct _::Ptr<AnyStruct> {
  using Elem = int;
  static AnyStruct::Reader get(const Segment *s, const u8 *p, u32 nest) { return readStruct(s, p, nest); }
};

// ***** messages *****

struct ReaderOptions {
  uint64_t traversalLimitInWords = 8 * 1024 * 1024;
  int nestingLimit = 64;  // capped at 254
};

// Reads a serialized message in place; `array` must outlive the reader. It doesn't need to be aligned.
class FlatArrayMessageReader {
public:
  FlatArrayMessageReader(kj::ArrayPtr<const word> array, ReaderOptions options = {}) : nest(options.nestingLimit < 0 ? 0 : options.nestingLimit > 254 ? 254 : options.nestingLimit) {
    arena.limit = options.traversalLimitInWords;
    init(array);
  }
  ~FlatArrayMessageReader() { if (!LITE_LIKELY(arena.segs == &one)) freeSegments(); }
  FlatArrayMessageReader(const FlatArrayMessageReader &) = delete;
  FlatArrayMessageReader &operator=(const FlatArrayMessageReader &) = delete;

  template <typename T> auto getRoot() {
    if (!LITE_LIKELY(seg0.end - seg0.begin >= 8)) kj::fail("Message did not contain a root pointer.");
    return _::Ptr<T>::get(&seg0, seg0.begin, nest);
  }
  const word *getEnd() const { return end; }

private:
  LITE_INLINE void init(kj::ArrayPtr<const word> array) {
    auto p = reinterpret_cast<const uint8_t *>(array.begin());
    if (LITE_LIKELY(array.size() > 0 && _::load<uint32_t>(p) == 0)) {
      uint32_t n = _::load<uint32_t>(p + 4);
      if (LITE_LIKELY(n < array.size())) {
        seg0 = {p + 8, p + 8 + n * uint64_t(8), &arena};
        arena.segs = &one;
        arena.count = 1;
        end = array.begin() + 1 + n;
        return;
      }
    }
    initSlow(array);
  }
  LITE_COLD void initSlow(kj::ArrayPtr<const word> array);
  LITE_COLD void freeSegments();
  _::Arena arena;
  _::Segment seg0;
  _::Segment *one = &seg0;
  const word *end = nullptr;
  uint32_t nest;
};

class Orphanage;

namespace _ {
// One buffer per thread is kept for the next message, so that publishing in a loop doesn't malloc.
// size stays set while the buffer is in use, to know what to allocate and whether to keep it.
struct BlockCache { u8 *block; size_t size; };
extern __thread BlockCache blockCache __attribute__((tls_model("initial-exec")));
}

class MessageBuilder {
public:
  LITE_INLINE explicit MessageBuilder(uint firstSegmentWords = 1024) {
    auto &cache = _::blockCache;
    size_t size = cache.size;
    uint8_t *block = cache.block;
    if (LITE_LIKELY(block && size >= (size_t(firstSegmentWords) + 1) * 8)) cache.block = nullptr;
    else block = newBlock(firstSegmentWords, size);
    init(block, size);
  }
  LITE_INLINE ~MessageBuilder() {
    auto &cache = _::blockCache;
    if (LITE_LIKELY(arena.segs == &one && !cache.block && size_t(seg0.end - seg0.begin) + 8 == cache.size)) cache.block = root() - 8;
    else destroy();
  }
  MessageBuilder(const MessageBuilder &) = delete;
  MessageBuilder &operator=(const MessageBuilder &) = delete;

  template <typename T> LITE_INLINE auto initRoot() { return _::Ptr<T>::init(&seg0, root()); }
  template <typename T> LITE_INLINE auto initRoot(uint n) { return _::Ptr<T>::init(&seg0, root(), n); }
  template <typename T> auto getRoot() { return _::Ptr<T>::get(&seg0, root()); }
  template <typename R> void setRoot(R &&r) {
    using V = std::decay_t<R>;
    if constexpr (std::is_base_of_v<_::StructReader, V>) _::setStruct(&seg0, root(), r);
    else setRoot(r.asReader());
  }
  Orphanage getOrphanage();

  size_t sizeInWords() const;                     // serialized size, including the segment table
  void serialize(kj::ArrayPtr<word> out) const;   // out.size() >= sizeInWords()
  void writeTo(kj::ArrayOutputStream &out) const;
  // Serialized message without copying if it's in a single segment. Valid until the builder is next changed or destroyed.
  kj::ArrayPtr<word> serializeInPlace();

private:
  friend class Orphanage;
  LITE_COLD static uint8_t *newBlock(uint words, size_t &size);
  LITE_COLD void destroy();
  // The word before the first segment is reserved for the segment table, see serializeInPlace()
  LITE_INLINE void init(uint8_t *block, size_t size) {
    seg0.begin = block + 8;
    seg0.end = block + size;
    seg0.pos = block + 16;
    seg0.arena = &arena;
    _::storeAligned<uint64_t>(block + 8, 0);
    arena.segs = &one;
    arena.count = 1;
  }
  LITE_INLINE uint8_t *root() { return const_cast<uint8_t *>(seg0.begin); }
  _::Arena arena;
  _::BuilderSegment seg0;
  _::Segment *one = &seg0;
  kj::Array<word> flat;
};

using MallocMessageBuilder = MessageBuilder;

// Data owned by someone else, linked into the message without copying. It must stay valid until the message is serialized.
template <> class Orphan<Data> {
public:
  Orphan() = default;
  Orphan(Orphan &&) = default;
  Orphan &operator=(Orphan &&) = default;
  void adoptInto(_::BuilderSegment *seg, uint8_t *p);

private:
  friend class Orphanage;
  Orphan(_::BuilderSegment *e, size_t n) : ext(e), size(n) {}
  _::BuilderSegment *ext = nullptr;
  size_t size = 0;
};

class Orphanage {
public:
  explicit Orphanage(MessageBuilder &message) : m(message) {}
  Orphan<Data> referenceExternalData(Data::Reader data) const;

private:
  MessageBuilder &m;
};
inline Orphanage MessageBuilder::getOrphanage() { return Orphanage(*this); }

inline size_t computeSerializedSizeInWords(const MessageBuilder &m) { return m.sizeInWords(); }
inline kj::Array<word> messageToFlatArray(const MessageBuilder &m) {
  auto r = kj::heapArray<word>(m.sizeInWords());
  m.serialize(r);
  return r;
}
inline void writeMessage(kj::ArrayOutputStream &out, const MessageBuilder &m) { m.writeTo(out); }

}  // namespace capnp
