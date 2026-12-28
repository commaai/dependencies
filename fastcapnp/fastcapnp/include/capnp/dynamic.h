// Schema-driven reading of messages, API follows the reader half of capnproto's dynamic.h (MIT).
#pragma once
#pragma GCC system_header  // DynamicValue::VOID shadows capnp::VOID, both are part of the API

#include <capnp/schema.h>
#include <kj/string.h>
#include <limits>
#include <optional>

namespace capnp {

struct DynamicStruct { class Reader; };
struct DynamicList { class Reader; };
struct DynamicValue {
  enum Type { UNKNOWN, VOID, BOOL, INT, UINT, FLOAT, TEXT, DATA, LIST, ENUM, STRUCT, CAPABILITY, ANY_POINTER };
  class Reader;
};

class DynamicEnum {
public:
  DynamicEnum() = default;
  DynamicEnum(const _::RawSchema *s, uint16_t v) : schema(s), raw(v) {}
  uint16_t getRaw() const { return raw; }
  // Name of the enumerant, null if it's not in the schema
  const char *getName() const { return raw < schema->count ? schema->enumerants[raw] : nullptr; }

private:
  const _::RawSchema *schema = nullptr;
  uint16_t raw = 0;
};

class DynamicStruct::Reader {
public:
  Reader() = default;
  Reader(StructSchema s, const _::StructReader &r) : schema(s), reader(r) {}
  template <typename R, typename T = typename R::Reads> Reader(const R &r) : schema(Schema::from<T>()), reader(r) {}

  StructSchema getSchema() const { return schema; }
  DynamicValue::Reader get(StructSchema::Field field) const;
  DynamicValue::Reader get(kj::StringPtr name) const;
  bool has(StructSchema::Field field) const;
  bool has(kj::StringPtr name) const { return has(schema.getFieldByName(name)); }
  std::optional<StructSchema::Field> which() const;  // active union member

private:
  bool isActive(const _::RawField &f) const;
  StructSchema schema;
  _::StructReader reader;
};

class DynamicList::Reader : public _::ListOps<DynamicList::Reader> {
public:
  Reader() = default;
  // `f` gives the innermost type, `d` how many List()s are wrapped around it, including this one
  Reader(const _::RawField *f, uint8_t d, const _::ListReader &r) : field(f), depth(d), reader(r) {}
  uint _size() const { return reader.count; }
  DynamicValue::Reader _at(uint i) const;

private:
  const _::RawField *field = nullptr;
  uint8_t depth = 0;
  _::ListReader reader;
};

class DynamicValue::Reader {
public:
  Reader() : type(UNKNOWN), u(0) {}
  Reader(Void) : type(VOID), u(0) {}
  Reader(bool v) : type(BOOL), b(v) {}
  Reader(int64_t v) : type(INT), i(v) {}
  Reader(uint64_t v) : type(UINT), u(v) {}
  Reader(float v) : type(FLOAT), isFloat32(true), f(v) {}
  Reader(double v) : type(FLOAT), f(v) {}
  Reader(Text::Reader v) : type(TEXT), text(v) {}
  Reader(Data::Reader v) : type(DATA), data(v) {}
  Reader(DynamicEnum v) : type(ENUM), e(v) {}
  Reader(const DynamicStruct::Reader &v) : type(STRUCT), s(v) {}
  Reader(const DynamicList::Reader &v) : type(LIST), l(v) {}
  Reader(AnyPointer::Reader v) : type(ANY_POINTER), p(v) {}

  Type getType() const { return type; }
  template <typename T> auto as() const {
    if constexpr (std::is_same_v<T, Text>) return check(TEXT), text;
    else if constexpr (std::is_same_v<T, Data>) return type == TEXT ? Data::Reader(text.asBytes()) : (check(DATA), data);
    else if constexpr (std::is_same_v<T, DynamicStruct>) return check(STRUCT), s;
    else if constexpr (std::is_same_v<T, DynamicList>) return check(LIST), l;
    else if constexpr (std::is_same_v<T, DynamicEnum>) return check(ENUM), e;
    else if constexpr (std::is_same_v<T, bool>) return check(BOOL), b;
    else return number<T>();
  }

private:
  friend void stringify(std::string &out, const Reader &v, bool isElement);
  void check(Type t) const { if (type != t) kj::fail("Value type mismatch."); }
  template <typename T> T number() const {
    static_assert(std::is_arithmetic_v<T>);
    if (type == FLOAT) {
      constexpr double low = double(std::numeric_limits<T>::lowest()), high = double(std::numeric_limits<T>::max() / 2 + 1) * 2;
      if (std::is_integral_v<T> && !(f >= low && f < high)) kj::fail("Value out-of-range for requested type.");
      T r = T(f);
      if (std::is_integral_v<T> && double(r) != f) kj::fail("Value out-of-range for requested type.");
      return r;
    }
    if (type != UINT) check(INT);
    T r = type == INT ? T(i) : T(u);
    if (std::is_integral_v<T> && (type == INT ? int64_t(r) != i || (r < T(0)) != (i < 0) : uint64_t(r) != u || r < T(0))) kj::fail("Value out-of-range for requested type.");
    return r;
  }

  Type type;
  bool isFloat32 = false;
  union {
    bool b;
    int64_t i;
    uint64_t u;
    double f;
    Text::Reader text;
    Data::Reader data;
    DynamicEnum e;
    DynamicStruct::Reader s;
    DynamicList::Reader l;
    AnyPointer::Reader p;
  };
};

template <typename R, typename R::Reads * = nullptr> DynamicStruct::Reader toDynamic(const R &r) { return r; }
template <typename B, typename B::Builds * = nullptr> DynamicStruct::Reader toDynamic(const B &b) { return b.asReader(); }

// for kj::str(), same output as capnproto
void stringify(std::string &out, const DynamicValue::Reader &v, bool isElement = false);
inline void stringify(std::string &out, const DynamicStruct::Reader &v) { stringify(out, DynamicValue::Reader(v)); }
inline void stringify(std::string &out, const DynamicList::Reader &v) { stringify(out, DynamicValue::Reader(v)); }

}  // namespace capnp
