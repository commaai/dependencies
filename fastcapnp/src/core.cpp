// CPython bindings: one Reader and one Builder type per struct.
//
// Attribute access goes through tp_getattro and a collision-free hash of interned name pointers (one per struct). That
// beats descriptors on CPython 3.12, whose LOAD_ATTR does not specialize for getset-like descriptors anyway.
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <math.h>
#include <stddef.h>
#include <algorithm>
#include <string>
#include "compiler.h"
#include "wire.h"

#if PY_VERSION_HEX < 0x030C0000 || defined(Py_GIL_DISABLED)
#error "needs CPython 3.12 or newer, with the GIL"
#endif

using namespace wire;
using schema::Brand, schema::Decl, schema::NO_DISC, schema::Type, schema::idOf;
using schema::VOID, schema::BOOL, schema::INT8, schema::INT16, schema::INT32, schema::INT64, schema::UINT8, schema::UINT16, schema::UINT32, schema::UINT64;
using schema::FLOAT32, schema::FLOAT64, schema::TEXT, schema::DATA, schema::LIST, schema::ENUM, schema::STRUCT, schema::ANYPTR, schema::GROUP, schema::WHICH;

struct PyErrSet {};  // thrown when a Python exception is already set

static PyObject* KjException;  // set by init(), like the hooks: Python callables for the cold paths
static struct { PyObject *schema, *str, *repr, *size, *b64encode, *b64decode, *reduce; } hooks;

#define CATCH(ret)                                                                  \
  catch (const Error& e) { PyErr_SetString(KjException, e.msg); return ret; }       \
  catch (const schema::Error& e) { setSchemaError(e); return ret; }                 \
  catch (const PyErrSet&) { return ret; }                                           \
  catch (const std::bad_alloc&) { PyErr_NoMemory(); return ret; }

static void setSchemaError(const schema::Error& e) {  // may quote text that isn't UTF-8
  PyObject* s = PyUnicode_DecodeUTF8(e.what(), strlen(e.what()), "replace");
  if (s) PyErr_SetObject(KjException, s);
  Py_XDECREF(s);
}

static PyObject* need(PyObject* p) {
  if (UNLIKELY(!p)) throw PyErrSet();
  return p;
}

static bool truth(PyObject* o) {  // null is false
  int r = o ? PyObject_IsTrue(o) : 0;
  if (r < 0) throw PyErrSet();
  return r;
}

struct Ref {  // owned reference
  PyObject* p;
  explicit Ref(PyObject* p) : p(need(p)) {}
  Ref(const Ref&) = delete;
  ~Ref() { Py_XDECREF(p); }
  operator PyObject*() const { return p; }
  PyObject* release() { PyObject* r = p; p = nullptr; return r; }
};

struct Nest {  // bounds recursion. CPython's own limit for C code needs megabytes of stack, more than some threads have
  static inline int depth = 0;
  Nest() {
    if (depth >= 1000) { PyErr_SetString(PyExc_RecursionError, "structs are nested too deeply"); throw PyErrSet(); }
    depth++;
  }
  ~Nest() { depth--; }
};

// ***** schema: made from the compiler's declarations on first use. It lives forever, like in pycapnp's global parser *****

struct StructInfo;
struct EnumInfo;
struct ListInfo;
union TypeRef { StructInfo* st; EnumInfo* en; ListInfo* lt; };

struct Field {
  PyObject* name;  // interned
  uint64_t def;    // scalars: XOR mask. Pointers: address of a Default, or 0
  uint32_t off;    // scalars: byte (bool: bit) offset. Pointers: index
  uint16_t disc;
  uint8_t kind;
  bool shadowed;   // by a method of the same name; those win on reads, as in pycapnp
  TypeRef t;
};
static_assert(sizeof(Field) == 32 || sizeof(Field) == 64, "fits cache lines");

struct Default { Msg msg; };  // the words follow
static const size_t MAX_DEFAULTS = 1 << 20;  // words, in one struct
struct ListInfo { uint32_t kind; TypeRef t; };
struct EnumInfo { Decl* decl; uint32_t count; PyObject **names, **objs; };  // null until first used

struct StructInfo {
  Field* tab;  // hash table; null until first used
  uint32_t mult, shift;
  uint32_t discOffset;  // bytes
  uint16_t dataWords, ptrs;
  uint32_t nfields, nunion;
  Field** order;      // by ordinal
  Field* hidden;      // a field called "which", which attribute access can't reach
  Field** byDisc;     // [nunion]
  PyObject** which_objs;  // [nunion], WhichObj
  Decl* decl;
  Brand* brand;      // null: not generic, or with AnyPointer for all parameters
  StructInfo* next;  // with other bindings
  PyObject *handle, *schema;  // InfoObj, capnp._StructSchema
  const char* error;          // why it can't be compiled
  PyTypeObject types[2];  // reader, builder
};

struct StructObj {
  PyObject_HEAD
  PyObject* owner;  // the message's root object, null if this is the root
  StructRef r;
};
struct Root : StructObj {
  Msg msg;
  PyObject* src;  // buffer being read; null for builders
  bool written;
};
struct ListObj { PyObject_HEAD PyObject* owner; ListRef l; const ListInfo* lt; };
struct ListIter { PyObject_HEAD ListObj* list; uint32_t i; };
struct EnumObj { PyObject_HEAD const EnumInfo* en; uint16_t raw; };
struct WhichObj { PyObject_HEAD vectorcallfunc call; PyObject* name; uint16_t raw; };
struct BufferObj { PyObject_HEAD Py_buffer view; };
struct ExitObj { PyObject_HEAD vectorcallfunc call; PyObject* self; };
struct InfoObj { PyObject_HEAD StructInfo* si; };
struct TypeObj { PyObject_HEAD uint32_t kind; TypeRef t; };
struct FieldObj { PyObject_HEAD StructInfo* si; Field* f; };
struct AnyObj { PyObject_HEAD PyObject* owner; Seg* seg; uint8_t* ref; uint16_t depth; };
struct MultiReader { PyObject_HEAD PyObject* src; const uint8_t* p; size_t size, off; StructInfo* si; uint64_t budget; uint16_t depth; };

static PyTypeObject StructTypes[2], ListTypes[2], ListIterType, EnumType, WhichType, InfoType, BufferType, FieldType, TypeType, AnyType, MultiType;

static PyObject* rootOf(StructObj* o) { return o->owner ? o->owner : (PyObject*)o; }

template <bool B> static StructInfo* infoOf(PyObject* o) {
  return (StructInfo*)((char*)Py_TYPE(o) - offsetof(StructInfo, types) - B * sizeof(PyTypeObject));
}
static bool isBuilder(PyObject* o) { return Py_TYPE(o)->tp_getattro == StructTypes[1].tp_getattro; }
static bool isStruct(PyObject* o) { return Py_TYPE(o)->tp_dealloc == StructTypes[0].tp_dealloc; }
static StructInfo* infoOfAny(PyObject* o) { return isBuilder(o) ? infoOf<true>(o) : infoOf<false>(o); }
static bool isList(PyObject* o) { return Py_IS_TYPE(o, &ListTypes[0]) || Py_IS_TYPE(o, &ListTypes[1]); }

static uint32_t slotOf(const StructInfo* si, PyObject* name) {
  return uint32_t(uint32_t((uintptr_t)name >> 4) * si->mult) >> si->shift;
}
static Field* find(const StructInfo* si, PyObject* internedName) {
  Field* f = &si->tab[slotOf(si, internedName)];
  return f->name == internedName ? f : nullptr;
}
static Field* findAny(const StructInfo* si, PyObject* name) {
  Field* f = find(si, name);
  if (f || (PyUnicode_CheckExact(name) && PyUnicode_CHECK_INTERNED(name))) return f;
  PyObject* n = need(PyUnicode_FromObject(name));
  PyUnicode_InternInPlace(&n);
  f = find(si, n);
  Py_DECREF(n);
  return f;
}
[[noreturn]] static void noSuch(const char* what, PyObject* name) {
  PyErr_Format(KjException, "%s has no such %s; name = %S", what, *what == 's' ? "member" : "enumerant", name);
  throw PyErrSet();
}
static Field* findField(const StructInfo* si, PyObject* name) {
  Field* f = findAny(si, name);
  if (UNLIKELY(f && f->kind == WHICH)) f = si->hidden;
  if (!f) noSuch("struct", name);
  return f;
}

static PyObject* intern(schema::sv s) {
  PyObject* o = need(PyUnicode_FromStringAndSize(s.data(), s.size()));
  PyUnicode_InternInPlace(&o);
  return o;
}
template <typename T> static T* zalloc(size_t n) {
  T* p = (T*)PyMem_RawCalloc(n, sizeof(T));
  if (!p) throw std::bad_alloc();
  return p;
}

static StructInfo* structInfo(Decl* d, Brand* brand) {
  if (brand && schema::isUnbound(brand)) brand = nullptr;
  for (StructInfo* si = (StructInfo*)d->info; si; si = si->next) {
    if (brand ? si->brand && schema::sameBindings(si->brand, brand) : !si->brand) return si;
  }
  StructInfo* si = zalloc<StructInfo>(1);
  si->decl = d;
  si->brand = brand;
  si->next = (StructInfo*)d->info;
  d->info = si;
  return si;
}

static EnumInfo* enumInfo(Decl* d) {
  if (!d->info) {
    d->info = zalloc<EnumInfo>(1);
    ((EnumInfo*)d->info)->decl = d;
  }
  return (EnumInfo*)d->info;
}

static TypeRef typeRef(Type* type) {
  TypeRef t{};
  if (type->kind == STRUCT) t.st = structInfo(type->node, type->brand);
  else if (type->kind == ENUM) t.en = enumInfo(type->node);
  else if (type->kind == LIST) {
    if (!type->info) {
      TypeRef elem = typeRef(type->elem);
      ListInfo* lt = zalloc<ListInfo>(1);
      *lt = {type->elem->kind, elem};
      type->info = lt;
    }
    t.lt = (ListInfo*)type->info;
  }
  return t;
}

static bool isPointer(uint32_t kind) { return schema::lgSize(kind) == -2; }

static uint64_t defaultOf(Decl* d, uint32_t kind, size_t* total) {  // for Field::def
  if (!d->value) return 0;
  if (!isPointer(kind)) return schema::scalarValue(d);
  std::vector<uint64_t> words = schema::pointerValue(d);
  if (!words[0] || (kind <= DATA && words[0] >> 35 <= (kind == TEXT))) return 0;  // empty strings are like no default, as upstream
  if ((*total += words.size()) > MAX_DEFAULTS) throw schema::Error("the default values of " + schema::displayName(d->scope) + " are too large");
  Default* def = (Default*)zalloc<char>(sizeof(Default) + words.size() * 8);
  new (&def->msg) Msg();
  def->msg.nseg = 1;
  def->msg.first = Seg{(uint8_t*)(def + 1), (uint32_t)words.size(), (uint32_t)words.size(), 0, &def->msg};
  memcpy((void*)(def + 1), words.data(), words.size() * 8);
  return (uintptr_t)def;
}

static Field makeField(Decl* f, StructInfo* si, size_t* defaults) {
  Field out = {};
  out.disc = f->disc;
  if (f->kind != schema::FIELD) {
    out.kind = GROUP;
    out.t.st = structInfo(f, si->brand);
  } else {
    Type* t = schema::bind(schema::typeOf(f), si->brand);
    int lg = schema::lgSize(t->kind);
    out.kind = t->kind;
    out.off = lg > 3 ? f->offset << (lg - 3) : f->offset;
    out.t = typeRef(t);
    out.def = defaultOf(f, t->kind, defaults);
  }
  out.name = intern(f->name);  // lives forever
  return out;
}

[[gnu::noinline]] static void inflate(StructInfo* si) {
  Decl* d = si->decl;
  schema::layOut(d);
  struct Fields : std::vector<Field> {
    ~Fields() { for (Field& f : *this) if (f.def && isPointer(f.kind)) PyMem_RawFree((void*)f.def); }  // if this fails
  } fields;
  fields.reserve(d->nfields + 1);
  size_t defaults = 0;
  for (Decl* f = d->fields; f; f = f->nextField) fields.push_back(makeField(f, si, &defaults));
  si->discOffset = d->discOffset * 2;
  si->dataWords = d->dataWords;
  si->ptrs = d->pointers;
  si->nfields = d->nfields;
  si->nunion = d->nunion;
  if (!si->order) {
    for (int b = 0; b < 2; b++) {
      PyTypeObject& tp = si->types[b];
      if (tp.tp_flags & Py_TPFLAGS_READY) continue;
      tp = {};  // memory may have run out before
      Py_SET_REFCNT(&tp, 1);
      tp.tp_name = StructTypes[b].tp_name;
      tp.tp_base = &StructTypes[b];
      tp.tp_basicsize = sizeof(StructObj);
      tp.tp_dealloc = StructTypes[b].tp_dealloc;
      tp.tp_getattro = StructTypes[b].tp_getattro;
      tp.tp_setattro = StructTypes[b].tp_setattro;
      tp.tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION;
      if (PyType_Ready(&tp) < 0) throw PyErrSet();
    }
    si->byDisc = zalloc<Field*>(si->nunion + 1);
    si->which_objs = zalloc<PyObject*>(si->nunion + 1);
    si->order = zalloc<Field*>(si->nfields + 1);
  }

  for (Field& f : fields) f.shadowed = _PyType_Lookup(&si->types[1], f.name) != nullptr;
  PyObject* which = intern("which");
  fields.push_back({which, 0, 0, NO_DISC, WHICH, false, {}});
  uint32_t n = fields.size();

  // A field called "which" is hidden by the method, so it goes in an extra slot after the table.
  auto hidden = [&](uint32_t i) { return i < si->nfields && fields[i].name == which; };

  // Look for a multiplier that hashes all names to different slots, in the smallest table that has one.
  uint32_t bits = 1;
  while ((1u << bits) < n + n / 2) bits++;
  uint32_t mult = 0x9e3779b1;
  Field* tab = nullptr;
  for (int tries = 0; !tab; tries++, mult = mult * 0x2c9277b5 + 2) {
    if (tries && tries % 64 == 0 && ++bits > 20) fail("can't hash the field names");
    si->mult = mult;
    si->shift = 32 - bits;
    std::string used(size_t(1) << bits, 0);
    uint32_t i = 0;
    for (; i < n; i++) {
      if (hidden(i)) continue;
      char& slot = used[slotOf(si, fields[i].name)];
      if (slot) break;
      slot = 1;
    }
    if (i == n) tab = zalloc<Field>((size_t(1) << bits) + 1);
  }
  for (uint32_t i = 0; i < n; i++) {
    Field* f = &tab[hidden(i) ? 1u << bits : slotOf(si, fields[i].name)];
    *f = fields[i];
    if (hidden(i)) si->hidden = f;
    if (i < si->nfields) si->order[i] = f;
    if (f->disc < si->nunion) si->byDisc[f->disc] = f;
  }
  si->tab = tab;
  fields.clear();
}

