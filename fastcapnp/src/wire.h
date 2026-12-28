// Cap'n Proto wire format: validated reads and segment-based building. No Python in here.
//
// The build half follows capnproto 1.0.1's layout.c++ step by step (same allocation order, far pointers, zeroing), so
// messages come out byte-identical to upstream's. That file is Copyright (c) 2013-2016 Sandstorm Development Group,
// Inc. and contributors, licensed under the MIT License; see LICENSE.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <new>

namespace wire {

static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "little endian only");
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

struct Error { const char* msg; bool inUnions = false; };  // becomes KjException. inUnions: to_dict() raises it for union members too
[[noreturn, gnu::noinline, gnu::cold]] inline void fail(const char* msg) { throw Error{msg}; }

constexpr uint32_t MAX_SEGMENT_WORDS = (1u << 29) - 1, MAX_ELEMENTS = (1u << 29) - 1;
constexpr uint16_t MAX_DEPTH = 512;  // bounds every recursion over untrusted or user-built nesting
constexpr uint32_t FIRST_SEGMENT_WORDS = 1024;

enum { PTR_STRUCT, PTR_LIST, PTR_FAR, PTR_OTHER };
enum ESize : uint8_t { E_VOID, E_BIT, E_1, E_2, E_4, E_8, E_PTR, E_COMPOSITE };
constexpr uint8_t DATA_BYTES[] = {0, 0, 1, 2, 4, 8, 0, 0};

template <typename T> inline T load(const void* p) { T v; memcpy(&v, p, sizeof(T)); return v; }
template <typename T> inline void store(void* p, T v) { memcpy(p, &v, sizeof(T)); }
inline uint64_t composeStruct(uint32_t dataWords, uint32_t ptrs) { return uint64_t(dataWords) << 32 | uint64_t(ptrs) << 48; }
inline uint64_t composeList(ESize e, uint32_t count) { return uint64_t(e) << 32 | uint64_t(count) << 35; }

struct Msg;
struct Seg {
  uint8_t* p;
  uint32_t words, cap;  // `words` bounds all reads; builders allocate up to `cap`
  uint32_t id;
  Msg* msg;
  int64_t indexOf(const void* q) const { return ((const uint8_t*)q - p) >> 3; }
};

struct Msg {
  uint64_t budget = UINT64_MAX;  // words that may still be traversed
  uint32_t nseg = 0, nextWords = FIRST_SEGMENT_WORDS;
  Seg first{};
  Seg** more = nullptr;  // segments 1..nseg-1. Segs never move: readers and builders point at them

  Seg* seg(uint32_t i) { return i >= nseg ? nullptr : i == 0 ? &first : more[i - 1]; }
};

struct StructRef {  // the pointer section directly follows the data section
  uint8_t* data = nullptr;
  Seg* seg = nullptr;
  uint32_t dataBytes = 0;
  uint16_t nptrs = 0, depth = 0;  // depth: how many more levels may be followed

  uint8_t* ptrs() const { return data + dataBytes; }
  template <typename T> T get(uint32_t off, T def = 0) const {
    return (uint64_t(off) + sizeof(T) <= dataBytes ? load<T>(data + off) : T(0)) ^ def;
  }
  bool bit(uint32_t off) const { return off / 8 < dataBytes && (data[off / 8] >> (off % 8) & 1); }
  template <typename T> void set(uint32_t off, T v) const {
    if (UNLIKELY(uint64_t(off) + sizeof(T) > dataBytes)) fail("struct is smaller than its schema");
    store(data + off, v);
  }
};

struct ListRef {
  uint8_t* data = nullptr;
  Seg* seg = nullptr;
  uint32_t count = 0;
  uint32_t step : 24, esize : 8;  // bytes between elements (0 for bits), as encoded
  uint32_t dataBytes = 0;
  uint16_t nptrs = 0, depth = 0;
  ListRef() : step(0), esize(E_VOID) {}

