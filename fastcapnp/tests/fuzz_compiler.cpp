// fuzz_compiler <seed> <count> <directory> <file>...: compiles damaged versions of the schemas, once all at once and once in random order, which
// must give the same nodes or errors. For use with sanitizers. <directory>/a and /b are for the damaged files, and have what the schemas import.
#include <unistd.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include "compiler.h"

using schema::Decl;
typedef std::vector<uint64_t> Words;

static std::mt19937 rng;

static std::string damage(std::string s) {
  static const char CHARS[] = "@$:;,.(){}[]\"\\`#-=0x9e!u \n\0\xff";
  static const char* const TOKENS[] = {" import \"", " embed \"other.capnp\"", "struct ", "union {", "group ", "using ", "const ", "enum ", "List(", "(((((((", "{", "}", "\"",
                                       "0x\"", "18446744073709551615", "-9223372036854775809", "1e999", "@65535", "@0!", " = ", "$", ":Text", ":AnyPointer", ".", "\xef\xbb\xbf"};
  for (int n = 1 + rng() % 3; n > 0 && !s.empty(); n--) {
    size_t a = rng() % s.size(), b = rng() % s.size(), len = rng() % 4 ? rng() % 12 : rng() % 400;
    switch (rng() % 8) {
      case 0: if (rng() % 4 == 0) s.resize(a); break;
      case 1: s.erase(a, len); break;
      case 2: s[a] = CHARS[rng() % (sizeof(CHARS) - 1)]; break;
      case 3: s[a] = rng(); break;
      case 4: s.insert(a, s.substr(b, len)); break;
      case 5: s.replace(a, len, s.substr(b, len)); break;
      case 6: s.insert(a, TOKENS[rng() % (sizeof(TOKENS) / sizeof(*TOKENS))]); break;
      case 7: for (std::string part = s.substr(b, len % 40); part.size() < 20000 && rng() % 8; ) part += part, s.insert(a, part); break;
    }
  }
  return s;
}

// Mostly still valid: replaces a number or a name by another one of the same schema
static std::string change(std::string s) {
  std::vector<std::pair<size_t, size_t>> words[2];
  for (size_t i = 0; i < s.size(); i++) {
    size_t start = i;
    if (s[i] == '#') i = std::min(s.find('\n', i), s.size());
    else if (s[i] == '"') i = std::min(s.find('"', i + 1), s.size());
    else {
      while (i < s.size() && isalnum((unsigned char)s[i])) i++;
      if (i > start && (isupper((unsigned char)s[start]) || (isdigit((unsigned char)s[start]) && start && s[start - 1] != '@')))
        words[!!isdigit((unsigned char)s[start])].push_back({start, i - start});
    }
  }
  auto& w = words[rng() % 2];
  if (w.empty()) return s;
  auto to = w[rng() % w.size()], from = w[rng() % w.size()];
  return s.replace(to.first, to.second, s.substr(from.first, from.second));
}

static std::string repeat(const std::string& s, int n) {
  std::string out;
  while (n-- > 0) out += s;
  return out;
}

// Deeply nested, or a long chain of things that need each other
static std::string deep() {
  int n = 1 << rng() % 18;
  int chained = std::min(n, 1000);  // every link is asked for the same error, so it takes quadratic time
  std::string head = "@0xabcdefabcdefabcd;\n", chain = head;
  switch (rng() % 9) {
    case 0: return head + repeat("struct A {", n) + repeat("}", n);
    case 1: return head + "struct A { a @0 :" + repeat("List(", n) + "Int8" + repeat(")", n) + "; }";
    case 2: return head + "struct A { a @0 :List(A) = " + repeat("[(a = ", n) + "[]" + repeat(")]", n) + "; }";
    case 3: return head + "struct A {" + repeat("g :group {", n) + "a @0 :Int8;" + repeat("}", n) + "}";
    case 4: return head + "const a :Int64 = " + repeat("-", n) + repeat("9", n) + ";";
    case 5: return head + "const a :Text = \"" + repeat("\\x4", n) + "\";";
    case 6: for (int i = 0; i < chained; i++) chain += "using A" + std::to_string(i) + " = A" + std::to_string(i + 1) + ";"; return chain;
    case 7: for (int i = 0; i < chained; i++) chain += "const c" + std::to_string(i) + " :Int8 = .c" + std::to_string(i + 1) + ";"; return chain;
    default: return head + "struct G(T) { a @0 :" + repeat("G(", n) + "T" + repeat(")", n) + "; b @1 :G(G(T)); }";
  }
}

static std::string schemaText(const std::vector<std::string>& originals) {
  std::string s = originals[rng() % originals.size()];
  switch (rng() % 16) {
    case 0: for (char& c : s) c = rng(); return s.substr(0, rng() % 300);
    case 1: return deep();
    case 2: case 3: case 4: case 5: case 6: case 7: for (int n = 1 + rng() % 3; n > 0; n--) s = change(s); return s;
    default: return damage(s);
  }
}