[[gnu::noinline, gnu::cold]] static void inflateOnce(StructInfo* si) {
  if (si->error) throw schema::Error(si->error);
  try {
    inflate(si);
  } catch (const schema::Error& e) {
    si->error = strdup(e.what());
    throw;
  }
}
static StructInfo* ready(StructInfo* si) {
  if (UNLIKELY(!si->tab)) inflateOnce(si);  // small, because it's inlined everywhere
  return si;
}

[[gnu::noinline]] static void inflate(EnumInfo* en) {
  schema::layOut(en->decl);
  uint32_t i = 0;
  PyObject** names = zalloc<PyObject*>(en->decl->nfields + 1);
  for (Decl* e = en->decl->fields; e; e = e->nextField) names[i++] = intern(e->name);
  en->objs = zalloc<PyObject*>(i + 1);
  en->count = i;
  en->names = names;
}
static EnumInfo* ready(EnumInfo* en) {
  if (UNLIKELY(!en->names)) inflate(en);
  return en;
}

// Schemas that were loaded apart may have the same types.
static bool same(const Decl* a, const Decl* b) { return a == b || idOf(const_cast<Decl*>(a)) == idOf(const_cast<Decl*>(b)); }

// ***** Python objects from wire data *****

template <typename T> struct Spares { static inline T* objs[8]; static inline int n; };  // guarded by the GIL

template <typename T> static T* newObj(PyTypeObject* tp) {  // for our own non-GC, static types
  T* o = LIKELY(Spares<T>::n) ? Spares<T>::objs[--Spares<T>::n] : (T*)PyObject_Malloc(sizeof(T));
  if (UNLIKELY(!o)) throw std::bad_alloc();
  Py_SET_TYPE(o, tp);
  // not Py_SET_REFCNT, which skips garbage that looks immortal
#if PY_VERSION_HEX < 0x030E0000
  ((PyObject*)o)->ob_refcnt = 1;
#else
  ((PyObject*)o)->ob_refcnt_full = 1;  // with the flags
#endif
  return o;
}
template <typename T> static void freeObj(PyObject* o) {
  if (LIKELY(Spares<T>::n < MAX_SPARES)) Spares<T>::objs[Spares<T>::n++] = (T*)o;
  else PyObject_Free(o);
}

template <bool B> static PyObject* newStruct(StructInfo* si, PyObject* owner, const StructRef& r) {
  StructObj* o = newObj<StructObj>(&ready(si)->types[B]);
  o->owner = Py_NewRef(owner);
  o->r = r;
  return (PyObject*)o;
}

static PyObject* newList(bool b, const ListInfo* lt, PyObject* owner, const ListRef& l) {
  ListObj* o = newObj<ListObj>(&ListTypes[b]);
  o->owner = Py_NewRef(owner);
  o->l = l;
  o->lt = lt;
  return (PyObject*)o;
}

static PyObject* enumObj(EnumInfo* en, uint16_t raw) {
  bool known = raw < ready(en)->count;
  if (known && en->objs[raw]) return Py_NewRef(en->objs[raw]);
  EnumObj* o = newObj<EnumObj>(&EnumType);
  o->en = en;
  o->raw = raw;
  if (known) en->objs[raw] = Py_NewRef((PyObject*)o);
  return (PyObject*)o;
}

static PyObject* enumName(const EnumInfo* en, uint16_t raw) {  // borrowed
  if (raw < en->count) return en->names[raw];
  PyErr_SetString(PyExc_RuntimeError, "Member was null.");
  throw PyErrSet();
}

static ESize esizeOf(uint32_t kind) {
  static const ESize sizes[] = {E_VOID, E_BIT, E_1, E_2, E_4, E_8, E_1, E_2, E_4, E_8, E_4, E_8, E_PTR, E_PTR, E_PTR, E_2, E_COMPOSITE, E_PTR};
  if (kind >= sizeof(sizes)) fail("List(AnyPointer) not supported.");
  return sizes[kind];
}

// Where a scalar comes from: a struct field, which may be missing and has a default, or a list element.
struct FieldSource {
  const StructRef& r;
  const Field* f;
  template <typename T> T get() const { return r.get<T>(f->off, T(f->def)); }
  bool bit() const { return r.bit(f->off) ^ (f->def & 1); }
};
struct ElementSource {
  const ListRef& l;
  uint32_t i;
  template <typename T> T get() const { return load<T>(l.at(i)); }
  bool bit() const { return l.bit(i); }
};

template <typename To, typename From> static To bitcast(From v) {
  static_assert(sizeof(To) == sizeof(From), "size");
  To r;
  memcpy(&r, &v, sizeof(r));
  return r;
}

template <typename S> static inline PyObject* scalar(uint32_t kind, const S& s) {  // may return null
  switch (kind) {
    case VOID: Py_RETURN_NONE;
    case BOOL: return Py_NewRef(s.bit() ? Py_True : Py_False);
    case INT8: return PyLong_FromLong((int8_t)s.template get<uint8_t>());
    case INT16: return PyLong_FromLong((int16_t)s.template get<uint16_t>());
    case INT32: return PyLong_FromLong((int32_t)s.template get<uint32_t>());
    case INT64: return PyLong_FromLongLong((int64_t)s.template get<uint64_t>());
    case UINT8: return PyLong_FromLong(s.template get<uint8_t>());
    case UINT16: return PyLong_FromLong(s.template get<uint16_t>());
    case UINT32: return PyLong_FromLongLong(s.template get<uint32_t>());
    case UINT64: return PyLong_FromUnsignedLongLong(s.template get<uint64_t>());
    case FLOAT32: return PyFloat_FromDouble(bitcast<float>(s.template get<uint32_t>()));
    case FLOAT64: return PyFloat_FromDouble(bitcast<double>(s.template get<uint64_t>()));
    default: fail("Cannot convert type to Python. Type is unhandled");
  }
}

static PyObject* blobObj(uint32_t kind, const Blob& b) {
  return kind == TEXT ? PyUnicode_DecodeUTF8(b.p, b.size, nullptr) : PyBytes_FromStringAndSize(b.p, b.size);
}

struct Ptr { Seg* seg; uint8_t* ref; uint64_t w; };  // a pointer and its value; w == 0: null

static Ptr pointerOf(const StructRef& r, const Field* f) {
  if (UNLIKELY(f->off >= r.nptrs)) return {nullptr, nullptr, 0};
  uint8_t* ref = r.ptrs() + f->off * 8;
  return {r.seg, ref, load<uint64_t>(ref)};
}
static Ptr elementPointer(const ListRef& l, uint32_t i) {
  uint8_t* ref = l.ptrAt(i);
  return {l.seg, ref, load<uint64_t>(ref)};
}
[[gnu::noinline]] static Ptr defaultPointer(const Field* f) {
  Seg* seg = &((Default*)(uintptr_t)f->def)->msg.first;
  return {seg, seg->p, load<uint64_t>(seg->p)};
}
[[gnu::always_inline]] static inline Ptr readPointer(const StructRef& r, const Field* f) {
  Ptr p = pointerOf(r, f);
  return UNLIKELY(!p.w && f->def) ? defaultPointer(f) : p;
}

static StructRef structBehind(const Ptr& p, uint16_t depth) {
  if (p.w) return readStruct(follow(p.seg, p.ref, p.w), depth);
  StructRef r;
  r.depth = MAX_DEPTH;  // for the defaults in it
  return r;
}
static ListRef listBehind(const Ptr& p, uint16_t depth, uint32_t kind) {
  ESize e = esizeOf(kind);
  if (p.w) return readList(follow(p.seg, p.ref, p.w), depth, e);
  ListRef l;
  l.esize = e;
  return l;
}
[[gnu::always_inline]] static inline Blob blobBehind(const Ptr& p, uint32_t kind) {
  return p.w ? readBlob(follow(p.seg, p.ref, p.w), kind == TEXT) : Blob{"", 0};
}

static StructRef initStructOf(StructInfo* si, Seg* seg, uint8_t* ref) {
  ready(si);
  return initStruct(seg, ref, si->dataWords, si->ptrs);
}
static ListRef initListOf(const ListInfo* lt, Seg* seg, uint8_t* ref, uint64_t n) {
  if (n > MAX_ELEMENTS) fail("tried to allocate list with too many elements");
  if (lt->kind != STRUCT) return initList(seg, ref, esizeOf(lt->kind), n);
  StructInfo* st = ready(lt->t.st);
  return initStructList(seg, ref, n, st->dataWords, st->ptrs);
}
static ListRef writableList(const ListInfo* lt, const Ptr& p) {
  if (!p.w || lt->kind != STRUCT) return listBehind(p, MAX_DEPTH, lt->kind);
  StructInfo* st = ready(lt->t.st);
  return growStructList(p.seg, p.ref, st->dataWords, st->ptrs);
}

static uint16_t discOf(const StructInfo* si, const StructRef& r) { return r.get<uint16_t>(si->discOffset); }
static bool isSet(const StructInfo* si, const StructRef& r, const Field* f) { return f->disc == NO_DISC || discOf(si, r) == f->disc; }
[[noreturn, gnu::noinline, gnu::cold]] static void failUnset(const StructInfo* si, const Field* f) {
  PyErr_Format(KjException, "expected isSetInUnion(field); Tried to get() a union member which is not currently initialized.; "
               "field.getProto().getName() = %U; schema.getProto().getDisplayName() = %s", f->name, schema::displayName(si->decl).c_str());
  throw PyErrSet();
}

// The pointer a builder writes to.
static Ptr writablePointer(const StructRef& r, const Field* f) {
  Ptr p = pointerOf(r, f);
  if (UNLIKELY(!p.ref)) fail("struct is smaller than its schema");
  return p;
}
static Ptr writableOrDefault(const StructRef& r, const Field* f) {
  Ptr p = writablePointer(r, f);
  if (UNLIKELY(!p.w && f->def)) {
    Ptr d = defaultPointer(f);
    copyPtr(p.seg, p.ref, d.seg, d.ref, MAX_DEPTH);
    p.w = load<uint64_t>(p.ref);
  }
  return p;
}
static StructRef writableStruct(const StructRef& r, const Field* f) {
  Ptr p = writableOrDefault(r, f);
  StructInfo* st = ready(f->t.st);
  return p.w ? growStruct(p.seg, p.ref, st->dataWords, st->ptrs) : initStruct(p.seg, p.ref, st->dataWords, st->ptrs);
}

static PyObject* anyObj(PyObject* owner, const Ptr& p, uint16_t depth) {
  AnyObj* o = newObj<AnyObj>(&AnyType);
  o->owner = Py_NewRef(owner);
  o->seg = p.seg;
  o->ref = p.w ? p.ref : nullptr;
  o->depth = depth;
  return (PyObject*)o;
}

template <bool B> [[gnu::noinline]] static PyObject* getObject(StructObj* o, const Field* f) {
  const StructRef& r = o->r;
  switch (f->kind) {
    default: fail("Cannot convert type to Python. Type is unhandled");
    case ENUM: return enumObj(f->t.en, r.get<uint16_t>(f->off, f->def));
    case TEXT:
    case DATA: return blobObj(f->kind, blobBehind(B ? writableOrDefault(r, f) : readPointer(r, f), f->kind));
    case GROUP: return newStruct<B>(f->t.st, rootOf(o), r);
    case STRUCT: return newStruct<B>(f->t.st, rootOf(o), B ? writableStruct(r, f) : structBehind(readPointer(r, f), r.depth));
    case LIST:
      return newList(B, f->t.lt, rootOf(o), B ? writableList(f->t.lt, writableOrDefault(r, f)) : listBehind(readPointer(r, f), r.depth, f->t.lt->kind));
    case ANYPTR: return anyObj(rootOf(o), readPointer(r, f), r.depth);
  }
}

template <bool B> static inline PyObject* getField(StructInfo* si, StructObj* o, const Field* f) {
  if (f->disc != NO_DISC && UNLIKELY(discOf(si, o->r) != f->disc)) failUnset(si, f);
  return f->kind < TEXT ? scalar(f->kind, FieldSource{o->r, f}) : getObject<B>(o, f);  // apart, so that scalars get a small frame
}

