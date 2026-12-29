// Uses about everything the generated code for test.capnp has. Its output must be the same as with capnproto's code generator
// and library, see test_cpp.py.
#include "test.capnp.h"

#include <capnp/any.h>
#include <capnp/dynamic.h>
#include <capnp/message.h>
#include <capnp/schema.h>
#include <capnp/serialize.h>
#include <cstdio>
#include <string>
#include <type_traits>

using namespace test::ns;
using capnp::toDynamic;

template <typename T, typename = void> constexpr bool isList = false;
template <typename T> constexpr bool isList<T, std::void_t<decltype(std::declval<T &>()[0]), decltype(std::declval<T &>().size())>> = true;

template <typename T> std::string text(T v) {
  if constexpr (std::is_same_v<T, capnp::Void>) return "void";
  else if constexpr (std::is_enum_v<T>) return "#" + std::to_string(int(v));
  else if constexpr (std::is_arithmetic_v<T>) return kj::str(v).cStr();
  else if constexpr (std::is_convertible_v<T, kj::StringPtr>) { kj::StringPtr s = v; return "'" + std::string(s.cStr(), s.size()) + "'"; }
  else if constexpr (std::is_convertible_v<T, kj::ArrayPtr<const kj::byte>>) {
    std::string out = "x";
    for (auto b : kj::ArrayPtr<const kj::byte>(v)) { char buf[4]; snprintf(buf, sizeof(buf), "%02x", b); out += buf; }
    return out;
  } else if constexpr (isList<T>) {
    std::string out = "[";
    for (auto e : v) out += text(e) + ",";
    out += "]";
    for (unsigned i = 0; i < v.size(); i++) out += text(v[i]) == text(*(v.begin() + i)) ? "" : " iterator differs!";
    return out;
  } else return kj::str(toDynamic(v)).cStr();
}
#define P(...) printf("%s = %s\n", #__VA_ARGS__, text(__VA_ARGS__).c_str())

// The whole message, as a tree and as bytes
template <typename T> void show(const char *name, capnp::MallocMessageBuilder &m) {
  auto words = capnp::messageToFlatArray(m);
  capnp::FlatArrayMessageReader r(words);
  auto root = r.getRoot<T>();
  printf("%s: %s\n", name, text(root).c_str());
  if (text(root) != text(m.getRoot<T>().asReader())) printf("builder and reader differ!\n");
  unsigned hash = 0;
  for (auto b : words.asPtr().asBytes()) hash = hash * 31 + b;
  printf("%zu words, hash %u\n", words.size(), hash);
}

template <typename R> void defaults(R r) {
  P(r.getVoid()); P(r.getBool()); P(r.getInt8()); P(r.getInt16()); P(r.getInt32()); P(r.getInt64()); P(r.getUInt8()); P(r.getUInt16()); P(r.getUInt32());
  P(r.getUInt64()); P(r.getFloat32()); P(r.getFloat64()); P(r.getFloatNan()); P(r.getFloatInf()); P(r.getText()); P(r.getEmptyText()); P(r.getData());
  P(r.getColor()); P(r.getBools()); P(r.getInts()); P(r.getFloats()); P(r.getColors()); P(r.getVoids()); P(r.getTexts()); P(r.getDatas());
  P(r.getStruct().getInt32()); P(r.getStruct().getChild().getUInt16()); P(r.getStruct().getImported().getKind()); P(r.getConstStruct().getChild().getInt8());
  P(r.getStructs().size()); P(r.getStructs()[1].getText()); P(r.getNested()); P(r.getPoints()[1].getLabel()); P(r.getPoints()[1].getX());
  P(r.getSelf().getInt8()); P(r.getSelf().getBool()); P(r.getSelf().getInt16()); P(r.getSelf().getSelf().getText()); P(r.getUnions().getInner().getB());
  P(r.getUnions().getNamed().getGroup().getY());
  P(r.hasText()); P(r.hasEmptyText()); P(r.hasData()); P(r.hasStruct()); P(r.hasBools()); P(r.hasSelf()); P(r.hasNested());
}

