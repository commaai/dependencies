@0xd12f9faaa6e3fd02;

struct Outer {
  struct Box(T) {
    value @0 :T;
    after @1 :After;
    list @2 :List(After);
    struct Inner { value @0 :T; }
    enum Color { red @0; green @1; }
    union {
      number @3 :Int32;
      group :group { value @4 :T; }
    }
  }
  box @0 :Box(Text);
  inner @1 :Box(Outer).Inner;
}
struct TopBox(T) {
  after @0 :After;
  value @1 :T;
  inner @2 :Outer.Box(T).Inner;
  inners @3 :List(Outer.Box(T).Inner);
  last @4 :LastBox(Text).Inner;
  lasts @5 :List(LastBox(T).Inner);
  color @6 :Outer.Box(T).Color;
  colors @7 :List(LastBox(T).Color);
}
struct LastBox(T) {
  struct Inner { value @0 :T; group :group { last @1 :LastBox(T); } }
  enum Color { red @0; green @1; }
  inner @0 :Inner;
  color @1 :Color;
}
struct After { number @0 :Int32; box @1 :Outer.Box(After); top @2 :TopBox(Text); }