static PyObject* getElement(bool b, const ListInfo* lt, const ListRef& l, uint32_t i, PyObject* owner) {
  switch (lt->kind) {
    default: return scalar(lt->kind, ElementSource{l, i});
    case ENUM: return enumObj(lt->t.en, load<uint16_t>(l.at(i)));
    case TEXT:
    case DATA: return blobObj(lt->kind, blobBehind(elementPointer(l, i), lt->kind));
    case STRUCT: return b ? newStruct<true>(lt->t.st, owner, l.structAt(i)) : newStruct<false>(lt->t.st, owner, l.structAt(i));
    case LIST: {
      const ListInfo* inner = lt->t.lt;
      Ptr p = elementPointer(l, i);
      return newList(b, inner, owner, b ? writableList(inner, p) : listBehind(p, l.depth, inner->kind));
    }
  }
}

// ***** to_dict: straight from the wire, without intermediate objects *****

struct Dump {
  PyObject* root;
  bool verbose, b64;
  bool builder;  // like in pycapnp, dumping a builder initializes the structs it visits
};

static PyObject* toDict(StructInfo* si, const StructRef& r, const Dump& how);

template <typename T, typename F> static PyObject* scalarList(const ListRef& l, F make) {
  Ref out(PyList_New(l.count));
  for (uint32_t i = 0; i < l.count; i++) PyList_SET_ITEM(out.p, i, need(make(load<T>(l.at(i)))));
  return out.release();
}

static PyObject* toList(const ListInfo* lt, const ListRef& l, const Dump& how);

static PyObject* blobValue(uint32_t kind, const Blob& b, bool b64) {
  PyObject* v = need(blobObj(kind, b));
  if (kind == TEXT || !b64) return v;
  Ref owned(v);
  return need(PyObject_CallOneArg(hooks.b64encode, v));
}

static PyObject* fieldValue(const StructRef& r, const Field* f, const Dump& how) {
  switch (f->kind) {
    default: return need(scalar(f->kind, FieldSource{r, f}));
    case ENUM: return Py_NewRef(enumName(ready(f->t.en), r.get<uint16_t>(f->off, f->def)));
    case TEXT:
    case DATA: return blobValue(f->kind, blobBehind(readPointer(r, f), f->kind), how.b64);
    case GROUP: return toDict(f->t.st, r, how);
    case STRUCT: return toDict(f->t.st, how.builder ? writableStruct(r, f) : structBehind(readPointer(r, f), r.depth), how);
    case LIST: return toList(f->t.lt, how.builder ? writableList(f->t.lt, writableOrDefault(r, f)) : listBehind(readPointer(r, f), r.depth, f->t.lt->kind), how);
    case ANYPTR: return anyObj(how.root, readPointer(r, f), r.depth);
  }
}

static PyObject* toList(const ListInfo* lt, const ListRef& l, const Dump& how) {
  switch (lt->kind) {
    case FLOAT32: return scalarList<float>(l, [](float v) { return PyFloat_FromDouble(v); });
    case FLOAT64: return scalarList<double>(l, [](double v) { return PyFloat_FromDouble(v); });
  }
  Ref out(PyList_New(l.count));
  for (uint32_t i = 0; i < l.count; i++) {
    PyObject* v;
    switch (lt->kind) {
      default: v = need(scalar(lt->kind, ElementSource{l, i})); break;
      case ENUM: v = Py_NewRef(enumName(ready(lt->t.en), load<uint16_t>(l.at(i)))); break;
      case TEXT:
      case DATA: v = blobValue(lt->kind, blobBehind(elementPointer(l, i), lt->kind), how.b64); break;
      case STRUCT: v = toDict(lt->t.st, l.structAt(i), how); break;
      case LIST: v = toList(lt->t.lt, how.builder ? writableList(lt->t.lt, elementPointer(l, i)) : listBehind(elementPointer(l, i), l.depth, lt->t.lt->kind), how); break;
    }
    PyList_SET_ITEM(out.p, i, v);
  }
  return out.release();
}

static void dictSet(PyObject* d, PyObject* k, PyObject* v) {
  int err = PyDict_SetItem(d, k, v);
  Py_DECREF(v);
  if (err) throw PyErrSet();
}

static bool has(const StructInfo* si, const StructRef& r, const Field* f) {
  if (!isSet(si, r, f)) return false;
  return f->kind < TEXT || f->kind == ENUM || f->kind == GROUP || pointerOf(r, f).w;
}

static PyObject* toDict(StructInfo* si, const StructRef& r, const Dump& how) {
  ready(si);
  Nest nest;  // verbose dumps of recursive types never end
  Ref out(_PyDict_NewPresized(si->nfields - si->nunion + 1));
  if (si->nunion) {
    uint16_t d = discOf(si, r);
    if (Field* f = d < si->nunion ? si->byDisc[d] : nullptr) {
      try {
        dictSet(out, f->name, fieldValue(r, f, how));
      } catch (const Error& e) {  // pycapnp leaves out most unreadable union members
        if (e.inUnions) throw;
      }
    }
  }
  for (uint32_t i = 0; i < si->nfields; i++) {
    const Field* f = si->order[i];
    if (f->disc == NO_DISC && (how.verbose || has(si, r, f))) dictSet(out, f->name, fieldValue(r, f, how));
  }
  return out.release();
}

// ***** writing Python values *****

// Raises what pycapnp would: it converts the value before it looks at the field's type.
[[noreturn, gnu::noinline, gnu::cold]] static void failType(PyObject* v, PyObject* name) {
  if (PyUnicode_Check(v)) need(PyUnicode_AsUTF8(v) ? v : nullptr);
  if (PyLong_CheckExact(v)) {
    int overflow = 0;
    if (PyLong_AsLongLongAndOverflow(v, &overflow), overflow) PyErr_Clear(), PyLong_AsUnsignedLongLong(v);
    if (PyErr_Occurred()) { PyErr_Clear(); PyErr_SetString(PyExc_OverflowError, "Python int too large to convert to C long"); throw PyErrSet(); }
  }
  if (PyMemoryView_Check(v) && !PyBuffer_IsContiguous(PyMemoryView_GET_BUFFER(v), 'C')) {
    PyErr_SetString(PyExc_BufferError, "memoryview: underlying buffer is not C-contiguous");
    throw PyErrSet();
  }
  if (PyDict_CheckExact(v)) { PyErr_Format(PyExc_AttributeError, "'%S' can't be set from a dict", name); throw PyErrSet(); }
  bool known = PyLong_CheckExact(v) || PyFloat_CheckExact(v) || PyBool_Check(v) || PyBytes_CheckExact(v) || PyMemoryView_Check(v) ||
               PyUnicode_Check(v) || PyList_CheckExact(v) || PyTuple_CheckExact(v) || PyDict_CheckExact(v) || v == Py_None ||
               isStruct(v) || isList(v) || Py_IS_TYPE(v, &EnumType) || Py_IS_TYPE(v, &AnyType);
  if (known) fail("Value type mismatch.");
  PyErr_Format(KjException, "Tried to set field: '%S' with a value of: '%S' which is an unsupported type: '%S'", name, v, (PyObject*)Py_TYPE(v));
  throw PyErrSet();
}

static uint16_t enumerantNamed(const EnumInfo* en, PyObject* name) {
  for (uint32_t i = 0; i < en->count; i++) if (en->names[i] == name) return i;
  for (uint32_t i = 0; i < en->count; i++) if (PyUnicode_Compare(en->names[i], name) == 0) return i;
  noSuch("enum", name);
}

static inline int64_t asInt64(PyObject* v, int* overflow) {
  if (LIKELY(PyUnstable_Long_IsCompact((PyLongObject*)v))) return *overflow = 0, PyUnstable_Long_CompactValue((PyLongObject*)v);
  return PyLong_AsLongLongAndOverflow(v, overflow);
}

static uint64_t intBits(uint32_t kind, PyObject* v, PyObject* name) {  // range-checked, two's complement
  static const struct { int64_t min; uint64_t max; } ranges[] = {
    {INT8_MIN, INT8_MAX}, {INT16_MIN, INT16_MAX}, {INT32_MIN, INT32_MAX}, {INT64_MIN, INT64_MAX},
    {0, UINT8_MAX}, {0, UINT16_MAX}, {0, UINT32_MAX}, {0, UINT64_MAX}};
  auto& range = ranges[kind == ENUM ? UINT16 - INT8 : kind - INT8];
  if (PyLong_CheckExact(v)) {
    int overflow;
    int64_t s = asInt64(v, &overflow);
    uint64_t u = s;
    if (UNLIKELY(overflow)) {
      if (overflow < 0) { PyErr_SetString(PyExc_OverflowError, "Python int too large to convert to C long"); throw PyErrSet(); }
      u = PyLong_AsUnsignedLongLong(v);
      if (PyErr_Occurred()) throw PyErrSet();
    }
    if (UNLIKELY(!overflow && s < 0 ? s < range.min : u > range.max)) fail("Value out-of-range for requested type.");
    return u;
  }
  if (PyFloat_CheckExact(v)) {
    double d = PyFloat_AS_DOUBLE(v);
    if (!(d >= double(range.min) && d < ldexp(double(range.max / 2 + 1), 1) && trunc(d) == d)) fail("Value out-of-range for requested type.");
    return d < 0 ? uint64_t(int64_t(d)) : uint64_t(d);
  }
  failType(v, name);
}

template <typename T> static T floatOf(PyObject* v, PyObject* name) {
  if (PyFloat_CheckExact(v)) return T(PyFloat_AS_DOUBLE(v));
  if (!PyLong_CheckExact(v)) failType(v, name);
  int overflow;
  int64_t s = asInt64(v, &overflow);
  if (!overflow) return T(s);
  if (overflow < 0) { PyErr_SetString(PyExc_OverflowError, "Python int too large to convert to C long"); throw PyErrSet(); }
  uint64_t u = PyLong_AsUnsignedLongLong(v);
  if (PyErr_Occurred()) throw PyErrSet();
  return T(u);
}

static bool boolOf(PyObject* v, PyObject* name) {
  if (!PyBool_Check(v)) failType(v, name);
  return v == Py_True;
}

static uint16_t enumBits(EnumInfo* en, PyObject* v, bool allowInt, PyObject* name) {
  ready(en);
  if (PyUnicode_Check(v)) { need(PyUnicode_AsUTF8(v) ? v : nullptr); return enumerantNamed(en, v); }
  if (PyLong_CheckExact(v) && allowInt) return intBits(ENUM, v, name);
  if (PyBytes_CheckExact(v)) return enumerantNamed(en, Ref(PyUnicode_DecodeUTF8(PyBytes_AS_STRING(v), PyBytes_GET_SIZE(v), nullptr)));
  if (PyMemoryView_Check(v) && PyBuffer_IsContiguous(PyMemoryView_GET_BUFFER(v), 'C')) noSuch("enum", v);
  if (!Py_IS_TYPE(v, &EnumType) || !same(((EnumObj*)v)->en->decl, en->decl)) failType(v, name);
  return ((EnumObj*)v)->raw;
}

// Convert v to `kind` and hand its bits to store(uintN_t). Not for bools and pointers.
template <typename F> static inline void withBits(uint32_t kind, TypeRef t, PyObject* v, bool enumFromInt, PyObject* name, F store) {
  switch (kind) {
    case VOID: if (v != Py_None) failType(v, name); return;
    case FLOAT32: return store(bitcast<uint32_t>(floatOf<float>(v, name)));
    case FLOAT64: return store(bitcast<uint64_t>(floatOf<double>(v, name)));
    case INT8:
    case UINT8: return store(uint8_t(intBits(kind, v, name)));
    case INT16:
    case UINT16: return store(uint16_t(intBits(kind, v, name)));
    case INT32:
    case UINT32: return store(uint32_t(intBits(kind, v, name)));
    case INT64:
    case UINT64: return store(uint64_t(intBits(kind, v, name)));
    case ENUM: return store(enumBits(t.en, v, enumFromInt, name));
    default: fail("can't set element of this type");
  }
}

static void fromDict(StructInfo* si, const StructRef& r, PyObject* dict);
static void setElement(const ListInfo* lt, const ListRef& l, uint32_t i, PyObject* v, PyObject* name);

static bool sameType(const ListInfo* a, const ListInfo* b) {
  if (a->kind != b->kind) return false;
  if (a->kind == STRUCT) return same(a->t.st->decl, b->t.st->decl);
  if (a->kind == ENUM) return same(a->t.en->decl, b->t.en->decl);
  return a->kind != LIST || sameType(a->t.lt, b->t.lt);
}

static void setBlob(uint32_t kind, Seg* seg, uint8_t* ref, PyObject* v, PyObject* name) {
  const char* p;
  Py_ssize_t n;
  Py_buffer view;
  view.obj = nullptr;
  if (PyUnicode_Check(v)) {
    p = PyUnicode_AsUTF8AndSize(v, &n);
    if (!p) throw PyErrSet();
  } else if (PyBytes_CheckExact(v)) {
    p = PyBytes_AS_STRING(v);
    n = PyBytes_GET_SIZE(v);
  } else if (PyMemoryView_Check(v)) {
    if (PyObject_GetBuffer(v, &view, PyBUF_CONTIG_RO) < 0) throw PyErrSet();
    p = (const char*)view.buf;
    n = view.len;
  } else {
    if (PyList_CheckExact(v) || PyTuple_CheckExact(v)) { PyErr_Format(PyExc_TypeError, "'%S' can't be set from a list", name); throw PyErrSet(); }
    failType(v, name);
  }
  struct Release { Py_buffer* v; ~Release() { if (v->obj) PyBuffer_Release(v); } } release{&view};
  char* dst = initBlob(seg, ref, n, kind == TEXT);
  if (n) memcpy(dst, p, n);
}

struct Buffer : Py_buffer {
  Buffer(PyObject* v, int flags) { if (PyObject_GetBuffer(v, this, flags) < 0) throw PyErrSet(); }
  Buffer(const Buffer&) = delete;
  ~Buffer() { PyBuffer_Release(this); }
};