template <typename R> void unions(R r) {
  P(r.which()); P(r.isA()); P(r.isB()); P(r.isNothing()); P(r.isInner()); P(r.isBoth()); P(r.isList()); P(r.hasB()); P(r.hasList());
  P(r.getNamed().which()); P(r.getNamed().hasStruct()); P(r.getNamed().isGroup()); P(r.getNamed().isFirst());
  P(r.getOld().which()); P(r.getOld().hasZ()); P(r.getBefore()); P(r.getAfter());
}

template <typename R> void inner(R r) { P(r.which()); P(r.isA()); P(r.isB()); P(r.isC()); P(r.hasB()); P(r.hasC()); P(r.getFlag()); }

static void testUnions() {
  capnp::MallocMessageBuilder m;
  auto r = m.initRoot<Unions>();
  unions(r.asReader());
  P(r.getA());
  r.setA(7); r.setBefore(1); r.setAfter(2); unions(r); P(r.getA()); show<Unions>("a", m);
  r.setB("text"); unions(r); P(r.getB()); show<Unions>("b", m);
  r.setNothing(); unions(r); show<Unions>("nothing", m);
  auto i = r.initInner();
  P(i.getFlag()); P(i.getA());
  i.setFlag(false); i.setC({1, 2, 3}); unions(r.asReader()); inner(i); inner(i.asReader()); P(i.getC()); show<Unions>("inner", m);
  i = r.initInner();  // cleared
  unions(r); inner(i); show<Unions>("inner cleared", m);
  i.setB("deep"); inner(r.asReader().getInner()); show<Unions>("inner b", m);
  auto both = r.initBoth();
  P(both.getX()); P(both.hasY()); P(both.getZ()); show<Unions>("both", m);
  both.setX(-0.5); both.setY(kj::StringPtr("abc").asBytes()); both.setZ(0); show<Unions>("both set", m);
  auto list = r.initList(3);
  P(list.size()); P(list[2].which());
  list[0].setB("x"); list[1].getNamed().setSecond(Color::NULL_); list[2].initList(1)[0].initInner().setA(-1);
  unions(r); show<Unions>("list", m);

  auto named = r.getNamed();
  named.setSecond(Color::RED); unions(r); P(named.getSecond()); show<Unions>("second", m);
  auto group = named.initGroup();
  P(group.getX()); P(group.hasY()); P(group.getBits().getP()); P(group.getBits().getQ()); P(group.getBits().getR());
  group.setX(-3); group.getBits().setP(true); group.getBits().setQ(false); group.getBits().setR(true); show<Unions>("group", m);
  P(group.getY());  // the builder's getter copies the default
  show<Unions>("group y", m);
  auto bits = group.initBits();
  P(bits.getP()); P(bits.getQ()); P(bits.getR()); P(group.getX()); show<Unions>("bits cleared", m);
  named.initGroup(); show<Unions>("group cleared", m);
  named.initStruct().setInt8(4); unions(r); show<Unions>("struct", m);
  r.initNamed(); show<Unions>("named cleared", m);
  named.setFirst(); show<Unions>("first", m);
  r.getOld().setY(1.25f); P(r.getOld().getY()); show<Unions>("old y", m);
  r.getOld().setZ("zz"); P(r.getOld().which()); r.initOld(); P(r.getOld().which()); P(r.getOld().getX()); show<Unions>("old cleared", m);
}

// Members of different types share their bytes: the compiler must not reorder the writes (it did with clang -O2)
__attribute__((noinline)) static void alternate(Unions::Old::Builder a, Unions::Old::Builder b, int n) {
  for (int i = 0; i < n; i++) { a.setY(1.5f); b.setX(i); }
}
__attribute__((noinline)) static void alternate(capnp::List<Unions>::Builder l, unsigned i, unsigned j, int n) {
  for (int k = 0; k < n; k++) { l[i].getOld().setX(k); l[j].getOld().setY(2.5f); }
}
static void testUnionWrites() {
  capnp::MallocMessageBuilder msg;
  auto old = msg.initRoot<Unions>().getOld();
  alternate(old, old, 10);
  printf("union writes: %d %u", old.isX(), unsigned(old.getX()));
  alternate(msg.initRoot<Lists>().initGroups(2), 1, 1, 10);
  old = msg.getRoot<Lists>().getGroups()[1].getOld();
  printf(" %d %g\n", old.isY(), double(old.getY()));
}

