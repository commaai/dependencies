@0xd1ff000000000001;
using Imp = import "sub/imp.capnp";  # not a real one: import "nowhere.capnp"
using Alias = import "/abs.capnp".Shared;
using Color = Imp.Color;
annotation note @0xd1ff0000000000f1 (struct, field) :Text;
const answer :Int32 = -42;
const hello :Text = "héllo";
const blob :Data = 0x"00 ff 61";
const color :Color = blue;
const numbers :List(Int16) = [1, -2, 3];
const point :Point = (x = 7, y = .answer);

struct Point { x @0 :Int32; y @1 :Int32 = -1; }
struct Empty {}
struct Scalars $note("s") {
  b @0 :Bool; bt @1 :Bool = true; i8 @2 :Int8 = -7; i16 @3 :Int16 = -300; i32 @4 :Int32 = 70000; i64 @5 :Int64 = -5000000000;
  u8 @6 :UInt8 = 200; u16 @7 :UInt16 = 65535; u32 @8 :UInt32 = 4000000000; u64 @9 :UInt64 = 18446744073709551615;
  f32 @10 :Float32 = 1.5; f64 @11 :Float64 = -inf; nan @12 :Float32 = nan; v @13 :Void; c @14 :Color = green; z @15 :UInt64;
}
struct Pointers {
  t @0 :Text = "déf"; d @1 :Data = 0x"01 00 02"; l @2 :List(Int16) = [5, 6, 7]; s @3 :Point = (x = 3, y = 4);
  ls @4 :List(Point) = [(x = 1), (y = 2)]; lt @5 :List(Text) = ["a", "", "c"]; ll @6 :List(List(Bool)) = [[true, false], [], [true]];
  n @7 :Pointers; e @8 :Empty; a @9 :AnyPointer; deep @10 :Scalars = (i8 = 1, c = blue); et @11 :Text = "";
}
struct Lists {
  v @0 :List(Void); b @1 :List(Bool); i8 @2 :List(Int8); i16 @3 :List(Int16); i32 @4 :List(Int32); i64 @5 :List(Int64);
  u8 @6 :List(UInt8); u16 @7 :List(UInt16); u32 @8 :List(UInt32); u64 @9 :List(UInt64); f32 @10 :List(Float32); f64 @11 :List(Float64);
  t @12 :List(Text); d @13 :List(Data); e @14 :List(Color); s @15 :List(Point); z @16 :List(Empty); p @17 :List(Pointers);
}
struct Nested {
  v @0 :List(List(Void)); b @1 :List(List(Bool)); i8 @2 :List(List(Int8)); i16 @3 :List(List(Int16)); i32 @4 :List(List(Int32));
  i64 @5 :List(List(Int64)); f32 @6 :List(List(Float32)); f64 @7 :List(List(Float64)); t @8 :List(List(Text)); d @9 :List(List(Data));
  e @10 :List(List(Color)); s @11 :List(List(Point)); z @12 :List(List(Empty)); ll @13 :List(List(List(UInt16)));
}
struct Unions {
  before @0 :UInt8;
  union { a @1 :Void; b @2 :Int32 = 9; c @3 :Text = "cc"; g :group { x @4 :Int16 = 5; union { p @5 :Point; q @6 :Bool = true; } } l @7 :List(Color); }
  named :union { m @8 :Float64; n @9 :Data; o :group { r @10 :Text; s @11 :Alias; } }
  plain :group { h @12 :UInt16 = 77; i @13 :List(Int8); }
}
struct Generic(K, V) {
  k @0 :K; vs @1 :List(Pair); g :group { inner @2 :V; } twice @3 :Generic(V, K);
  struct Pair { key @0 :K; value @1 :V; union { none @2 :Void; own @3 :Own(Text); } struct Own(T) { a @0 :T; b @1 :V; } }
  struct Fixed { n @0 :Int8 = 3; }
}
struct UsesGeneric {
  m @0 :Generic(Text, Point); bare @1 :Generic; nest @2 :Generic(Data, List(Color)).Pair; fixed @3 :Generic(Text, Text).Fixed;
  lg @4 :List(Generic(Generic(Text, Data), Lists)); fa @5 :Imp.Far(Point);
}
struct Shadows {
  which @0 :Int32; schema @1 :Text; toDict @2 :Int8; init @3 :Int16 = 4; copy @4 :List(Int8); totalSize @5 :Bool; get @6 :UInt8;
  union { asReader @7 :Void; fromDict @8 :Point; }
}
struct WhichUnion { which :union { a @0 :Int8; b @1 :Text; } }
