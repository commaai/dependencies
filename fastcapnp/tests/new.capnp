@0xd1ff000000000004;
enum E @0xd1ff0000000000e1 { a @0; b @1; c @2; }
struct Item @0xd1ff0000000000e2 { x @0 :Int32; y @1 :Int64 = -9; name @2 :Text = "new"; subs @3 :List(Item); f @4 :Bool = true; }
struct Num(T) { v @0 :T; }
struct I8 { v @0 :Int8; w @1 :Int32 = 8; } struct I32 { v @0 :Int32; w @1 :Text; } struct U64 { v @0 :UInt64; w @1 :UInt64 = 2; }
struct T { v @0 :Text; w @1 :Int8 = 1; } struct V { w @0 :UInt16 = 3; z @1 :Text; } struct Es { v @0 :E; w @1 :E = c; } struct I16 { v @0 :Int16; w @1 :Int16 = 5; }
struct Root @0xd1ff0000000000e3 {
  i @0 :Int32; t @1 :Text; e @2 :E; item @3 :Item; items @4 :List(Item);
  i8s @5 :List(I8); i32s @6 :List(I32); u64s @7 :List(U64); ts @8 :List(T); vs @9 :List(V); es @10 :List(Es);
  union { p @11 :Int16; q @12 :Text; r @17 :Item; s :group { s1 @18 :Float64 = 2.5; s2 @19 :Text; } }
  moved :union { alone @13 :Int32 = 6; other @20 :Bool; } grp :group { aloneP @14 :Item; more @21 :UInt8 = 4; }
  lls @15 :List(List(I16)); ds @16 :List(T2); extra @22 :List(Item) = [(x = 1)]; big @23 :UInt64 = 1; struct T2 { v @0 :Data; }
}