// Every kind of list and struct: builder to reader, explicitly and implicitly
template <typename L> static void readers(typename L::Builder b) {
  typename L::Reader a = b.asReader(), c = b;
  printf(" %u %u", a.size(), c.size());
}
static void testConversions() {
  capnp::MallocMessageBuilder msg, copy;
  auto t = msg.initRoot<Lists>();
  printf("conversions:");
  readers<capnp::List<Unions>>(t.initGroups(2));
  readers<capnp::List<capnp::Text>>(msg.initRoot<capnp::List<capnp::Text>>(3));
  readers<capnp::List<capnp::Data>>(msg.initRoot<capnp::List<capnp::Data>>(4));
  readers<capnp::List<float>>(msg.initRoot<capnp::List<float>>(5));
  readers<capnp::List<bool>>(msg.initRoot<capnp::List<bool>>(6));
  readers<capnp::List<capnp::List<Unions>>>(msg.initRoot<capnp::List<capnp::List<Unions>>>(7));
  auto list = msg.initRoot<capnp::List<Unions>>(2);
  list[0].setAfter(9);
  list.setWithCaveats(1, list[0].asReader());
  Unions::Reader r = list[1];
  capnp::AnyStruct::Reader any = r;
  copy.setRoot(r);
  printf(" %u %u %u\n", r.getAfter(), any.as<Unions>().getAfter(), copy.getRoot<Unions>().asReader().getAfter());
}

// One struct's builder must not pass for another's, its memory may be too small
static_assert(!std::is_convertible_v<Unions::Builder, Lists::Builder> && !std::is_convertible_v<Unions::Reader, Lists::Reader>);
static_assert(!std::is_convertible_v<capnp::List<Unions>::Builder, capnp::List<Lists>::Builder>);
static_assert(!std::is_convertible_v<capnp::List<Unions>::Reader, capnp::List<Lists>::Reader>);

static void testDefaults() {
  capnp::MallocMessageBuilder m;
  auto r = m.initRoot<Defaults>();
  defaults(r.asReader());
  printf("%s\n", text(r.asReader()).c_str());
  defaults(r);  // copies pointer defaults into the message
  defaults(r.asReader());
  show<Defaults>("defaults", m);
  // set to zero, the default, and something else
  r.setBool(false); r.setInt8(0); r.setInt32(+NUM); r.setInt64(1); r.setUInt64(~BIG); r.setFloat32(0); r.setFloat64(-1e-300); r.setFloatNan(0); r.setColor(Color::RED);
  r.setText(""); r.setData(capnp::Data::Reader()); r.getStruct().setBool(false); r.setInts({5}); r.initSelf(); r.getStructs()[0].setText("changed");
  defaults(r); defaults(r.asReader());
  show<Defaults>("set", m);
  // from an empty message
  capnp::word zeros[2] = {};
  uint32_t header[2] = {0, 1};
  memcpy(static_cast<void *>(zeros), header, sizeof(header));
  capnp::FlatArrayMessageReader empty(kj::arrayPtr(zeros, 2));
  defaults(empty.getRoot<Defaults>());
  unions(empty.getRoot<Unions>());
}

