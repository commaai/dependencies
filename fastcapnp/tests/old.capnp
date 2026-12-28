@0xd1ff000000000004;
enum E @0xd1ff0000000000e1 { a @0; b @1; }
struct Item @0xd1ff0000000000e2 { x @0 :Int32; }
struct Root @0xd1ff0000000000e3 {
  i @0 :Int32; t @1 :Text; e @2 :E; item @3 :Item; items @4 :List(Item);
  i8s @5 :List(Int8); i32s @6 :List(Int32); u64s @7 :List(UInt64); ts @8 :List(Text); vs @9 :List(Void); es @10 :List(E);
  union { p @11 :Int16; q @12 :Text; } alone @13 :Int32 = 6; aloneP @14 :Item; lls @15 :List(List(Int16)); ds @16 :List(Data);
}