template <typename From, typename To> static void copyFloats(uint8_t* dst, const Py_buffer& b) {
  const char* p = (const char*)b.buf;
  for (Py_ssize_t i = 0, n = b.shape[0], step = b.strides[0]; i < n; i++) store(dst + i * sizeof(To), To(load<From>(p + i * step)));
}

// One-dimensional arrays of float or double, in particular numpy's. Upstream needs a list.
static bool setFloats(ListInfo* lt, Seg* seg, uint8_t* ref, PyObject* v) {
  Buffer b(v, PyBUF_STRIDES | PyBUF_FORMAT);
  if (b.ndim != 1 || !b.shape || !b.strides || !b.format || (strcmp(b.format, "f") && strcmp(b.format, "d"))) return false;
  uint8_t* dst = initListOf(lt, seg, ref, b.shape[0]).data;
  bool from32 = b.format[0] == 'f', to32 = lt->kind == FLOAT32;
  (from32 ? to32 ? copyFloats<float, float> : copyFloats<float, double> : to32 ? copyFloats<double, float> : copyFloats<double, double>)(dst, b);
  return true;
}

static void setPointer(uint32_t kind, TypeRef t, Seg* seg, uint8_t* ref, PyObject* v, PyObject* name) {
  switch (kind) {
    case TEXT:
    case DATA: return setBlob(kind, seg, ref, v, name);
    case STRUCT:
      if (!isStruct(v) || !same(infoOfAny(v)->decl, t.st->decl)) failType(v, name);
      setStruct(seg, ref, ((StructObj*)v)->r);
      return;
    case LIST:
      if (PyList_CheckExact(v) || PyTuple_CheckExact(v)) {
        Py_ssize_t n = Py_SIZE(v);
        PyObject** items = PySequence_Fast_ITEMS(v);
        ListRef l = initListOf(t.lt, seg, ref, n);
        Py_ssize_t i = 0;
        if (t.lt->kind == FLOAT32) for (; i < n && PyFloat_CheckExact(items[i]); i++) store(l.data + i * 4, float(PyFloat_AS_DOUBLE(items[i])));
        for (; i < n; i++) {  // converting an element may run Python code, which could change the list
          if (UNLIKELY(Py_SIZE(v) != n)) { PyErr_SetString(PyExc_RuntimeError, "list changed size during assignment"); throw PyErrSet(); }
          Ref item(Py_NewRef(PySequence_Fast_GET_ITEM(v, i)));
          setElement(t.lt, l, i, item, name);
        }
        return;
      }
      if ((t.lt->kind == FLOAT32 || t.lt->kind == FLOAT64) && PyObject_CheckBuffer(v) && !PyMemoryView_Check(v) && setFloats(t.lt, seg, ref, v)) return;
      if (!isList(v) || !sameType(((ListObj*)v)->lt, t.lt)) failType(v, name);
      return setList(seg, ref, ((ListObj*)v)->l);
    case ANYPTR:
      if (isStruct(v)) { setStruct(seg, ref, ((StructObj*)v)->r); return; }
      if (isList(v)) return setList(seg, ref, ((ListObj*)v)->l);
      if (Py_IS_TYPE(v, &AnyType)) {
        AnyObj* a = (AnyObj*)v;
        static const uint64_t null = 0;
        return a->ref ? copyPtr(seg, ref, a->seg, a->ref, a->depth) : copyPtr(seg, ref, seg, (const uint8_t*)&null, 1);
      }
      return setBlob(TEXT, seg, ref, v, name);
    default: fail("can't set a field of this type");
  }
}

static void setElement(const ListInfo* lt, const ListRef& l, uint32_t i, PyObject* v, PyObject* name) {
  switch (lt->kind) {
    case BOOL: {
      uint8_t mask = 1 << i % 8;
      l.data[i / 8] = boolOf(v, name) ? l.data[i / 8] | mask : l.data[i / 8] & ~mask;
      return;
    }
    case STRUCT:
      if (PyDict_CheckExact(v)) return fromDict(ready(lt->t.st), l.structAt(i), v);
      if (!isStruct(v) || !same(infoOfAny(v)->decl, lt->t.st->decl)) failType(v, name);
      return copyContent(l.structAt(i), ((StructObj*)v)->r);
    case TEXT: case DATA: case LIST: return setPointer(lt->kind, lt->t, l.seg, l.ptrAt(i), v, name);
    default: withBits(lt->kind, lt->t, v, false, name, [&](auto bits) { store(l.at(i), bits); });
  }
}

static void setDisc(const StructInfo* si, const StructRef& r, const Field* f) {
  if (f->disc != NO_DISC) r.set<uint16_t>(si->discOffset, f->disc);
}

static void clearGroup(StructInfo* si, const StructRef& r);

static void clearField(StructInfo* si, const StructRef& r, const Field* f) {
  static const uint8_t bytes[] = {0, 0, 1, 2, 4, 8, 1, 2, 4, 8, 4, 8, 0, 0, 0, 2};
  setDisc(si, r, f);
  if (f->kind == GROUP) return clearGroup(ready(f->t.st), r);
  if (f->kind == BOOL) { if (f->off / 8 < r.dataBytes) r.data[f->off / 8] &= ~(1 << f->off % 8); return; }
  if (f->kind < TEXT || f->kind == ENUM) { if (f->off + bytes[f->kind] <= r.dataBytes) memset(r.data + f->off, 0, bytes[f->kind]); return; }
  Ptr p = writablePointer(r, f);
  if (p.w) {
    zeroPtr(p.seg, p.ref);
    store(p.ref, uint64_t(0));
  }
}

static void clearGroup(StructInfo* si, const StructRef& r) {
  if (si->nunion && si->byDisc[0]) clearField(si, r, si->byDisc[0]);
  for (uint32_t i = 0; i < si->nfields; i++) if (si->order[i]->disc == NO_DISC) clearField(si, r, si->order[i]);
}

static void copyGroup(StructInfo* si, const StructRef& d, const StructRef& s) {
  uint16_t which = si->nunion ? discOf(si, s) : 0;
  for (uint32_t i = 0; i < si->nfields; i++) {
    const Field* f = si->order[i];
    if (f->disc == NO_DISC ? !has(si, s, f) : f->disc != which) continue;
    setDisc(si, d, f);
    switch (f->kind) {
      case VOID: break;
      case BOOL: if (s.bit(f->off)) d.data[f->off / 8] |= 1 << f->off % 8; else d.data[f->off / 8] &= ~(1 << f->off % 8); break;
      case INT8: case UINT8: d.set(f->off, s.get<uint8_t>(f->off)); break;
      case INT16: case UINT16: case ENUM: d.set(f->off, s.get<uint16_t>(f->off)); break;
      case INT32: case UINT32: case FLOAT32: d.set(f->off, s.get<uint32_t>(f->off)); break;
      case INT64: case UINT64: case FLOAT64: d.set(f->off, s.get<uint64_t>(f->off)); break;
      case GROUP: clearGroup(ready(f->t.st), d); copyGroup(f->t.st, d, s); break;
      default: {
        Ptr from = pointerOf(s, f), to = writablePointer(d, f);
        if (from.w) copyPtr(to.seg, to.ref, from.seg, from.ref, s.depth);
      }
    }
  }
}

// Make f the active member of its union, if it's in one. pycapnp takes a dict to mean "what is there already".
static void switchTo(const StructInfo* si, const StructRef& r, const Field* f, PyObject* v) {
  if (f->disc == NO_DISC) return;
  if (UNLIKELY(PyDict_CheckExact(v) && !isSet(si, r, f))) failUnset(si, f);
  setDisc(si, r, f);
}

// inDict: a dict may switch the union to its field, like pycapnp's from_dict() does and its setattr doesn't
[[gnu::noinline]] static void setObject(StructInfo* si, const StructRef& r, const Field* f, PyObject* v, bool inDict) {
  if (PyDict_CheckExact(v) && (f->kind == STRUCT || f->kind == GROUP)) {
    if (!isSet(si, r, f)) {
      if (!inDict) failUnset(si, f);
      setDisc(si, r, f);
      if (f->kind == GROUP) clearGroup(ready(f->t.st), r);
      else { Ptr p = writablePointer(r, f); initStructOf(f->t.st, p.seg, p.ref); }
    }
    return fromDict(ready(f->t.st), f->kind == GROUP ? r : writableStruct(r, f), v);
  }
  switchTo(si, r, f, v);
  if (f->kind == GROUP) {
    StructInfo* st = ready(f->t.st);
    if (!isStruct(v) || !same(infoOfAny(v)->decl, st->decl)) failType(v, f->name);
    clearGroup(st, r);
    return copyGroup(st, r, ((StructObj*)v)->r);
  }
  Ptr p = writablePointer(r, f);
  setPointer(f->kind, f->t, p.seg, p.ref, v, f->name);
}

[[gnu::always_inline]] static inline void setScalar(StructInfo* si, const StructRef& r, const Field* f, PyObject* v) {
  switchTo(si, r, f, v);
  if (f->kind != BOOL) return withBits(f->kind, f->t, v, true, f->name, [&](auto bits) { r.set<decltype(bits)>(f->off, bits ^ decltype(bits)(f->def)); });
  if (UNLIKELY(f->off / 8 >= r.dataBytes)) fail("struct is smaller than its schema");
  uint8_t &byte = r.data[f->off / 8], mask = 1 << f->off % 8;
  byte = boolOf(v, f->name) ^ (f->def & 1) ? byte | mask : byte & ~mask;
}

static void setField(StructInfo* si, const StructRef& r, const Field* f, PyObject* v, bool inDict) {
  if (f->kind >= TEXT && f->kind != ENUM) return setObject(si, r, f, v, inDict);
  setScalar(si, r, f, v);
}

static void setNamed(StructInfo* si, const StructRef& r, PyObject* name, PyObject* v) {  // one item of a dict
  Field* f = findAny(si, name);
  if (UNLIKELY(!f)) noSuch("struct", name);
  if (f->kind == WHICH) return;
  if (f->kind == DATA && PyUnicode_Check(v)) return setField(si, r, f, Ref(PyObject_CallOneArg(hooks.b64decode, v)), true);
  setField(si, r, f, v, true);
}

static void fromDict(StructInfo* si, const StructRef& r, PyObject* dict) {
  Nest nest;
  PyObject *k, *v;
  Py_ssize_t pos = 0;
  while (PyDict_Next(dict, &pos, &k, &v)) {
    if (!PyUnicode_Check(k)) { PyErr_SetString(PyExc_TypeError, "field names must be strings"); throw PyErrSet(); }
    Ref key(Py_NewRef(k)), value(Py_NewRef(v));  // b64decode is Python code, which could change the dict
    setNamed(si, r, key, value);
  }
}

// For sizes and limits: anything with __index__, like numpy's integers
static unsigned long long asSize(PyObject* v) {
  if (LIKELY(PyLong_CheckExact(v))) return PyLong_AsUnsignedLongLong(v);
  Ref i(PyNumber_Index(v));
  return PyLong_AsUnsignedLongLong(i);
}

static PyObject* initField(StructInfo* si, StructObj* o, const Field* f, PyObject* sizeObj) {
  const StructRef& r = o->r;
  if (sizeObj == Py_None) {
    if (f->kind != STRUCT && f->kind != GROUP) fail("init() without a size is only valid for struct and object fields.");
    setDisc(si, r, f);
    if (f->kind == GROUP) {
      clearGroup(ready(f->t.st), r);
      return newStruct<true>(f->t.st, rootOf(o), r);
    }
    Ptr p = writablePointer(r, f);
    return newStruct<true>(f->t.st, rootOf(o), initStructOf(f->t.st, p.seg, p.ref));
  }
  unsigned long long n = asSize(sizeObj);
  if (PyErr_Occurred()) throw PyErrSet();
  if (f->kind != LIST && f->kind != TEXT && f->kind != DATA) fail("init() with size is only valid for list, text, or data fields.");
  setDisc(si, r, f);
  Ptr p = writablePointer(r, f);
  if (f->kind == LIST) return newList(true, f->t.lt, rootOf(o), initListOf(f->t.lt, p.seg, p.ref, n));
  char* b = initBlob(p.seg, p.ref, n > MAX_ELEMENTS ? MAX_ELEMENTS + 1ull : n, f->kind == TEXT);
  return blobObj(f->kind, {b, uint32_t(n)});
}

// ***** messages *****

static Root* newRoot(StructInfo* si, bool builder) {
  Root* o = newObj<Root>(&ready(si)->types[builder]);
  o->owner = nullptr;
  new (&o->r) StructRef();
  new (&o->msg) Msg();
  o->src = nullptr;
  o->written = false;
  return o;
}

// Parse the segment table of the message at p. Returns its size in words.
static size_t openMessage(Root* o, PyObject* src, const uint8_t* p, size_t words, uint64_t budget) {
  Msg& m = o->msg;
  o->src = Py_NewRef(src);
  m.budget = budget;
  if (words == 0) return 0;
  uint64_t n = uint64_t(load<uint32_t>(p)) + 1, off = n / 2 + 1;
  if (words < off) fail("Message ends prematurely in segment table.");
  if (n > 1) {  // the pointers and the Segs share one block
    m.more = (Seg**)malloc((n - 1) * (sizeof(Seg*) + sizeof(Seg)));
    if (!m.more) throw std::bad_alloc();
  }
  Seg* rest = (Seg*)(m.more + (n - 1));
  for (uint64_t i = 0; i < n; i++) {
    uint32_t size = load<uint32_t>(p + 4 + i * 4);
    if (words - off < size) fail(i ? "Message ends prematurely." : "Message ends prematurely in first segment.");
    Seg* s = i ? m.more[i - 1] = &rest[i - 1] : &m.first;
    *s = Seg{const_cast<uint8_t*>(p) + off * 8, size, size, uint32_t(i), &m};  // never written to: only builders are
    off += size;
  }
  m.nseg = n;
  return off;
}