  uint8_t* at(uint32_t i) const { return data + uint64_t(i) * step; }
  uint8_t* ptrAt(uint32_t i) const { return at(i) + dataBytes; }
  bool bit(uint32_t i) const { return data[i / 8] >> (i % 8) & 1; }
  StructRef structAt(uint32_t i) const {
    if (UNLIKELY(depth == 0)) fail("Message is too deeply-nested or contains cycles.  See capnp::ReaderOptions.");
    return {at(i), seg, dataBytes, nptrs, uint16_t(depth - 1)};
  }
};

// ***** reading *****

struct Target { Seg* seg; int64_t idx; uint64_t tag; };  // idx is within [0, seg->words]

inline void charge(Msg* m, uint64_t words, const char* msg) {
  if (UNLIKELY(words > m->budget)) fail(msg);
  m->budget -= words;
}

inline void check(const Target& t, uint64_t words, const char* msg) {
  if (UNLIKELY(words > uint64_t(t.seg->words - t.idx))) fail(msg);
  charge(t.seg->msg, words, "Exceeded message traversal limit.  See capnp::ReaderOptions.");
}

inline int64_t clampIndex(const Seg* s, int64_t idx) { return UNLIKELY(uint64_t(idx) > s->words) ? s->words : idx; }

inline Target nearTarget(Seg* seg, const uint8_t* ref, uint64_t w) {
  return {seg, clampIndex(seg, seg->indexOf(ref) + 1 + (int32_t(uint32_t(w)) >> 2)), w};
}

[[gnu::noinline]] inline Target followFar(Seg* seg, uint64_t w) {
  Seg* s = seg->msg->seg(w >> 32);
  if (!s) fail("Message contains far pointer to unknown segment.");
  Target pad{s, clampIndex(s, uint32_t(w) >> 3), 0};
  bool dbl = w & 4;
  check(pad, 1 + dbl, "Message contains out-of-bounds far pointer.");
  const uint8_t* p = s->p + pad.idx * 8;
  uint64_t w2 = load<uint64_t>(p);
  if (!dbl) return nearTarget(s, p, w2);
  Seg* s2 = seg->msg->seg(w2 >> 32);
  if (!s2) fail("Message contains double-far pointer to unknown segment.");
  if ((w2 & 3) != PTR_FAR) fail("Second word of double-far pad must be far pointer.");
  return {s2, clampIndex(s2, uint32_t(w2) >> 3), load<uint64_t>(p + 8)};
}

// `ref` must lie within `seg`.
inline Target follow(Seg* seg, const uint8_t* ref, uint64_t w) {
  return UNLIKELY((w & 3) == PTR_FAR) ? followFar(seg, w) : nearTarget(seg, ref, w);
}

inline void checkDepth(uint16_t depth) {
  if (UNLIKELY(depth == 0)) fail("Message is too deeply-nested or contains cycles.  See capnp::ReaderOptions.");
}

inline StructRef readStruct(const Target& t, uint16_t depth) {
  checkDepth(depth);
  if (UNLIKELY((t.tag & 3) != PTR_STRUCT)) fail("Schema mismatch: Message contains non-struct pointer where struct pointer was expected.");
  uint32_t dw = uint16_t(t.tag >> 32), pw = uint16_t(t.tag >> 48);
  check(t, dw + pw, "Message contained out-of-bounds struct pointer.");
  return {t.seg->p + t.idx * 8, t.seg, dw * 8, uint16_t(pw), uint16_t(depth - 1)};
}

inline uint64_t listWords(ESize e, uint32_t count) {
  return e == E_BIT ? (uint64_t(count) + 63) / 64 : (uint64_t(count) * (e == E_PTR ? 8 : DATA_BYTES[e]) + 7) / 8;
}

