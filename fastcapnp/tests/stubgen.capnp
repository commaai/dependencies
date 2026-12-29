@0xd12f9faaa6e3fded;

enum Color { red @0; green @1; import @2; }

struct Main {
  number @0 :Int32;
  ratio @1 :Float32;
  flag @2 :Bool;
  nothing @3 :Void;
  text @4 :Text;
  data @5 :Data;
  color @6 :Color;
  numbers @7 :List(Int32);
  ratios @8 :List(Float32);
  flags @9 :List(Bool);
  texts @10 :List(Text);
  colors @11 :List(Color);
  nested @12 :List(List(Int32));
  child @13 :Child;
  children @14 :List(Child);
  anything @15 :AnyPointer;
  position :group {
    x @16 :Float32;
    y @17 :Float32;
  }
  choice :union {
    a @18 :Int8;
    b @19 :Void;
  }
  union {
    one @20 :Int8;
    two @21 :Text;
  }

  # names that need care
  methodName @22 :Text;
  copy @23 :Int8;      # a method
  self @24 :Int8;      # a parameter
  from @25 :Int8;      # a keyword
  int @26 :Int8;       # a builtin, used by the ones below
  float @27 :Float32;
  bool @28 :Bool;
  property @29 :Int8;
  overload @30 :Int8;
  last @31 :Int8;
  box @32 :Box(Text);
  none @33 :None;
  nones @34 :List(None);
  true :group { value @35 :Int8; }

  struct Child {
    number @0 :Int32;
    parent @1 :Main;
    color @2 :Color;   # the other one, not the nested
    enum Color { blue @0; }
    nested @3 :Color;
  }
}

struct Box(T) { value @0 :T; }
struct Empty {}
enum None { a @0; }
enum NoNames {}

const answer :Int32 = 42;
const names :List(Text) = ["a"];
const main :Main = (number = 1);
