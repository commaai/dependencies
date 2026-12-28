@0xe1e2e3e4e5e6e7e8;
using Cxx = import "/include/c++.capnp";
$Cxx.namespace("test::imported");

struct Point {
  x @0 :Int32 = 100;
  y @1 :Int32;
  kind @2 :Kind = c;
  label @3 :Text = "none";
  enum Kind { a @0; b @1; c @2; }
}
