// The schema compiler. Everything happens on demand: load() only looks for the declarations at the top level of each file, a struct is
// parsed when its members are needed, laid out when its fields are, and values are evaluated last. What was loaded lives forever.
#pragma once
#include <stdint.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace schema {

enum Kind : uint8_t {  // schema.capnp's Type.which, plus GROUP and WHICH
  VOID, BOOL, INT8, INT16, INT32, INT64, UINT8, UINT16, UINT32, UINT64, FLOAT32, FLOAT64, TEXT, DATA, LIST, ENUM, STRUCT,
  INTERFACE, ANYPTR, GROUP, WHICH
};
constexpr uint16_t NO_DISC = 0xffff;

typedef std::string_view sv;
typedef const char* Pos;  // into the text of a File, which is how errors get their line

struct Error : std::runtime_error { using std::runtime_error::runtime_error; };  // "path:line:column: error: what"

struct Expr;
struct Annotation;
struct File;
struct Union;
struct Space;
struct Type;
struct Decl;

// For each generic scope around a declaration, innermost first: what its parameters are bound to. Other scopes are left out.
struct Brand {
  Decl* scope;
  bool inherit;  // seen from inside the scope: parameters stand for themselves
  Type** args;   // null and !inherit: unbound, i.e. AnyPointer
  Brand* parent;
  int depth;
};

enum : uint8_t { ANY_KIND, ANY_STRUCT, ANY_LIST, ANY_CAPABILITY, ANY_PARAMETER };
struct Type {
  uint8_t kind;
  uint8_t any;     // of ANYPTR
  uint16_t index;  // ANY_PARAMETER: parameter number `index` of `node`
  Decl* node;      // ENUM, STRUCT
  Brand* brand;
  Type* elem;      // LIST
  int depth;
  void* info;      // for the user of the compiler
};

enum DeclKind : uint8_t { FILE_, CONST, ENUM_, ENUMERANT, STRUCT_, FIELD, UNION, GROUP_, ANNOTATION = 11, USING };  // up to here a bit number in `targets`

struct Decl {
  DeclKind kind;
  uint8_t parsed, laidOut;  // State
  bool placed;
  sv name;
  Pos pos;
  File* file;
  Decl* parent;
  Decl* scope;                // where the name lives: `parent`, or what encloses it if that is an unnamed union
  Decl *first, *last, *next;  // members, once parsed
  Expr *type, *value;
  Annotation* annotations;
  int ordinal;                // -1: none
  Pos ordinalPos;
  Type* resolved;             // `type`, once laid out

  // Files, structs, enums, constants and annotations
  Pos body;
  Expr* params;               // names of the generic parameters
  uint32_t nparams;
  uint16_t targets;
  int depth;
  uint64_t id;                // 0: not known yet, see idOf()
  Brand* brand;               // all inherited
  const char* error;          // why it can't be parsed or laid out

  // Structs, groups and named unions; enums have enumerants for fields
  Decl *fields, *lastField;   // by ordinal, linked through nextField
  uint32_t nfields;
  uint32_t nunion, discOffset;  // offsets are in multiples of the size of the value
  uint32_t dataWords, pointers;
  Union* layout;              // of the union directly in here
  void* info;                 // for the user of the compiler

  // Their members
  Decl* nextField;
  uint32_t index, codeOrder, offset;
  uint16_t disc;
  Space* space;

  bool isNode() const { return kind == FILE_ || kind == CONST || kind == ENUM_ || kind == STRUCT_ || kind == ANNOTATION; }
  bool isMember() const { return kind == FIELD || kind == UNION || kind == GROUP_; }
};

// All of these throw Error

Decl* load(const std::string& path, const std::vector<std::string>& importPaths);
const std::string& pathOf(const Decl* file);
std::vector<std::pair<Decl*, sv>> importsOf(const Decl* file);  // and what the import says
void parse(Decl* d);   // finds the members of a file, struct or enum
void layOut(Decl* d);  // finds the fields of a struct, group or enum
Type* typeOf(Decl* d);  // of a constant, annotation or laid out field
uint64_t scalarValue(Decl* d);             // of a field's default or a constant that isn't a pointer
std::vector<uint64_t> pointerValue(Decl* d);  // of one that is: a segment

int lgSize(uint8_t kind);  // log2 of the number of bits, -1 for Void, -2 for pointers
uint64_t idOf(Decl* d);
std::string displayName(const Decl* d);

Type* bind(Type* t, Brand* context);  // what a type found in a generic scope is with the bindings of `context`
bool isUnbound(const Brand* b);       // whether all parameters are AnyPointer
bool sameBindings(const Brand* a, const Brand* b);  // of the same node

std::vector<uint64_t> node(Decl* d);  // a segment with a Node of schema.capnp
std::vector<Decl*> allNodes(Decl* file, bool imports);  // of a file, and of all it imports: parses everything
Decl* findStruct(uint64_t id);        // null if no loaded file has it

}  // namespace schema
