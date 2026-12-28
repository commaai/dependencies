// Reads, copies and prints damaged messages. Any outcome but a kj::Exception or a valid read is a bug, which ASAN and UBSAN make visible.
// usage: test_malformed [number of messages] [seed]
#include "test.capnp.h"

#include <capnp/dynamic.h>
#include <capnp/serialize.h>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace test::ns;
using Words = std::vector<uint64_t>;

static Words serialize(capnp::MallocMessageBuilder &m) {
  Words out(capnp::computeSerializedSizeInWords(m));
  kj::ArrayOutputStream stream(kj::arrayPtr(reinterpret_cast<capnp::byte *>(out.data()), out.size() * 8));
  capnp::writeMessage(stream, m);
  return out;
}

// firstSegment = 1 puts every object into a segment of its own, behind far pointers
static Words lists(unsigned firstSegment) {
  capnp::MallocMessageBuilder m(firstSegment);
  auto r = m.initRoot<Lists>();
  r.initVoids(5); r.initBools(11).set(8, true); r.setInt16s({-1, 2, 3}); r.setDoubles({1e300, 2}); r.setTexts({"one", "", "three"});
  r.initDatas(2).init(1, 30)[2] = 9;
  auto structs = r.initStructs(3);
  structs[1].setText("t"); structs[2].initChild().initChild().setData(kj::StringPtr("data").asBytes());
  r.initTextLists(2).init(1, 2).set(0, "nested");
  r.initStructLists(2).init(0, 2)[1].setInt64(-9);
  r.initDeep(2).init(0, 2).init(1, 3).set(2, 42);
  auto groups = r.initGroups(3);
  groups[0].initInner().setC({1, 2, 3}); groups[1].getNamed().initGroup().setX(1); groups[2].initList(2)[1].setB("x");
  return serialize(m);
}

static Words tree() {
  capnp::MallocMessageBuilder m;
  auto t = m.initRoot<Tree>();
  t.getLeft().getRight().getValue().setN(3);
  t.initChildren(2)[1].getValue().initForest().initTrees(1)[0].initOwner().setEnd();
  return serialize(m);
}

template <typename T> static void use(const Words &message) {
  // allocated exactly, for ASAN
  auto exact = std::make_unique<uint64_t[]>(message.size());
  std::copy(message.begin(), message.end(), exact.get());
  capnp::ReaderOptions options;
  options.traversalLimitInWords = 4096;
  capnp::FlatArrayMessageReader r(kj::arrayPtr(reinterpret_cast<capnp::word *>(exact.get()), message.size()), options);
  auto root = r.getRoot<T>();
  try { kj::str(capnp::toDynamic(root)); } catch (const kj::Exception &) {}
  capnp::MallocMessageBuilder copy;
  copy.setRoot(root);
  copy.getRoot<T>();
  capnp::messageToFlatArray(copy);
}

// An object that is over the limit doesn't use it up: smaller ones can still be read
static bool limitIsPerObject() {
  capnp::MallocMessageBuilder m;
  auto lists = m.initRoot<Lists>();
  lists.initDoubles(1000); lists.setInt16s({1, 2, 3});
  Words message = serialize(m);
  capnp::ReaderOptions options;
  options.traversalLimitInWords = 100;
  capnp::FlatArrayMessageReader r(kj::arrayPtr(reinterpret_cast<capnp::word *>(message.data()), message.size()), options);
  auto root = r.getRoot<Lists>();
  try { root.getDoubles(); return false; } catch (const kj::Exception &) {}
  return root.getInt16s()[2] == 3;
}

// Setters copy all of a list whose elements have more fields than this version of the schema knows
static bool upgradedListsKeepFields() {
  capnp::MallocMessageBuilder a, b, c;
  auto n = a.initRoot<NewLists>();
  auto pair = n.initInts(2)[1];
  pair.setA(1); pair.setB(2); pair.setC("c");
  auto note = n.initTexts(2)[1];
  note.setText("t"); note.setN(3);
  auto from = a.getRoot<OldLists>().asReader();
  auto to = b.initRoot<OldLists>();
  to.setInts(from.getInts()); to.setTexts(from.getTexts());
  auto again = c.initRoot<OldLists>();  // from a builder's lists
  again.setInts(to.getInts()); again.setTexts(to.getTexts());
  auto text = [](auto r) { return std::string(kj::str(capnp::toDynamic(r)).cStr()); };
  if (again.asReader().getInts()[1] != 1 || again.asReader().getTexts()[1] != "t" || text(from) != text(again.asReader())) return false;
  return text(n.asReader()) == text(c.getRoot<NewLists>().asReader());
}

static bool externalDataIsReadOnly() {
  static const uint64_t data[] = {0x61};  // "a"
  capnp::MallocMessageBuilder m;
  auto r = m.initRoot<OnePointer>();
  r.adoptData(m.getOrphanage().referenceExternalData(capnp::Data::Reader(reinterpret_cast<const capnp::byte *>(data), 8)));
  int threw = 0;
  try { r.getData(); } catch (const kj::Exception &) { threw++; }
  try { r.getText(); } catch (const kj::Exception &) { threw++; }
  try { r.getBytes(); } catch (const kj::Exception &) { threw++; }
  return threw == 3 && r.asReader().getData().size() == 8;
}

static bool anyPointerDefault() {
  capnp::MallocMessageBuilder m;
  return m.initRoot<AnyDefault>().asReader().getAny().getAs<Loop>().getNum() == 8;
}

int main(int argc, char **argv) {
  int count = argc > 1 ? atoi(argv[1]) : 20000, rejected = 0;
  std::mt19937_64 rng(argc > 2 ? atoi(argv[2]) : 0);
  const Words valid[] = {lists(1024), lists(1), lists(20), tree()};
  for (int i = 0; i < count; i++) {
    int which = rng() % 4;
    Words m = valid[which];
    for (int n = i < 4 ? 0 : 1 + rng() % 3; n > 0; n--) {
      uint64_t &w = m[rng() % m.size()], bits = rng();
      switch (rng() % 6) {
        case 0: w ^= 1ull << (bits % 64); break;
        case 1: w = m[bits % m.size()]; break;
        case 2: w += int64_t(bits % 33 - 16) * 4; break;                           // pointer offset
        case 3: w = (w & 0xffffffff) | bits << 32; break;                          // size
        case 4: w = (bits % 4) | (bits >> 8 & 0x3f) << 3 | (bits >> 40 & 3) << 32; break;  // some pointer
        case 5: m.resize(1 + bits % m.size()); break;
      }
    }
    try {
      which == 3 ? use<Tree>(m) : use<Lists>(m);
    } catch (const kj::Exception &) { rejected++; }
  }
  if (!limitIsPerObject()) return 2;
  if (!upgradedListsKeepFields()) return 3;
  if (!externalDataIsReadOnly()) return 4;
  if (!anyPointerDefault()) return 5;
  // some of both, or this tests nothing
  printf("%d messages, %d rejected\n", count, rejected);
  return !(rejected > count / 10 && rejected < count * 9 / 10);
}