static void readRoot(Root* o, uint16_t depth) {
  Seg* s = o->msg.seg(0);
  if (!s || s->words == 0) fail("Message did not contain a root pointer.");
  charge(&o->msg, 1, "Message did not contain a root pointer.");
  o->r = structBehind({s, s->p, load<uint64_t>(s->p)}, depth);
}

// CPython can't call methods without a bound object if tp_getattro is custom, and making one costs more than most methods
// do. So the last ones are reused. Their reference to self is borrowed until self dies or the slot is needed.
static PyCFunctionObject* bound[2];  // without and with keywords: most messages see one of each

static void unbind(PyCFunctionObject*& b) {
  PyCFunctionObject* old = b;
  b = nullptr;
  if (Py_REFCNT(old) > 1) Py_XINCREF(old->m_self);
  else old->m_self = nullptr;
  Py_DECREF(old);  // may run weakref callbacks
}

static PyObject* bindMethod(PyObject* self, PyMethodDef* m) {
  PyCFunctionObject*& b = bound[bool(m->ml_flags & METH_KEYWORDS)];
  if (UNLIKELY(!b || Py_REFCNT(b) > 1 || b->m_weakreflist || b->m_module || (b->m_ml != m && b->m_ml->ml_flags != m->ml_flags))) {
    PyCFunctionObject* fresh = (PyCFunctionObject*)PyCFunction_New(m, self);
    if (!fresh) return nullptr;
    while (b) unbind(b);  // it may run Python code, which may bind another
    b = fresh;
    Py_DECREF(self);
    PyObject_GC_UnTrack(b);  // gc.get_objects() must not find it once self is gone
  }
  b->m_ml = m;
  b->m_self = self;
  return Py_NewRef((PyObject*)b);
}

static void struct_dealloc(PyObject* self) {
  for (PyCFunctionObject*& b : bound) if (UNLIKELY(b && b->m_self == self && Py_REFCNT(b) > 1)) return unbind(b);  // which revives self
  PyCFunctionObject* dead[2] = {};
  for (int i = 0; i < 2; i++) {
    PyCFunctionObject*& b = bound[i];
    if (LIKELY(!b || b->m_self != self)) continue;
    b->m_self = nullptr;
    if (UNLIKELY(b->m_weakreflist)) dead[i] = b, b = nullptr;
  }
  for (PyCFunctionObject* d : dead) Py_XDECREF(d);
  StructObj* o = (StructObj*)self;
  if (o->owner) {
    Py_DECREF(o->owner);
    return freeObj<StructObj>(self);
  }
  Root* root = (Root*)o;
  if (root->src) {
    free(root->msg.more);
    Py_DECREF(root->src);
  } else {
    freeBuilder(&root->msg);
  }
  freeObj<Root>(self);
}

static Root* newBuilder(StructInfo* si, PyObject* firstWords, uint8_t*& ref, Seg*& seg) {
  uint32_t words = FIRST_SEGMENT_WORDS;
  if (firstWords && firstWords != Py_None) {
    unsigned long long n = asSize(firstWords);
    if (PyErr_Occurred()) throw PyErrSet();
    if (n > MAX_SEGMENT_WORDS) fail("first segment is too large");
    words = n;
  }
  Root* o = newRoot(si, true);
  Ref owned((PyObject*)o);
  o->msg.nextWords = words;
  ref = allocAnywhere(&o->msg, 1, seg);
  return (Root*)owned.release();
}

static PyObject* copyToBuilder(StructInfo* si, const StructRef& r, PyObject* firstWords) {
  uint8_t* ref;
  Seg* seg;
  Root* o = newBuilder(si, firstWords, ref, seg);
  Ref owned((PyObject*)o);
  setStruct(seg, ref, r);
  o->r = growStruct(seg, ref, si->dataWords, si->ptrs);
  return owned.release();
}

static bool sameName(PyObject* name, PyObject* interned) {
  return name == interned || (!PyUnicode_CHECK_INTERNED(name) && PyUnicode_Compare(name, interned) == 0);
}

// Collect up to N arguments by position or keyword.
template <int N> static void parseArgs(const char* fn, PyObject* const (&names)[N], PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames, PyObject* (&out)[N]) {
  if (nargs > N) { PyErr_Format(PyExc_TypeError, "%s() takes at most %d arguments", fn, N); throw PyErrSet(); }
  for (Py_ssize_t i = 0; i < nargs; i++) out[i] = args[i];
  Py_ssize_t nkw = kwnames ? PyTuple_GET_SIZE(kwnames) : 0;
  for (Py_ssize_t k = 0; k < nkw; k++) {
    int i = 0;
    while (i < N && !sameName(PyTuple_GET_ITEM(kwnames, k), names[i])) i++;
    if (i == N) { PyErr_Format(PyExc_TypeError, "%s() got an unexpected keyword argument '%U'", fn, PyTuple_GET_ITEM(kwnames, k)); throw PyErrSet(); }
    out[i] = args[nargs + k];
  }
}

static void readLimits(PyObject* traversal, PyObject* nesting, uint64_t& budget, uint16_t& depth) {
  budget = 8 * 1024 * 1024;
  depth = 64;
  static PyObject* last;  // almost always the same big number, which is slow to convert
  static uint64_t lastBudget;
  if (traversal && traversal != Py_None) {
    if (UNLIKELY(traversal != last)) {
      uint64_t n = asSize(traversal);
      if (PyErr_Occurred()) throw PyErrSet();
      budget = lastBudget = n;
      Py_XSETREF(last, Py_NewRef(traversal));  // may run __del__
    } else {
      budget = lastBudget;
    }
  }
  if (nesting && nesting != Py_None) {
    long n = PyLong_AsLong(nesting);
    if (PyErr_Occurred()) throw PyErrSet();
    depth = n < 0 ? 0 : n > MAX_DEPTH ? MAX_DEPTH : n;
  }
}

static void buffer_dealloc(PyObject* o) {
  PyBuffer_Release(&((BufferObj*)o)->view);
  freeObj<BufferObj>(o);
}

// Returns an owned object that keeps [p, p + size) alive and unmoved. Not a memoryview: gc.get_objects() finds those, and they can be released.
static PyObject* openBuffer(PyObject* buf, const uint8_t*& p, size_t& size) {
  if (PyBytes_Check(buf)) {
    p = (const uint8_t*)PyBytes_AS_STRING(buf);
    size = PyBytes_GET_SIZE(buf);
    return Py_NewRef(buf);
  }
  if (!PyObject_CheckBuffer(buf)) { PyErr_SetString(PyExc_TypeError, "expected buffer-like object in FlatArrayMessageReader"); throw PyErrSet(); }
  Ref view((PyObject*)newObj<BufferObj>(&BufferType));
  Py_buffer* b = &((BufferObj*)view.p)->view;
  b->obj = nullptr;
  if (PyObject_GetBuffer(buf, b, PyBUF_FULL_RO) < 0) { b->obj = nullptr; throw PyErrSet(); }
  if (!PyBuffer_IsContiguous(b, 'C')) { PyErr_SetString(PyExc_ValueError, "Invalid buffer passed to BufferView"); throw PyErrSet(); }
  p = (const uint8_t*)b->buf;
  size = b->len;
  return view.release();
}

static PyObject* info_from_bytes(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
  try {
    static PyObject* const names[] = {intern("buf"), intern("traversal_limit_in_words"), intern("nesting_limit"), intern("builder")};
    PyObject* a[4] = {};
    parseArgs("from_bytes", names, args, nargs, kwnames, a);
    if (!a[0]) { PyErr_SetString(PyExc_TypeError, "from_bytes() missing required argument 'buf'"); return nullptr; }
    StructInfo* si = ((InfoObj*)self)->si;
    uint64_t budget;
    uint16_t depth;
    readLimits(a[1], a[2], budget, depth);
    const uint8_t* p;
    size_t size;
    Ref src(openBuffer(a[0], p, size));
    if (size % 8) { PyErr_SetString(PyExc_ValueError, "input length must be a multiple of eight bytes"); return nullptr; }
    Root* o = newRoot(si, false);
    Ref owned((PyObject*)o);
    openMessage(o, src, p, size / 8, budget);
    readRoot(o, depth);
    if (truth(a[3])) return copyToBuilder(si, o->r, nullptr);
    return owned.release();
  } CATCH(nullptr)
}

static PyObject* info_read_multiple_bytes(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
  try {
    static PyObject* const names[] = {intern("buf"), intern("traversal_limit_in_words"), intern("nesting_limit")};
    PyObject* a[3] = {};
    parseArgs("read_multiple_bytes", names, args, nargs, kwnames, a);
    if (!a[0]) { PyErr_SetString(PyExc_TypeError, "read_multiple_bytes() missing required argument 'buf'"); return nullptr; }
    uint64_t budget;
    uint16_t depth;
    readLimits(a[1], a[2], budget, depth);
    const uint8_t* p;
    size_t size;
    Ref src(openBuffer(a[0], p, size));
    MultiReader* o = newObj<MultiReader>(&MultiType);
    o->src = src.release();
    o->p = p;
    o->size = size;
    o->off = 0;
    o->si = ((InfoObj*)self)->si;
    o->budget = budget;
    o->depth = depth;
    return (PyObject*)o;
  } CATCH(nullptr)
}

static PyObject* multi_next(PyObject* self) {
  MultiReader* it = (MultiReader*)self;
  if (it->off == it->size) return nullptr;
  try {
    Root* o = newRoot(it->si, false);
    Ref owned((PyObject*)o);
    it->off += openMessage(o, it->src, it->p + it->off, (it->size - it->off) / 8, it->budget) * 8;
    readRoot(o, it->depth);
    return owned.release();
  } CATCH(nullptr)
}
static void multi_dealloc(PyObject* self) {
  Py_DECREF(((MultiReader*)self)->src);
  PyObject_Free(self);
}

static PyObject* info_new_message(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
  try {
    StructInfo* si = ready(((InfoObj*)self)->si);
    if (nargs > 1) { PyErr_SetString(PyExc_TypeError, "new_message() takes at most 1 positional argument"); return nullptr; }
    static PyObject* const first = intern("num_first_segment_words");
    PyObject* firstWords = nargs ? args[0] : nullptr;
    Py_ssize_t nkw = kwnames ? PyTuple_GET_SIZE(kwnames) : 0;
    for (Py_ssize_t i = 0; i < nkw; i++) {
      if (sameName(PyTuple_GET_ITEM(kwnames, i), first)) firstWords = args[nargs + i];
    }
    uint8_t* ref;
    Seg* seg;
    Root* o = newBuilder(si, firstWords, ref, seg);
    Ref owned((PyObject*)o);
    o->r = initStruct(seg, ref, si->dataWords, si->ptrs);
    for (Py_ssize_t i = 0; i < nkw; i++) {
      PyObject* k = PyTuple_GET_ITEM(kwnames, i);
      if (args[nargs + i] == firstWords && sameName(k, first)) continue;
      setNamed(si, o->r, k, args[nargs + i]);
    }
    return owned.release();
  } CATCH(nullptr)
}

// ***** struct types *****

static void asAttributeError() {  // like pycapnp's KjException._to_python()
  if (!PyErr_ExceptionMatches(KjException)) return;
  PyObject* e = PyErr_GetRaisedException();
  PyObject* s = PyObject_Str(e);
  const char* msg = s ? PyUnicode_AsUTF8(s) : nullptr;
  if (msg && strstr(msg, "has no such")) {
    PyErr_SetString(PyExc_AttributeError, msg);
    Py_DECREF(e);
  } else {
    PyErr_SetRaisedException(e);
  }
  Py_XDECREF(s);
}

static PyObject* whichObj(StructInfo* si, const StructRef& r) {  // borrowed
  uint16_t d = si->nunion ? discOf(si, r) : 0;
  if (UNLIKELY(d >= si->nunion || !si->byDisc[d])) fail("Attempted to call which on a non-union type");
  if (UNLIKELY(!si->which_objs[d])) {
    WhichObj* w = newObj<WhichObj>(&WhichType);
    w->call = [](PyObject* self, PyObject* const*, size_t nargsf, PyObject* kw) -> PyObject* {
      if (PyVectorcall_NARGS(nargsf) || (kw && PyTuple_GET_SIZE(kw))) { PyErr_SetString(PyExc_TypeError, "which() takes no arguments"); return nullptr; }
      return Py_NewRef(((WhichObj*)self)->name);
    };
    w->name = Py_NewRef(si->byDisc[d]->name);
    w->raw = d;
    si->which_objs[d] = (PyObject*)w;
  }
  return si->which_objs[d];
}


template <bool B> static PyObject* struct_getattro(PyObject* self, PyObject* name) {
  StructInfo* si = infoOf<B>(self);
  Field* f = find(si, name);
  if (UNLIKELY(!f || f->shadowed)) {
    if (PyObject* d = _PyType_Lookup(Py_TYPE(self), name)) {
      return Py_IS_TYPE(d, &PyMethodDescr_Type) ? bindMethod(self, ((PyMethodDescrObject*)d)->d_method) : PyObject_GenericGetAttr(self, name);
    }
    try {
      f = findField(si, name);
    } catch (const PyErrSet&) {
      asAttributeError();
      return nullptr;
    }
  }
  try {
    if (f->kind == WHICH) return Py_NewRef(whichObj(si, ((StructObj*)self)->r));
    return getField<B>(si, (StructObj*)self, f);
  } CATCH(nullptr)
}