static void testLists() {
  capnp::MallocMessageBuilder m;
  auto r = m.initRoot<Lists>();
  P(r.hasBools()); P(r.getBools().size()); P(r.getStructs().size()); P(r.asReader().getStructs().size()); P(r.asReader().getDeep().size());
  auto voids = r.initVoids(5);
  voids.set(1, capnp::VOID); P(voids); P(r.asReader().getVoids());
  auto bools = r.initBools(11);
  for (unsigned i = 0; i < 11; i += 3) bools.set(i, true);
  bools.set(3, false); P(bools); P(r.asReader().getBools());
  auto int8s = r.initInt8s(3); int8s.set(0, -128); int8s.set(2, 127); P(r.getInt8s());
  r.setUInt8s({1, 255}); P(r.getUInt8s());
  r.setInt16s({-1, 32767, 5}); P(r.getInt16s());
  const int32_t values[] = {5, -6, 7};
  r.setInt32s(kj::arrayPtr(values, 3)); P(r.getInt32s());
  r.setUInt64s({~0ull, 1}); P(r.getUInt64s());
  r.setFloats({1.5f, -0.0f}); P(r.getFloats());
  r.setDoubles({1e300}); P(r.getDoubles());
  r.setColors({Color::DARK_BLUE, Color::HEX_RGB, static_cast<Color>(77)}); P(r.getColors());
  r.setTexts({"one", "", "three"}); P(r.getTexts()); r.getTexts().set(1, "two, longer"); P(r.asReader().getTexts());
  auto datas = r.initDatas(2); datas.set(0, kj::StringPtr("\x01\x02").asBytes()); P(r.getDatas()); datas.init(1, 3)[2] = 9; P(r.asReader().getDatas());
  auto structs = r.initStructs(3);
  structs[0].setInt32(1); structs[1].setText("t"); structs[2].initChild().setBool(true);
  structs.setWithCaveats(0, structs[1].asReader()); P(r.getStructs());
  auto boolLists = r.initBoolLists(3); boolLists.init(0, 9).set(8, true); boolLists.set(2, {true, false}); P(r.getBoolLists());
  auto textLists = r.initTextLists(2); textLists.init(1, 2).set(0, "nested"); P(r.getTextLists());
  auto structLists = r.initStructLists(2); structLists.init(0, 2)[1].setInt64(-9); P(r.getStructLists()); P(r.asReader().getStructLists()[0][1].getInt64());
  auto deep = r.initDeep(2); deep.init(0, 2).init(1, 3).set(2, 42); P(r.getDeep()); P(r.asReader().getDeep()[0][1][2]);
  P(r.initEmpties(4).size()); P(r.asReader().getEmpties());
  r.initGroups(2)[1].initBoth().setX(2); P(r.getGroups());
  show<Lists>("lists", m);

  capnp::MallocMessageBuilder copy;
  auto c = copy.initRoot<Lists>();
  auto s = r.asReader();
  c.setVoids(s.getVoids()); c.setBools(s.getBools()); c.setInt16s(s.getInt16s()); c.setColors(s.getColors()); c.setTexts(s.getTexts()); c.setDatas(s.getDatas());
  c.setStructs(s.getStructs()); c.setBoolLists(s.getBoolLists()); c.setTextLists(s.getTextLists()); c.setStructLists(s.getStructLists()); c.setDeep(s.getDeep());
  c.setEmpties(s.getEmpties()); c.setGroups(s.getGroups()); show<Lists>("copied", copy);
  copy.setRoot(s); show<Lists>("copied root", copy);
}

static void testAllTypes() {
  capnp::MallocMessageBuilder m;
  auto r = m.initRoot<AllTypes>();
  show<AllTypes>("empty", m);
  P(r.getVoid()); P(r.hasText()); P(r.hasChild()); P(r.hasAny()); P(r.getText()); P(r.getData());
  r.setVoid(); r.setBool(true); r.setInt8(-1); r.setInt16(-2); r.setInt32(-3); r.setInt64(-4); r.setUInt8(1); r.setUInt16(2); r.setUInt32(3); r.setUInt64(4);
  r.setFloat32(0.1f); r.setFloat64(0.1); r.setText("h\xc3\xa9llo\n\"\x7f"); r.setData(kj::StringPtr("\x80\xff\n").asBytes()); r.setColor(Color::HEX_RGB);
  r.initImported().setKind(test::imported::Point::Kind::A); r.setImportedKind(test::imported::Point::Kind::B);
  auto t = r.getChild().initText(3); memcpy(t.begin(), "abc", 3);
  auto d = r.getChild().initData(2); d[1] = 5;
  capnp::MallocMessageBuilder other;
  other.setRoot(r.asReader());
  r.getChild().setChild(other.getRoot<AllTypes>().asReader());
  P(r.getBool()); P(r.getInt8()); P(r.getInt64()); P(r.getUInt64()); P(r.getFloat32()); P(r.getText()); P(r.getData()); P(r.getColor()); P(r.getImportedKind());
  P(r.hasAny()); P(r.asReader().getAny().isNull());
  show<AllTypes>("all", m);
  P(+RATIO); P(+PI); P(+NUM); P(+BIG); P(+LOWEST); P(YES); P(SHADE); P(+Outer::Inner::ANSWER);
}

