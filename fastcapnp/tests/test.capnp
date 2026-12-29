@0xd1d2d3d4d5d6d7d8;
# Everything the code generator supports, used by the C++ tests

using Cxx = import "/include/c++.capnp";
using Import = import "test_import.capnp";
$Cxx.namespace("test::ns");

enum Color { red @0; green @1; darkBlue @3; null @2; hexRGB @4 $Cxx.name("hexRgb"); }

const num :Int32 = -123456;
const big :UInt64 = 0xfedcba9876543210;
const lowest :Int64 = -0x8000000000000000;
const ratio :Float32 = 0.1;
const pi :Float64 = 3.141592653589793;
const yes :Bool = true;
const shade :Color = darkBlue;

struct AllTypes {
  void @0 :Void;
  bool @1 :Bool;
  int8 @2 :Int8;
  int16 @3 :Int16;
  int32 @4 :Int32;
  int64 @5 :Int64;
  uInt8 @6 :UInt8;
  uInt16 @7 :UInt16;
  uInt32 @8 :UInt32;
  uInt64 @9 :UInt64;
  float32 @10 :Float32;
  float64 @11 :Float64;
  text @12 :Text;
  data @13 :Data;
  child @14 :AllTypes;
  color @15 :Color;
  any @16 :AnyPointer;
  imported @17 :Import.Point;
  importedKind @18 :Import.Point.Kind;
}

const defaults :AllTypes = (int8 = 5, text = "const", child = (int8 = 6));

struct Defaults {
  void @0 :Void = void;
  bool @1 :Bool = true;
  int8 @2 :Int8 = -128;
  int16 @3 :Int16 = -12345;
  int32 @4 :Int32 = .num;
  int64 @5 :Int64 = -9223372036854775808;
  uInt8 @6 :UInt8 = 255;
  uInt16 @7 :UInt16 = 0xffff;
  uInt32 @8 :UInt32 = 0xffffffff;
  uInt64 @9 :UInt64 = .big;
  float32 @10 :Float32 = 1.1;
  float64 @11 :Float64 = -1e-300;
  floatNan @12 :Float32 = nan;
  floatInf @13 :Float64 = inf;
  text @14 :Text = "foo \"bar\"\n\x01??/ é";
  emptyText @15 :Text = "";
  data @16 :Data = 0x"00 ff 41";
  color @17 :Color = darkBlue;
  struct @18 :AllTypes = (bool = true, int32 = 7, float64 = 1.5, text = "in", data = "\0x", child = (uInt16 = 9, color = green), imported = (x = 1));
  constStruct @19 :AllTypes = .defaults;
  bools @20 :List(Bool) = [true, false, true, true, false, false, true, false, true];
  ints @21 :List(Int16) = [1, -2, 3, -32768];
  floats @22 :List(Float32) = [0.5, inf, -0.0];
  colors @23 :List(Color) = [red, darkBlue];
  voids @24 :List(Void) = [void, void];
  texts @25 :List(Text) = ["a", "", "ccc"];
  datas @26 :List(Data) = [0x"01", "b"];
  structs @27 :List(AllTypes) = [(int8 = 1), .defaults, (text = "x")];
  nested @28 :List(List(Int32)) = [[1, 2], [], [3]];
  points @29 :List(Import.Point) = [(x = 1, kind = b), (label = "p")];
  self @30 :Defaults = (int8 = 1, bool = false, self = (text = "deeper"));
  unions @31 :Unions = (inner = (b = "x"), named = (group = (y = "z")));
}

struct Unions {
  before @0 :UInt8;
  union {
    a @1 :Int32 = 5;
    b @2 :Text;
    nothing @3 :Void;
    inner :group {
      flag @4 :Bool = true;
      union { a @5 :Int64; b @6 :Text; c @7 :List(UInt8); }
    }
    both :group { x @8 :Float64; y @9 :Data; z @20 :Int8 = -1; }
    list @10 :List(Unions);
  }
  after @11 :UInt16;
  named :union {
    first @12 :Void;
    second @13 :Color = green;
    group :group { x @14 :Int8; y @15 :Text = "why"; bits :group { p @16 :Bool; q @17 :Bool = true; r @21 :Bool; } }
    struct @18 :AllTypes;
  }
  old @22! :union { x @19 :UInt32; y @23 :Float32; z @24 :Text; }
}

struct Lists {
  voids @0 :List(Void);
  bools @1 :List(Bool);
  int8s @2 :List(Int8);
  uInt8s @3 :List(UInt8);
  int16s @4 :List(Int16);
  int32s @5 :List(Int32);
  uInt64s @6 :List(UInt64);
  floats @7 :List(Float32);
  doubles @8 :List(Float64);
  colors @9 :List(Color);
  texts @10 :List(Text);
  datas @11 :List(Data);
  structs @12 :List(AllTypes);
  boolLists @13 :List(List(Bool));
  textLists @14 :List(List(Text));
  structLists @15 :List(List(AllTypes));
  deep @16 :List(List(List(Int16)));
  empties @17 :List(Empty);
  groups @18 :List(Unions);
}

struct Empty {}

# mutually recursive, with an array of groups in between
struct Tree { left @0 :Tree; right @1 :Tree; children @2 :List(Tree); owner @3 :Forest; value :group { n @4 :Int32; forest @5 :Forest; } }
struct Forest { trees @0 :List(Tree); main @1 :Tree; union { next @2 :Forest; end @3 :Void; } }

struct Outer {
  inner @0 :Inner;
  mode @1 :Mode = slow;
  innermost @2 :Inner.Most;
  enum Mode { fast @0; slow @1; }
  struct Inner {
    mode @0 :Mode;
    up @1 :Outer;
    struct Most $Cxx.name("Innermost") { x @0 :Int32 $Cxx.name("renamed"); }
    const answer :UInt8 = 42;
  }
}

struct Map(Key, Value) {
  entries @0 :List(Entry);
  count @1 :UInt32 = 3;
  struct Entry { key @0 :Key; value @1 :Value; info :union { none @2 :Void; note @3 :Text; owner @4 :Map(Key, Value); } }
}
struct Box(T) { value @0 :T; swapped @1 :Map(Text, T); union { empty @2 :Void; again @3 :Box(T); } }

using TextMap = Map(Text, AllTypes);
struct Generics {
  map @0 :TextMap;
  lists @1 :Map(Data, List(Int32));
  box @2 :Box(Outer.Inner);
  entry @3 :Map(Text, Text).Entry;
  boxes @4 :List(Box(Text));
  nested @5 :Map(Text, Map(Text, Color2));
  unbound @6 :Map;
  given @7 :Map(Text, Data) = (entries = [(key = "k", value = 0x"01 02", info = (note = "n"))], count = 1);
}
struct Loop { self @0 :Loop = .Loop.start; num @1 :Int32 = 7; const start :Loop = (num = 8); }  # needs its own layout to encode a default
struct Color2 { color @0 :Color = green; }
struct AnyDefault { any @0 :AnyPointer = .Loop.start; }

# the same message in two versions
struct NewLists {
  ints @0 :List(Pair);
  texts @1 :List(Note);
  struct Pair { a @0 :UInt32; b @1 :UInt32; c @2 :Text; }
  struct Note { text @0 :Text; n @1 :Int32; }
}
struct OldLists { ints @0 :List(UInt32); texts @1 :List(Text); }
struct OnePointer { union { data @0 :Data; text @1 :Text; bytes @2 :List(UInt8); } }