static int builder_setattro(PyObject* self, PyObject* name, PyObject* v) {
  if (UNLIKELY(!v)) {
    PyErr_Format(PyExc_AttributeError, "'%s' object has no attribute '%S'", Py_TYPE(self)->tp_name, name);
    return -1;
  }
  StructInfo* si = infoOf<true>(self);
  auto set = [&]() -> int {
    try {
      Field* f = find(si, name);
      setField(si, ((StructObj*)self)->r, f && f->kind != WHICH ? f : findField(si, name), v, false);
      return 0;
    } CATCH(-1)
  };
  int r = set();
  if (UNLIKELY(r)) asAttributeError();
  return r;
}

static Field* fieldArg(StructInfo* si, PyObject* arg) {
  if (Py_TYPE(arg)->tp_base != &FieldType) { PyErr_SetString(PyExc_TypeError, "expected a _StructSchemaField"); throw PyErrSet(); }
  FieldObj* field = (FieldObj*)arg;
  if (UNLIKELY(field->si != si)) {
    if (field->si->decl != si->decl && same(field->si->decl, si->decl)) return findField(si, field->f->name);  // same struct from another load()
    fail("expected field.getContainingStruct() == schema; `field` is not a field of this struct.");
  }
  return field->f;
}

template <bool B> static PyObject* struct_get(PyObject* self, PyObject* name, bool byField) {
  try {
    StructInfo* si = infoOf<B>(self);
    if (!byField && !PyUnicode_Check(name)) { PyErr_SetString(PyExc_TypeError, "field name must be a string"); return nullptr; }
    Field* f = byField ? fieldArg(si, name) : findField(si, name);
    return getField<B>(si, (StructObj*)self, f);
  } CATCH(nullptr)
}
template <bool B> static PyObject* struct__get(PyObject* self, PyObject* name) { return struct_get<B>(self, name, false); }
template <bool B> static PyObject* struct__get_by_field(PyObject* self, PyObject* field) { return struct_get<B>(self, field, true); }

static PyObject* struct__has(PyObject* self, PyObject* name) {
  try {
    StructInfo* si = infoOfAny(self);
    if (PyUnicode_Check(name)) return PyBool_FromLong(has(si, ((StructObj*)self)->r, findField(si, name)));
    return PyBool_FromLong(has(si, ((StructObj*)self)->r, fieldArg(si, name)));
  } CATCH(nullptr)
}

static PyObject* struct_to_dict(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
  try {
    static PyObject* const names[] = {intern("verbose"), intern("ordered"), intern("encode_bytes_as_base64")};
    PyObject* a[3] = {};
    parseArgs("to_dict", names, args, nargs, kwnames, a);
    StructObj* o = (StructObj*)self;
    return toDict(infoOfAny(self), o->r, {rootOf(o), truth(a[0]), truth(a[2]), isBuilder(self)});
  } CATCH(nullptr)
}

static PyObject* struct_as_builder(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
  try {
    static PyObject* const names[] = {intern("num_first_segment_words")};
    PyObject* a[1] = {};
    parseArgs("as_builder", names, args, nargs, kwnames, a);
    return copyToBuilder(infoOfAny(self), ((StructObj*)self)->r, a[0]);
  } CATCH(nullptr)
}

static PyObject* struct_total_size(PyObject* self, void*) {
  try {
    const StructRef& r = ((StructObj*)self)->r;
    uint64_t words = (r.dataBytes + 7) / 8 + r.nptrs, budget = r.nptrs ? r.seg->msg->budget : 0;
    for (uint32_t i = 0; i < r.nptrs; i++) words += totalWords(r.seg, r.ptrs() + i * 8, r.depth);
    if (r.nptrs) r.seg->msg->budget = budget;  // it's likely about to be traversed again
    return PyObject_CallFunction(hooks.size, "Ki", (unsigned long long)words, 0);
  } CATCH(nullptr)
}

static PyObject* handleOf(StructInfo* si);

static PyObject* struct_schema(PyObject* self, void*) {
  try {
    StructInfo* si = infoOfAny(self);
    if (!si->schema) {
      Ref made(PyObject_CallOneArg(hooks.schema, handleOf(si)));
      if (!si->schema) si->schema = made.release();  // another thread may have been here
    }
    return Py_NewRef(si->schema);
  } CATCH(nullptr)
}

static PyObject* struct_dir(PyObject* self, PyObject*) {
  try {
    StructInfo* si = infoOfAny(self);
    Ref names(PyObject_Dir((PyObject*)Py_TYPE(self)));
    for (uint32_t i = 0; i < si->nfields; i++) {
      if (!si->order[i]->shadowed && PyList_Append(names, si->order[i]->name) < 0) return nullptr;
    }
    return names.release();
  } CATCH(nullptr)
}

static PyObject* struct_str(PyObject* self) { return PyObject_CallOneArg(hooks.str, self); }
static PyObject* struct_repr(PyObject* self) { return PyObject_CallOneArg(hooks.repr, self); }
static PyObject* struct_reduce(PyObject* self, PyObject*) { return PyObject_CallOneArg(hooks.reduce, self); }
static PyObject* struct_enter(PyObject* self, PyObject*) { return Py_NewRef(self); }

static PyObject* builder__set(PyObject* self, PyObject* const* args, Py_ssize_t nargs) {
  if (nargs != 2) { PyErr_SetString(PyExc_TypeError, "_set() takes a field and a value"); return nullptr; }
  try {
    StructInfo* si = infoOf<true>(self);
    if (PyUnicode_Check(args[0])) {
      setField(si, ((StructObj*)self)->r, findField(si, args[0]), args[1], false);
    } else {
      Field* f = fieldArg(si, args[0]);
      if (PyTuple_CheckExact(args[1])) { PyErr_Format(KjException, "Tried to set field: '%U' with a tuple, which is an unsupported type", f->name); return nullptr; }
      setField(si, ((StructObj*)self)->r, f, args[1], false);
    }
    Py_RETURN_NONE;
  } CATCH(nullptr)
}

static PyObject* builder_init(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
  try {
    static PyObject* const names[] = {intern("field"), intern("size")};
    PyObject* a[2] = {nullptr, Py_None};
    parseArgs("init", names, args, nargs, kwnames, a);
    if (!a[0]) { PyErr_SetString(PyExc_TypeError, "init() missing required argument 'field'"); return nullptr; }
    StructInfo* si = infoOf<true>(self);
    return initField(si, (StructObj*)self, PyUnicode_Check(a[0]) ? findField(si, a[0]) : fieldArg(si, a[0]), a[1]);
  } CATCH(nullptr)
}

static PyObject* builder_from_dict(PyObject* self, PyObject* dict) {
  if (!PyDict_Check(dict)) { PyErr_SetString(PyExc_TypeError, "from_dict() expects a dict"); return nullptr; }
  try {
    fromDict(infoOf<true>(self), ((StructObj*)self)->r, dict);
    Py_RETURN_NONE;
  } CATCH(nullptr)
}

static PyObject* builder_as_reader(PyObject* self, PyObject*) {
  try {
    return newStruct<false>(infoOf<true>(self), rootOf((StructObj*)self), ((StructObj*)self)->r);
  } CATCH(nullptr)
}

static PyObject* builder_to_bytes(PyObject* self, PyObject*) {
  Root* o = (Root*)self;
  if (o->owner) { PyErr_SetString(KjException, "You can only call write() on the message's root struct."); return nullptr; }
  if (UNLIKELY(o->written) && PyErr_WarnEx(PyExc_UserWarning,
      "to_bytes() was already called on this message. Setting text, data, struct or list fields again leaves their old content in the message, "
      "so it grows. Call clear_write_flag() after to_bytes() if that is intended.", 1) < 0) return nullptr;
  Msg& m = o->msg;
  size_t header = (m.nseg / 2 + 1) * 8, size = header;
  for (uint32_t i = 0; i < m.nseg; i++) size += size_t(m.seg(i)->words) * 8;
  PyObject* out = PyBytes_FromStringAndSize(nullptr, size);
  if (!out) return nullptr;
  char* p = PyBytes_AS_STRING(out);
  store(p + header - 8, uint64_t(0));  // padding
  store(p, m.nseg - 1);
  for (uint32_t i = 0; i < m.nseg; i++) store(p + 4 + i * 4, m.seg(i)->words);
  p += header;
  for (uint32_t i = 0; i < m.nseg; i++) {
    memcpy(p, m.seg(i)->p, size_t(m.seg(i)->words) * 8);
    p += size_t(m.seg(i)->words) * 8;
  }
  o->written = true;
  return out;
}

static PyObject* builder_clear_write_flag(PyObject* self, PyObject*) {
  if (!((StructObj*)self)->owner) ((Root*)self)->written = false;
  Py_RETURN_NONE;
}

#define FAST(f) (PyCFunction)(void (*)(void))(f)
static PyMethodDef readerMethods[] = {
  {"_get", struct__get<false>, METH_O, nullptr},
  {"_get_by_field", struct__get_by_field<false>, METH_O, nullptr},
  {"_has", struct__has, METH_O, nullptr},
  {"_has_by_field", struct__has, METH_O, nullptr},
  {"to_dict", FAST(struct_to_dict), METH_FASTCALL | METH_KEYWORDS, nullptr},
  {"as_builder", FAST(struct_as_builder), METH_FASTCALL | METH_KEYWORDS, "Deep-copy into a new message."},
  {"__dir__", struct_dir, METH_NOARGS, nullptr},
  {"__reduce_ex__", struct_reduce, METH_O, nullptr},
  {},
};
static PyMethodDef builderMethods[] = {
  {"_get", struct__get<true>, METH_O, nullptr},
  {"_get_by_field", struct__get_by_field<true>, METH_O, nullptr},
  {"_has", struct__has, METH_O, nullptr},
  {"_has_by_field", struct__has, METH_O, nullptr},
  {"to_dict", FAST(struct_to_dict), METH_FASTCALL | METH_KEYWORDS, nullptr},
  {"copy", FAST(struct_as_builder), METH_FASTCALL | METH_KEYWORDS, "Deep-copy into a new message."},
  {"__dir__", struct_dir, METH_NOARGS, nullptr},
  {"__reduce_ex__", struct_reduce, METH_O, nullptr},
  {"_set", FAST(builder__set), METH_FASTCALL, nullptr},
  {"_set_by_field", FAST(builder__set), METH_FASTCALL, nullptr},
  {"init", FAST(builder_init), METH_FASTCALL | METH_KEYWORDS, "(Re)initialize a struct, or a list of the given size."},
  {"_init_by_field", FAST(builder_init), METH_FASTCALL | METH_KEYWORDS, nullptr},
  {"from_dict", builder_from_dict, METH_O, nullptr},
  {"as_reader", builder_as_reader, METH_NOARGS, "A live, read-only view of this builder."},
  {"to_bytes", builder_to_bytes, METH_NOARGS, nullptr},
  {"clear_write_flag", builder_clear_write_flag, METH_NOARGS, nullptr},
  {},
};
// `with` looks __enter__ and __exit__ up on the type, so tp_getattro can't help. These descriptors do.
static PyMethodDef enterMethod = {"__enter__", struct_enter, METH_NOARGS, nullptr};
static PyObject* enter_get(PyObject* descr, PyObject* self, PyObject*) {
  if (!self) return Py_NewRef(descr);
  if (!isStruct(self)) { PyErr_SetString(PyExc_TypeError, "__enter__ needs a struct"); return nullptr; }
  return bindMethod(self, &enterMethod);
}
static PyTypeObject EnterType, ExitType;
// Python holds the bound __exit__ until the block ends, and with it the message, even without `as`.
static PyObject* exit_call(PyObject*, PyObject* const*, size_t, PyObject*) { Py_RETURN_NONE; }
static PyObject* exit_get(PyObject* descr, PyObject* self, PyObject*) {
  if (!self) return Py_NewRef(descr);
  try {
    ExitObj* o = newObj<ExitObj>(&ExitType);
    o->call = exit_call;
    o->self = Py_NewRef(self);
    return (PyObject*)o;
  } CATCH(nullptr)
}
static void exit_dealloc(PyObject* o) {
  Py_XDECREF(((ExitObj*)o)->self);
  freeObj<ExitObj>(o);
}
static PyGetSetDef structGetSet[] = {
  {"schema", struct_schema, nullptr, nullptr, nullptr},
  {"total_size", struct_total_size, nullptr, nullptr, nullptr},
  {"is_root", [](PyObject* self, void*) { return PyBool_FromLong(!((StructObj*)self)->owner); }, nullptr, nullptr, nullptr},
  {},
};

// ***** lists *****

static Py_ssize_t list_len(PyObject* self) { return ((ListObj*)self)->l.count; }

