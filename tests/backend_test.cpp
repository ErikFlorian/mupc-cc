// Tests of the layout and emission stage (backend.cpp) on hand-written and
// random IR. Random modules run twice, once emitted by the backend and once
// through a naive lowering that shortens and shares nothing, and must behave
// the same under both carry conventions of docs/architecture.md.
//
// Usage: backend_test [random modules] [first seed]
#include "mupc/ir.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

using namespace mupc;
using namespace mupc::ir;

namespace {

void check(bool ok, const std::string &what) {
  if (!ok)
    throw std::runtime_error(what);
}

// ---------------------------------------------------------------------------
// Simulator

struct Machine {
  std::vector<std::uint8_t> mem = std::vector<std::uint8_t>(65536);
  std::vector<std::uint8_t> stack = std::vector<std::uint8_t>(65536);
  std::array<std::uint8_t, 4> r{};
  std::uint16_t pc = 0, sp = 0;
  bool carry = false;
  bool emulatorCarry; // the formulas of the reference emulator
  std::string output;
  long steps = 0;

  // Nothing may depend on what registers, stack or unused RAM hold at reset.
  Machine(bool emulator, unsigned seed) : emulatorCarry(emulator) {
    auto random = [&] {
      seed = seed * 1664525u + 1013904223u;
      return static_cast<std::uint8_t>(seed >> 16);
    };
    std::generate(mem.begin(), mem.end(), random);
    std::generate(stack.begin(), stack.end(), random);
    std::generate(r.begin(), r.end(), random);
    sp = static_cast<std::uint16_t>(random() * 257);
    carry = random() & 1;
  }

  static int sign(std::uint8_t x) { return static_cast<std::int8_t>(x); }
  std::uint16_t address() const {
    return static_cast<std::uint16_t>(r[2] << 8 | r[3]);
  }

  void run(const Image &image, long limit = 400000) {
    std::copy(image.bytes.begin(), image.bytes.end(),
              mem.begin() + image.loadAddress);
    pc = static_cast<std::uint16_t>(image.loadAddress);
    const std::uint16_t initialStack = sp;
    while (step())
      check(++steps < limit, "program does not halt");
    check(sp == initialStack, "hardware stack is not balanced");
  }

