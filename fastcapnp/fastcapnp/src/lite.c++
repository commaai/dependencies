#include <capnp/lite.h>
#include <cstdlib>

namespace kj {
void fail(const char *description) { throw Exception(description); }
void failIndex() { fail("index out of bounds"); }
}  // namespace kj

namespace capnp {
namespace _ {

using kj::fail;

__thread BlockCache blockCache;

namespace {

// A pointer with far pointers resolved: `w` is the kind/size word, `target` the (unchecked!) object address.
struct Ref {
  const Segment *seg;
  const u8 *target;
  u64 w;
};

Ref follow(const Segment *seg, const u8 *p) {
  u64 w = load<u64>(p);
  auto segment = [arena = seg->arena](u64 far) {
    u32 id = far >> 32;
    // Like upstream, an empty segment is as good as none
    if (id >= arena->count || arena->segs[id]->begin == arena->segs[id]->end) fail("Message contains far pointer to unknown segment.");
    return arena->segs[id];
  };
  // Like upstream, targets outside of the segment become its end, where only empty objects are valid
  auto clamp = [](const Segment *s, const u8 *t) { return s->contains(t, 0) ? t : s->end; };
  auto position = [](u64 far) { return u64(u32(far) >> 3) * 8; };

  if (kind(w) != FAR) return {seg, clamp(seg, at(p, 8 + offset(w))), w};
  bool isDouble = w & 4;
  seg = segment(w);
  const u8 *pad = at(seg->begin, position(w));
  if (!seg->contains(pad, isDouble ? 16 : 8) || !seg->arena->charge(1 + isDouble)) fail("Message contains out-of-bounds far pointer.");
  u64 v = load<u64>(pad);
  if (!isDouble) {
    if (kind(v) == FAR) fail("Message contains far pointer to a far pointer.");
    return {seg, clamp(seg, at(pad, 8 + offset(v))), v};
  }
  if (kind(v) != FAR) fail("Second word of double-far pad must be a far pointer.");
  u64 tag = load<u64>(pad + 8);
  if (kind(tag) == FAR) fail("Message contains far pointer to a far pointer.");
  seg = segment(v);
  return {seg, clamp(seg, at(seg->begin, position(v))), tag};
}

BuilderSegment *writable(const Segment *seg) { return static_cast<BuilderSegment *>(const_cast<Segment *>(seg)); }
u8 *writable(const u8 *p) { return const_cast<u8 *>(p); }

// ***** message memory *****

constexpr size_t MAX_CACHED = 1 << 20;
// blockCache is a plain struct for speed, and usable by thread_local builders that outlive this. This frees it when the thread exits.
thread_local bool cacheDead = false;
struct CacheCleaner { ~CacheCleaner() { free(blockCache.block); blockCache = {}; cacheDead = true; } };

void *checkedMalloc(size_t n) {
  void *p = malloc(n);
  if (!p) fail("out of memory");
  return p;
}

BuilderSegment *addSegment(Arena *arena, size_t bytes, const u8 *external) {
  Segment **old = arena->segs;
  u32 n = arena->count;
  auto seg = new (checkedMalloc(sizeof(BuilderSegment) + (external ? 0 : bytes))) BuilderSegment();
  if ((n & (n - 1)) == 0) {  // full at powers of two
    auto segs = static_cast<Segment **>(malloc(2 * n * sizeof(Segment *)));
    if (!segs) {
      free(seg);
      fail("out of memory");
    }
    memcpy(segs, old, n * sizeof(Segment *));
    arena->segs = segs;
    if (n > 1) free(old);
  }
  u8 *mem = reinterpret_cast<u8 *>(seg + 1);
  seg->begin = external ? external : mem;
  seg->end = seg->begin + bytes;
  seg->pos = external ? nullptr : mem;
  seg->arena = arena;
  seg->id = n;
  arena->segs[arena->count++] = seg;
  return seg;
}

// Allocates words in whatever segment has room, adding one if necessary.
u8 *allocAnywhere(BuilderSegment *&seg, u64 words) {
  Arena *arena = seg->arena;
  BuilderSegment *last;
  for (u32 i = arena->count; !(last = writable(arena->segs[--i]))->pos;) {}
  if (u64(last->end - last->pos) < words * 8) {
    u64 total = 0;
    for (u32 i = 0; i < arena->count; i++) if (writable(arena->segs[i])->pos) total += arena->segs[i]->end - arena->segs[i]->begin;
    if (words > MAX_ELEMS) fail("Object too large for a segment.");
    if (total > (u64(1) << 30)) total = u64(1) << 30;
    last = addSegment(arena, total > words * 8 ? total : words * 8, nullptr);
  }
  seg = last;
  u8 *t = last->pos;
  last->pos += words * 8;
  return t;
}

u64 farPtr(const BuilderSegment *seg, const u8 *pad, bool isDouble) {
  return FAR | u64(isDouble) << 2 | u64(pad - seg->begin) | u64(seg->id) << 32;  // byte offset == words << 3
}

// ***** zeroing replaced objects, so stale data isn't sent *****

void zeroObject(const Ref &r) {
  BuilderSegment *seg = writable(r.seg);
  if (!seg->pos) return;  // external data
  u8 *t = writable(r.target);
  auto zero = [seg](u8 *obj, u32 count, u64 dataBytes, u32 ptrs) {
    if (ptrs) {
      for (u32 i = 0; i < count; i++) {
        u8 *p = obj + i * (dataBytes + ptrs * 8) + dataBytes;
        for (u32 j = 0; j < ptrs; j++, p += 8) if (load<u64>(p)) clearPtr(seg, p);
      }
    }
    memset(obj, 0, count * (dataBytes + ptrs * 8));
  };
  if (kind(r.w) == STRUCT) {
    zero(t, 1, dataWords(r.w) * 8, ptrCount(r.w));
  } else if (kind(r.w) == LIST) {
    u32 n = elemCount(r.w);
    switch (elemSize(r.w)) {
      case ES_VOID: break;
      case ES_BIT: memset(t, 0, (u64(n) + 7) / 8); break;
      case ES_PTR: zero(t, n, 0, 1); break;
      case ES_STRUCT: {
        u64 tag = load<u64>(t);
        zero(t + 8, u32(tag) >> 2, dataWords(tag) * 8, ptrCount(tag));
        store<u64>(t, 0);
        break;
      }
      default: memset(t, 0, u64(n) * ES_BYTES[elemSize(r.w)]);
    }
  }
}

void copyPtr(BuilderSegment *dstSeg, u8 *dst, const Segment *seg, const u8 *src, u32 nest) {
  u64 w = load<u64>(src);
  if (w == 0) {
    if (load<u64>(dst)) clearPtr(dstSeg, dst);
    return;
  }
  // Most pointers are to text, data and lists of numbers in the same segment.
  if (kind(w) == LIST && elemSize(w) >= ES_1 && elemSize(w) <= ES_8) {
    const u8 *t = at(src, 8 + offset(w));
    u64 bytes = u64(elemCount(w)) * ES_BYTES[elemSize(w)], words = (bytes + 7) / 8;
    if (seg->contains(t, bytes) && nest > 0 && seg->arena->charge(words)) {
      u8 *d = alloc(dstSeg, dst, words, listTag(elemSize(w), elemCount(w)));
      if (words) store<u64>(d + words * 8 - 8, 0);
      memcpy(d, t, bytes);
      return;
    }
  }
  switch (kind(w) == FAR ? kind(follow(seg, src).w) : kind(w)) {
    case STRUCT: return setStruct(dstSeg, dst, readStruct(seg, src, nest));
    case LIST: return setList(dstSeg, dst, readList(seg, src, nest, ES_ANY));
    default: fail("Message contains an unsupported pointer type.");
  }
}

}  // namespace

// ***** readers *****

StructReader readStructSlow(const Segment *seg, const u8 *p, u32 nest) {
  if (!p || load<u64>(p) == 0) return {seg, nullptr, 0, 0, 0xff};  // the depth is for reading default values
  Ref r = follow(seg, p);
  if (kind(r.w) != STRUCT) fail("Schema mismatch: Message contains non-struct pointer where struct pointer was expected.");
  if (nest == 0) fail("Message is too deeply-nested or contains cycles.  See capnp::ReaderOptions.");
  u32 words = dataWords(r.w) + ptrCount(r.w);
  if (!r.seg->contains(r.target, words * 8)) fail("Message contains out-of-bounds struct pointer.");
  if (!r.seg->arena->charge(words)) fail("Exceeded message traversal limit.  See capnp::ReaderOptions.");
  return {r.seg, r.target, dataWords(r.w) * 8, u16(ptrCount(r.w)), u16(nest - 1)};
}

Bytes readBytesSlow(const Segment *seg, const u8 *p, bool text) {
  if (!p || load<u64>(p) == 0) return {reinterpret_cast<const u8 *>(""), 0};
  Ref r = follow(seg, p);
  if (kind(r.w) != LIST || elemSize(r.w) != ES_1) fail("Schema mismatch: Message contains something other than a byte list where text or data was expected.");
  u32 n = elemCount(r.w);
  if (!r.seg->contains(r.target, n)) fail("Message contains out-of-bounds text or data pointer.");
  if (!r.seg->arena->charge((u64(n) + 7) / 8)) fail("Exceeded message traversal limit.  See capnp::ReaderOptions.");
  if (text && (n == 0 || r.target[n - 1] != 0)) fail("Message contains text that is not NUL-terminated.");
  return {r.target, text ? n - 1 : n};
}

ListReader readList(const Segment *seg, const u8 *p, u32 nest, ElemSize expected) {
  if (!p || load<u64>(p) == 0) return {seg, nullptr, 0, 0, 0, 0, 0, expected == ES_ANY ? ES_VOID : expected};
  Ref r = follow(seg, p);
  if (nest == 0) fail("Message is too deeply-nested or contains cycles.  See capnp::ReaderOptions.");
  if (kind(r.w) != LIST) fail("Schema mismatch: Message contains non-list pointer where list pointer was expected.");

  constexpr const char *BAD_TYPE = "Schema mismatch: Message contained list with incompatible element type.";
  ElemSize es = elemSize(r.w);
  u32 n = elemCount(r.w);
  u8 deeper = u8(nest - 1);
  u64 bytes = es == ES_STRUCT ? (u64(n) + 1) * 8 : es == ES_BIT ? (u64(n) + 7) / 8 : u64(n) * ES_BYTES[es];
  if (!r.seg->contains(r.target, bytes)) fail("Message contains out-of-bounds list pointer.");
  // Zero-sized elements are charged one word each, as they'd otherwise be free to claim in any number.
  if (!r.seg->arena->charge(es == ES_VOID ? n : (bytes + 7) / 8)) fail("Exceeded message traversal limit.  See capnp::ReaderOptions.");

  if (es == ES_STRUCT) {
    u64 tag = load<u64>(r.target);
    const u8 *t = r.target + 8;
    if (kind(tag) != STRUCT) fail("INLINE_COMPOSITE lists of non-STRUCT type are not supported.");
    u32 count = u32(tag) >> 2 & MAX_ELEMS, dw = dataWords(tag), pc = ptrCount(tag), step = (dw + pc) * 8;
    if (u64(count) * (dw + pc) > n) fail("INLINE_COMPOSITE list's elements overrun its word count.");
    if (step == 0 && !r.seg->arena->charge(count)) fail("Message contains amplified list pointer.");
    switch (expected) {
      case ES_BIT: fail(BAD_TYPE);
      case ES_1: case ES_2: case ES_4: case ES_8:
        if (dw == 0) fail(BAD_TYPE);
        break;
      case ES_PTR:
        if (pc == 0) fail(BAD_TYPE);
        break;
      default: break;
    }
    return {r.seg, t, count, step, dw * 8, u16(pc), deeper, ES_STRUCT};
  }

  if (expected != ES_ANY) {
    if (es == ES_BIT && expected != ES_BIT) fail(BAD_TYPE);
    if (expected == ES_PTR ? es != ES_PTR : expected == ES_BIT ? es == ES_VOID || es == ES_PTR :
        expected != ES_STRUCT && (es == ES_PTR ? 0 : ES_BYTES[es]) < ES_BYTES[expected]) fail(BAD_TYPE);
  }
  u32 step = ES_BYTES[es];
  return {r.seg, r.target, n, step, es == ES_PTR ? 0 : step, u16(es == ES_PTR), deeper, es};
}

// ***** builders *****

void clearPtr(BuilderSegment *seg, u8 *p) {
  u64 w = load<u64>(p);
  zeroObject(follow(seg, p));
  if (kind(w) == FAR) {  // landing pad
    BuilderSegment *padSeg = writable(seg->arena->segs[w >> 32]);
    memset(writable(padSeg->begin) + (u32(w) & ~7u), 0, w & 4 ? 16 : 8);
  }
  store<u64>(p, 0);
}

Allocation allocSlow(BuilderSegment *seg, u8 *p, u64 words, u64 tag) {
  u8 *pad = allocAnywhere(seg, words + 1);
  store<u64>(pad, tag);  // offset 0: the object follows its landing pad
  store<u64>(p, farPtr(seg, pad, false));
  return {seg, pad + 8};
}

StructBuilder getStructSlow(BuilderSegment *seg, u8 *p, u32 dw, u32 pc) {
  if (load<u64>(p) == 0) return initStruct(seg, p, dw, pc);
  Ref r = follow(seg, p);
  if (kind(r.w) != STRUCT) fail("Schema mismatch: Message contains non-struct pointer where struct pointer was expected.");
  u32 oldDw = dataWords(r.w), oldPc = ptrCount(r.w);
  if (oldDw >= dw && oldPc >= pc) return {writable(r.seg), writable(r.target), oldDw * 8, u16(oldPc)};
  // Came from an older schema: move to a bigger struct.
  StructReader old = readStructSlow(seg, p, 0xff);
  store<u64>(p, 0);
  StructBuilder b = initStruct(seg, p, dw > oldDw ? dw : oldDw, pc > oldPc ? pc : oldPc);
  copyStruct(b, old);
  zeroObject(r);
  return b;
}

ListBuilder getList(BuilderSegment *seg, u8 *p, ElemSize es, u32 dw, u32 pc) {
  if (load<u64>(p) == 0) return {seg, nullptr, 0, 0, 0, 0, es};
  ListReader old = readList(seg, p, 0xff, es);
  if (!writable(old.seg)->pos) fail("Tried to form a Builder to external data.");
  if (es == ES_BIT && old.es != ES_BIT) fail("Schema mismatch: Found non-bit list where bit list was expected.");
  if (es == ES_STRUCT && old.count && (old.dataBytes < dw * 8 || old.ptrs < pc)) {
    Ref r = follow(seg, p);
    u32 oldDw = (old.dataBytes + 7) / 8;
    store<u64>(p, 0);
    ListBuilder b = initStructList(seg, p, old.count, dw > oldDw ? dw : oldDw, pc > old.ptrs ? pc : old.ptrs);
    for (u32 i = 0; i < old.count; i++) copyStruct(b.elem(i), old.elem(i));
    zeroObject(r);
    return b;
  }
  return {writable(old.seg), writable(old.ptr), old.count, old.step, old.dataBytes, old.ptrs, old.es};
}

void checkWritable(const Segment *seg, const u8 *p) {
  if (!writable(follow(seg, p).seg)->pos) fail("Tried to form a Builder to external data.");
}

void copyStruct(const StructBuilder &dst, const StructReader &src) {
  u32 n = src.dataBytes < dst.dataBytes ? src.dataBytes : dst.dataBytes;
  if (n) memcpy(dst.data, src.data, n);
  memset(dst.data + n, 0, dst.dataBytes - n);
  for (u32 i = 0; i < dst.ptrs; i++) {
    if (i < src.ptrs) copyPtr(dst.seg, dst.ptr(i), src.seg, src.ptr(i), src.nest);
    else dst._clear(i);
  }
}

void setStruct(BuilderSegment *seg, u8 *p, const StructReader &r) {
  copyStruct(initStruct(seg, p, (r.dataBytes + 7) / 8, r.ptrs), r);
}

void setList(BuilderSegment *seg, u8 *p, const ListReader &r) {
  if (r.es == ES_STRUCT) {
    ListBuilder l = initStructList(seg, p, r.count, r.dataBytes / 8, r.ptrs);
    if (r.ptrs == 0) {
      if (r.count) memcpy(l.ptr, r.ptr, u64(r.count) * r.step);
    } else {
      for (u32 i = 0; i < r.count; i++) copyStruct(l.elem(i), {r.seg, r.ptr + u64(i) * r.step, r.dataBytes, r.ptrs, r.nest});
    }
  } else if (r.es == ES_PTR) {
    ListBuilder l = initList(seg, p, r.count, ES_PTR);
    for (u32 i = 0; i < r.count; i++) copyPtr(l.seg, l.ptr + u64(i) * 8, r.seg, r.ptr + u64(i) * r.step, r.nest);
  } else {
    ListBuilder l = initList(seg, p, r.count, ElemSize(r.es), false);
    size_t n = r.es == ES_BIT ? (size_t(r.count) + 7) / 8 : size_t(r.count) * r.step;
    if (n) memcpy(l.ptr, r.ptr, n);
  }
}

}  // namespace _

// ***** messages *****

using namespace _;

void FlatArrayMessageReader::initSlow(kj::ArrayPtr<const word> array) {
  end = array.end();
  if (array.size() == 0) return;  // empty message, getRoot() will throw
  auto base = reinterpret_cast<const u8 *>(array.begin());
  u64 count = u64(load<u32>(base)) + 1, pos = count / 2 + 1;
  if (array.size() < pos) fail("Message ends prematurely in segment table.");
  // Bounded by the input size: the segment table was just checked to be there.
  arena.count = u32(count);
  if (count > 1) {
    arena.segs = static_cast<Segment **>(checkedMalloc(count * (sizeof(Segment *) + sizeof(Segment))));
  } else {
    arena.segs = &one;
  }
  auto rest = reinterpret_cast<Segment *>(arena.segs + count);
  for (u64 i = 0; i < count; i++) {
    u64 size = load<u32>(base + 4 + i * 4);
    if (array.size() - pos < size) {
      if (count > 1) freeSegments();
      fail("Message ends prematurely.");
    }
    Segment *seg = i == 0 ? &seg0 : new (rest + i) Segment();
    *seg = {base + pos * 8, base + (pos + size) * 8, &arena};
    arena.segs[i] = seg;
    pos += size;
  }
  end = array.begin() + pos;
}

// The object must stay destructible: the constructor can throw into code that reuses its memory and destroys it again, like SubMaster.
void FlatArrayMessageReader::freeSegments() {
  free(arena.segs);
  arena.segs = &one;
  arena.count = 0;
}

u8 *MessageBuilder::newBlock(uint words, size_t &size) {
  // Pointer offsets can't span more than MAX_ELEMS words
  size = (size_t(words < 1 ? 1 : words > MAX_ELEMS ? MAX_ELEMS : words) + 1) * 8;
  if (size < blockCache.size) size = blockCache.size;  // the cached block is in use, or was freed on another thread
  return static_cast<u8 *>(checkedMalloc(size));
}

void MessageBuilder::destroy() {
  u8 *block = root() - 8;
  size_t size = seg0.end - block;
  if (arena.segs != &one) {
    size_t total = 8;
    for (u32 i = 0; i < arena.count; i++) {
      auto seg = writable(arena.segs[i]);
      if (seg->pos) total += seg->end - seg->begin;
      if (i > 0) free(seg);
    }
    free(arena.segs);
    if (total > size && total <= MAX_CACHED && total > blockCache.size) {
      // didn't fit: the next message gets a segment big enough for this one
      free(block);
      block = static_cast<u8 *>(malloc(total));
      size = total;
    }
  }
  if (!cacheDead && block && size <= MAX_CACHED && size >= blockCache.size) {
    thread_local CacheCleaner cleaner;
    free(blockCache.block);
    blockCache = {block, size};
  } else {
    free(block);
  }
}

size_t MessageBuilder::sizeInWords() const {
  size_t n = arena.count / 2 + 1;
  for (u32 i = 0; i < arena.count; i++) n += writable(arena.segs[i])->words();
  return n;
}

namespace {
template <typename Write> void serializeTo(const Arena &arena, Write write) {
  static const u64 zero = 0;
  u32 n = arena.count - 1;
  write(&n, 4);
  for (u32 i = 0; i <= n; i++) {
    u64 words = writable(arena.segs[i])->words();
    if (words > MAX_ELEMS) fail("segment too large");
    u32 size = u32(words);
    write(&size, 4);
  }
  if (n % 2 == 1) write(&zero, 4);
  for (u32 i = 0; i <= n; i++) {
    auto seg = writable(arena.segs[i]);
    size_t size = (seg->pos ? seg->pos : seg->end) - seg->begin;
    write(seg->begin, size);
    if (size % 8) write(&zero, 8 - size % 8);
  }
}
}  // namespace

void MessageBuilder::serialize(kj::ArrayPtr<word> out) const {
  if (out.size() < sizeInWords()) fail("buffer too small");
  auto p = reinterpret_cast<u8 *>(out.begin());
  serializeTo(arena, [&p](const void *src, size_t n) { memcpy(p, src, n); p += n; });
}

void MessageBuilder::writeTo(kj::ArrayOutputStream &out) const {
  serializeTo(arena, [&out](const void *src, size_t n) { out.write(src, n); });
}

kj::ArrayPtr<word> MessageBuilder::serializeInPlace() {
  size_t n = sizeInWords();
  if (LITE_LIKELY(arena.count == 1)) {
    u8 *start = root() - 8;
    store<u64>(start, u64(n - 1) << 32);
    return {reinterpret_cast<word *>(start), n};
  }
  if (flat.size() < n) flat = kj::heapArray<word>(n);
  serialize(flat);
  return flat.slice(0, n);
}

Orphan<Data> Orphanage::referenceExternalData(Data::Reader data) const {
  if (data.size() > MAX_ELEMS) fail("text or data blob too big");
  if (data.size() == 0) return {};  // readers reject pointers into empty segments
  return {addSegment(&m.arena, data.size(), data.begin()), data.size()};
}

void Orphan<Data>::adoptInto(BuilderSegment *seg, u8 *p) {
  if (ext && ext->arena != seg->arena) fail("Adopted object must live in the same message.");
  if (!ext) return void(initBytes(seg, p, 0, false));
  if (load<u64>(p)) clearPtr(seg, p);
  // The external segment has no room for a landing pad, which is what double-far pointers are for.
  u8 *pad = allocAnywhere(seg, 2);
  store<u64>(pad, farPtr(ext, ext->begin, false));
  store<u64>(pad + 8, listTag(ES_1, u32(size)));
  store<u64>(p, farPtr(seg, pad, true));
  ext = nullptr;
}

}  // namespace capnp