// Any valid list, as encoded.
inline ListRef readAnyList(const Target& t, uint16_t depth) {
  checkDepth(depth);
  if (UNLIKELY((t.tag & 3) != PTR_LIST)) fail("Schema mismatch: Message contains non-list pointer where list pointer was expected.");
  ListRef l;
  ESize e = ESize(t.tag >> 32 & 7);
  uint32_t n = t.tag >> 35;
  l.seg = t.seg;
  l.data = t.seg->p + t.idx * 8;
  l.esize = e;
  l.depth = depth - 1;
  if (e == E_COMPOSITE) {
    check(t, uint64_t(n) + 1, "Message contains out-of-bounds list pointer.");
    uint64_t tag = load<uint64_t>(l.data);
    if (UNLIKELY((tag & 3) != PTR_STRUCT)) fail("INLINE_COMPOSITE lists of non-STRUCT type are not supported.");
    uint32_t dw = uint16_t(tag >> 32), pw = uint16_t(tag >> 48);
    l.data += 8;
    l.count = uint32_t(tag) >> 2;
    l.step = (dw + pw) * 8;
    l.dataBytes = dw * 8;
    l.nptrs = pw;
    if (UNLIKELY(uint64_t(l.count) * (dw + pw) > n)) fail("INLINE_COMPOSITE list's elements overrun its word count.");
  } else {
    check(t, listWords(e, n), "Message contains out-of-bounds list pointer.");
    l.count = n;
    l.dataBytes = DATA_BYTES[e];
    l.nptrs = e == E_PTR;
    l.step = l.dataBytes + l.nptrs * 8;
  }
  // zero-sized elements can claim to be arbitrarily many without having sent any data
  if (UNLIKELY(l.step == 0 && e != E_BIT)) charge(t.seg->msg, l.count, "Message contains amplified list pointer.");
  return l;
}

// A list whose elements can be read as `want` (E_COMPOSITE: as structs of any size).
inline ListRef readList(const Target& t, uint16_t depth, ESize want) {
  ListRef l = readAnyList(t, depth);
  if (UNLIKELY((l.esize == E_BIT) != (want == E_BIT))) {
    fail(l.esize == E_BIT ? "Found bit list where non-bit list was expected; upgrading boolean lists to structs is no longer supported."
                          : "Found non-bit list where bit list was expected; upgrading boolean lists to structs is no longer supported.");
  }
  if (UNLIKELY(DATA_BYTES[want] > l.dataBytes || (want == E_PTR && l.nptrs == 0))) {
    fail("Schema mismatch: Message contained list with incompatible element type.");
  }
  return l;
}

struct Blob { const char* p; uint32_t size; };
inline Blob readBlob(const Target& t, bool text) {
  if (UNLIKELY((t.tag & 3) != PTR_LIST)) fail("Schema mismatch: Message contains non-list pointer where text or data was expected.");
  if (UNLIKELY((t.tag >> 32 & 7) != E_1)) fail("Schema mismatch: Message contains list pointer of non-bytes where text or data was expected.");
  uint32_t n = t.tag >> 35;
  check(t, (uint64_t(n) + 7) / 8, "Message contained out-of-bounds text or data pointer.");
  const char* p = (const char*)t.seg->p + t.idx * 8;
  if (!text) return {p, n};
  // KJ's message has the byte in place of the NUL. If it isn't ASCII, pycapnp raises a UnicodeDecodeError, which its to_dict() doesn't catch.
  if (UNLIKELY(n == 0 || p[n - 1] != 0)) throw Error{"Message contains text that is not NUL-terminated.", n && p[n - 1] & 0x80};
  return {p, n - 1};
}

// Words of everything reachable from a pointer, not counting far pointer overhead.
inline uint64_t totalWords(Seg* seg, const uint8_t* ref, uint16_t depth) {
  uint64_t w = load<uint64_t>(ref), total = 0;
  if (!w || (w & 3) == PTR_OTHER) return 0;
  Target t = follow(seg, ref, w);
  auto pointers = [&](Seg* s, uint8_t* p, uint32_t n, uint16_t d) { for (; n--; p += 8) total += totalWords(s, p, d); };
  if ((t.tag & 3) == PTR_STRUCT) {
    StructRef s = readStruct(t, depth);
    total = s.dataBytes / 8 + s.nptrs;
    pointers(s.seg, s.ptrs(), s.nptrs, s.depth);
  } else {
    ListRef l = readAnyList(t, depth);
    total = l.esize == E_COMPOSITE ? uint64_t(l.count) * (l.step / 8) + 1 : listWords(ESize(l.esize), l.count);
    if (l.nptrs) for (uint32_t i = 0; i < l.count; i++) pointers(l.seg, l.ptrAt(i), l.nptrs, l.depth);
  }
  return total;
}

// ***** building *****