  bool step() {
    const std::uint8_t ins = mem[pc++];
    const int op = ins >> 4, x = ins >> 2 & 3, y = ins & 3;
    std::uint8_t &p = r[x], &q = r[y];
    bool jump = false;
    switch (op) {
    case 0: p = q; break;
    case 1: {
      const int sum = p + q;
      const auto operand = q;
      p = static_cast<std::uint8_t>(sum);
      carry = emulatorCarry ? sign(p) < sign(x == y ? p : operand) : sum > 255;
      break;
    }
    case 2: {
      const auto before = p, operand = q;
      p = static_cast<std::uint8_t>(p - q);
      carry = emulatorCarry ? sign(p) > sign(x == y ? p : operand)
                            : before < operand;
      break;
    }
    case 3: p &= q; carry = false; break;
    case 4: p |= q; carry = false; break;
    case 5: p ^= q; carry = false; break;
    case 6:
      p = static_cast<std::uint8_t>(sign(p) >> std::min<int>(q, 7));
      carry = false;
      break;
    case 7: {
      const int old = carry;
      const auto before = q;
      switch (x) {
      case 0: carry = ++q == 0; break;
      case 1:
        --q;
        carry = emulatorCarry ? sign(q) < 0 : before == 0;
        break;
      case 2:
        q = static_cast<std::uint8_t>(q + old);
        carry = emulatorCarry ? sign(q) < sign(mem[pc - 1])
                              : before + old > 255;
        break;
      default:
        q = static_cast<std::uint8_t>(q - old);
        carry = emulatorCarry ? sign(q) < 1 : before < old;
        break;
      }
      break;
    }
    case 8:
      jump = x == 0 || (x == 1 && q == 0) || (x == 2 && q != 0) ||
             (x == 3 && carry);
      break;
    case 9: jump = p == q; break;
    case 10: jump = sign(p) > sign(q); break;
    case 11: jump = sign(p) < sign(q); break;
    case 12:
      switch (x) {
      case 0: q = mem[address()]; break;
      case 1: mem[address()] = q; break;
      case 2: q = stack[--sp]; break;
      default: stack[sp++] = q; break;
      }
      break;
    case 13:
      check(mem[pc++] == 0, "wrong channel byte");
      check(x == 1, "unexpected input instruction");
      output += static_cast<char>(q);
      break;
    case 14:
      check(x == 0 || x == 2, "unexpected instruction");
      if (x == 2)
        return false;
      q = 1;
      break;
    default:
      check(x < 2, "unexpected instruction");
      q = static_cast<std::uint8_t>((x ? q : 0) + mem[pc++]);
      break;
    }
    if (jump)
      pc = address();
    return true;
  }
};

// ---------------------------------------------------------------------------
// Reference lowering: every instruction in its full form, one after the other

std::string naiveAssembly(const Module &m) {
  std::string out;
  int labels = 0;
  auto line = [&](const std::string &text) { out += text + '\n'; };
  auto reg = [](int r) { return std::string(1, "abcd"[r]); };
  auto byteOf = [](const Imm &imm) {
    if (imm.kind == Imm::Const)
      return std::to_string(imm.value);
    return (imm.kind == Imm::Lo ? "<" : ">") + imm.sym + '+' +
           std::to_string(imm.value);
  };
  auto load = [&](const std::string &target) {
    line("ldi c db >" + target + " ldi d db <" + target);
  };
  bool rawOrigin = false;
  for (const auto &f : m.functions)
    for (const auto &i : f.code)
      rawOrigin = rawOrigin || (i.op == Op::Raw && inspect(i.text).origin >= 0);
  if (!rawOrigin)
    line("org " + std::to_string(m.origin));
  for (std::size_t f = 0; f < m.functions.size(); ++f) {
    line(f ? ".__fn_" + m.functions[f].name : ".__entry");
    for (const auto &i : m.functions[f].code) {
      std::string name = dump(i); // "    mnemonic operands", or ".label"
      name.erase(0, name.find_first_not_of(' '));
      name = name.substr(0, name.find(' '));
      const auto place = i.sym + '+' + std::to_string(i.off);
      const auto next = i.sym + '+' + std::to_string(i.off + 1);
      switch (i.op) {
      case Op::Label: line('.' + i.sym); break;
      case Op::Ldi: case Op::Adi:
        line(name + ' ' + reg(i.r1) + " db " + byteOf(i.imm));
        break;
      case Op::Ld: load(place); line("rdm " + reg(i.r1)); break;
      case Op::St: load(place); line("wrm " + reg(i.r1)); break;
      case Op::LdPtr:
        load(place);
        line("rdm c push c");
        load(next);
        line("rdm c pop d");
        break;
      case Op::LdInd: line("rdm " + reg(i.r1)); break;
      case Op::StInd: line("wrm " + reg(i.r1)); break;
      case Op::Out: line("out " + reg(i.r1) + " db 0"); break;
      case Op::Halt: line("sdw"); break;
      case Op::Ret: line("pop d pop c jmp"); break;
      case Op::Call: {
        const auto back = "naive_ret" + std::to_string(++labels);
        load(back);
        line("push c push d");
        load("__fn_" + i.sym);
        line("jmp");
        line('.' + back);
        break;
      }
      case Op::Raw: line(i.text); break;
      default:
        if (isBranch(i.op))
          load(i.sym);
        if (i.r1 != NoReg)
          name += ' ' + reg(i.r1);
        if (i.r2 != NoReg)
          name += ", " + reg(i.r2);
        line(name);
        break;
      }
    }
  }
  for (const auto &x : m.objects) {
    if (x.pageLocal) { // pad to the next page if necessary
      const int at = (inspect(out).origin + assembledSize(out)) & 255;
      for (int i = at; at + x.size > 255 && i < 256; ++i)
        line("db 0");
    }
    line('.' + x.name);
    for (int i = 0; i < x.size; ++i) {
      std::string value =
          i < static_cast<int>(x.init.size()) ? std::to_string(x.init[i]) : "0";
      for (const auto &[at, imm] : x.addressInit)
        if (at == i)
          value = byteOf(imm);
      line("db " + value);
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// Building IR by hand

Ins ins(Op op, int r1 = NoReg, int r2 = NoReg) {
  Ins i{};
  i.op = op;
  i.r1 = r1;
  i.r2 = r2;
  return i;
}
Ins constant(Op op, int r, int value) {
  Ins i = ins(op, r);
  i.imm.value = value;
  return i;
}
Ins addressByte(Op op, int r, Imm::Kind kind, const std::string &sym,
                int off = 0) {
  Ins i = ins(op, r);
  i.imm.kind = kind;
  i.imm.sym = sym;
  i.imm.value = off;
  return i;
}
Ins memory(Op op, int r, const std::string &sym, int off = 0) {
  Ins i = ins(op, r);
  i.sym = sym;
  i.off = off;
  return i;
}
Ins control(Op op, const std::string &sym, int r1 = NoReg, int r2 = NoReg) {
  Ins i = ins(op, r1, r2);
  i.sym = sym;
  return i;
}
Ins raw(const std::string &text, unsigned uses, unsigned defs) {
  Ins i = ins(Op::Raw);
  i.text = text;
  i.uses = uses;
  i.defs = defs;
  return i;
}
Object object(const std::string &name, int size,
              std::vector<std::uint8_t> init = {}) {
  Object x;
  x.name = name;
  x.size = size;
  x.init = std::move(init);
  x.global = true;
  return x;
}
Function function(const std::string &name, std::vector<Ins> code) {
  Function f;
  f.name = name;
  f.code = std::move(code);
  return f;
}

// Runs a module both ways and compares output and the named objects.
void compare(const Module &m, const std::vector<std::string> &observed) {
  const auto emitted = emit(m);
  const auto naive = assemble(naiveAssembly(m));
  // Page-local objects may leave holes, more or less of them by luck.
  if (std::none_of(m.objects.begin(), m.objects.end(),
                   [](const Object &x) { return x.pageLocal; }))
    check(emitted.image.bytes.size() <= naive.bytes.size(),
          "backend output is larger than the naive one");
  for (bool emulator : {false, true}) {
    Machine expected(emulator, 1), actual(emulator, 2);
    expected.run(naive);
    actual.run(emitted.image);
    check(actual.output == expected.output, "output differs");
    for (const auto &x : m.objects) {
      if (std::find(observed.begin(), observed.end(), x.name) ==
          observed.end())
        continue;
      for (int i = 0; i < x.size; ++i)
        check(actual.mem[emitted.image.symbols.at(x.name) + i] ==
                  expected.mem[naive.symbols.at(x.name) + i],
              "contents of " + x.name + " differ at " + std::to_string(i));
    }
  }
}

// ---------------------------------------------------------------------------
// Random modules

// Generates structured code that never lets an address reach the observable
// state. Registers a and b hold data; c and d are only used inside one
// statement, as the code generator does it.
class Generator {
public:
  Module module;
  std::vector<std::string> observed;

  explicit Generator(unsigned seed) : random(seed) {
    static const int origins[] = {0, 0, 0, 1, 0x80f0, 0x1234, 0xf3, 0x7ff0};
    module.origin = origins[pick(8)];
    withRaw = pick(4) == 0;
    recursive = pick(3) == 0;
    makeObjects();
    const int count = 1 + pick(6);
    for (int f = 0; f < count; ++f)
      module.functions.push_back(
          function(f ? "f" + std::to_string(f) : "<entry>", {}));
    for (int f = 0; f < count; ++f) {
      current = f;
      if (f == 0 && withRaw && module.origin == 0 && pick(3) == 0)
        add(raw("org " + std::to_string(pick(3000)), 0, 0));
      emitBody(f ? 1 + pick(8) : 3 + pick(20), 0);
      finish();
    }
    makeConflicts();
  }

private:
  std::mt19937 random;
  int current = 0, names = 0;
  bool withRaw = false;
  bool recursive = false; // calls form cycles, limited by the object "fuel"
  bool valid[2] = {false, false}; // a and b hold data (not addresses)
  // Temporaries live inside one statement, so those of different statements
  // may share RAM. Pairs of the same statement may not.
  std::set<std::string> temporaries;
  std::vector<std::pair<std::string, std::string>> simultaneous;

  int pick(int bound) { return static_cast<int>(random() % unsigned(bound)); }
  bool chance(int percent) { return pick(100) < percent; }
  std::string fresh(const std::string &prefix) {
    return prefix + std::to_string(++names);
  }
  void add(const Ins &i) {
    auto copy = i;
    copy.line = 1 + static_cast<int>(module.functions[current].code.size()) / 4;
    module.functions[current].code.push_back(copy);
  }

  std::vector<std::string> scalars, arrays, pointers;
  std::vector<int> arraySizes; // usable prefix, a power of two
  std::vector<char> arrayPageLocal;

  void makeObjects() {
    std::vector<std::uint8_t> init;
    const int scalarCount = 2 + pick(10);
    for (int i = 0; i < scalarCount; ++i) {
      init.clear();
      const int size = 1 + pick(3);
      for (int k = 0; chance(50) && k < size; ++k)
        init.push_back(static_cast<std::uint8_t>(pick(256)));
      scalars.push_back("s" + std::to_string(i));
      module.objects.push_back(object(scalars.back(), size, init));
      observed.push_back(scalars.back());
    }
    const int arrayCount = 1 + pick(6);
    for (int i = 0; i < arrayCount; ++i) {
      const int usable = 1 << pick(8);
      const bool local = chance(60);
      const int size =
          std::min(usable + pick(140), local ? 255 : 1 + usable + pick(600));
      init.clear();
      for (int k = 0; chance(80) && k < std::min(size, 40); ++k)
        init.push_back(static_cast<std::uint8_t>(
            chance(70) ? " ;\"\\'<ab"[pick(8)] : pick(256)));
      arrays.push_back("arr" + std::to_string(i));
      arraySizes.push_back(usable);
      arrayPageLocal.push_back(local);
      auto x = object(arrays.back(), std::max(size, usable), init);
      x.pageLocal = local;
      x.escaped = true;
      module.objects.push_back(x);
      observed.push_back(arrays.back());
    }
    for (int i = 0; i < 2; ++i) {
      const int target = pick(arrayCount);
      auto x = object("p" + std::to_string(i), 2);
      const int off = pick(arraySizes[target]);
      x.addressInit = {{0, {Imm::Lo, off, arrays[target]}},
                       {1, {Imm::Hi, off, arrays[target]}}};
      pointers.push_back(x.name);
      module.objects.push_back(x);
    }
    module.objects.push_back(
        object("fuel", 1, {static_cast<std::uint8_t>(1 + pick(6))}));
  }

  std::string temporary() {
    auto x = object(fresh("t"), 1);
    x.global = false;
    module.objects.push_back(x);
    temporaries.insert(x.name);
    return x.name;
  }

  void makeConflicts() {
    if (chance(20))
      return; // nothing shares
    const auto &objects = module.objects;
    module.conflicts.assign(objects.size(), {});
    auto conflict = [&](std::size_t i, std::size_t j) {
      module.conflicts[i].insert(static_cast<int>(j));
      module.conflicts[j].insert(static_cast<int>(i));
    };
    std::map<std::string, std::size_t> index;
    for (std::size_t i = 0; i < objects.size(); ++i) {
      index[objects[i].name] = i;
      for (std::size_t j = 0; j < i; ++j)
        if (!temporaries.count(objects[i].name) ||
            !temporaries.count(objects[j].name))
          conflict(i, j);
    }
    for (const auto &[x, y] : simultaneous)
      conflict(index.at(x), index.at(y));
  }

  const std::string &scalar(int &off) {
    const int i = pick(static_cast<int>(scalars.size()));
    off = pick(module.objects[i].size);
    return scalars[i];
  }

  void need(int r) {
    if (valid[r])
      return;
    loadData(r);
  }
  void loadData(int r) {
    int off = 0;
    if (chance(40)) {
      static const int interesting[] = {0, 1, 2, 3, 127, 128, 254, 255};
      add(constant(Op::Ldi, r, chance(60) ? interesting[pick(8)] : pick(256)));
    } else {
      const auto &sym = scalar(off);
      add(memory(Op::Ld, r, sym, off));
    }
    valid[r] = true;
  }

  void simple() {
    int off = 0;
    const int r = pick(2);
    switch (pick(13)) {
    case 0: case 1:
      loadData(r);
      break;
    case 2: case 3: case 4: {
      need(r);
      const auto &sym = scalar(off);
      add(memory(Op::St, r, sym, off));
      break;
    }
    case 5: {
      static const Op ops[] = {Op::Add, Op::Sub, Op::And, Op::Or, Op::Xor};
      need(0);
      need(1);
      add(ins(ops[pick(5)], r, pick(2)));
      break;
    }
    case 6:
      need(r);
      add(chance(50) ? ins(chance(50) ? Op::Inc : Op::Dec, r)
                     : constant(Op::Adi, r, chance(50) ? pick(4) : pick(256)));
      break;
    case 7:
      need(1);
      need(0);
      add(constant(Op::Ldi, 1, pick(8)));
      add(ins(Op::Shr, 0, 1));
      break;
    case 8:
      need(r);
      add(ins(Op::Out, r));
      break;
    case 9:
      need(r);
      add(ins(Op::Mov, 1 - r, r));
      valid[1 - r] = true;
      break;
    case 10:
      increment();
      break;
    case 11:
      need(r);
      add(ins(Op::Push, r));
      loadData(chance(50) ? r : 1 - r);
      need(r);
      add(ins(Op::Out, r));
      add(ins(Op::Pop, r));
      break;
    default: {
      // Write before read makes a temporary independent of its RAM's past.
      const auto x = temporary(), y = temporary();
      need(r);
      add(memory(Op::St, r, x));
      loadData(r);
      add(memory(Op::St, r, y));
      add(memory(Op::Ld, 1 - r, x));
      add(memory(Op::Ld, r, y));
      valid[1 - r] = true;
      simultaneous.push_back({x, y});
      break;
    }
    }
  }

  // A 16-bit increment: the carry must survive the address loads in between.
  void increment() {
    std::vector<std::string> words;
    for (std::size_t i = 0; i < scalars.size(); ++i)
      if (module.objects[i].size >= 2)
        words.push_back(scalars[i]);
    if (words.empty())
      return;
    const auto &word = words[pick(static_cast<int>(words.size()))];
    const int r = pick(2);
    add(memory(Op::Ld, r, word, 0));
    add(ins(Op::Inc, r));
    add(memory(Op::St, r, word, 0));
    if (chance(30)) {
      int off = 0;
      const auto &other = scalar(off);
      add(memory(Op::Ld, 1 - r, other, off));
      valid[1 - r] = true;
    }
    if (chance(20))
      add(constant(Op::Ldi, 1 - r, pick(3))), valid[1 - r] = true;
    add(memory(Op::Ld, r, word, 1));
    add(ins(Op::Adc, r));
    add(memory(Op::St, r, word, 1));
    valid[r] = true;
  }

  void indexed() {
    const int i = pick(static_cast<int>(arrays.size()));
    const auto &array = arrays[i];
    const int r = pick(2);
    if (!arrayPageLocal[i] || chance(20)) {
      const int off = pick(module.objects[scalars.size() + i].size);
      if (chance(50)) {
        need(r);
        add(memory(Op::St, r, array, off));
      } else {
        add(memory(Op::Ld, r, array, off));
        valid[r] = true;
      }
      return;
    }
    // d = index & mask, then c:d = array + d without a carry.
    need(0);
    add(constant(Op::Ldi, 1, arraySizes[i] - 1));
    add(ins(Op::And, 0, 1));
    valid[1] = true;
    const int extra = pick(module.objects[scalars.size() + i].size -
                           arraySizes[i] + 1);
    const bool lateHigh = chance(50), viaMemory = chance(30);
    if (viaMemory) { // the load of d leaves the page of the index in c
      const auto index = temporary();
      add(memory(Op::St, 0, index));
      add(memory(Op::Ld, D, index));
    }
    if (!lateHigh)
      add(addressByte(Op::Ldi, C, Imm::Hi, array));
    if (!viaMemory)
      add(ins(Op::Mov, D, 0));
    add(addressByte(Op::Adi, D, Imm::Lo, array, extra));
    if (lateHigh)
      add(addressByte(Op::Ldi, C, Imm::Hi, array));
    if (chance(50)) {
      add(ins(Op::StInd, r));
    } else if (chance(50)) {
      add(ins(Op::LdInd, r));
    } else {
      add(ins(Op::LdInd, D));
      add(ins(Op::Mov, r, D));
    }
  }

  void pointer() {
    const auto &p = pointers[pick(2)];
    const int r = pick(2);
    if (chance(40)) {
      const int target = pick(static_cast<int>(arrays.size()));
      const int size = module.objects[scalars.size() + target].size;
      // &array[off], also spelled with an offset that wraps around.
      const int off = pick(size);
      add(addressByte(Op::Ldi, r, Imm::Lo, arrays[target], off));
      add(memory(Op::St, r, p, 0));
      add(addressByte(Op::Ldi, r, Imm::Hi, arrays[target], off));
      add(memory(Op::St, r, p, 1));
      valid[r] = false;
    }
    const int scratch = pick(3) - 1;
    need(r);
    if (scratch == r || chance(50)) {
      add(memory(Op::LdPtr, scratch, p));
      if (scratch >= 0)
        valid[scratch] = false;
      add(ins(Op::LdInd, r));
      valid[r] = true;
    } else {
      add(memory(Op::LdPtr, scratch, p));
      if (scratch >= 0)
        valid[scratch] = false;
      add(ins(Op::StInd, r));
    }
  }

  void rawCode() {
    const unsigned both = MaskA | MaskB;
    need(0);
    need(1);
    const auto name = fresh("raw");
    switch (pick(6)) {
    case 0:
      add(raw("inc a ; user code", MaskA, MaskA | MaskCarry));
      break;
    case 5:
      // Leaves the function behind the back of the backend.
      if (current > 0)
        add(raw(":" + name + " jz b pop d pop c jmp ." + name, MaskB, MaskCD));
      break;
    case 1: {
      // A carry handed from one Raw to the next past other instructions.
      int off = 0;
      add(raw("inc b", MaskB, MaskB | MaskCarry));
      const auto &sym = scalar(off);
      add(memory(Op::Ld, 0, sym, off));
      if (chance(50))
        add(constant(Op::Ldi, 1, pick(3)));
      add(raw("adc a", MaskA | MaskCarry, MaskA | MaskCarry));
      break;
    }
    case 2:
      add(raw(":" + name + " jz a inc a ." + name + "\n", MaskA,
              both | MaskCD | MaskCarry));
      break;
    case 3: {
      // Raw reaching an ordinary label of the IR.
      add(raw(":" + name + " jnz b", MaskB, MaskCD));
      add(constant(Op::Ldi, 0, pick(256)));
      add(ins(Op::Out, 0));
      add(control(Op::Label, name));
      break;
    }
    default:
      add(raw("ldi c\ndb 7\nmov d, c", 0, MaskCD));
      break;
    }
  }

  Ins condition(const std::string &target) {
    need(0);
    need(1);
    static const Op ops[] = {Op::Jz, Op::Jnz, Op::Je, Op::Jg, Op::Jl};
    const Op op = ops[pick(5)];
    const int r = pick(2);
    return control(op, target, r,
                   op == Op::Jz || op == Op::Jnz ? int(NoReg) : 1 - r);
  }

  void call() {
    const int count = static_cast<int>(module.functions.size());
    const bool cycle = recursive && count > 1 && chance(50);
    if (!cycle && current + 1 >= count)
      return;
    const auto skip = fresh("L");
    if (cycle) {
      add(memory(Op::Ld, 0, "fuel"));
      add(control(Op::Jz, skip, 0));
      add(ins(Op::Dec, 0));
      add(memory(Op::St, 0, "fuel"));
      valid[0] = true;
    }
    const int callee =
        cycle ? 1 + pick(count - 1) : current + 1 + pick(count - current - 1);
    const int kept = chance(30) ? pick(2) : -1;
    if (kept >= 0) {
      need(kept);
      add(ins(Op::Push, kept));
    }
    add(control(Op::Call, "f" + std::to_string(callee)));
    valid[0] = valid[1] = false;
    if (kept >= 0)
      add(ins(Op::Pop, kept));
    if (cycle)
      add(control(Op::Label, skip));
    else if (kept >= 0)
      valid[kept] = true;
  }

  void emitBody(int statements, int depth) {
    for (int k = 0; k < statements; ++k) {
      const int kind = pick(100);
      if (kind < 60 || depth > 2) {
        simple();
      } else if (kind < 68) {
        indexed();
      } else if (kind < 74) {
        pointer();
      } else if (kind < 80) {
        call();
      } else if (kind < 85 && withRaw) {
        rawCode();
      } else if (kind < 94) {
        const auto otherwise = fresh("L"), end = fresh("L");
        add(condition(otherwise));
        const bool before[2] = {valid[0], valid[1]};
        emitBody(1 + pick(3), depth + 1);
        add(control(Op::Jmp, end));
        add(control(Op::Label, otherwise));
        const bool after[2] = {valid[0], valid[1]};
        std::copy(before, before + 2, valid);
        if (chance(60))
          emitBody(1 + pick(3), depth + 1);
        add(control(Op::Label, end));
        valid[0] = valid[0] && after[0];
        valid[1] = valid[1] && after[1];
      } else {
        // The counter has no other users, so the loop terminates.
        const auto counter = fresh("n"), head = fresh("L");
        auto x = object(counter, 1);
        module.objects.push_back(x);
        add(constant(Op::Ldi, 0, 1 + pick(3)));
        add(memory(Op::St, 0, counter));
        add(control(Op::Label, head));
        valid[0] = valid[1] = false;
        emitBody(1 + pick(3), depth + 1);
        add(memory(Op::Ld, 0, counter));
        const auto end = fresh("L");
        if (recursive) // an inner activation may have counted to zero already
          add(control(Op::Jz, end, 0));
        add(ins(Op::Dec, 0));
        add(memory(Op::St, 0, counter));
        add(control(Op::Jnz, head, 0));
        add(control(Op::Label, end));
        valid[0] = true;
      }
    }
  }

  void finish() {
    valid[0] = valid[1] = false;
    if (current == 0) {
      add(ins(Op::Halt));
      return;
    }
    const int count = static_cast<int>(module.functions.size());
    if (current + 1 < count && chance(40))
      add(control(Op::Jmp, "__fn_f" + std::to_string(
                                          current + 1 +
                                          pick(count - current - 1))));
    else
      add(ins(Op::Ret));
  }
};

// ---------------------------------------------------------------------------
// Hand-written tests

void testShortForms() {
  // x and y are neighbors on the page of the code: only d ever changes, and
  // the constant 1 and the zero come for one byte.
  Module m;
  m.objects = {object("x", 1), object("y", 1)};
  m.functions = {function("<entry>", {constant(Op::Ldi, A, 1),
                                      memory(Op::St, A, "x"),
                                      memory(Op::St, A, "y"),
                                      constant(Op::Ldi, B, 0),
                                      memory(Op::St, B, "y"),
                                      ins(Op::Halt)})};
  compare(m, {"x", "y"});
  const auto e = emit(m);
  // ldo a; xor c,c | ldi c; ldi d,x; wrm; inc d; wrm; xor b,b; wrm; sdw; x; y
  check(e.image.bytes.size() <= 13, "short forms are not used:\n" + e.assembly);
}

void testLiveCarry() {
  // The address of the high byte is one above that of the low byte, but
  // `inc d` would destroy the carry.
  for (int origin : {0, 0xe8, 0xec, 0x80f0}) {
    Module m;
    m.origin = origin;
    m.objects = {object("x", 2, {255, 7})};
    m.functions = {function(
        "<entry>",
        {memory(Op::Ld, A, "x"), ins(Op::Inc, A), memory(Op::St, A, "x"),
         memory(Op::Ld, A, "x", 1), ins(Op::Adc, A),
         memory(Op::St, A, "x", 1), ins(Op::Halt)})};
    compare(m, {"x"});
  }
}

// A carry that Raw code hands over from `before` to an `adc a` that runs after
// other instructions. x and y are neighbors, so that loading one after the
// other invites an `inc d`.
void checkCarryArrives(const std::string &what, std::vector<Function> code) {
  Module m;
  m.objects = {object("x", 1), object("y", 1)};
  m.functions = std::move(code);
  compare(m, {"x"});
  Machine machine(false, 3);
  const auto image = emit(m).image;
  machine.run(image);
  check(machine.mem[image.symbols.at("x")] == 1, "carry was lost " + what);
}

void testCarryAcrossCode() {
  const auto setCarry = raw("inc a", MaskA, MaskA | MaskCarry);
  const auto addCarry = raw("adc a", MaskA | MaskCarry, MaskA | MaskCarry);
  const auto x = memory(Op::Ld, B, "x"), y = memory(Op::Ld, B, "y");
  checkCarryArrives(
      "in a call",
      {function("<entry>",
                {constant(Op::Ldi, A, 255), setCarry, control(Op::Call, "f"),
                 memory(Op::Ld, A, "x"), addCarry, memory(Op::St, A, "x"),
                 ins(Op::Halt)}),
       function("f", {x, y, x, control(Op::Jmp, "__fn_g")}),
       function("g", {y, x, y, constant(Op::Ldi, B, 0), ins(Op::Ret)})});
  checkCarryArrives(
      "on the way to a jump in Raw code",
      {function("<entry>",
                {constant(Op::Ldi, A, 255), setCarry, x, y, x,
                 raw(":target jmp", 0, MaskCD), ins(Op::Halt),
                 raw(".target adc a", MaskAll, MaskAll),
                 memory(Op::St, A, "x"), ins(Op::Halt)})});
  checkCarryArrives(
      "on return to Raw code",
      {function("<entry>",
                {raw(":back push c push d :__fn_f jmp .back adc a", MaskAll,
                     MaskAll),
                 memory(Op::St, A, "x"), ins(Op::Halt)}),
       function("f", {constant(Op::Ldi, A, 255), setCarry, x, y, x,
                      ins(Op::Ret)})});
}

void testRawLabel() {
  // The second time around, a does not hold 5 when control reaches `again`.
  Module m;
  m.objects = {object("n", 1)};
  m.functions = {function(
      "<entry>",
      {constant(Op::Ldi, A, 5), raw(".again", 0, 0), constant(Op::Ldi, A, 5),
       memory(Op::Ld, B, "n"), ins(Op::Add, B, A), memory(Op::St, B, "n"),
       constant(Op::Ldi, A, 10), control(Op::Je, "done", A, B),
       constant(Op::Ldi, A, 11), control(Op::Je, "done", A, B),
       constant(Op::Ldi, A, 6), raw(":again jmp", 0, MaskCD),
       control(Op::Label, "done"), ins(Op::Halt)})};
  compare(m, {"n"});
  Machine machine(false, 4);
  const auto image = emit(m).image;
  machine.run(image);
  check(machine.mem[image.symbols.at("n")] == 10, "value survived a raw label");
}

void testRawReturn() {
  // f may leave through the user's code, with another value in a.
  Module m;
  m.objects = {object("x", 1), object("zero", 1)};
  m.functions = {
      function("<entry>",
               {control(Op::Call, "f"), constant(Op::Ldi, A, 7),
                memory(Op::St, A, "x"), ins(Op::Halt)}),
      function("f", {memory(Op::Ld, B, "zero"), control(Op::Jz, "early", B),
                     constant(Op::Ldi, A, 7), ins(Op::Ret),
                     control(Op::Label, "early"),
                     raw("ldi a db 9 pop d pop c jmp", 0, MaskAll),
                     constant(Op::Ldi, A, 7), ins(Op::Ret)})};
  m.functions[1].retRegs = MaskA;
  compare(m, {"x"});
  // Raw also reaches an ordinary label, where a is no longer known.
  m.functions = {function(
      "<entry>",
      {constant(Op::Ldi, A, 7), raw("ldi a db 9 :there jmp", 0, MaskCD),
       control(Op::Label, "there"), constant(Op::Ldi, A, 7),
       memory(Op::St, A, "x"), ins(Op::Halt)})};
  compare(m, {"x"});
}

void testCodeAddress() {
  // f is called with 5 in a, but also reached through a table with 6 in it.
  Module m;
  auto table = object("table", 2);
  table.addressInit = {{0, {Imm::Lo, 0, "__fn_f"}},
                       {1, {Imm::Hi, 0, "__fn_f"}}};
  m.objects = {table, object("x", 1)};
  m.functions = {
      function("<entry>",
               {constant(Op::Ldi, A, 5), control(Op::Call, "f"),
                constant(Op::Ldi, A, 6), memory(Op::LdPtr, NoReg, "table"),
                raw("jmp", MaskCD, 0), ins(Op::Halt)}),
      function("f", {constant(Op::Ldi, A, 5), memory(Op::Ld, B, "x"),
                     ins(Op::Add, A, B), memory(Op::St, A, "x"),
                     constant(Op::Ldi, A, 10), control(Op::Je, "done", A, B),
                     constant(Op::Ldi, A, 5), control(Op::Je, "done", A, B),
                     ins(Op::Ret), control(Op::Label, "done"),
                     ins(Op::Halt)})};
  compare(m, {"x"});
}

void testRecursion() {
  // Counts down through a cycle in the call graph.
  Module m;
  m.objects = {object("n", 1, {5}), object("sum", 1)};
  m.functions = {
      function("<entry>", {control(Op::Call, "even"), ins(Op::Halt)}),
      function("even",
               {memory(Op::Ld, A, "n"), control(Op::Jz, "end", A),
                ins(Op::Dec, A), memory(Op::St, A, "n"),
                control(Op::Call, "odd"), memory(Op::Ld, A, "sum"),
                constant(Op::Adi, A, 16), memory(Op::St, A, "sum"),
                control(Op::Label, "end"), ins(Op::Ret)}),
      function("odd",
               {memory(Op::Ld, A, "n"), control(Op::Jz, "stop", A),
                ins(Op::Dec, A), memory(Op::St, A, "n"),
                control(Op::Call, "even"), memory(Op::Ld, A, "sum"),
                ins(Op::Inc, A), memory(Op::St, A, "sum"),
                control(Op::Label, "stop"), ins(Op::Ret)})};
  compare(m, {"n", "sum"});
}

void testTailCall() {
  Module m;
  m.functions = {function("<entry>", {control(Op::Call, "f"), ins(Op::Halt)}),
                 function("g", {constant(Op::Ldi, A, 'g'), ins(Op::Out, A),
                                ins(Op::Ret)}),
                 function("h", {control(Op::Jmp, "__fn_g")}),
                 function("f", {constant(Op::Ldi, A, 'f'), ins(Op::Out, A),
                                control(Op::Jmp, "__fn_h")})};
  compare(m, {});
  const auto e = emit(m);
  int jumps = 0;
  for (const auto &name : inspect(e.assembly).mnemonics)
    jumps += name == "jmp";
  check(jumps == 2, "tail calls do not fall through:\n" + e.assembly);
}

void testReturnThreading() {
  // The callee returns straight to the target of the jump behind the call.
  Module m;
  m.functions = {
      function("<entry>",
               {control(Op::Call, "f"), control(Op::Jmp, "end"),
                control(Op::Label, "other"), constant(Op::Ldi, A, 'x'),
                ins(Op::Out, A), control(Op::Label, "end"),
                constant(Op::Ldi, A, 'y'), ins(Op::Out, A), ins(Op::Halt)}),
      function("f", {constant(Op::Ldi, A, 'f'), ins(Op::Out, A),
                     ins(Op::Ret)})};
  compare(m, {});
}

void testSharing() {
  Module m;
  m.objects = {object("x", 10), object("y", 10), object("z", 10),
               object("k", 10, {0, 5})};
  m.functions = {function("<entry>", {ins(Op::Halt)})};
  check(emit(m).image.bytes.size() == 41, "objects share without permission");
  m.conflicts = {{1}, {0}, {}, {}};
  const auto e = emit(m);
  const auto &s = e.image.symbols;
  check(std::abs(s.at("x") - s.at("y")) >= 10, "conflicting objects overlap");
  // k has contents, so it shares with nobody although it conflicts with none.
  check(e.image.bytes.size() == 31, "objects do not share RAM");
  for (const char *other : {"x", "y", "z"})
    check(std::abs(s.at("k") - s.at(other)) >= 10,
          "initialized object is overlapped");
  check(e.image.bytes[s.at("k") + 1] == 5, "initial contents are lost");
  m.objects[3].init.clear();
  m.objects[3].addressInit = {{0, {Imm::Lo, 0, "x"}}};
  check(emit(m).image.bytes.size() == 31, "address initializer is overlapped");
}

void testAddressInit() {
  for (int origin : {0, 0x80f0}) {
    Module m;
    m.origin = origin;
    auto p = object("p", 6, {1, 2, 3, 4, 5, 6});
    p.addressInit = {{1, {Imm::Lo, 300, "x"}},
                     {2, {Imm::Hi, 300, "x"}},
                     {3, {Imm::Lo, 65535, "x"}}, // x-1
                     {4, {Imm::Hi, 65535, "x"}},
                     {5, {Imm::Const, 9, ""}}};
    m.objects = {p, object("x", 400)};
    m.functions = {function("<entry>", {ins(Op::Halt)})};
    const auto image = emit(m).image;
    const int x = image.symbols.at("x");
    const auto *at = &image.bytes[image.symbols.at("p") - origin];
    check(at[0] == 1 && at[1] == ((x + 300) & 255) && at[2] == (x + 300) >> 8 &&
              at[3] == ((x - 1) & 255) && at[4] == (x - 1) >> 8 && at[5] == 9,
          "wrong address in initial contents");
  }
}

void testWrappedOffset() {
  // 65535 stands for -1 in immediates.
  Module m;
  m.objects = {object("x", 3, {10, 20, 30}), object("p", 2)};
  m.functions = {function(
      "<entry>",
      {addressByte(Op::Ldi, A, Imm::Lo, "p", 65535),
       addressByte(Op::Adi, A, Imm::Const, "", 1), memory(Op::St, A, "p"),
       addressByte(Op::Ldi, A, Imm::Hi, "p", 0), memory(Op::St, A, "p", 1),
       memory(Op::LdPtr, NoReg, "p"), ins(Op::LdInd, B),
       memory(Op::St, B, "x"), ins(Op::Halt)})};
  const auto image = emit(m).image;
  Machine machine(false, 5);
  machine.run(image);
  check(machine.mem[image.symbols.at("x")] == (image.symbols.at("p") & 255),
        "wrapped offset is wrong");
}

void testPageLocal() {
  std::mt19937 random(7);
  for (int round = 0; round < 60; ++round) {
    Module m;
    m.origin = static_cast<int>(random() % 1000);
    for (int i = 0; i < 6; ++i) {
      auto x = object("x" + std::to_string(i),
                      i ? 1 + static_cast<int>(random() % 200) : 255);
      x.pageLocal = i < 4;
      m.objects.push_back(x);
    }
    m.functions = {function("<entry>", {ins(Op::Halt)})};
    const auto image = emit(m).image;
    for (int i = 0; i < 4; ++i) {
      const int at = image.symbols.at(m.objects[i].name);
      check(at >> 8 == (at + m.objects[i].size) >> 8,
            "page-local object crosses a page");
    }
  }
}

void testOverflow() {
  auto sized = [](int origin, int size) {
    Module m;
    m.origin = origin;
    m.objects = {object("big", size)};
    m.functions = {function("<entry>", {ins(Op::Halt)})};
    return m;
  };
  auto message = [](const Module &m) -> std::string {
    try {
      emit(m);
    } catch (const std::runtime_error &e) {
      return e.what();
    }
    return {};
  };
  check(emit(sized(0, 65535)).image.bytes.size() == 65536,
        "full address space is not usable");
  check(message(sized(0, 65536))
                .find("1 bytes of code + 65536 bytes of data") !=
            std::string::npos,
        "overflow is not reported");
  check(emit(sized(0x8000, 32767)).image.bytes.size() == 32768,
        "space above the origin is not usable");
  check(message(sized(0x8000, 32768)).find("does not fit") !=
            std::string::npos,
        "overflow above the origin is not reported");
}

void testRawOrigin() {
  Module m;
  m.objects = {object("x", 2)};
  m.functions = {function("<entry>", {raw("org 0x12f0", 0, 0),
                                      constant(Op::Ldi, A, 3),
                                      memory(Op::St, A, "x", 1),
                                      ins(Op::Halt)})};
  const auto image = emit(m).image;
  check(image.loadAddress == 0x12f0, "org in Raw is ignored");
  compare(m, {"x"});
}

void testListing() {
  Module m;
  m.objects = {object("text", 9, {'h', 'i', ' ', 'y', 'o', 'u', '"', '\\', 0})};
  auto load = memory(Op::Ld, A, "text");
  load.line = 12;
  m.functions = {function("<entry>", {load, ins(Op::Out, A), ins(Op::Halt)})};
  const auto text = emit(m).assembly;
  check(text.rfind("; generated by mupc-cc", 0) == 0, "missing header");
  for (const char *part : {"\n.__entry\n", "\n; line 12\n", "\n; data\n",
                           "\n.text\n", "db \"hi you\""})
    check(text.find(part) != std::string::npos,
          std::string("listing lacks ") + part);
}

void testBadInput() {
  auto rejects = [](std::vector<Ins> code) {
    Module m;
    m.functions = {function("<entry>", std::move(code))};
    try {
      emit(m);
    } catch (const std::logic_error &) {
      return true;
    }
    return false;
  };
  check(rejects({ins(Op::FrameSave), ins(Op::Halt)}), "FrameSave is accepted");
  check(rejects({control(Op::Jmp, "nowhere")}), "unknown label is accepted");
}

} // namespace

int main(int argc, char **argv) {
  const unsigned count =
      argc > 1 ? static_cast<unsigned>(std::strtoul(argv[1], nullptr, 10))
               : 1000;
  const unsigned first =
      argc > 2 ? static_cast<unsigned>(std::strtoul(argv[2], nullptr, 10)) : 1;
  const std::pair<const char *, void (*)()> tests[] = {
      {"short forms", testShortForms},
      {"live carry", testLiveCarry},
      {"carry across code", testCarryAcrossCode},
      {"raw label", testRawLabel},
      {"raw return", testRawReturn},
      {"code address", testCodeAddress},
      {"recursion", testRecursion},
      {"tail call", testTailCall},
      {"return threading", testReturnThreading},
      {"sharing", testSharing},
      {"address init", testAddressInit},
      {"wrapped offset", testWrappedOffset},
      {"page local", testPageLocal},
      {"overflow", testOverflow},
      {"raw origin", testRawOrigin},
      {"listing", testListing},
      {"bad input", testBadInput}};
  int failures = 0;
  for (const auto &[name, test] : tests)
    try {
      test();
    } catch (const std::exception &e) {
      std::cerr << "FAIL " << name << ": " << e.what() << '\n';
      ++failures;
    }
  for (unsigned seed = first; seed < first + count && failures < 5; ++seed) {
    const Generator random(seed);
    try {
      compare(random.module, random.observed);
    } catch (const std::exception &e) {
      std::cerr << "FAIL seed " << seed << ": " << e.what() << '\n';
      if (std::getenv("BACKEND_TEST_DUMP"))
        std::cerr << dump(random.module);
      ++failures;
    }
  }
  if (failures)
    return 1;
  std::cout << "backend: " << std::size(tests) << " tests and " << count
            << " random modules passed\n";
}