static void testRecursive() {
  capnp::MallocMessageBuilder m;
  auto t = m.initRoot<Tree>();
  P(t.asReader().getLeft().getRight().getOwner().getMain().getValue().getN()); P(t.hasLeft());
  t.getLeft().getRight().getValue().setN(3); t.initChildren(2)[1].getValue().initForest().initTrees(1)[0].initOwner().setEnd();
  auto f = t.initOwner().initNext(); f.getMain().initLeft(); f.setEnd(); P(t.getOwner().which()); P(t.getOwner().getNext().isEnd());
  auto v = t.initValue(); P(v.hasForest());
  show<Tree>("tree", m);

  capnp::MallocMessageBuilder o;
  auto r = o.initRoot<Outer>();
  P(r.getMode()); r.setMode(Outer::Mode::FAST); r.initInner().setMode(Outer::Mode::SLOW); r.getInner().initUp().setMode(Outer::Mode::SLOW);
  Outer::Inner::Innermost::Builder most = r.initInnermost(); most.setRenamed(5); P(r.asReader().getInnermost().getRenamed());
  show<Outer>("outer", o);
}

static void testGenerics() {
  capnp::MallocMessageBuilder m;
  auto r = m.initRoot<Generics>();
  P(r.asReader().getMap().getEntries().size()); P(r.asReader().getMap().getCount()); P(r.asReader().getGiven().getEntries()[0].getValue());
  P(r.asReader().getGiven().getEntries()[0].getInfo().getNote()); P(r.asReader().getBoxes().size());
  auto entries = r.initMap().initEntries(2);
  entries[0].setKey("key"); entries[0].initValue().setInt8(3); entries[1].getInfo().setNote("note"); P(entries[0].hasKey()); P(entries[1].hasKey());
  entries[0].getInfo().initOwner().setCount(9); P(entries[0].getInfo().which()); P(entries[0].getInfo().getOwner().getCount());
  for (Map<capnp::Text, AllTypes>::Entry::Reader e : r.asReader().getMap().getEntries()) { P(e.getKey()); P(e.getValue().getInt8()); P(e.getInfo().isNote()); }
  auto lists = r.initLists().initEntries(1)[0]; lists.setKey(kj::StringPtr("k").asBytes()); lists.initValue(2).set(1, -5); P(lists.getValue());
  P(r.asReader().getLists().getEntries()[0].getValue());
  auto box = r.initBox(); box.initValue().setMode(Outer::Mode::SLOW); box.initSwapped().initEntries(1)[0].initValue().setMode(Outer::Mode::SLOW);
  box.initAgain().initValue(); P(box.which()); P(box.getAgain().isEmpty()); P(box.isAgain());
  P(box.which() == Box<Outer::Inner>::AGAIN);
  r.initEntry().setKey("a"); r.getEntry().setValue("b"); r.initBoxes(2)[1].setValue("boxed");
  auto nested = r.initNested().initEntries(1)[0].initValue().initEntries(2); P(nested[1].getValue().getColor()); nested[1].getValue().setColor(Color::RED);
  show<Generics>("generics", m);
}

template <typename F> void raises(const char *name, F f) {
  try { f(); printf("%s: no exception\n", name); } catch (const kj::Exception &) { printf("%s: kj::Exception\n", name); }
}

// All fields by reflection, including the defaults of unset pointers, which kj::str() skips
static void fields(capnp::DynamicStruct::Reader r) {
  auto schema = r.getSchema();
  printf("%s %016llx\n", schema.getProto().getDisplayName().cStr(), (unsigned long long)schema.getProto().getId());
  printf("%u fields, %u in the union\n", unsigned(schema.getFields().size()), unsigned(schema.getUnionFields().size()));
  for (auto f : schema.getFields()) {
    auto name = f.getProto().getName();
    printf("%u %s: discriminant %d", f.getIndex(), name.cStr(), f.getProto().getDiscriminantValue());
    try {
      auto v = r.get(name);
      printf(", type %d, %s, %s\n", int(v.getType()), r.has(f) ? "set" : "unset", kj::str(v).cStr());
    } catch (const kj::Exception &) { printf(" is not active\n"); }
  }
}