// Zeroed space in `s`, or null if it is full.
inline uint8_t* bump(Seg* s, uint32_t words) {
  if (UNLIKELY(words > s->cap - s->words)) return nullptr;
  uint8_t* p = s->p + uint64_t(s->words) * 8;
  s->words += words;
  memset(p, 0, uint64_t(words) * 8);
  return p;
}

#ifndef __has_feature
#define __has_feature(x) 0
#endif
#if defined(__SANITIZE_ADDRESS__) || __has_feature(address_sanitizer)
constexpr int MAX_SPARES = 0;  // ASAN can't see mistakes in recycled memory
#else
constexpr int MAX_SPARES = 8;
#endif

// Buffers of first segments are recycled: every new message needs one, and most never need more.
struct SegmentCache {
  void* bufs[8];
  int n = 0;
  void* get() { return n ? bufs[--n] : malloc(FIRST_SEGMENT_WORDS * 8); }
  void put(void* p) { if (n < MAX_SPARES) bufs[n++] = p; else free(p); }
};
inline SegmentCache segmentCache;  // guarded by the GIL

// Space anywhere in the message: the newest segment, or else a new one, sized like MallocMessageBuilder does.
inline uint8_t* allocAnywhere(Msg* m, uint32_t words, Seg*& s) {
  if (m->nseg) {
    s = m->seg(m->nseg - 1);
    if (uint8_t* p = bump(s, words)) return p;
  }
  if (words > MAX_SEGMENT_WORDS) fail("requested object size exceeds maximum segment size");
  uint32_t size = words > m->nextWords ? words : m->nextWords;
  if (!m->nseg) {
    s = &m->first;
    s->p = (uint8_t*)(size == FIRST_SEGMENT_WORDS ? segmentCache.get() : malloc(uint64_t(size) * 8));
    if (!s->p) throw std::bad_alloc();
    m->nextWords = size;
  } else {
    Seg** more = (Seg**)realloc(m->more, m->nseg * sizeof(Seg*));
    if (!more) throw std::bad_alloc();
    m->more = more;
    s = (Seg*)malloc(sizeof(Seg) + uint64_t(size) * 8);
    if (!s) throw std::bad_alloc();
    s->p = (uint8_t*)(s + 1);
    more[m->nseg - 1] = s;
    m->nextWords = size <= MAX_SEGMENT_WORDS - m->nextWords ? m->nextWords + size : MAX_SEGMENT_WORDS;
  }
  s->words = 0;
  s->cap = size;
  s->msg = m;
  s->id = m->nseg++;
  return bump(s, words);
}

inline void freeBuilder(Msg* m) {
  for (uint32_t i = 1; i < m->nseg; i++) free(m->more[i - 1]);
  free(m->more);
  if (m->nseg) {
    if (m->first.cap == FIRST_SEGMENT_WORDS) segmentCache.put(m->first.p);
    else free(m->first.p);
  }
}

inline void setNear(uint8_t* ref, Seg* seg, const uint8_t* target, uint64_t tag) {  // tag: upper half and kind
  store(ref, (tag & ~0xfffffffcull) | uint32_t((seg->indexOf(target) - seg->indexOf(ref) - 1) * 4));
}
inline void setFar(uint8_t* ref, bool dbl, const Seg* seg, const uint8_t* pad) {
  store(ref, uint64_t(seg->id) << 32 | uint32_t(seg->indexOf(pad) << 3) | dbl << 2 | PTR_FAR);
}

inline void zeroPtr(Seg* seg, uint8_t* ref, uint16_t depth = MAX_DEPTH);

inline void zeroTarget(const Target& t, uint16_t depth) {
  auto pointers = [&](uint8_t* p, uint32_t n) { for (; n--; p += 8) zeroPtr(t.seg, p, depth); };
  if ((t.tag & 3) == PTR_STRUCT) {
    StructRef s = readStruct(t, 1);
    pointers(s.ptrs(), s.nptrs);
    memset(s.data, 0, s.dataBytes + s.nptrs * 8);
  } else if ((t.tag & 3) == PTR_LIST) {
    ListRef l = readAnyList(t, 1);
    if (l.nptrs) for (uint32_t i = 0; i < l.count; i++) pointers(l.ptrAt(i), l.nptrs);
    if (l.esize == E_COMPOSITE) memset(l.data - 8, 0, 8 + uint64_t(l.count) * l.step);
    else memset(l.data, 0, listWords(ESize(l.esize), l.count) * 8);
  }
}