static std::string withoutDirectory(const std::string& error) { return error.substr(std::min(error.size(), error.find(".capnp:"))); }

static std::string wholeFile(const std::string& path, const std::vector<std::string>& imports, std::map<uint64_t, Words>* nodes) {
  try {
    for (Decl* d : schema::allNodes(schema::load(path, imports), true)) (*nodes)[schema::idOf(d)] = schema::node(d);
    return "";
  } catch (const schema::Error& e) {
    return withoutDirectory(e.what());
  }
}

static void sum(const Words& words) {
  static volatile uint64_t sink;
  for (uint64_t w : words) sink = sink + w;
}

static std::set<std::string> randomOrder(const std::string& path, const std::vector<std::string>& imports, std::map<uint64_t, Words>* nodes) {
  std::set<std::string> all;
  auto attempt = [&](auto f) {
    std::string errors[2];
    for (std::string& error : errors) {
      try { f(); } catch (const schema::Error& e) { error = withoutDirectory(e.what()); }
    }
    if (errors[0] != errors[1]) { std::cout << "first " << errors[0] << "\nthen " << errors[1] << "\n"; exit(1); }
    if (!errors[0].empty()) all.insert(errors[0]);
    return errors[0].empty();
  };
  std::vector<Decl*> todo;
  if (!attempt([&] { todo = {schema::load(path, imports)}; })) return all;
  while (!todo.empty()) {
    size_t i = rng() % todo.size();
    Decl* d = todo[i];
    todo[i] = todo.back();
    todo.pop_back();
    if (rng() % 2) attempt([&] { schema::layOut(d); });
    if (attempt([&] { schema::parse(d); })) for (Decl* c = d->first; c && d->isNode(); c = c->next) if (c->isNode()) todo.push_back(c);
    if (d->kind != schema::ENUM_ && attempt([&] { schema::layOut(d); })) {
      for (Decl* f = d->fields; f; f = f->nextField) {
        if (f->kind != schema::FIELD) todo.push_back(f);
        else if (rng() % 2) attempt([&] {
          uint8_t kind = schema::typeOf(f)->kind;
          if (!f->value) return;
          if (schema::lgSize(kind) == -2) sum(schema::pointerValue(f));
          else schema::scalarValue(f);
        });
      }
    }
    attempt([&] { (*nodes)[schema::idOf(d)] = schema::node(d); });
  }
  return all;
}

int main(int argc, char** argv) {
  if (argc < 5) return 2;
  rng.seed(atoi(argv[1]));
  const std::string dir = argv[3];
  std::vector<std::string> originals;
  for (int i = 4; i < argc; i++) {
    std::stringstream in;
    in << std::ifstream(argv[i]).rdbuf();
    originals.push_back(in.str());
  }
  int accepted = 0, late = 0, count = atoi(argv[2]);
  // two files that can import each other
  const std::string names[2] = {std::to_string(getpid()) + ".capnp", std::to_string(getpid()) + "_2.capnp"}, dirs[2] = {dir + "/a/", dir + "/b/"};
  for (int i = 0; i < count; i++) {
    std::string texts[2];
    for (int k = 0; k < 2; k++) {
      texts[k] = i || k ? schemaText(originals) : originals[0];
      if (i && rng() % 2) texts[k] += "\nusing Cycle = import \"" + names[rng() % 2] + "\"; struct CycleUser { a @0 :Cycle.CycleUser; b @1 :List(CycleUser); }";
    }
    std::map<uint64_t, Words> nodes[2];
    for (const std::string& d : dirs) for (int k = 0; k < 2; k++) {
      std::ofstream(d + names[k]) << texts[k] << "\n#" << i;
      std::filesystem::last_write_time(d + names[k], std::filesystem::file_time_type(std::chrono::seconds(i)));  // tells it from the last one
    }
    auto start = std::chrono::steady_clock::now();
    std::string error = wholeFile(dirs[0] + names[0], {dirs[0]}, &nodes[0]);
    std::set<std::string> errors = randomOrder(dirs[1] + names[0], {dirs[1]}, &nodes[1]);
    bool same = !error.empty() || errors.empty();
    if (error.empty()) for (auto& [id, words] : nodes[1]) same &= nodes[0][id] == words;
    if (!same) return std::cout << dirs[0] << names[0] << " differs in random order: " << (errors.empty() ? "nodes" : *errors.begin()) << "\n", 1;
    if (std::chrono::steady_clock::now() - start > std::chrono::seconds(20)) return std::cout << dirs[0] << names[0] << ": too slow\n", 1;
    accepted += error.empty();
    late += !error.empty() && !errors.count(error);
  }
  for (const std::string& d : dirs) for (const std::string& name : names) unlink((d + name).c_str());
  std::cout << accepted << " of " << count << " accepted, " << late << " errors found only by checking everything\n";
}
