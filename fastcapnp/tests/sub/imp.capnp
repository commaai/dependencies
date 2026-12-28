@0xd1ff000000000002;
using Up = import "../abs.capnp";
enum Color { red @0; green @1; blue @2; }
struct Far(T) { t @0 :T; s @1 :Up.Shared; struct Inner { k @0 :Kind = two; enum Kind { one @0; two @1; } } i @2 :Inner; }