// Zero the object behind a pointer that is about to be overwritten, with its landing pads, but not the pointer itself.
inline void zeroPtr(Seg* seg, uint8_t* ref, uint16_t depth) {
  uint64_t w = load<uint64_t>(ref);
  if (!w || depth == 0) return;  // beyond the depth limit garbage is left behind, which is harmless
  zeroTarget(follow(seg, ref, w), depth - 1);
  if ((w & 3) == PTR_FAR) memset(seg->msg->seg(w >> 32)->p + uint64_t(uint32_t(w) >> 3) * 8, 0, w & 4 ? 16 : 8);
}

// Point `ref` at a new zeroed object. Afterwards `seg` is the object's segment.
inline uint8_t* allocate(Seg*& seg, uint8_t* ref, uint64_t words, uint64_t tag) {
  if (load<uint64_t>(ref)) zeroPtr(seg, ref);
  if (words == 0 && (tag & 3) == PTR_STRUCT) {
    store(ref, tag | 0xfffffffc);  // empty structs point at their own pointer, so they can't look null
    return ref;
  }
  if (words >= MAX_SEGMENT_WORDS) fail("requested object size exceeds maximum segment size");
  uint8_t* p = bump(seg, words);
  if (UNLIKELY(!p)) {
    store(ref, uint64_t(0));  // stays valid if the allocation fails
    uint8_t* pad = allocAnywhere(seg->msg, words + 1, seg);
    setFar(ref, false, seg, pad);
    ref = pad;
    p = pad + 8;
  }
  setNear(ref, seg, p, tag);
  return p;
}

inline StructRef initStruct(Seg* seg, uint8_t* ref, uint32_t dataWords, uint32_t ptrs) {
  uint8_t* p = allocate(seg, ref, dataWords + ptrs, composeStruct(dataWords, ptrs) | PTR_STRUCT);
  return {p, seg, dataWords * 8, uint16_t(ptrs), MAX_DEPTH};
}

inline ListRef initList(Seg* seg, uint8_t* ref, ESize e, uint32_t count) {
  if (count > MAX_ELEMENTS) fail("tried to allocate list with too many elements");
  ListRef l;
  l.data = allocate(seg, ref, listWords(e, count), composeList(e, count) | PTR_LIST);
  l.seg = seg;
  l.count = count;
  l.esize = e;
  l.dataBytes = DATA_BYTES[e];
  l.nptrs = e == E_PTR;
  l.step = l.dataBytes + l.nptrs * 8;
  l.depth = MAX_DEPTH;
  return l;
}

inline ListRef initStructList(Seg* seg, uint8_t* ref, uint32_t count, uint32_t dataWords, uint32_t ptrs) {
  uint64_t words = uint64_t(count) * (dataWords + ptrs);
  if (count > MAX_ELEMENTS) fail("tried to allocate list with too many elements");
  if (words >= MAX_SEGMENT_WORDS - 1) fail("total size of struct list is larger than max segment size");
  ListRef l;
  l.data = allocate(seg, ref, words + 1, composeList(E_COMPOSITE, words) | PTR_LIST) + 8;
  store(l.data - 8, composeStruct(dataWords, ptrs) | uint32_t(count << 2) | PTR_STRUCT);
  l.seg = seg;
  l.count = count;
  l.esize = E_COMPOSITE;
  l.dataBytes = dataWords * 8;
  l.nptrs = ptrs;
  l.step = l.dataBytes + ptrs * 8;
  l.depth = MAX_DEPTH;
  return l;
}

inline char* initBlob(Seg* seg, uint8_t* ref, uint64_t size, bool text) {
  if (size + text > MAX_ELEMENTS) fail("text blob too big");
  return (char*)allocate(seg, ref, (size + text + 7) / 8, composeList(E_1, size + text) | PTR_LIST);
}

