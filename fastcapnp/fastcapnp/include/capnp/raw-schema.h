// Compact schema tables emitted by the code generator into *.capnp.c++, used by schema.h and dynamic.h.
#pragma once

#include <cstdint>

namespace capnp::_ {

struct RawSchema;

// Values match schema.capnp's Type union. GROUP is ours.
enum class RawType : uint8_t {
  VOID, BOOL, INT8, INT16, INT32, INT64, UINT8, UINT16, UINT32, UINT64, FLOAT32, FLOAT64, TEXT, DATA, LIST, ENUM, STRUCT, INTERFACE, ANY_POINTER, GROUP
};

struct RawField {
  const char *name;
  const RawSchema *sub;  // struct, group or enum type, of the innermost element for lists
  uint64_t def;          // default bits of a scalar
  const void *defPtr;    // default of text (NUL-terminated char*), data (bytes), or structs and lists (encoded message); null if there is none
  uint32_t defSize;      // bytes in defPtr for text and data, excluding NUL
  uint32_t offset;       // in units of the field's size, or pointer index
  uint16_t discriminant; // 0xffff if not in the union
  RawType type;          // innermost element type for lists
  uint8_t listDepth;     // 0: not a list, 1: List(type), 2: List(List(type)), ...
};

struct RawSchema {
  const char *name;  // display name, "log.capnp:Event"
  uint64_t id;
  RawType kind;  // STRUCT, GROUP or ENUM
  uint16_t dataWords, ptrs;
  uint16_t unionCount;          // number of fields in the union, 0 if there is none
  uint32_t discriminantOffset;  // in units of 16 bits
  uint32_t count;               // fields or enumerants
  const RawField *fields;           // in ordinal order, like capnp's schema nodes
  const char *const *enumerants;
};

}  // namespace capnp::_
