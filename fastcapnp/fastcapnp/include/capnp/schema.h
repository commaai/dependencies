// Read-only view of the schema tables in generated code, API follows capnproto's schema.h (MIT).
#pragma once

#include <capnp/lite.h>
#include <capnp/raw-schema.h>

namespace capnp {

class StructSchema;

class Schema {
public:
  // What getProto() returns: the bits of schema.capnp's Node and Field that are used.
  struct Proto {
    const char *name;
    uint64_t id;
    Text::Reader getDisplayName() const { return name; }
    uint64_t getId() const { return id; }
  };

  Schema() = default;
  explicit Schema(const _::RawSchema *r) : raw(r) {}
  template <typename T> static StructSchema from();
  StructSchema asStruct() const;
  Proto getProto() const { return {raw->name, raw->id}; }
  bool operator==(const Schema &o) const { return raw == o.raw; }
  bool operator!=(const Schema &o) const { return raw != o.raw; }

  const _::RawSchema *raw = nullptr;
};

class StructSchema : public Schema {
public:
  using Schema::Schema;

  class Field {
  public:
    struct Proto {
      const _::RawField *raw;
      Text::Reader getName() const { return raw->name; }
      uint16_t getDiscriminantValue() const { return raw->discriminant; }
    };
    Proto getProto() const { return {raw}; }
    uint getIndex() const { return raw - parent->fields; }
    bool operator==(const Field &o) const { return raw == o.raw; }
    bool operator!=(const Field &o) const { return raw != o.raw; }

    const _::RawSchema *parent = nullptr;
    const _::RawField *raw = nullptr;
  };

  enum class Subset { ALL, UNION };
  class FieldList {
  public:
    FieldList(const _::RawSchema *r, Subset s) : raw(r), subset(s) {}
    uint size() const { return subset == Subset::ALL ? raw->count : raw->unionCount; }
    Field operator[](uint i) const { return *(begin() + i); }

    // Skips the fields that aren't in the subset
    class Iterator {
    public:
      Iterator(const _::RawSchema *r, Subset s, uint start) : raw(r), subset(s), i(start) { skip(); }
      Field operator*() const { if (i >= raw->count) kj::failIndex(); return {raw, raw->fields + i}; }
      Iterator &operator++() { ++i; skip(); return *this; }
      Iterator operator+(uint n) const { auto r = *this; while (n--) ++r; return r; }
      bool operator==(const Iterator &o) const { return i == o.i; }
      bool operator!=(const Iterator &o) const { return i != o.i; }

    private:
      void skip() { while (i < raw->count && subset == Subset::UNION && raw->fields[i].discriminant == 0xffff) ++i; }
      const _::RawSchema *raw;
      Subset subset;
      uint i;
    };
    Iterator begin() const { return {raw, subset, 0}; }
    Iterator end() const { return {raw, subset, raw->count}; }

  private:
    const _::RawSchema *raw;
    Subset subset;
  };

  FieldList getFields() const { return {raw, Subset::ALL}; }
  FieldList getUnionFields() const { return {raw, Subset::UNION}; }
  Field getFieldByName(kj::StringPtr name) const {
    for (auto f : getFields()) if (name == f.raw->name) return f;
    kj::fail("struct has no such member");
  }
};

template <typename T> StructSchema Schema::from() { return StructSchema(&T::_schema); }
inline StructSchema Schema::asStruct() const {
  if (raw->kind == _::RawType::ENUM) kj::fail("Tried to use non-struct schema as a struct.");
  return StructSchema(raw);
}

}  // namespace capnp