inline void copyPtr(Seg* dseg, uint8_t* dref, Seg* sseg, const uint8_t* sref, uint16_t depth);

inline StructRef setStruct(Seg* seg, uint8_t* ref, const StructRef& v) {
  StructRef d = initStruct(seg, ref, (v.dataBytes + 7) / 8, v.nptrs);
  if (v.dataBytes) memcpy(d.data, v.data, v.dataBytes);
  for (uint32_t i = 0; i < v.nptrs; i++) copyPtr(d.seg, d.ptrs() + i * 8, v.seg, v.ptrs() + i * 8, v.depth);
  return d;
}

inline void setList(Seg* seg, uint8_t* ref, const ListRef& v) {
  if (v.esize == E_COMPOSITE) {
    ListRef d = initStructList(seg, ref, v.count, v.dataBytes / 8, v.nptrs);
    if (!v.nptrs) {
      if (v.count && v.step) memcpy(d.data, v.data, uint64_t(v.count) * v.step);
      return;
    }
    for (uint32_t i = 0; i < v.count; i++) {
      memcpy(d.at(i), v.at(i), v.dataBytes);
      for (uint32_t j = 0; j < v.nptrs; j++) copyPtr(d.seg, d.ptrAt(i) + j * 8, v.seg, v.ptrAt(i) + j * 8, v.depth);
    }
    return;
  }
  ListRef d = initList(seg, ref, ESize(v.esize), v.count);
  if (v.esize == E_PTR) {
    for (uint32_t i = 0; i < v.count; i++) copyPtr(d.seg, d.at(i), v.seg, v.at(i), v.depth);
  } else if (v.esize == E_BIT) {
    if (v.count / 8) memcpy(d.data, v.data, v.count / 8);
    if (v.count % 8) d.data[v.count / 8] = v.data[v.count / 8] & ((1 << v.count % 8) - 1);
  } else if (v.count && v.step) {
    memcpy(d.data, v.data, uint64_t(v.count) * v.step);
  }
}

// Deep-copy whatever sref points at.
inline void copyPtr(Seg* dseg, uint8_t* dref, Seg* sseg, const uint8_t* sref, uint16_t depth) {
  uint64_t w = load<uint64_t>(sref);
  if (!w) {
    if (load<uint64_t>(dref)) {
      zeroPtr(dseg, dref);
      store(dref, uint64_t(0));
    }
    return;
  }
  Target t = follow(sseg, sref, w);
  uint32_t e = t.tag >> 32 & 7, n = t.tag >> 35;
  if ((t.tag & 3) == PTR_LIST && e >= E_1 && e <= E_8) {  // most lists, so skip the detour through ListRef
    checkDepth(depth);
    uint64_t words = listWords(ESize(e), n);
    check(t, words, "Message contains out-of-bounds list pointer.");
    memcpy(allocate(dseg, dref, words, t.tag & ~0xfffffffcull), t.seg->p + t.idx * 8, uint64_t(n) * DATA_BYTES[e]);
    return;
  }
  switch (t.tag & 3) {
    case PTR_STRUCT: setStruct(dseg, dref, readStruct(t, depth)); break;
    case PTR_LIST: setList(dseg, dref, readAnyList(t, depth)); break;
    default: fail("Message contained a capability or unknown pointer type.");
  }
}

// Make dref own the object that sref points at. The caller zeroes sref.
inline void transferPtr(Seg* dseg, uint8_t* dref, Seg* sseg, const uint8_t* sref) {
  uint64_t w = load<uint64_t>(sref);
  if (!w || (w & 3) >= PTR_FAR) return store(dref, w);
  Target t = nearTarget(sseg, sref, w);
  uint8_t* p = sseg->p + t.idx * 8;
  if (dseg == sseg) return (w & 3) == PTR_STRUCT && !(w >> 32) ? store(dref, w | 0xfffffffc) : setNear(dref, dseg, p, w);
  if (uint8_t* pad = bump(sseg, 1)) {
    setNear(pad, sseg, p, w);
    setFar(dref, false, sseg, pad);
  } else {
    Seg* padSeg;
    pad = allocAnywhere(sseg->msg, 2, padSeg);
    setFar(pad, false, sseg, p);
    store(pad + 8, w & ~0xfffffffcull);
    setFar(dref, true, padSeg, pad);
  }
}

