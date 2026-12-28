// Object lifetimes, meant for ASAN: a reader whose constructor threw is destroyed again, as SubMaster does with the memory it reuses.
// Builders that are destroyed or created after the thread's cached buffer is gone: thread_local and static variables at exit.
#include <capnp/lite.h>
#include <cstdio>
#include <new>
#include <thread>

using capnp::MessageBuilder;

static MessageBuilder *global;

struct AtExit {
  ~AtExit() {
    { MessageBuilder a(100), b(5000); }
    delete global;
    { MessageBuilder c; }
    puts("exit ok");
  }
} at_exit;

struct ThreadLocal {
  MessageBuilder *m = nullptr;
  ~ThreadLocal() { delete m; MessageBuilder another; }
};
thread_local ThreadLocal local;

static void rejectedMessage() {
  static uint64_t good[4] = {uint64_t(1) << 32, 0, 0}, truncated[2] = {uint64_t(1) << 32 | 2, 0};  // three segments, the data is missing
  alignas(capnp::FlatArrayMessageReader) unsigned char memory[sizeof(capnp::FlatArrayMessageReader)];
  auto reader = reinterpret_cast<capnp::FlatArrayMessageReader *>(memory);
  auto words = [](uint64_t *p, size_t n) { return kj::arrayPtr(reinterpret_cast<const capnp::word *>(p), n); };
  new (memory) capnp::FlatArrayMessageReader(words(good, 2));
  for (int i = 0; i < 3; i++) {
    reader->~FlatArrayMessageReader();
    bool threw = false;
    try { new (memory) capnp::FlatArrayMessageReader(words(truncated, 2)); } catch (const kj::Exception &) { threw = true; }
    if (!threw) puts("truncated message was accepted");
  }
  reader->~FlatArrayMessageReader();
  puts("rejected message ok");
}

int main() {
  rejectedMessage();
  global = new MessageBuilder;
  { MessageBuilder a; }
  std::thread([] {
    local.m = new MessageBuilder;
    { MessageBuilder a; }
  }).join();
}