static uint32_t listIndex(ListObj* o, int64_t i) {
  if (i >= int64_t(o->l.count) || o->l.count == 0) { PyErr_SetString(PyExc_IndexError, "Out of bounds"); throw PyErrSet(); }
  if (LIKELY(i >= 0)) return i;
  int64_t m = i % int64_t(o->l.count);  // any negative index wraps around, as in pycapnp
  return m < 0 ? m + o->l.count : m;
}
static PyObject* list_item(PyObject* self, Py_ssize_t i) {
  ListObj* o = (ListObj*)self;
  try {
    return getElement(Py_IS_TYPE(self, &ListTypes[1]), o->lt, o->l, listIndex(o, i), o->owner);
  } CATCH(nullptr)
}
static int list_ass_item(PyObject* self, Py_ssize_t i, PyObject* v) {
  ListObj* o = (ListObj*)self;
  if (!v) { PyErr_SetString(PyExc_TypeError, "list items can't be deleted"); return -1; }
  try {
    uint32_t idx = listIndex(o, i);
    setElement(o->lt, o->l, idx, v, Ref(PyLong_FromLong(idx)));
    return 0;
  } CATCH(-1)
}
static PyObject* list_subscript(PyObject* self, PyObject* key) {
  if (LIKELY(PyLong_CheckExact(key) && PyUnstable_Long_IsCompact((PyLongObject*)key))) return list_item(self, PyUnstable_Long_CompactValue((PyLongObject*)key));
  Py_ssize_t i = PyNumber_AsSsize_t(key, PyExc_IndexError);
  return i == -1 && PyErr_Occurred() ? nullptr : list_item(self, i);
}
static int list_ass_subscript(PyObject* self, PyObject* key, PyObject* v) {
  Py_ssize_t i = PyNumber_AsSsize_t(key, PyExc_IndexError);
  return i == -1 && PyErr_Occurred() ? -1 : list_ass_item(self, i, v);
}
static void list_dealloc(PyObject* self) {
  Py_DECREF(((ListObj*)self)->owner);
  freeObj<ListObj>(self);
}
static PyObject* list_iter(PyObject* self) {
  try {
    ListIter* it = newObj<ListIter>(&ListIterType);
    it->list = (ListObj*)Py_NewRef(self);
    it->i = 0;
    return (PyObject*)it;
  } CATCH(nullptr)
}
static PyObject* listiter_next(PyObject* self) {
  ListIter* it = (ListIter*)self;
  ListObj* o = it->list;
  if (it->i >= o->l.count) return nullptr;
  if (o->lt->kind == FLOAT32) return PyFloat_FromDouble(load<float>(o->l.at(it->i++)));
  try {
    return getElement(Py_IS_TYPE(o, &ListTypes[1]), o->lt, o->l, it->i++, o->owner);
  } CATCH(nullptr)
}
static void listiter_dealloc(PyObject* self) {
  Py_DECREF(((ListIter*)self)->list);
  freeObj<ListIter>(self);
}
static PyObject* list__get(PyObject* self, PyObject* i) { return list_subscript(self, i); }
static PyObject* list_init(PyObject* self, PyObject* const* args, Py_ssize_t nargs) {
  ListObj* o = (ListObj*)self;
  if (nargs != 2) { PyErr_SetString(PyExc_TypeError, "init() takes an index and a size"); return nullptr; }
  try {
    uint32_t i = listIndex(o, PyLong_AsLongLong(args[0]));
    unsigned long long n = asSize(args[1]);
    if (PyErr_Occurred()) return nullptr;
    if (o->lt->kind == LIST) return newList(true, o->lt->t.lt, o->owner, initListOf(o->lt->t.lt, o->l.seg, o->l.ptrAt(i), n));
    if (o->lt->kind != TEXT && o->lt->kind != DATA) fail("Expected a list or blob.");
    initBlob(o->l.seg, o->l.ptrAt(i), n > MAX_ELEMENTS ? MAX_ELEMENTS + 1ull : n, o->lt->kind == TEXT);
    return getElement(true, o->lt, o->l, i, o->owner);
  } CATCH(nullptr)
}
static PyObject* typeObj(uint32_t kind, TypeRef t);
static PyObject* list_type(PyObject* self, void*) {  // for str()
  try {
    TypeRef t;
    t.lt = const_cast<ListInfo*>(((ListObj*)self)->lt);
    return typeObj(LIST, t);
  } CATCH(nullptr)
}
// np.array(floats) without a Python float per element. The result has the dtype that numpy would find: float64, unless asked for another.
static PyObject* list_array(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
  static PyObject *empty, *array, *f8, *f4;
  try {
    if (!f4) {
      Ref np(PyImport_ImportModule("numpy")), dtype(PyObject_GetAttrString(np, "dtype"));
      Ref e(PyObject_GetAttrString(np, "empty")), a(PyObject_GetAttrString(np, "array")), f(PyObject_CallFunction(dtype, "s", "f4")), d(PyObject_CallFunction(dtype, "s", "f8"));
      if (!f4) empty = e.release(), array = a.release(), f8 = d.release(), f4 = f.release();
    }
    PyObject* want = nargs ? args[0] : Py_None;
    for (Py_ssize_t i = 0; kwnames && i < PyTuple_GET_SIZE(kwnames); i++) {
      if (PyUnicode_CompareWithASCIIString(PyTuple_GET_ITEM(kwnames, i), "dtype") == 0) want = args[nargs + i];
    }
    const ListObj* o = (ListObj*)self;
    uint32_t kind = o->lt->kind;
    bool narrow = kind == FLOAT32 && want == f4;
    if ((kind != FLOAT32 && kind != FLOAT64) || (want != Py_None && want != f8 && !narrow)) {
      Ref items(PySequence_List(self));
      return PyObject_CallFunctionObjArgs(array, items.p, want, nullptr);
    }
    Ref n(PyLong_FromUnsignedLong(o->l.count)), out(PyObject_CallFunctionObjArgs(empty, n.p, narrow ? f4 : f8, nullptr));
    Py_buffer view;
    if (PyObject_GetBuffer(out, &view, PyBUF_CONTIG) < 0) return nullptr;
    if (view.len != Py_ssize_t(o->l.count) * (narrow ? 4 : 8)) { PyBuffer_Release(&view); PyErr_SetString(PyExc_RuntimeError, "numpy.empty() returned another size"); return nullptr; }
    ListRef l = o->l;  // loaded after the last call that may run Python code
    uint8_t* p = (uint8_t*)view.buf;
    if (narrow) for (uint32_t i = 0; i < l.count; i++) store(p + size_t(i) * 4, load<float>(l.at(i)));
    else if (kind == FLOAT32) for (uint32_t i = 0; i < l.count; i++) store(p + size_t(i) * 8, double(load<float>(l.at(i))));
    else for (uint32_t i = 0; i < l.count; i++) store(p + size_t(i) * 8, load<double>(l.at(i)));
    PyBuffer_Release(&view);
    return out.release();
  } CATCH(nullptr)
}
#define ARRAY {"__array__", FAST(list_array), METH_FASTCALL | METH_KEYWORDS, nullptr}
static PyMethodDef listReaderMethods[] = {{"_get", list__get, METH_O, nullptr}, ARRAY, {}};
static PyMethodDef listBuilderMethods[] = {{"_get", list__get, METH_O, nullptr}, ARRAY, {"init", FAST(list_init), METH_FASTCALL, nullptr}, {}};
static PyGetSetDef listGetSet[] = {{"_type", list_type, nullptr, nullptr, nullptr}, {}};
static PySequenceMethods listSeq[2];
static PyMappingMethods listMap[2] = {{list_len, list_subscript, nullptr}, {list_len, list_subscript, list_ass_subscript}};

// ***** enums, and what `which` returns *****

static PyObject* compareNamed(PyObject* name, uint16_t raw, PyObject* other, int op) {
  if (PyUnicode_Check(other)) {
    if (!name) { PyErr_SetString(PyExc_RuntimeError, "Member was null."); return nullptr; }
    return PyObject_RichCompare(name, other, op);
  }
  if (Py_IS_TYPE(other, &EnumType)) Py_RETURN_RICHCOMPARE(raw, ((EnumObj*)other)->raw, op);
  PyObject* i = PyLong_FromLong(raw);
  if (!i) return nullptr;
  PyObject* r = PyObject_RichCompare(i, other, op);
  Py_DECREF(i);
  return r;
}
static PyObject* enumNameOrNull(PyObject* o) {
  EnumObj* e = (EnumObj*)o;
  return e->raw < e->en->count ? e->en->names[e->raw] : nullptr;
}
static PyObject* enum_str(PyObject* o) {
  try { return Py_NewRef(enumName(((EnumObj*)o)->en, ((EnumObj*)o)->raw)); } CATCH(nullptr)
}
static PyObject* enum_repr(PyObject* o) {
  try { return PyUnicode_FromFormat("<%U enum>", enumName(((EnumObj*)o)->en, ((EnumObj*)o)->raw)); } CATCH(nullptr)
}
static PyObject* enum_compare(PyObject* o, PyObject* other, int op) { return compareNamed(enumNameOrNull(o), ((EnumObj*)o)->raw, other, op); }
static Py_hash_t enum_hash(PyObject* o) {
  try { return PyObject_Hash(enumName(((EnumObj*)o)->en, ((EnumObj*)o)->raw)); } CATCH(-1)
}
static PyObject* enum_raw(PyObject* o, void*) { return PyLong_FromLong(((EnumObj*)o)->raw); }
static PyGetSetDef enumGetSet[] = {{"raw", enum_raw, nullptr, nullptr, nullptr}, {}};

static PyObject* which_str(PyObject* o) { return Py_NewRef(((WhichObj*)o)->name); }
static PyObject* which_repr(PyObject* o) { return PyUnicode_FromFormat("<%U which-enum>", ((WhichObj*)o)->name); }
static PyObject* which_compare(PyObject* o, PyObject* other, int op) { return compareNamed(((WhichObj*)o)->name, ((WhichObj*)o)->raw, other, op); }
static PyObject* which_raw(PyObject* o, void*) { return PyLong_FromLong(((WhichObj*)o)->raw); }
static PyGetSetDef whichGetSet[] = {{"raw", which_raw, nullptr, nullptr, nullptr}, {}};

static void plain_dealloc(PyObject* self) { PyObject_Free(self); }

// ***** AnyPointer: read-only *****

static void any_dealloc(PyObject* self) {
  Py_DECREF(((AnyObj*)self)->owner);
  PyObject_Free(self);
}
static PyObject* any_as_text(PyObject* self, PyObject*) {
  AnyObj* o = (AnyObj*)self;
  try { return blobObj(TEXT, blobBehind({o->seg, o->ref, o->ref ? load<uint64_t>(o->ref) : 0}, TEXT)); } CATCH(nullptr)
}
static PyObject* any_as_struct(PyObject* self, PyObject* mod) {
  AnyObj* o = (AnyObj*)self;
  try {
    Ref handle(PyObject_GetAttrString(mod, "_info"));
    if (!Py_IS_TYPE(handle.p, &InfoType)) { PyErr_SetString(PyExc_TypeError, "expected a struct type"); return nullptr; }
    return newStruct<false>(((InfoObj*)handle.p)->si, o->owner, structBehind({o->seg, o->ref, o->ref ? load<uint64_t>(o->ref) : 0}, o->depth));
  } CATCH(nullptr)
}
static PyMethodDef anyMethods[] = {{"as_text", any_as_text, METH_NOARGS, nullptr}, {"as_struct", any_as_struct, METH_O, nullptr}, {}};

// ***** schema access for the Python half: _StructInfo for files and structs, _TypeInfo for enums and lists *****

static PyObject* handleOf(StructInfo* si) {  // borrowed
  if (!si->handle) {
    InfoObj* o = newObj<InfoObj>(&InfoType);
    o->si = si;
    si->handle = (PyObject*)o;
  }
  return si->handle;
}

static PyObject* typeObj(uint32_t kind, TypeRef t) {
  if (kind == STRUCT || kind == GROUP) return Py_NewRef(handleOf(t.st));
  if (kind != ENUM && kind != LIST) Py_RETURN_NONE;
  TypeObj* o = newObj<TypeObj>(&TypeType);
  o->kind = kind;
  o->t = t;
  return (PyObject*)o;
}

static PyObject* nodeBytes(Decl* d) {  // a message with the Node
  std::vector<uint64_t> words = schema::node(d);
  words.insert(words.begin(), uint64_t(words.size()) << 32);
  return need(PyBytes_FromStringAndSize((const char*)words.data(), words.size() * 8));
}

static PyObject* type_describe(PyObject* self, PyObject*) {  // enum: (id, names). List: (kind, type) of the elements
  try {
    TypeObj* o = (TypeObj*)self;
    if (o->kind == LIST) return Py_BuildValue("(IN)", o->t.lt->kind, typeObj(o->t.lt->kind, o->t.lt->t));
    EnumInfo* en = ready(o->t.en);
    Ref names(PyTuple_New(en->count));
    for (uint32_t i = 0; i < en->count; i++) PyTuple_SET_ITEM(names.p, i, Py_NewRef(en->names[i]));
    return Py_BuildValue("(KO)", (unsigned long long)idOf(en->decl), names.p);
  } CATCH(nullptr)
}
static PyObject* type_node(PyObject* self, PyObject*) {
  TypeObj* o = (TypeObj*)self;
  if (o->kind != ENUM) { PyErr_SetString(PyExc_TypeError, "lists have no node"); return nullptr; }
  try { return nodeBytes(o->t.en->decl); } CATCH(nullptr)
}
static PyMethodDef typeMethods[] = {{"describe", type_describe, METH_NOARGS, nullptr}, {"node", type_node, METH_NOARGS, nullptr}, {}};

static PyObject* displayName(Decl* d) {
  std::string name = schema::displayName(d);
  return need(PyUnicode_DecodeUTF8(name.data(), name.size(), "replace"));  // file names can be anything
}