// Forget an object that is being moved: zero the pointer and its landing pads only.
inline void zeroPtrAndFars(Seg* seg, uint8_t* ref) {
  uint64_t w = load<uint64_t>(ref);
  if ((w & 3) == PTR_FAR) memset(seg->msg->seg(w >> 32)->p + uint64_t(uint32_t(w) >> 3) * 8, 0, w & 4 ? 16 : 8);
  store(ref, uint64_t(0));
}

// Move struct contents to a roomier, zeroed place.
inline void moveStruct(const StructRef& d, const StructRef& s) {
  if (s.dataBytes) memcpy(d.data, s.data, s.dataBytes);
  for (uint32_t i = 0; i < s.nptrs; i++) transferPtr(d.seg, d.ptrs() + i * 8, s.seg, s.ptrs() + i * 8);
}

// The struct behind a non-null pointer, first grown to the given size if an older schema wrote it.
inline StructRef growStruct(Seg* seg, uint8_t* ref, uint32_t dataWords, uint32_t ptrs) {
  StructRef s = readStruct(follow(seg, ref, load<uint64_t>(ref)), MAX_DEPTH);
  s.depth = MAX_DEPTH;
  if (s.dataBytes >= dataWords * 8 && s.nptrs >= ptrs) return s;
  zeroPtrAndFars(seg, ref);
  StructRef d = initStruct(seg, ref, s.dataBytes / 8 > dataWords ? s.dataBytes / 8 : dataWords, s.nptrs > ptrs ? s.nptrs : ptrs);
  moveStruct(d, s);
  if (s.dataBytes + s.nptrs) memset(s.data, 0, s.dataBytes + s.nptrs * 8);
  return d;
}

inline ListRef growStructList(Seg* seg, uint8_t* ref, uint32_t dataWords, uint32_t ptrs) {
  ListRef s = readList(follow(seg, ref, load<uint64_t>(ref)), MAX_DEPTH, E_COMPOSITE);
  s.depth = MAX_DEPTH;
  if (s.esize == E_COMPOSITE && s.dataBytes >= dataWords * 8 && s.nptrs >= ptrs) return s;
  uint32_t sw = (s.dataBytes + 7) / 8;
  // before the old list is given up:
  if (uint64_t(s.count) * ((sw > dataWords ? sw : dataWords) + (s.nptrs > ptrs ? s.nptrs : ptrs)) >= MAX_SEGMENT_WORDS - 1) fail("total size of struct list is larger than max segment size");
  if (s.esize != E_VOID) zeroPtrAndFars(seg, ref);
  ListRef d = initStructList(seg, ref, s.count, sw > dataWords ? sw : dataWords, s.nptrs > ptrs ? s.nptrs : ptrs);
  for (uint32_t i = 0; i < s.count; i++) moveStruct(d.structAt(i), s.structAt(i));
  if (s.esize == E_COMPOSITE) memset(s.data - 8, 0, 8 + uint64_t(s.count) * s.step);
  else if (s.count) memset(s.data, 0, listWords(ESize(s.esize), s.count) * 8);
  return d;
}

// Overwrite a list element. Pointers are deep-copied.
inline void copyContent(const StructRef& d, const StructRef& s) {
  uint32_t shared = d.dataBytes < s.dataBytes ? d.dataBytes : s.dataBytes, ptrs = d.nptrs < s.nptrs ? d.nptrs : s.nptrs;
  if ((shared && s.data == d.data) || (ptrs && s.ptrs() == d.ptrs())) return;
  if (d.dataBytes) {
    if (shared) memmove(d.data, s.data, shared);
    memset(d.data + shared, 0, d.dataBytes - shared);
  }
  for (uint32_t i = 0; i < d.nptrs; i++) {
    zeroPtr(d.seg, d.ptrs() + i * 8);
    store(d.ptrs() + i * 8, uint64_t(0));
  }
  for (uint32_t i = 0; i < ptrs; i++) copyPtr(d.seg, d.ptrs() + i * 8, s.seg, s.ptrs() + i * 8, s.depth);
}

}  // namespace wire
