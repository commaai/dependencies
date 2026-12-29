// Generic structs inside others, and with fields of structs that come later
#include <cstdio>

#include <capnp/message.h>
#include <capnp/serialize.h>
#include "generic.capnp.h"

int main() {
  capnp::MallocMessageBuilder message;
  auto outer = message.initRoot<Outer>();
  auto box = outer.initBox();
  box.setValue("value");
  box.initAfter().setNumber(1);
  box.initList(2)[1].setNumber(2);
  box.initGroup().setValue("group");
  auto top = box.getAfter().initTop();
  top.initAfter().setNumber(3);
  top.setValue("top");
  top.initInner().setValue("inner");
  top.initInners(1)[0].setValue("inners");
  top.initLast().initGroup().initLast().initInner().setValue("last");
  top.initLasts(1)[0].setValue("lasts");
  top.setColor(Outer::Box<capnp::Text>::Color::GREEN);
  top.setColors({LastBox<capnp::Text>::Color::GREEN});
  outer.initInner().initValue().initBox().setAfter(box.getAfter().asReader());

  auto words = capnp::messageToFlatArray(message);
  capnp::FlatArrayMessageReader reader(words);
  auto b = reader.getRoot<Outer>().getBox();
  auto t = reader.getRoot<Outer>().getInner().getValue().getBox().getAfter().getTop();
  printf("%s %d %d %d %s %d %s\n", b.getValue().cStr(), b.getAfter().getNumber(), b.getList()[1].getNumber(), b.isGroup(), b.getGroup().getValue().cStr(),
         t.getAfter().getNumber(), t.getValue().cStr());
  printf("%s %s %s %s %d %d\n", t.getInner().getValue().cStr(), t.getInners()[0].getValue().cStr(), t.getLast().getGroup().getLast().getInner().getValue().cStr(),
         t.getLasts()[0].getValue().cStr(), int(t.getColor()), int(t.getColors()[0]));
}