static PyObject* info_describe(PyObject* self, PyObject*) {  // (id, name, is it a group, ((name, discriminant or -1, kind, type), ...))
  try {
    StructInfo* si = ready(((InfoObj*)self)->si);
    Ref fields(PyTuple_New(si->nfields));
    for (uint32_t i = 0; i < si->nfields; i++) {
      const Field* f = si->order[i];
      PyTuple_SET_ITEM(fields.p, i, need(Py_BuildValue("(OiiN)", f->name, f->disc == NO_DISC ? -1 : f->disc, (int)f->kind, typeObj(f->kind, f->t))));
    }
    return Py_BuildValue("(KNOO)", (unsigned long long)idOf(si->decl), displayName(si->decl),
                         si->decl->kind == schema::STRUCT_ ? Py_False : Py_True, fields.p);
  } CATCH(nullptr)
}
static PyObject* info_node(PyObject* self, PyObject*) {
  try { return nodeBytes(((InfoObj*)self)->si->decl); } CATCH(nullptr)
}
static PyObject* info_nodes(PyObject* self, PyObject*) {  // {id: (name, node, {field index: default})} of a file and its imports. Finds all errors
  try {
    Ref out(PyDict_New());
    for (Decl* d : schema::allNodes(((InfoObj*)self)->si->decl, true)) {
      Ref node(nodeBytes(d)), values(PyDict_New());  // values that are pointers, as a segment. A constant is field 0
      auto add = [&](Decl* v) {
        if (!v->value || !isPointer(schema::typeOf(v)->kind)) return;
        std::vector<uint64_t> words = schema::pointerValue(v);
        dictSet(values, Ref(PyLong_FromLong(v->index)), need(PyBytes_FromStringAndSize((const char*)words.data(), words.size() * 8)));
      };
      if (d->kind == schema::CONST) add(d);
      else if (d->kind != schema::ENUM_) for (Decl* f = d->fields; f; f = f->nextField) add(f);
      dictSet(out, Ref(PyLong_FromUnsignedLongLong(idOf(d))), need(Py_BuildValue("(NOO)", displayName(d), node.p, values.p)));
    }
    return out.release();
  } CATCH(nullptr)
}
static PyObject* info_files(PyObject* self, PyObject*) {  // [(id, path, [(id of an imported file, what the import says), ...]), ...] of a file and its imports
  try {
    Ref out(PyList_New(0));
    std::vector<Decl*> todo = {((InfoObj*)self)->si->decl};
    for (size_t i = 0; i < todo.size(); i++) {
      Ref imports(PyList_New(0));
      for (auto& [d, target] : schema::importsOf(todo[i])) {
        if (std::find(todo.begin(), todo.end(), d) == todo.end()) todo.push_back(d);
        PyObject* name = need(PyUnicode_DecodeFSDefaultAndSize(target.data(), target.size()));
        if (PyList_Append(imports, Ref(Py_BuildValue("(KN)", (unsigned long long)idOf(d), name)))) throw PyErrSet();
      }
      Ref path(PyUnicode_DecodeFSDefault(schema::pathOf(todo[i]).c_str()));
      if (PyList_Append(out, Ref(Py_BuildValue("(KOO)", (unsigned long long)idOf(todo[i]), path.p, imports.p)))) throw PyErrSet();
    }
    return out.release();
  } CATCH(nullptr)
}
static PyObject* info_types(PyObject* self, PyObject*) {
  try {
    StructInfo* si = ready(((InfoObj*)self)->si);
    return PyTuple_Pack(2, &si->types[0], &si->types[1]);
  } CATCH(nullptr)
}
static PyObject* info_empty(PyObject* self, PyObject*) {  // reads as all defaults
  try {
    Root* o = newRoot(((InfoObj*)self)->si, false);
    o->src = Py_NewRef(Py_None);
    o->r.depth = MAX_DEPTH;
    return (PyObject*)o;
  } CATCH(nullptr)
}

static Decl* fileOf(Decl* d) {
  while (d->parent) d = d->parent;
  return d;
}

// Constants are the default of a field in a struct that isn't there.
static PyObject* constant(StructInfo* file, Decl* d) {
  if (d->info) return Py_NewRef((PyObject*)d->info);
  Type* t = schema::typeOf(d);
  size_t size = 0;
  Field f = {nullptr, defaultOf(d, t->kind, &size), 0, NO_DISC, t->kind, false, typeRef(t)};
  Root* o = newRoot(file, false);
  Ref owner((PyObject*)o);
  o->src = Py_NewRef(Py_None);
  o->r.depth = MAX_DEPTH;
  d->info = need(getField<false>(file, o, &f));
  return Py_NewRef((PyObject*)d->info);
}

static void addGroups(PyObject* out, Decl* scope) {
  for (Decl* d = scope->first; d; d = d->next) {
    if (d->kind != schema::GROUP_ && d->kind != schema::UNION) continue;
    if (d->name.empty()) { addGroups(out, d); continue; }
    std::string name(d->name);
    name[0] -= 'a' - 'A';  // the compiler made sure that it's a lower case letter
    dictSet(out, Ref(intern(name)), Py_NewRef(handleOf(structInfo(d, nullptr))));
  }
}
static PyObject* info_members(PyObject* self, PyObject*) {  // {name: _StructInfo, _TypeInfo of an enum, or value of a constant} in a file or struct
  try {
    Decl* scope = ((InfoObj*)self)->si->decl;
    schema::parse(scope);
    Ref out(PyDict_New());
    for (Decl* d = scope->first; d; d = d->next) {
      if (d->kind == schema::STRUCT_) {
        dictSet(out, Ref(intern(d->name)), Py_NewRef(handleOf(structInfo(d, nullptr))));
      } else if (d->kind == schema::CONST) {
        dictSet(out, Ref(intern(d->name)), constant(structInfo(fileOf(d), nullptr), d));
      } else if (d->kind == schema::ENUM_) {
        TypeRef t;
        t.en = enumInfo(d);
        dictSet(out, Ref(intern(d->name)), typeObj(ENUM, t));
      }
    }
    if (scope->kind != schema::FILE_) addGroups(out, scope);
    return out.release();
  } CATCH(nullptr)
}
static PyMethodDef infoMethods[] = {
  {"new_message", FAST(info_new_message), METH_FASTCALL | METH_KEYWORDS, "Returns the root builder of a new message, with fields set from keywords."},
  {"from_bytes", FAST(info_from_bytes), METH_FASTCALL | METH_KEYWORDS, "Returns the root reader of a message. It can be used as a context manager."},
  {"read_multiple_bytes", FAST(info_read_multiple_bytes), METH_FASTCALL | METH_KEYWORDS, "Iterates over the root readers of concatenated messages."},
  {"describe", info_describe, METH_NOARGS, nullptr},
  {"members", info_members, METH_NOARGS, nullptr},
  {"node", info_node, METH_NOARGS, nullptr},
  {"nodes", info_nodes, METH_NOARGS, nullptr},
  {"files", info_files, METH_NOARGS, nullptr},
  {"types", info_types, METH_NOARGS, nullptr},
  {"empty", info_empty, METH_NOARGS, nullptr},
  {},
};

static PyObject* field_new(PyTypeObject* tp, PyObject* args, PyObject*) {
  InfoObj* info;
  unsigned i;
  if (!PyArg_ParseTuple(args, "O!I", &InfoType, &info, &i)) return nullptr;
  try {
    if (i >= ready(info->si)->nfields) { PyErr_SetString(PyExc_IndexError, "no such field"); return nullptr; }
    FieldObj* o = (FieldObj*)need(tp->tp_alloc(tp, 0));
    o->si = info->si;
    o->f = info->si->order[i];
    return (PyObject*)o;
  } CATCH(nullptr)
}

static PyObject* core_load(PyObject*, PyObject* args) {  // (absolute path, [import path, ...]) -> _StructInfo of the file
  PyObject *path, *imports;
  if (!PyArg_ParseTuple(args, "O&O!", PyUnicode_FSConverter, &path, &PyList_Type, &imports)) return nullptr;
  try {
    Ref owned(path);
    std::vector<std::string> dirs;
    for (Py_ssize_t i = 0; i < PyList_GET_SIZE(imports); i++) {
      PyObject* dir;
      if (!PyUnicode_FSConverter(PyList_GET_ITEM(imports, i), &dir)) return nullptr;
      dirs.emplace_back(PyBytes_AS_STRING(dir));
      Py_DECREF(dir);
    }
    return Py_NewRef(handleOf(structInfo(schema::load(PyBytes_AS_STRING(path), dirs), nullptr)));
  } CATCH(nullptr)
}

static PyObject* core_find(PyObject*, PyObject* arg) {  // id -> _StructInfo
  unsigned long long id = PyLong_AsUnsignedLongLong(arg);
  if (PyErr_Occurred()) return nullptr;
  try {
    Decl* d = schema::findStruct(id);
    if (!d) fail("no schema with this struct is loaded");
    return Py_NewRef(handleOf(structInfo(d, nullptr)));
  } CATCH(nullptr)
}

static PyObject* core_init(PyObject*, PyObject* args) {
  if (!PyArg_ParseTuple(args, "OOOOOOOO", &KjException, &hooks.schema, &hooks.str, &hooks.repr, &hooks.size, &hooks.b64encode, &hooks.b64decode, &hooks.reduce)) return nullptr;
  Py_INCREF(args);  // keeps them all
  Py_RETURN_NONE;
}

static PyMethodDef coreMethods[] = {
  {"load", core_load, METH_VARARGS, nullptr},
  {"find", core_find, METH_O, nullptr},
  {"init", core_init, METH_VARARGS, "Set KjException and the hooks."},
  {},
};
static PyModuleDef coreModule = {PyModuleDef_HEAD_INIT, "_core", nullptr, -1, coreMethods, nullptr, nullptr, nullptr, nullptr};

static int addType(PyObject* m, PyTypeObject& t, const char* name, size_t size, destructor dealloc) {
  std::string full = std::string("fastcapnp.lib.capnp.") + name;
  t.tp_name = strdup(full.c_str());
  t.tp_basicsize = size;
  t.tp_dealloc = dealloc;
  if (!t.tp_flags) t.tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION;
  Py_SET_REFCNT(&t, 1);
  return PyType_Ready(&t) < 0 ? -1 : PyModule_AddObjectRef(m, name, (PyObject*)&t);
}

PyMODINIT_FUNC PyInit__core(void) {
  PyObject* m = PyModule_Create(&coreModule);
  if (!m) return nullptr;
  for (int b = 0; b < 2; b++) {
    PyTypeObject& s = StructTypes[b];
    s.tp_methods = b ? builderMethods : readerMethods;
    s.tp_getset = structGetSet;
    s.tp_str = struct_str;
    s.tp_repr = struct_repr;
    s.tp_getattro = b ? struct_getattro<true> : struct_getattro<false>;
    if (b) s.tp_setattro = builder_setattro;
    PyTypeObject& l = ListTypes[b];
    l.tp_methods = b ? listBuilderMethods : listReaderMethods;
    l.tp_getset = listGetSet;
    l.tp_str = struct_str;
    l.tp_repr = struct_repr;
    l.tp_iter = list_iter;
    listSeq[b].sq_length = list_len;
    listSeq[b].sq_item = list_item;
    if (b) listSeq[b].sq_ass_item = list_ass_item;
    l.tp_as_sequence = &listSeq[b];
    l.tp_as_mapping = &listMap[b];
  }
  ListIterType.tp_iter = PyObject_SelfIter;
  ListIterType.tp_iternext = listiter_next;
  MultiType.tp_iter = PyObject_SelfIter;
  MultiType.tp_iternext = multi_next;
  EnumType.tp_str = enum_str;
  EnumType.tp_repr = enum_repr;
  EnumType.tp_richcompare = enum_compare;
  EnumType.tp_hash = enum_hash;
  EnumType.tp_getset = enumGetSet;
  WhichType.tp_str = which_str;
  WhichType.tp_repr = which_repr;
  WhichType.tp_richcompare = which_compare;
  WhichType.tp_hash = PyObject_HashNotImplemented;
  WhichType.tp_getset = whichGetSet;
  WhichType.tp_call = PyVectorcall_Call;
  WhichType.tp_vectorcall_offset = offsetof(WhichObj, call);
  WhichType.tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION | Py_TPFLAGS_HAVE_VECTORCALL;
  AnyType.tp_methods = anyMethods;
  InfoType.tp_methods = infoMethods;
  TypeType.tp_methods = typeMethods;
  FieldType.tp_new = field_new;
  FieldType.tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE;
  if (addType(m, StructTypes[0], "_DynamicStructReader", sizeof(StructObj), struct_dealloc) ||
      addType(m, StructTypes[1], "_DynamicStructBuilder", sizeof(StructObj), struct_dealloc) ||
      addType(m, ListTypes[0], "_DynamicListReader", sizeof(ListObj), list_dealloc) ||
      addType(m, ListTypes[1], "_DynamicListBuilder", sizeof(ListObj), list_dealloc) ||
      addType(m, ListIterType, "_ListIterator", sizeof(ListIter), listiter_dealloc) ||
      addType(m, EnumType, "_DynamicEnum", sizeof(EnumObj), plain_dealloc) ||
      addType(m, WhichType, "_DynamicEnumField", sizeof(WhichObj), plain_dealloc) ||
      addType(m, InfoType, "_StructInfo", sizeof(InfoObj), plain_dealloc) ||
      addType(m, BufferType, "_Buffer", sizeof(BufferObj), buffer_dealloc) ||
      addType(m, TypeType, "_TypeInfo", sizeof(TypeObj), plain_dealloc) ||
      addType(m, AnyType, "_DynamicObjectReader", sizeof(AnyObj), any_dealloc) ||
      addType(m, MultiType, "_MultipleBytesMessageReader", sizeof(MultiReader), multi_dealloc) ||
      addType(m, FieldType, "_FieldBase", sizeof(FieldObj), nullptr)) return nullptr;
  EnterType.tp_descr_get = enter_get;
  ExitType.tp_descr_get = exit_get;
  ExitType.tp_call = PyVectorcall_Call;
  ExitType.tp_vectorcall_offset = offsetof(ExitObj, call);
  ExitType.tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION | Py_TPFLAGS_HAVE_VECTORCALL;
  if (addType(m, EnterType, "_Enter", sizeof(PyObject), nullptr) || addType(m, ExitType, "_Exit", sizeof(ExitObj), exit_dealloc)) return nullptr;
  PyObject* enter = PyType_GenericAlloc(&EnterType, 0);
  PyObject* exit = PyType_GenericAlloc(&ExitType, 0);
  if (!enter || !exit) return nullptr;
  ((ExitObj*)exit)->call = exit_call;
  for (PyTypeObject& t : StructTypes) {
    if (PyDict_SetItemString(t.tp_dict, "__enter__", enter) || PyDict_SetItemString(t.tp_dict, "__exit__", exit)) return nullptr;
  }
  return m;
}
