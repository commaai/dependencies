#include <capnp/dynamic.h>

#include <cfloat>
#include <cstdio>
#include <cstdlib>

namespace kj {

namespace {
// Shortest of the two usual precisions that round-trips. Same output as capnproto, which gives denormal floats the longer one.
void appendFloat(std::string &out, double v, int digits, bool isFloat) {
  char buf[40];
  if (v != v) { out += "nan"; return; }
  snprintf(buf, sizeof(buf), "%.*g", digits, v);
  bool denormal = v != 0 && v > -FLT_MIN && v < FLT_MIN;  // not errno, C libraries disagree on when strtof() sets it
  if (isFloat ? denormal || strtof(buf, nullptr) != float(v) : strtod(buf, nullptr) != v) snprintf(buf, sizeof(buf), "%.*g", digits + 2, v);
  for (char *p = buf; *p; p++) if (*p != '+') out += *p == ',' ? '.' : *p;  // locales can have a decimal comma
}
}  // namespace

void stringify(std::string &out, float v) { appendFloat(out, v, FLT_DIG, true); }
void stringify(std::string &out, double v) { appendFloat(out, v, DBL_DIG, false); }

}  // namespace kj

namespace capnp {

using namespace _;
using T = RawType;

namespace {

// Typed list readers expect the elements to be this size at least
ElemSize listElemSize(const RawField &f, uint8_t depth) {
  if (depth > 0) return ES_PTR;
  switch (f.type) {
    case T::VOID: return ES_VOID;
    case T::BOOL: return ES_BIT;
    case T::INT8: case T::UINT8: return ES_1;
    case T::INT16: case T::UINT16: case T::ENUM: return ES_2;
    case T::INT32: case T::UINT32: case T::FLOAT32: return ES_4;
    case T::INT64: case T::UINT64: case T::FLOAT64: return ES_8;
    case T::STRUCT: return ES_STRUCT;
    default: return ES_PTR;
  }
}

// An encoded default is part of generated code, so it's trusted and the segment can be all of memory.
Arena defaultArena;
const Segment defaultSegment{nullptr, reinterpret_cast<const u8 *>(UINTPTR_MAX), &defaultArena};

DynamicValue::Reader pointerValue(const RawField &f, uint8_t depth, const Segment *seg, const u8 *p, u32 nest) {
  if (depth > 0) return DynamicList::Reader(&f, depth, readList(seg, p, nest, listElemSize(f, depth - 1)));
  switch (f.type) {
    case T::TEXT: return Ptr<Text>::get(seg, p, nest);
    case T::DATA: return Ptr<Data>::get(seg, p, nest);
    case T::STRUCT: return DynamicStruct::Reader(StructSchema(f.sub), readStruct(seg, p, nest));
    default: return AnyPointer::Reader{seg, p, nest};
  }
}

// `get` returns the raw bits given a type to read
template <typename Get> DynamicValue::Reader scalarValue(const RawField &f, u64 def, Get get) {
  switch (f.type) {
    case T::VOID: return VOID;
    case T::INT8: return int64_t(int8_t(get(u8()) ^ def));
    case T::INT16: return int64_t(int16_t(get(u16()) ^ def));
    case T::INT32: return int64_t(int32_t(get(u32()) ^ def));
    case T::INT64: return int64_t(get(u64()) ^ def);
    case T::UINT8: return u64(u8(get(u8()) ^ def));
    case T::UINT16: return u64(u16(get(u16()) ^ def));
    case T::UINT32: return u64(u32(get(u32()) ^ def));
    case T::UINT64: return u64(get(u64()) ^ def);
    case T::FLOAT32: return bitCast<float>(u32(get(u32()) ^ def));
    case T::FLOAT64: return bitCast<double>(u64(get(u64()) ^ def));
    case T::ENUM: return DynamicEnum(f.sub, u16(get(u16()) ^ def));
    default: return {};
  }
}

bool isPointer(const RawField &f) { return f.listDepth > 0 || f.type == T::TEXT || f.type == T::DATA || f.type == T::STRUCT || f.type == T::ANY_POINTER; }

void escape(std::string &out, const char *s, size_t n, bool binary) {
  static const char CHARS[] = "\a\b\f\n\r\t\v'\"\\";
  out += '"';
  for (size_t i = 0; i < n; i++) {
    unsigned char c = s[i];
    const char *special = c ? strchr(CHARS, c) : nullptr;
    if (special) {
      out += '\\';
      out += "abfnrtv'\"\\"[special - CHARS];
    } else if (c < 0x20 || c == 0x7f || (binary && c > 0x7f)) {
      out += '\\';
      out += char('0' + c / 64);
      out += char('0' + c / 8 % 8);
      out += char('0' + c % 8);
    } else {
      out += char(c);
    }
  }
  out += '"';
}

}  // namespace

bool DynamicStruct::Reader::isActive(const RawField &f) const {
  return f.discriminant == 0xffff || reader._g<u16>(schema.raw->discriminantOffset * 2) == f.discriminant;
}

DynamicValue::Reader DynamicStruct::Reader::get(StructSchema::Field field) const {
  if (field.parent != schema.raw) kj::fail("`field` is not a field of this struct.");
  const RawField &f = *field.raw;
  if (!isActive(f)) kj::fail("Tried to get() a union member which is not currently initialized.");
  if (f.type == T::GROUP) return DynamicStruct::Reader(StructSchema(f.sub), reader);
  if (isPointer(f)) {
    if (f.defPtr && !reader._has(f.offset)) {
      if (f.listDepth == 0 && f.type == T::TEXT) return Text::Reader(static_cast<const char *>(f.defPtr), f.defSize);
      if (f.listDepth == 0 && f.type == T::DATA) return Data::Reader(static_cast<const byte *>(f.defPtr), f.defSize);
      return pointerValue(f, f.listDepth, &defaultSegment, static_cast<const u8 *>(f.defPtr), 0xff);
    }
    return pointerValue(f, f.listDepth, reader.seg, f.offset < reader.ptrs ? reader.ptr(f.offset) : nullptr, reader.nest);
  }
  if (f.type == T::BOOL) return bool(reader._bit(f.offset) ^ (f.def & 1));
  return scalarValue(f, f.def, [&](auto t) { return reader._g<decltype(t)>(f.offset * sizeof(t)); });
}

DynamicValue::Reader DynamicStruct::Reader::get(kj::StringPtr name) const { return get(schema.getFieldByName(name)); }

bool DynamicStruct::Reader::has(StructSchema::Field field) const {
  if (field.parent != schema.raw) kj::fail("`field` is not a field of this struct.");
  return isActive(*field.raw) && (field.raw->type == T::GROUP || !isPointer(*field.raw) || reader._has(field.raw->offset));
}

std::optional<StructSchema::Field> DynamicStruct::Reader::which() const {
  for (auto f : schema.getUnionFields()) if (isActive(*f.raw)) return f;
  return std::nullopt;
}

DynamicValue::Reader DynamicList::Reader::_at(uint i) const {
  const RawField &f = *field;
  const u8 *p = reader.ptr + u64(i) * reader.step;
  if (depth == 1) {
    if (f.type == T::STRUCT) return DynamicStruct::Reader(StructSchema(f.sub), reader.elem(i));
    if (f.type == T::BOOL) return loadElem<bool>(reader.ptr, i, 0);
    if (f.type <= T::FLOAT64 || f.type == T::ENUM) return scalarValue(f, 0, [p](auto t) { return load<decltype(t)>(p); });
  }
  return pointerValue(f, depth - 1, reader.seg, p + reader.dataBytes, reader.nest);
}

// Follows capnproto's stringify.c++ (MIT, see LICENSE).
// A Float32 that isn't in a struct or list is printed as a double, as capnproto doesn't know better either.
void stringify(std::string &out, const DynamicValue::Reader &v, bool isElement) {
  using V = DynamicValue;
  switch (v.type) {
    case V::UNKNOWN: out += "?"; break;
    case V::VOID: out += "void"; break;
    case V::BOOL: kj::stringify(out, v.b); break;
    case V::INT: kj::stringify(out, v.i); break;
    case V::UINT: kj::stringify(out, v.u); break;
    case V::FLOAT: v.isFloat32 && isElement ? kj::stringify(out, float(v.f)) : kj::stringify(out, v.f); break;
    case V::TEXT: escape(out, v.text.begin(), v.text.size(), false); break;
    case V::DATA: escape(out, reinterpret_cast<const char *>(v.data.begin()), v.data.size(), true); break;
    case V::LIST: {
      const char *sep = "";
      out += '[';
      for (auto e : v.l) { out += sep; stringify(out, e, true); sep = ", "; }
      out += ']';
      break;
    }
    case V::ENUM:
      if (const char *name = v.e.getName()) out += name;
      else out += "(" + std::to_string(v.e.getRaw()) + ")";
      break;
    case V::STRUCT: {
      const char *sep = "";
      out += '(';
      auto active = v.s.which();
      // the first member of a union isn't printed if it's an unset pointer
      if (active && active->raw->discriminant == 0 && !v.s.has(*active)) active.reset();
      auto fields = v.s.getSchema().getFields();  // not inline: a false -Wdangling-reference in GCC 14
      for (auto f : fields) {
        if (f.raw->discriminant != 0xffff ? !active || f != *active : !v.s.has(f)) continue;
        out += sep;
        out += f.raw->name;
        out += " = ";
        stringify(out, v.s.get(f), true);
        sep = ", ";
      }
      out += ')';
      break;
    }
    case V::CAPABILITY: out += "<external capability>"; break;
    case V::ANY_POINTER: out += "<opaque pointer>"; break;
  }
}

}  // namespace capnp