static void testDynamic() {
  capnp::MallocMessageBuilder m;
  fields(m.initRoot<Defaults>().asReader()); fields(m.initRoot<Generics>().asReader()); fields(m.initRoot<Lists>().asReader());
  fields(m.initRoot<Loop>().asReader());
  auto u = m.initRoot<Unions>();
  fields(u.asReader()); u.initInner(); fields(u.asReader()); fields(u.asReader().getInner()); fields(u.asReader().getNamed()); u.getNamed().initGroup(); fields(u.asReader().getNamed().getGroup());
  u.setB("x"); fields(u.asReader());

  auto r = m.initRoot<AllTypes>();
  r.setText("bad utf8 \xff\xc3(\xe2\x82 \x01\x1f\x7f\a\b\t\v\f\r'\\"); r.setColor(static_cast<Color>(9)); r.setImportedKind(static_cast<test::imported::Point::Kind>(65535));
  P(r.asReader()); r.setText(kj::StringPtr("nul\0inside", 10)); P(r.asReader());
  r.setInt8(-5); r.setUInt64(~0ull); r.setFloat64(1.5); r.setFloat32(300); r.setInt64(-(1ll << 62));
  capnp::DynamicStruct::Reader d = toDynamic(r.asReader());
  P(d.get("int8").as<int>()); P(d.get("int8").as<float>()); P(d.get("uInt64").as<uint64_t>()); P(d.get("uInt64").as<double>()); P(d.get("float32").as<int>());
  P(d.get("float32").as<float>()); P(d.get("float64").as<double>()); P(d.get("text").as<capnp::Text>()); P(d.get("text").as<capnp::Data>()); P(d.get("bool").as<bool>());
  P(d.get("color").as<capnp::DynamicEnum>().getRaw()); P(d.get("child").as<capnp::DynamicStruct>().get("int32").as<int32_t>()); P(d.has("child")); P(d.has("text"));
  raises("no such field", [&]() { d.get("nope"); });
  raises("negative to unsigned", [&]() { P(d.get("int8").as<unsigned>()); });
  raises("too large", [&]() { P(d.get("uInt64").as<int64_t>()); });
  raises("too small", [&]() { P(d.get("int64").as<int32_t>()); });
  raises("float too large", [&]() { P(d.get("float32").as<int8_t>()); });
  raises("text as struct", [&]() { d.get("text").as<capnp::DynamicStruct>(); });
  raises("int as text", [&]() { d.get("int8").as<capnp::Text>(); });
  raises("int as bool", [&]() { d.get("int8").as<bool>(); });

  // floats
  uint64_t bits = 1, hash = 0;
  for (int i = 0; i < 300000; i++) {
    bits ^= bits << 13; bits ^= bits >> 7; bits ^= bits << 17;
    uint64_t b = i % 4 == 0 ? bits >> (i % 60) : bits;  // small ones are denormal
    float f; double g;
    memcpy(&f, &b, 4); memcpy(&g, &b, 8);
    auto s = kj::str(f, ' ', g, ' ', float(int(bits % 100000)) / 1000, ' ', double(int(bits % 1000000)) / 100);
    for (char c : s) hash = hash * 31 + (unsigned char)c;
    if (i % 5000 == 0) printf("%s %llu\n", s.cStr(), (unsigned long long)hash);
  }
  P(1.0f); P(1e6f); P(1e7f); P(16777216.0f); P(1e21); P(123456789012345678.0); P(3.4028235e38f); P(1.17549435e-38f); P(5e-324); P(-0.0); P(0.1f); P(0.3); P(-1.0 / 0.0);
  P(kj::str(int8_t(-3), uint8_t(200), true, "x", 'c', -9223372036854775807ll - 1, ~0ull, kj::StringPtr("s"), kj::str("t")));
}

int main() {
  testAllTypes();
  testDefaults();
  testUnions();
  testUnionWrites();
  testConversions();
  testLists();
  testRecursive();
  testGenerics();
  testDynamic();
}
