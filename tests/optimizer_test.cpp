// Tests of the optimizer on IR alone. An interpreter runs a module before and
// after optimization; output and final globals must agree. Whatever the
// contract in ir.hpp leaves unspecified (clobbered registers, stale carry) is
// filled with garbage that differs from run to run, so relying on it shows.
//
//   mupc-optimizer-tests [iterations [first seed]]
#include "mupc/assembler.hpp"
#include "mupc/ir.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
using namespace mupc::ir;

namespace {

// ---------------------------------------------------------------------------
// Building IR

Ins make(Op op, int r1 = NoReg, int r2 = NoReg) {
  Ins i{};
  i.op = op;
  i.r1 = r1;
  i.r2 = r2;
  return i;
}
Ins ldi(int r, int value) {
  Ins i = make(Op::Ldi, r);
  i.imm = {Imm::Const, value & 255, {}};
  return i;
}
Ins adi(int r, int value) {
  Ins i = ldi(r, value);
  i.op = Op::Adi;
  return i;
}
Ins ldiAddress(int r, Imm::Kind kind, const std::string &sym, int off = 0) {
  Ins i = make(Op::Ldi, r);
  i.imm = {kind, off, sym};
  return i;
}
Ins mem(Op op, int r, const std::string &sym, int off = 0) {
  Ins i = make(op, r);
  i.sym = sym;
  i.off = off;
  return i;
}
Ins jump(Op op, const std::string &label, int r1 = NoReg, int r2 = NoReg) {
  Ins i = make(op, r1, r2);
  i.sym = label;
  return i;
}
Ins label(const std::string &name) { return jump(Op::Label, name); }
Ins call(const std::string &name) { return jump(Op::Call, name); }
Ins paired(Op op, int id, int r = NoReg) {
  Ins i = make(op, r);
  i.id = id;
  return i;
}
Ins raw(const std::string &text, unsigned uses, unsigned defs) {
  Ins i = make(Op::Raw);
  i.text = text;
  i.uses = uses;
  i.defs = defs;
  return i;
}
Object object(const std::string &name, int size, const std::string &owner,
              bool escaped = false, bool pageLocal = false) {
  Object o;
  o.name = name;
  o.size = size;
  o.owner = owner;
  o.escaped = escaped;
  o.pageLocal = pageLocal;
  return o;
}
Object global(const std::string &name, int size = 1) {
  Object o = object(name, size, "");
  o.global = true;
  return o;
}

// ---------------------------------------------------------------------------
// Running IR

struct Result {
  std::string output;
  std::map<std::string, std::vector<int>> globals;
  bool finished = false;
  long steps = 0;
  bool operator==(const Result &o) const {
    return output == o.output && globals == o.globals && finished == o.finished;
  }
};

// A byte that remembers whether it is garbage. Garbage may be copied and
// computed with, but must not influence what the program does.
struct Byte {
  std::uint8_t value = 0;
  bool garbage = false;
};

// Much faster than <random>. Every run fills 64 KB with garbage.
class Noise {
  std::uint64_t state;

public:
  explicit Noise(unsigned seed) : state(seed) {}
  unsigned operator()() {
    std::uint64_t x = state += 0x9e3779b97f4a7c15u;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9u;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebu;
    return unsigned(x >> 32);
  }
};

class Machine {
public:
  Machine(const Module &module, unsigned seed)
      : m(module), garbage(seed), memory(65536) {
    for (auto &byte : memory)
      byte = noise();
    placeObjects();
    for (std::size_t f = 0; f < m.functions.size(); ++f) {
      functions[m.functions[f].name] = int(f);
      labels.emplace_back();
      const auto &code = m.functions[f].code;
      for (std::size_t i = 0; i < code.size(); ++i)
        if (code[i].op == Op::Label &&
            !labels.back().emplace(code[i].sym, int(i)).second)
          fail("duplicate label " + code[i].sym);
    }
    findCycles();
  }

  Result run(long limit) {
    Result result;
    int f = 0, at = 0;
    std::vector<Frame> frames{{0, 0, 0}};
    std::map<int, std::vector<std::vector<Byte>>> saved;
    for (int r = 0; r < 4; ++r)
      reg[r] = noise();
    for (; result.steps < limit; ++result.steps) {
      const auto &function = m.functions[f];
      if (at >= int(function.code.size()))
        fail("ran past the end of " + function.name);
      const Ins &i = function.code[at++];
      auto x = [&]() -> Byte & { return reg[i.r1]; };
      auto y = [&]() -> Byte & { return reg[i.r2]; };
      auto isGeneral = [](int r) { return r == A || r == B; };
      auto branch = [&](bool taken) {
        if (taken) {
          const auto target = labels[f].find(i.sym);
          if (target == labels[f].end())
            fail("no label " + i.sym);
          at = target->second;
        }
        reg[C] = noise(), reg[D] = noise();
      };
      auto compute = [&](int value) {
        // x ^ x and x - x are zero for any x.
        const bool cancels =
            i.r1 == i.r2 && (i.op == Op::Xor || i.op == Op::Sub);
        x() = {std::uint8_t(value),
               !cancels && (x().garbage || y().garbage)};
        carry = noise();
      };
      auto step = [&](int by, bool garbage = false) {
        x() = {std::uint8_t(x().value + by), x().garbage || garbage};
      };
      switch (i.op) {
      case Op::Mov: x() = y(); break;
      case Op::Add: compute(x().value + y().value); break;
      case Op::Sub: compute(x().value - y().value); break;
      case Op::And: compute(x().value & y().value); break;
      case Op::Or: compute(x().value | y().value); break;
      case Op::Xor: compute(x().value ^ y().value); break;
      case Op::Shr: compute(std::int8_t(x().value) >> (y().value & 7)); break;
      case Op::Inc:
        step(1);
        carry = {x().value == 0, x().garbage};
        break;
      case Op::Dec: step(-1), carry = noise(); break;
      case Op::Adc: step(carry.value & 1, carry.garbage), carry = noise(); break;
      case Op::Sbc: step(-(carry.value & 1), carry.garbage), carry = noise(); break;
      case Op::Ldi: x() = {immediate(i.imm)}; break;
      case Op::Adi: step(immediate(i.imm)); break;
      case Op::Ld: {
        const auto value = memory[address(i.sym, i.off)];
        reg[C] = noise(), reg[D] = noise();
        x() = value;
        break;
      }
      case Op::St:
        if (!isGeneral(i.r1))
          fail("st needs a or b");
        memory[address(i.sym, i.off)] = x();
        reg[C] = noise(), reg[D] = noise();
        break;
      case Op::LdPtr:
        if (i.r1 != NoReg) {
          if (!isGeneral(i.r1))
            fail("ldptr needs a or b");
          x() = noise();
        }
        reg[D] = memory[address(i.sym, i.off)];
        reg[C] = memory[address(i.sym, i.off + 1)];
        break;
      case Op::LdInd: x() = memory[pointer()]; break;
      case Op::StInd: memory[pointer()] = x(); break;
      case Op::Index: {
        const int how = i.imm.value;
        int index = used(reg[A]);
        if (how & IndexWord)
          index |= used(reg[B]) << 8;
        else if (how & IndexSigned)
          index = std::int8_t(index);
        const int sum = (used(reg[C]) << 8 | used(reg[D])) +
                        (how & IndexDown ? -index : index);
        reg[A] = noise(), reg[B] = noise();
        reg[C] = {std::uint8_t(sum >> 8)}, reg[D] = {std::uint8_t(sum)};
        carry = noise();
        break;
      }
      case Op::Push: stack.push_back(x()); break;
      case Op::Pop:
        if (int(stack.size()) <= frames.back().depth)
          fail("pop takes a return address in " + function.name);
        x() = stack.back();
        stack.pop_back();
        break;
      case Op::Out: result.output += char(used(x())); break;
      case Op::Halt:
        result.finished = true;
        for (const auto &o : m.objects)
          if (o.global)
            for (int k = 0; k < o.size; ++k)
              result.globals[o.name].push_back(
                  used(memory[address(o.name, k)]));
        return result;
      case Op::Label: break;
      case Op::Jmp:
        if (i.sym.compare(0, 5, "__fn_") == 0 &&
            functions.count(i.sym.substr(5))) {
          if (int(stack.size()) != frames.back().depth)
            fail("unbalanced stack at tail call in " + function.name);
          f = functions[i.sym.substr(5)];
          at = 0;
          enter(m.functions[f]);
          break;
        }
        branch(true);
        break;
      case Op::Jz: branch(used(x()) == 0); break;
      case Op::Jnz: branch(used(x()) != 0); break;
      case Op::Je: branch(used(x()) == used(y())); break;
      case Op::Jg:
        branch(std::int8_t(used(x())) > std::int8_t(used(y())));
        break;
      case Op::Jl:
        branch(std::int8_t(used(x())) < std::int8_t(used(y())));
        break;
      case Op::Call: {
        const auto callee = functions.find(i.sym);
        if (callee == functions.end() || callee->second == 0)
          fail("no function " + i.sym);
        frames.push_back({f, at, int(stack.size())});
        f = callee->second;
        at = 0;
        enter(m.functions[f]);
        break;
      }
      case Op::Ret:
        if (int(stack.size()) != frames.back().depth)
          fail("unbalanced stack at ret in " + function.name);
        if (frames.size() == 1)
          fail("ret from the entry");
        for (int r = 0; r < 4; ++r)
          if (!(function.retRegs & bit(r)))
            reg[r] = noise();
        carry = noise();
        f = frames.back().function;
        at = frames.back().at;
        frames.pop_back();
        break;
      case Op::FrameSave:
      case Op::FrameRestore: {
        // Without liveness, the whole frame of the recursion is saved.
        std::vector<int> bytes;
        for (const auto &o : m.objects)
          if (!o.owner.empty() && functions.count(o.owner) &&
              cycle[functions[o.owner]] == cycle[f])
            for (int k = 0; k < o.size; ++k)
              bytes.push_back(address(o.name, k));
        auto &values = saved[i.id];
        if (i.op == Op::FrameSave) {
          values.emplace_back();
          for (int byte : bytes)
            values.back().push_back(memory[byte]);
        } else {
          for (std::size_t k = 0; k < bytes.size(); ++k)
            memory[bytes[k]] = values.back()[k];
          values.pop_back();
        }
        reg[C] = noise(), reg[D] = noise();
        break;
      }
      case Op::Raw: runRaw(i, result); break;
      }
    }
    return result;
  }

private:
  struct Frame {
    int function, at, depth; // depth of the stack on entry of the callee
  };
  const Module &m;
  Noise garbage;
  std::vector<Byte> memory;
  std::unordered_map<std::string, int> addresses;
  std::unordered_map<std::string, int> functions;
  std::vector<std::unordered_map<std::string, int>> labels;
  std::vector<int> cycle;
  std::vector<Byte> stack;
  Byte reg[4], carry;

  [[noreturn]] static void fail(const std::string &what) {
    throw std::runtime_error(what);
  }
  Byte noise() { return {std::uint8_t(garbage() >> 7), true}; }
  static std::uint8_t used(const Byte &byte) {
    if (byte.garbage)
      fail("depends on garbage");
    return byte.value;
  }
  int pointer() const { return used(reg[C]) << 8 | used(reg[D]); }

  void enter(const Function &callee) {
    for (int r = 0; r < 4; ++r)
      if (!(callee.argRegs & bit(r)))
        reg[r] = noise();
    carry = noise();
  }

  int address(const std::string &sym, int off) const {
    const auto at = addresses.find(sym);
    if (at == addresses.end())
      fail("no object " + sym);
    return (at->second + off) & 65535;
  }
  std::uint8_t immediate(const Imm &imm) const {
    if (imm.kind == Imm::Const)
      return std::uint8_t(imm.value);
    const int at = address(imm.sym, imm.value);
    return std::uint8_t(imm.kind == Imm::Lo ? at : at >> 8);
  }

  // First fit, sharing RAM wherever the module allows it. Before optimization
  // the objects are far apart, so that wrong addresses in a test show.
  void placeObjects() {
    if (!m.conflicts.empty() && m.conflicts.size() != m.objects.size())
      fail("wrong number of conflicts");
    int base = 1000 + garbage() % 600;
    std::vector<int> start(m.objects.size());
    std::vector<char> written(65536);
    for (std::size_t o = 0; o < m.objects.size(); ++o) {
      const auto &x = m.objects[o];
      int at = base + (garbage() % 8 == 0 ? garbage() % 300 : 0);
      for (bool moved = true; moved;) {
        moved = false;
        if (x.pageLocal && (at & 255) + x.size > 255) {
          at = (at | 255) + 1;
          moved = true;
        }
        for (std::size_t q = 0; q < o; ++q) {
          const bool overlap = at < start[q] + m.objects[q].size &&
                               start[q] < at + x.size;
          if (overlap &&
              (m.conflicts.empty() || m.conflicts[o].count(int(q)))) {
            at = start[q] + m.objects[q].size;
            moved = true;
          }
        }
      }
      start[o] = at;
      if (m.conflicts.empty())
        base = at + x.size + 20 + garbage() % 200;
      if (!addresses.emplace(x.name, at).second)
        fail("duplicate object " + x.name);
    }
    for (std::size_t o = 0; o < m.objects.size(); ++o) {
      const auto &x = m.objects[o];
      for (int k = 0; k < x.size; ++k) {
        const int value = k < int(x.init.size()) ? x.init[k] : 0;
        if (value != 0 || !written[start[o] + k])
          memory[start[o] + k] = {std::uint8_t(value)};
        written[start[o] + k] = true;
      }
      for (const auto &[at, imm] : x.addressInit)
        memory[start[o] + at] = {immediate(imm)};
    }
  }

  void findCycles() {
    const int n = int(m.functions.size());
    std::vector<std::vector<char>> reaches(n, std::vector<char>(n));
    for (int f = 0; f < n; ++f)
      for (const auto &i : m.functions[f].code)
        if (i.op == Op::Call && functions.count(i.sym))
          reaches[f][functions[i.sym]] = true;
    for (int k = 0; k < n; ++k)
      for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j)
          if (reaches[i][k] && reaches[k][j])
            reaches[i][j] = true;
    for (int f = 0; f < n; ++f) {
      cycle.push_back(-1 - f);
      for (int g = 0; g < n && cycle[f] < 0; ++g)
        if (reaches[f][g] && reaches[g][f])
          cycle[f] = g;
    }
  }

  // Just enough assembly for the fragments used here and for the loops that
  // the optimizer writes itself.
  void runRaw(const Ins &ins, Result &result) {
    for (int r = 0; r < 4; ++r)
      if ((ins.defs & bit(r)) && !(ins.uses & bit(r)))
        reg[r] = noise();
    std::vector<std::vector<std::string>> lines;
    std::istringstream text(ins.text);
    for (std::string line; std::getline(text, line);) {
      std::replace(line.begin(), line.end(), ',', ' ');
      std::istringstream words(line);
      lines.emplace_back();
      for (std::string word; words >> word;)
        lines.back().push_back(word);
    }
    auto payload = [&](const std::string &word) -> int {
      if (word[0] != '<' && word[0] != '>')
        return std::stoi(word);
      const auto plus = word.find('+');
      Imm imm;
      imm.kind = word[0] == '<' ? Imm::Lo : Imm::Hi;
      imm.sym = word.substr(1, plus - 1);
      imm.value = plus == std::string::npos ? 0 : std::stoi(word.substr(plus + 1));
      return immediate(imm);
    };
    std::string target;
    for (std::size_t at = 0; at < lines.size(); ++at) {
      const auto &l = lines[at];
      if (l.empty() || l[0][0] == '.')
        continue;
      if (l[0][0] == ':') {
        target = l[0].substr(1);
        reg[C] = noise(), reg[D] = noise();
        continue;
      }
      Byte &x = reg[l.at(1)[0] - 'a'];
      auto step = [&](int by) { x.value = std::uint8_t(x.value + by); };
      if (l[0] == "ldi")
        x = {std::uint8_t(payload(lines.at(++at).at(1)))};
      else if (l[0] == "adi")
        step(payload(lines.at(++at).at(1)));
      else if (l[0] == "out")
        result.output += char(used(x)), ++at;
      else if (l[0] == "mov")
        x = reg[l.at(2)[0] - 'a'];
      else if (l[0] == "add")
        step(used(reg[l.at(2)[0] - 'a'])), carry = noise();
      else if (l[0] == "inc")
        step(1), carry = {x.value == 0, x.garbage};
      else if (l[0] == "dec")
        step(-1), carry = noise();
      else if (l[0] == "adc")
        step(used(carry)), carry = noise();
      else if (l[0] == "sbc")
        step(-used(carry)), carry = noise();
      else if (l[0] == "rdm")
        x = memory[pointer()];
      else if (l[0] == "wrm")
        memory[pointer()] = x;
      else if (l[0] == "push")
        stack.push_back(x);
      else if (l[0] == "pop")
        x = stack.back(), stack.pop_back();
      else if (l[0] == "jnz") {
        if (used(x) != 0)
          for (at = 0; lines[at].empty() || lines[at][0] != "." + target;)
            ++at;
      } else
        fail("raw instruction " + l[0]);
    }
  }
};

// Checks what the interpreter would not notice: the rules that let later stages
// remove or rename pushes. In particular, control must never leave the code
// between a Push and its Pop, other than by halting, because in a loop that
// would fill the stack and before a Ret it would destroy the return address.
std::string malformed(const Module &m) {
  std::set<std::string> functions;
  for (const auto &f : m.functions)
    functions.insert("__fn_" + f.name);
  // The assembly has one name space for everything.
  std::vector<std::string> names{"__entry"};
  for (const auto &f : m.functions) {
    names.push_back("__fn_" + f.name);
    for (const auto &i : f.code) {
      if (i.op == Op::Label)
        names.push_back(i.sym);
      if (i.op == Op::Raw)
        for (const auto &name : mupc::inspect(i.text).defined)
          names.push_back(name);
    }
  }
  for (const auto &o : m.objects)
    names.push_back(o.name);
  std::sort(names.begin(), names.end());
  const auto twice = std::adjacent_find(names.begin(), names.end());
  if (twice != names.end())
    return "name is not unique: " + *twice;
  std::set<int> ids;
  for (const auto &f : m.functions) {
    std::map<std::string, int> labels;
    for (int i = 0; i < int(f.code.size()); ++i)
      if (f.code[i].op == Op::Label)
        labels[f.code[i].sym] = i;
    std::vector<std::pair<int, int>> pairs; // positions
    std::vector<int> open;
    for (int i = 0; i < int(f.code.size()); ++i) {
      const Ins &ins = f.code[i];
      const bool general = (ins.r1 == A || ins.r1 == B || ins.r1 == NoReg) &&
                           (ins.r2 == A || ins.r2 == B || ins.r2 == NoReg);
      if (!general && (isBranch(ins.op) || ins.op == Op::St ||
                       ins.op == Op::LdPtr))
        return f.name + ": wrong register: " + dump(ins);
      if (ins.op == Op::Push || ins.op == Op::FrameSave) {
        if (ins.id == 0 || !ids.insert(ins.id).second)
          return f.name + ": id is not unique: " + dump(ins);
        open.push_back(i);
      } else if (ins.op == Op::Pop || ins.op == Op::FrameRestore) {
        if (open.empty() || f.code[open.back()].id != ins.id)
          return f.name + ": pair is not nested: " + dump(ins);
        pairs.push_back({open.back(), i});
        open.pop_back();
      }
    }
    if (!open.empty())
      return f.name + ": push without pop";
    for (int i = 0; i < int(f.code.size()); ++i) {
      const Ins &ins = f.code[i];
      if (!isBranch(ins.op) && ins.op != Op::Ret)
        continue;
      const auto target = labels.find(ins.sym);
      const bool leaves = ins.op == Op::Ret || target == labels.end();
      if (isBranch(ins.op) && leaves &&
          (ins.op != Op::Jmp || !functions.count(ins.sym)))
        return f.name + ": no such label: " + dump(ins);
      for (const auto &[push, pop] : pairs) {
        auto inside = [&, push = push, pop = pop](int at) {
          return push < at && at < pop;
        };
        if (leaves ? inside(i) : inside(i) != inside(target->second))
          return f.name + ": control crosses a push/pop pair: " + dump(ins);
      }
    }
  }
  return {};
}

int bytes(const Module &m) {
  int size = 0;
  for (const auto &f : m.functions)
    for (const auto &i : f.code)
      size += nominalSize(i);
  for (const auto &o : m.objects)
    size += o.size;
  return size;
}

// ---------------------------------------------------------------------------
// Random programs in the style of the code generator: every expression goes
// through a, variables are loaded whenever they are mentioned, and operands
// wait on the stack.

class Generator {
public:
  explicit Generator(unsigned seed) : random(seed) {}

  Module run() {
    const int count = 1 + pick(5);
    m.functions.resize(count + 1);
    m.functions[0].name = "<entry>";
    m.objects.push_back(global("fuel"));
    m.objects.back().init = {std::uint8_t(4 + pick(20))};
    for (int g = 0; g < 1 + pick(3); ++g) {
      m.objects.push_back(global("g" + std::to_string(g)));
      globals.push_back(m.objects.back().name);
      if (chance(50))
        m.objects.back().init = {std::uint8_t(pick(256))};
    }
    addArray("garray", "", true);
    if (chance(50))
      addArray("text", "", false);
    if (chance(30))
      m.objects.push_back(object("buffer", 1, ""));
    if (chance(40)) { // a pointer that is part of the image
      const auto &array = sharedArrays[pick(int(sharedArrays.size()))];
      m.objects.push_back(object("fixed", 2, ""));
      m.objects.back().addressInit = {{0, {Imm::Lo, 0, array.name}},
                                      {1, {Imm::Hi, 0, array.name}}};
      hasFixedPointer = true;
    }
    for (int f = 1; f <= count; ++f) {
      auto &function = m.functions[f];
      function.name = "f" + std::to_string(f);
      function.argRegs = pick(4);
      function.retRegs = pick(4);
      function.noInline = chance(10);
      const int parameters = pick(3);
      for (int k = 0; k < parameters; ++k) {
        m.objects.push_back(
            object(function.name + "_p" + std::to_string(k), 1, function.name));
        memoryParameters[f].push_back(m.objects.back().name);
      }
    }
    for (int f = count; f >= 0; --f)
      generate(f);
    removeNeedlessFrames();
    if (chance(50))
      confuseNames();
    return m;
  }

private:
  struct Array {
    std::string name;
    int mask;
    bool pageLocal;
  };
  std::mt19937 random;
  Module m;
  std::vector<std::string> globals;
  std::vector<Array> sharedArrays;
  std::map<int, std::vector<std::string>> memoryParameters;
  int nextId = 1, nextLabel = 1;
  bool hasFixedPointer = false;

  // The function being generated.
  int f = 0;
  std::vector<Ins> *code = nullptr;
  std::vector<std::string> scalars, pointers;
  std::vector<Array> arrays;
  std::vector<std::pair<std::string, std::string>> loops; // break, continue
  int loopDepth = 0, budget = 0, pending = 0;

  int pick(int n) { return int(random() % unsigned(n)); }
  bool chance(int percent) { return pick(100) < percent; }
  void emit(const Ins &i) {
    code->push_back(i);
    code->back().line = int(code->size());
  }
  std::string newLabel() { return "l" + std::to_string(nextLabel++); }

  // The optimizer derives new names from those it finds. Here some things
  // already have the names it would come up with.
  void confuseNames() {
    std::set<std::string> taken;
    std::vector<std::string> bases{"__tail", "__stash", "__frame"};
    auto add = [&](const std::string &name) {
      taken.insert(name);
      bases.push_back(name);
    };
    for (const auto &function : m.functions) {
      for (const auto &i : function.code) {
        if (i.op == Op::Label)
          add(i.sym);
        if (i.op == Op::Raw)
          for (const auto &name : mupc::inspect(i.text).defined)
            add(name);
      }
      if (&function == &m.functions[0])
        continue;
      add("__fn_" + function.name);
      bases.push_back("__loop_" + function.name);
      bases.push_back("__end_" + function.name);
    }
    for (const auto &o : m.objects)
      add(o.name);
    // From a name as it is now to one that is easy to mix up with another.
    using Names = std::map<std::string, std::string>;
    auto confuse = [&](Names &names, const std::string &name,
                       const std::string &prefix) {
      for (int attempt = chance(30) ? 0 : 20; attempt < 20; ++attempt) {
        auto other = bases[pick(int(bases.size()))];
        if (chance(80))
          other += "_" + std::to_string(1 + pick(3));
        if (other.compare(0, prefix.size(), prefix) == 0 &&
            taken.insert(other).second) {
          names[name] = other.substr(prefix.size());
          return;
        }
      }
    };
    Names functions, labels, objects;
    for (const auto &function : m.functions) {
      if (&function != &m.functions[0])
        confuse(functions, function.name, "__fn_");
      for (const auto &i : function.code)
        if (i.op == Op::Label)
          confuse(labels, i.sym, "");
    }
    for (const auto &o : m.objects)
      confuse(objects, o.name, "");
    auto rename = [](const Names &names, std::string &name) {
      if (const auto at = names.find(name); at != names.end())
        name = at->second;
    };
    for (auto &function : m.functions) {
      rename(functions, function.name);
      for (auto &i : function.code) {
        rename(i.op == Op::Call                           ? functions
               : i.op == Op::Label || isBranch(i.op) ? labels
                                                          : objects,
               i.sym);
        rename(objects, i.imm.sym);
      }
    }
    for (auto &o : m.objects) {
      rename(objects, o.name);
      rename(functions, o.owner);
      for (auto &entry : o.addressInit)
        rename(objects, entry.second.sym);
    }
  }

  void addArray(const std::string &name, const std::string &owner,
                bool isGlobal) {
    const int size = 2 << pick(4);
    Object o = object(name, size, owner, true, chance(60));
    o.global = isGlobal;
    for (int k = 0; k < size && chance(80); ++k)
      o.init.push_back(std::uint8_t(pick(256)));
    m.objects.push_back(o);
    (owner.empty() ? sharedArrays : arrays)
        .push_back({name, size - 1, o.pageLocal});
  }
  std::string temporary(int size = 1) {
    const auto name =
        m.functions[f].name + "_t" + std::to_string(nextLabel++);
    m.objects.push_back(object(f == 0 ? "main" + name.substr(7) : name, size,
                               m.functions[f].name));
    return m.objects.back().name;
  }

  void generate(int function) {
    f = function;
    code = &m.functions[f].code;
    scalars.clear(), pointers.clear(), arrays.clear(), loops.clear();
    loopDepth = pending = 0;
    budget = 12 + pick(50);
    for (int k = 1 + pick(4); k > 0; --k) {
      scalars.push_back(temporary());
      if (chance(25))
        m.objects.back().init = {std::uint8_t(pick(256))};
    }
    for (const auto &name : memoryParameters[f])
      scalars.push_back(name);
    arrays = sharedArrays;
    if (chance(60)) {
      const auto name = "array" + std::to_string(f);
      addArray(name, m.functions[f].name, false);
    }
    if (chance(50))
      pointers.push_back(temporary(2));
    // Arguments go to memory first.
    const unsigned args = m.functions[f].argRegs;
    for (int r : {int(A), int(B)})
      if (args & bit(r)) {
        scalars.push_back(temporary());
        emit(mem(Op::St, r, scalars.back()));
      }
    for (const auto &pointer : pointers)
      setPointer(pointer);
    if (f > 0) {
      const auto go = newLabel();
      emit(mem(Op::Ld, A, "fuel"));
      emit(jump(Op::Jnz, go, A));
      leave();
      emit(label(go));
      emit(mem(Op::Ld, A, "fuel"));
      emit(make(Op::Dec, A));
      emit(mem(Op::St, A, "fuel"));
    }
    while (budget > 0)
      statement();
    if (f == 0) {
      for (const auto &name : scalars)
        if (chance(50)) {
          emit(mem(Op::Ld, A, name));
          emit(make(Op::Out, A));
        }
      emit(make(Op::Halt));
    } else {
      leave();
    }
  }

  void leave() {
    const unsigned rets = m.functions[f].retRegs;
    if (rets & MaskA)
      expression(1);
    if (rets & MaskB)
      emit(chance(50) ? mem(Op::Ld, B, anyVariable()) : ldi(B, pick(256)));
    emit(f == 0 ? make(Op::Halt) : make(Op::Ret));
  }

  struct Place {
    std::string sym;
    int off = 0;
  };
  static Ins mem(Op op, int r, const Place &place) {
    return ::mem(op, r, place.sym, place.off);
  }
  static Ins mem(Op op, int r, const std::string &sym, int off = 0) {
    return ::mem(op, r, sym, off);
  }
  Place anyVariable() {
    if (chance(20))
      return {globals[pick(int(globals.size()))]};
    if (chance(12)) { // element with a constant index
      const auto &array = arrays[pick(int(arrays.size()))];
      return {array.name, pick(std::min(3, array.mask + 1))};
    }
    if (chance(4))
      for (const auto &o : m.objects)
        if (o.name == "buffer")
          return {o.name};
    return {scalars[pick(int(scalars.size()))]};
  }

  // a := expression. Preserves nothing.
  void expression(int depth) {
    --budget;
    const int kind = pick(depth <= 0 ? 4 : 15);
    if (kind == 14) {
      if (!callForValue())
        emit(ldi(A, 1));
    } else if (kind < 1) {
      emit(ldi(A, interesting()));
    } else if (kind < 4) {
      emit(mem(Op::Ld, A, anyVariable()));
    } else if (kind < 9) {
      static const Op ops[] = {Op::Add, Op::Sub, Op::And,
                               Op::Or,  Op::Xor, Op::Shr};
      binary(depth, ops[pick(6)]);
    } else if (kind < 10) {
      expression(depth - 1);
      emit(chance(50) ? make(chance(50) ? Op::Inc : Op::Dec, A)
                      : adi(A, interesting()));
    } else if (kind < 11) {
      truth(depth - 1);
    } else if (kind < 13) {
      element(depth - 1);
      emit(make(Op::LdInd, A));
    } else if (!throughPointer()) {
      expression(depth - 1);
      emit(raw("mov b, a\nadd a, b\nadi a\ndb 3", MaskA,
               MaskA | MaskB | MaskCarry));
    }
  }
  int interesting() {
    static const int values[] = {0, 1, 2, 3, 127, 128, 254, 255};
    return chance(70) ? values[pick(8)] : pick(256);
  }

  // a, b := two operands
  void operands(int depth) {
    if (chance(25)) {
      expression(depth - 1);
      emit(chance(50) ? ldi(B, interesting()) : mem(Op::Ld, B, anyVariable()));
      return;
    }
    if (chance(25)) {
      const auto t = temporary();
      expression(depth - 1);
      emit(mem(Op::St, A, t));
      expression(depth - 1);
      emit(make(Op::Mov, B, A));
      emit(mem(Op::Ld, A, t));
      return;
    }
    const int id = nextId++;
    expression(depth - 1);
    emit(paired(Op::Push, id, A));
    ++pending;
    expression(depth - 1);
    --pending;
    if (chance(70)) {
      emit(make(Op::Mov, B, A));
      emit(paired(Op::Pop, id, A));
    } else {
      emit(paired(Op::Pop, id, B));
    }
  }
  void binary(int depth, Op op) {
    operands(depth);
    if (op == Op::Shr) {
      const int id = nextId++;
      emit(paired(Op::Push, id, A));
      emit(ldi(A, 7));
      emit(make(Op::And, B, A));
      emit(paired(Op::Pop, id, A));
    }
    if (isSwappable(op) && chance(30)) {
      emit(make(op, B, A));
      emit(make(Op::Mov, A, B));
    } else {
      emit(make(op, A, B));
    }
  }
  static bool isSwappable(Op op) { return op != Op::Sub && op != Op::Shr; }

  // Jumps to one of the labels depending on a condition.
  void condition(int depth, const std::string &yes, const std::string &no) {
    --budget;
    const int kind = pick(depth <= 0 ? 6 : 9);
    if (kind < 2) {
      expression(depth);
      emit(jump(Op::Jz, no, A));
      emit(jump(Op::Jmp, yes));
    } else if (kind < 6) {
      operands(std::max(depth, 1));
      if (chance(40)) { // unsigned
        emit(adi(A, 128));
        emit(adi(B, 128));
      }
      static const Op ops[] = {Op::Je, Op::Jg, Op::Jl};
      emit(jump(ops[pick(3)], yes, A, B));
      emit(jump(Op::Jmp, no));
    } else if (kind < 8) {
      const auto middle = newLabel();
      const bool both = chance(50);
      condition(depth - 1, both ? middle : yes, both ? no : middle);
      emit(label(middle));
      condition(depth - 1, yes, no);
    } else {
      condition(depth - 1, no, yes);
    }
  }
  void truth(int depth) {
    const auto yes = newLabel(), no = newLabel(), end = newLabel();
    condition(depth, yes, no);
    emit(label(yes));
    emit(ldi(A, 1));
    emit(jump(Op::Jmp, end));
    emit(label(no));
    emit(ldi(A, 0));
    emit(label(end));
  }

  // c:d := address of an element of some array; may use a and b.
  void element(int depth) {
    const auto &array = arrays[pick(int(arrays.size()))];
    if (array.pageLocal) {
      expression(depth);
      emit(ldi(B, array.mask));
      emit(make(Op::And, A, B));
      emit(ldiAddress(D, Imm::Lo, array.name));
      emit(make(Op::Add, D, A));
      emit(ldiAddress(C, Imm::Hi, array.name));
      return;
    }
    if (chance(50)) {
      // Every element is inside, so marking the step is optional.
      static const int ways[] = {IndexByte, IndexSigned, IndexWord,
                                 IndexDown, IndexSigned | IndexDown,
                                 IndexWord | IndexDown};
      Ins index = make(Op::Index);
      index.imm.value = ways[pick(6)] | (chance(50) ? StaysInside : 0);
      expression(depth);
      emit(ldi(B, array.mask));
      emit(make(Op::And, A, B));
      if (index.imm.value & IndexWord)
        emit(ldi(B, 0));
      const int start = index.imm.value & IndexDown ? array.mask : 0;
      emit(ldiAddress(C, Imm::Hi, array.name, start));
      emit(ldiAddress(D, Imm::Lo, array.name, start));
      emit(index);
      return;
    }
    const int at = pick(array.mask + 1);
    const int steps = pick(std::min(3, array.mask + 1 - at));
    emit(ldiAddress(C, Imm::Hi, array.name, at));
    emit(ldiAddress(D, Imm::Lo, array.name, at));
    const int mark = chance(50) ? StaysInside : 0;
    for (int k = 0; k < steps; ++k) {
      emit(make(Op::Inc, D));
      emit(make(Op::Adc, C));
      code->back().imm.value = mark;
    }
    if (steps > 0 && chance(50)) { // and one back
      emit(make(Op::Dec, D));
      emit(make(Op::Inc, D));
      emit(make(Op::Sbc, C));
      emit(make(Op::Dec, D));
    }
  }
  // Pointers always point to the first element of an array between statements.
  void setPointer(const std::string &pointer) {
    const auto &array = arrays[pick(int(arrays.size()))];
    emit(ldiAddress(A, Imm::Lo, array.name));
    emit(mem(Op::St, A, pointer, 0));
    emit(ldiAddress(A, Imm::Hi, array.name));
    emit(mem(Op::St, A, pointer, 1));
  }
  bool throughPointer() {
    if (hasFixedPointer && chance(40)) {
      emit(mem(Op::LdPtr, A, "fixed"));
      emit(make(Op::LdInd, A));
      return true;
    }
    if (pointers.empty())
      return false;
    const auto &p = pointers[pick(int(pointers.size()))];
    emit(mem(Op::LdPtr, chance(70) ? int(A) : int(NoReg), p));
    if (chance(60)) {
      emit(make(Op::LdInd, A));
      return true;
    }
    // a = p[0] + *++p, leaving p as it was
    emit(make(Op::Inc, D));
    emit(make(Op::Adc, C));
    emit(make(Op::Mov, B, C));
    emit(make(Op::Mov, A, D));
    emit(mem(Op::St, A, p, 0));
    emit(mem(Op::St, B, p, 1));
    emit(mem(Op::LdPtr, NoReg, p));
    emit(make(Op::LdInd, A));
    emit(make(Op::Dec, D));
    emit(make(Op::Inc, D));
    emit(make(Op::Sbc, C));
    emit(make(Op::Dec, D));
    emit(make(Op::LdInd, B));
    emit(make(Op::Add, A, B));
    const int id = nextId++;
    emit(paired(Op::Push, id, A));
    emit(make(Op::Mov, A, C));
    emit(make(Op::Mov, B, D));
    emit(mem(Op::St, B, p, 0));
    emit(mem(Op::St, A, p, 1));
    emit(paired(Op::Pop, id, A));
    return true;
  }

  void statement() {
    --budget;
    switch (pick(14)) {
    case 12: case 13:
      registers();
      break;
    case 0: case 1: case 2:
      expression(3);
      emit(mem(Op::St, A, anyVariable()));
      break;
    case 3:
      expression(2);
      emit(make(Op::Out, A));
      break;
    case 4: { // variable++
      const auto name = anyVariable();
      emit(mem(Op::Ld, A, name));
      emit(make(chance(60) ? Op::Inc : Op::Dec, A));
      emit(mem(Op::St, A, name));
      break;
    }
    case 5: { // array[...] = ...
      const int id = nextId++;
      expression(2);
      emit(paired(Op::Push, id, A));
      element(1);
      emit(paired(Op::Pop, id, A));
      emit(make(Op::StInd, A));
      break;
    }
    case 6: case 7: {
      const auto yes = newLabel(), no = newLabel(), end = newLabel();
      condition(2, yes, no);
      emit(label(yes));
      block();
      emit(jump(Op::Jmp, end));
      emit(label(no));
      if (chance(60))
        block();
      emit(label(end));
      break;
    }
    case 8:
      if (loopDepth < 2)
        loop();
      break;
    case 9:
      callSomething();
      break;
    case 10:
      if (!loops.empty() && chance(50)) {
        const auto &target = loops[pick(int(loops.size()))];
        emit(jump(Op::Jmp, chance(50) ? target.first : target.second));
      } else if (chance(20)) {
        leave();
      } else if (!pointers.empty()) {
        setPointer(pointers[pick(int(pointers.size()))]);
      }
      break;
    default:
      if (chance(50)) {
        expression(1);
        emit(raw("out a\ndb 0", MaskA, 0));
      } else {
        // A loop of its own: outputs three characters.
        const auto name = "raw" + std::to_string(nextLabel++);
        emit(raw("ldi a\ndb 3\n." + name + "\nout a\ndb 0\ndec a\n:" + name +
                     "\njnz a",
                 0, MaskAll));
      }
      break;
    }
  }
  void block() {
    for (int k = 1 + pick(3); k > 0; --k)
      statement();
  }
  void loop() {
    const auto head = newLabel(), body = newLabel(), next = newLabel(),
               end = newLabel(), counter = temporary();
    const int times = 1 + pick(5);
    ++loopDepth;
    loops.push_back({end, next});
    emit(ldi(A, 0));
    emit(mem(Op::St, A, counter));
    const bool testFirst = chance(70);
    emit(label(head));
    auto test = [&] {
      emit(mem(Op::Ld, A, counter));
      emit(ldi(B, times));
      if (chance(50)) {
        emit(jump(Op::Jl, body, A, B));
        emit(jump(Op::Jmp, end));
      } else {
        emit(jump(Op::Je, end, A, B));
      }
    };
    if (testFirst)
      test();
    emit(label(body));
    block();
    emit(label(next));
    emit(mem(Op::Ld, A, counter));
    emit(make(Op::Inc, A));
    emit(mem(Op::St, A, counter));
    if (testFirst) {
      emit(jump(Op::Jmp, head));
    } else {
      emit(ldi(B, times));
      emit(jump(Op::Jl, head, A, B));
    }
    emit(label(end));
    loops.pop_back();
    --loopDepth;
  }

  // ---- Straight-line code that uses all registers for data, which the
  // expressions above do not. Only reads what is defined.

  struct Registers {
    unsigned valid = 0;  // a..d and carry
    std::string pointee; // object that c:d point into, or empty
    int offset = 0;

    void define(int r) {
      valid |= bit(r);
      if (r == C || r == D)
        pointee.clear();
    }
    void loseAddress() {
      valid &= ~unsigned(MaskCD);
      pointee.clear();
    }
  };
  int validRegister(const Registers &now, bool general = false) {
    std::vector<int> candidates;
    for (int r = A; r <= (general ? B : D); ++r)
      if (now.valid & bit(r))
        candidates.push_back(r);
    return candidates.empty() ? int(NoReg)
                              : candidates[pick(int(candidates.size()))];
  }
  // A register to write to. Mostly a or b, like in compiled code.
  int anyRegister() { return pick(chance(60) ? 2 : 4); }

  void registers() {
    Registers now;
    registers(now, 6 + pick(16), 2);
    for (int r : {int(A), int(B), int(C), int(D)})
      if ((now.valid & bit(r)) && chance(70))
        emit(make(Op::Out, r));
  }
  void registers(Registers &now, int length, int depth) {
    for (; length > 0; --length)
      registerInstruction(now, depth);
  }
  void registerInstruction(Registers &now, int depth) {
    const int r = anyRegister(), x = validRegister(now),
              y = validRegister(now);
    const auto scalar = anyVariable();
    switch (pick(23)) {
    case 20: case 21: case 22:
      if (x != NoReg)
        twoOperands(now, x);
      break;
    case 0: case 1:
      emit(ldi(r, interesting()));
      now.define(r);
      break;
    case 2: case 3: case 4:
      emit(mem(Op::Ld, r, scalar));
      now.loseAddress();
      now.define(r);
      break;
    case 5: case 6:
      if (const int stored = validRegister(now, true); stored != NoReg) {
        emit(mem(Op::St, stored, scalar));
        now.loseAddress();
      }
      break;
    case 7: case 8:
      if (x != NoReg) {
        emit(make(Op::Mov, r, x));
        now.define(r);
      }
      break;
    case 9: case 10: case 11:
      if (x != NoReg) {
        static const Op ops[] = {Op::Add, Op::Sub, Op::And, Op::Or, Op::Xor};
        emit(make(ops[pick(5)], x, y));
        now.define(x);
        now.valid &= ~unsigned(MaskCarry);
      }
      break;
    case 12:
      if (x != NoReg) {
        const bool up = chance(50);
        emit(chance(30) ? adi(x, interesting())
                        : make(up ? Op::Inc : Op::Dec, x));
        now.define(x);
        const Op op = code->back().op;
        if (op == Op::Inc)
          now.valid |= MaskCarry;
        else if (op == Op::Dec)
          now.valid &= ~unsigned(MaskCarry);
      }
      break;
    case 13:
      if (x != NoReg && (now.valid & MaskCarry)) {
        emit(make(chance(50) ? Op::Adc : Op::Sbc, x));
        now.define(x);
        now.valid &= ~unsigned(MaskCarry);
      }
      break;
    case 14:
      if (!pointers.empty() && chance(50)) {
        const int scratch = pick(3) - 1;
        const auto &pointer = pointers[pick(int(pointers.size()))];
        emit(mem(Op::LdPtr, scratch, pointer));
        now.loseAddress();
        now.valid &= ~bit(scratch);
        now.pointee = "?"; // some array, first element
        now.offset = 0;
      } else {
        const auto &array = arrays[pick(int(arrays.size()))];
        now.pointee = array.name;
        now.offset = pick(array.mask + 1);
        emit(ldiAddress(C, Imm::Hi, array.name, now.offset));
        emit(ldiAddress(D, Imm::Lo, array.name, now.offset));
        now.valid &= ~unsigned(MaskCD);
      }
      break;
    case 15: case 16:
      if (now.pointee.empty())
        break;
      if (chance(30) && now.pointee != "?") {
        const auto array = std::find_if(
            arrays.begin(), arrays.end(),
            [&](const Array &a) { return a.name == now.pointee; });
        if (now.offset < array->mask) {
          emit(make(Op::Inc, D));
          emit(make(Op::Adc, C));
          now.valid &= ~unsigned(MaskCarry);
          ++now.offset;
        }
      } else if (x != NoReg && chance(50)) {
        emit(make(Op::StInd, x));
      } else {
        emit(make(Op::LdInd, r));
        now.define(r);
      }
      break;
    case 17:
      if (x != NoReg && depth > 0) {
        const int id = nextId++;
        emit(paired(Op::Push, id, x));
        registers(now, 1 + pick(6), depth - 1);
        emit(paired(Op::Pop, id, r));
        now.define(r);
      }
      break;
    case 18:
      if (depth > 0) {
        const auto end = newLabel();
        const int left = validRegister(now, true),
                  right = validRegister(now, true);
        if (left == NoReg)
          break;
        static const Op ops[] = {Op::Jz, Op::Jnz, Op::Je, Op::Jg, Op::Jl};
        const Op op = ops[pick(5)];
        const bool single = op == Op::Jz || op == Op::Jnz;
        emit(jump(op, end, left, single ? int(NoReg) : right));
        now.loseAddress();
        const unsigned before = now.valid;
        registers(now, 1 + pick(6), depth - 1);
        emit(label(end));
        now.loseAddress();
        now.valid &= before;
      }
      break;
    default:
      if (x != NoReg)
        emit(make(Op::Out, x));
      break;
    }
  }

  // The first operand, in `x`, is moved out of the way for the second one.
  void twoOperands(Registers &now, int x) {
    const int t = pick(4);
    if (t == x)
      return;
    emit(make(Op::Mov, t, x));
    now.define(t);
    switch (pick(4)) {
    case 0:
      emit(ldi(x, interesting()));
      break;
    case 1:
      if (now.pointee.empty())
        return;
      emit(make(Op::LdInd, x));
      break;
    default:
      emit(mem(Op::Ld, x, anyVariable()));
      now.loseAddress();
      break;
    }
    now.define(x);
    if (chance(20))
      registerInstruction(now, 0);
    if (!(now.valid & bit(x)) || !(now.valid & bit(t)))
      return;
    static const Op ops[] = {Op::Add, Op::Sub, Op::And, Op::Or, Op::Xor};
    const bool first = chance(50);
    emit(make(ops[pick(5)], first ? t : x, first ? x : t));
    now.define(first ? t : x);
    now.valid &= ~unsigned(MaskCarry);
    if (chance(60)) { // the other operand is not needed again
      now.valid &= ~bit(first ? x : t);
      if ((first ? x : t) >= C)
        now.pointee.clear();
    }
  }

  // a := the result of some call; false if no function returns one.
  bool callForValue() {
    for (int tries = 0; tries < 4; ++tries) {
      const int g = 1 + pick(int(m.functions.size()) - 1);
      if (m.functions[g].retRegs & MaskA) {
        callFunction(g, true);
        return true;
      }
    }
    return false;
  }
  void callSomething() {
    callFunction(1 + pick(int(m.functions.size()) - 1), false);
  }
  void callFunction(int g, bool forValue) {
    const auto &callee = m.functions[g];
    std::vector<std::pair<std::string, std::string>> arguments;
    for (const auto &parameter : memoryParameters[g]) {
      arguments.push_back({parameter, temporary()});
      if (chance(30))
        emit(ldi(A, interesting()));
      else
        expression(1);
      emit(mem(Op::St, A, arguments.back().second));
    }
    std::string first = temporary();
    if (callee.argRegs & MaskA) {
      expression(2);
      emit(mem(Op::St, A, first));
    }
    const int id = nextId++;
    auto loadArguments = [&] {
      if (callee.argRegs & MaskB)
        emit(chance(30) ? ldi(B, 7) : mem(Op::Ld, B, anyVariable()));
      if (callee.argRegs & MaskA)
        emit(mem(Op::Ld, A, first));
    };
    const bool early = arguments.empty() && chance(50);
    if (early)
      loadArguments();
    emit(paired(Op::FrameSave, id));
    for (const auto &[parameter, value] : arguments) {
      emit(mem(Op::Ld, A, value));
      emit(mem(Op::St, A, parameter));
    }
    if (!early)
      loadArguments();
    emit(call(callee.name));
    emit(paired(Op::FrameRestore, id));
    if (forValue) {
      if ((callee.retRegs & MaskB) && chance(50))
        emit(make(Op::Add, A, B));
      return;
    }
    if (callee.retRegs & MaskA)
      emit(mem(Op::St, A, anyVariable()));
    if (callee.retRegs & MaskB)
      emit(mem(Op::St, B, anyVariable()));
    if (callee.retRegs == 0 && chance(20) && f > 0 && pending == 0 &&
        m.functions[f].retRegs == 0)
      emit(make(Op::Ret));
  }

  // Only calls within a recursion have frames.
  void removeNeedlessFrames() {
    const int n = int(m.functions.size());
    std::vector<std::vector<char>> reaches(n, std::vector<char>(n));
    auto index = [&](const Ins &i) { return std::stoi(i.sym.substr(1)); };
    for (int g = 0; g < n; ++g)
      for (const auto &i : m.functions[g].code)
        if (i.op == Op::Call)
          reaches[g][index(i)] = true;
    for (int k = 0; k < n; ++k)
      for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j)
          if (reaches[i][k] && reaches[k][j])
            reaches[i][j] = true;
    for (int g = 0; g < n; ++g) {
      std::set<int> needless;
      int open = 0;
      for (const auto &i : m.functions[g].code) {
        if (i.op == Op::FrameSave)
          open = i.id;
        if (i.op == Op::Call && !reaches[index(i)][g])
          needless.insert(open);
      }
      auto &c = m.functions[g].code;
      c.erase(std::remove_if(c.begin(), c.end(),
                             [&](const Ins &i) {
                               return (i.op == Op::FrameSave ||
                                       i.op == Op::FrameRestore) &&
                                      needless.count(i.id);
                             }),
              c.end());
    }
  }
};

// ---------------------------------------------------------------------------
// Checks

constexpr long Limit = 60000;

// Empty if optimization preserves the behavior of the module, otherwise what
// went wrong. A module whose behavior depends on garbage is no valid input;
// that sets `valid` to false and tells why.
std::string compare(const Module &before, unsigned seed, bool &valid,
                    Module *optimized = nullptr, unsigned runs = 3,
                    bool mustFinish = false) {
  valid = false;
  if (const auto problem = malformed(before); !problem.empty())
    return problem;
  Result expected;
  try {
    expected = Machine(before, seed).run(Limit);
    for (unsigned k = 1; k < runs; ++k)
      if (!(Machine(before, seed + k).run(Limit) == expected))
        return "depends on garbage";
    if (!expected.finished && mustFinish)
      return "does not finish";
  } catch (const std::runtime_error &e) {
    return e.what();
  }
  valid = true;
  Module after = before;
  try {
    optimize(after);
  } catch (const std::exception &e) {
    return std::string("optimize: ") + e.what();
  }
  if (optimized)
    *optimized = after;
  if (const auto problem = malformed(after); !problem.empty())
    return problem;
  for (const auto &f : after.functions)
    for (const auto &i : f.code)
      if (i.op == Op::FrameSave || i.op == Op::FrameRestore)
        return "frames were not expanded";
  for (unsigned k = 0; k < runs; ++k)
    try {
      auto actual = Machine(after, seed + 10 + k).run(2 * Limit);
      if (!expected.finished) {
        // Out of time: compare as far as both came. The optimized program may
        // well get further.
        const auto length =
            actual.finished ? expected.output.size()
                            : std::min(actual.output.size(),
                                       expected.output.size());
        if (actual.output.substr(0, length) !=
            expected.output.substr(0, length))
          return "different output of an endless program";
        continue;
      }
      if (!(actual == expected))
        return actual.output != expected.output ? "different output"
                                                : "different globals";
    } catch (const std::runtime_error &e) {
      return e.what();
    }
  return {};
}

// Removes instructions as long as the failure remains.
Module reduce(Module m, unsigned seed) {
  auto fails = [&](const Module &candidate) {
    bool valid = false;
    return !compare(candidate, seed, valid, nullptr, 12, true).empty() &&
           valid;
  };
  for (bool changed = true; changed;) {
    changed = false;
    for (std::size_t f = 0; f < m.functions.size(); ++f)
      for (int length = 64; length > 0; length /= 2)
        for (int at = 0; at < int(m.functions[f].code.size());) {
          Module candidate = m;
          auto &code = candidate.functions[f].code;
          const int end = std::min(at + length, int(code.size()));
          std::set<int> ids;
          for (int i = at; i < end; ++i)
            if (code[i].id)
              ids.insert(code[i].id);
          code.erase(code.begin() + at, code.begin() + end);
          code.erase(std::remove_if(
                         code.begin(), code.end(),
                         [&](const Ins &i) { return ids.count(i.id) > 0; }),
                     code.end());
          if (fails(candidate)) {
            m = candidate;
            changed = true;
          } else {
            at += length;
          }
        }
  }
  // Leave out what is no longer mentioned.
  std::string text;
  for (const auto &f : m.functions)
    for (const auto &i : f.code)
      text += dump(i) + "\n";
  m.objects.erase(std::remove_if(m.objects.begin(), m.objects.end(),
                                 [&](const Object &o) {
                                   return text.find(o.name) ==
                                          std::string::npos;
                                 }),
                  m.objects.end());
  return m;
}

int failures = 0;

void report(const std::string &name, const std::string &problem) {
  std::cerr << "FAIL " << name << ": " << problem << '\n';
  ++failures;
}

// ---------------------------------------------------------------------------
// Hand-written cases, in the notation of dump(). Differences: "args=ab" may
// name registers, objects may end with "init 1, 2, <x, >x", and Raw is "raw a,b -> a: text" with
// the registers it uses and defines, and with | between lines.

Module parse(const std::string &source) {
  static const std::map<std::string, Op> ops{
      {"mov", Op::Mov},     {"add", Op::Add},     {"sub", Op::Sub},
      {"and", Op::And},     {"or", Op::Or},       {"xor", Op::Xor},
      {"shr", Op::Shr},     {"inc", Op::Inc},     {"dec", Op::Dec},
      {"adc", Op::Adc},     {"sbc", Op::Sbc},     {"ldi", Op::Ldi},
      {"adi", Op::Adi},     {"ld", Op::Ld},       {"st", Op::St},
      {"ldptr", Op::LdPtr}, {"ldind", Op::LdInd}, {"stind", Op::StInd},
      {"index", Op::Index},
      {"push", Op::Push},   {"pop", Op::Pop},     {"out", Op::Out},
      {"halt", Op::Halt},   {"jmp", Op::Jmp},     {"jz", Op::Jz},
      {"jnz", Op::Jnz},     {"je", Op::Je},       {"jg", Op::Jg},
      {"jl", Op::Jl},       {"call", Op::Call},   {"ret", Op::Ret},
      {"framesave", Op::FrameSave}, {"framerestore", Op::FrameRestore}};
  auto registers = [](const std::string &names) {
    unsigned mask = 0;
    for (char c : names)
      if (c >= 'a' && c <= 'd')
        mask |= bit(c - 'a');
    return mask;
  };
  // "x+3" or "x"
  auto place = [](const std::string &word, std::string &sym, int &off) {
    const auto plus = word.find('+');
    sym = word.substr(0, plus);
    off = plus == std::string::npos ? 0 : std::stoi(word.substr(plus + 1));
  };
  auto address = [&](const std::string &word) {
    Imm imm;
    imm.kind = word[0] == '<' ? Imm::Lo : Imm::Hi;
    place(word.substr(1), imm.sym, imm.value);
    return imm;
  };
  Module m;
  std::istringstream lines(source);
  for (std::string line; std::getline(lines, line);) {
    if (const auto text = line.find("raw "); text != std::string::npos) {
      const auto arrow = line.find("->"), colon = line.find(": ");
      std::string body = line.substr(colon + 2);
      std::replace(body.begin(), body.end(), '|', '\n');
      m.functions.back().code.push_back(
          raw(body, registers(line.substr(text + 4, arrow - text - 4)),
              registers(line.substr(arrow, colon - arrow))));
      continue;
    }
    std::replace(line.begin(), line.end(), ',', ' ');
    std::istringstream words(line);
    std::vector<std::string> w;
    for (std::string word; words >> word;)
      w.push_back(word);
    if (w.empty())
      continue;
    auto option = [&](const std::string &name) -> std::string {
      for (const auto &word : w)
        if (word.compare(0, name.size() + 1, name + "=") == 0)
          return word.substr(name.size() + 1);
      return {};
    };
    auto has = [&](const std::string &word) {
      return std::find(w.begin(), w.end(), word) != w.end();
    };
    if (w[0] == "function") {
      Function f;
      f.name = w.at(1);
      f.argRegs = registers(option("args"));
      f.retRegs = registers(option("ret"));
      f.noInline = has("noinline");
      m.functions.push_back(f);
    } else if (w[0] == "object") {
      const auto size = option("size");
      Object o = object(w.at(1), size.empty() ? 1 : std::stoi(size),
                        option("owner"), has("escaped"), has("pagelocal"));
      o.global = has("global");
      for (auto it = std::find(w.begin(), w.end(), "init");
           it != w.end() && ++it != w.end();) {
        const bool isAddress = (*it)[0] == '<' || (*it)[0] == '>';
        if (isAddress)
          o.addressInit.push_back({int(o.init.size()), address(*it)});
        o.init.push_back(isAddress ? 0 : std::uint8_t(std::stoi(*it)));
      }
      m.objects.push_back(o);
    } else if (w[0][0] == '.') {
      m.functions.back().code.push_back(label(w[0].substr(1)));
    } else {
      Ins i = make(ops.at(w[0]));
      for (std::size_t k = 1; k < w.size(); ++k) {
        const auto &word = w[k];
        if (word.size() == 1 && word[0] >= 'a' && word[0] <= 'd')
          (i.r1 == NoReg ? i.r1 : i.r2) = word[0] - 'a';
        else if (word[0] == '[')
          place(word.substr(1, word.size() - 2), i.sym, i.off);
        else if (word[0] == '#')
          i.id = std::stoi(word.substr(1));
        else if (word[0] == '<' || word[0] == '>')
          i.imm = address(word);
        else if (std::isdigit(static_cast<unsigned char>(word[0])))
          i.imm.value = std::stoi(word);
        else
          i.sym = word;
      }
      m.functions.back().code.push_back(i);
    }
  }
  return m;
}

struct Case {
  const char *name;
  int maximum; // bytes of code (in full forms) and data after optimization
  std::vector<std::string> present, absent; // in the text of the result
  const char *source;
};

const std::vector<Case> cases{
    {"values are not loaded twice", 12, {}, {"ld b"}, R"(
function <entry>
    ld a [g]
    st a [x]
    ld a [x]
    out a
    ld b [x]
    ld a [g]
    add a, b
    out a
    halt
object g global init 7
object x owner=<entry>)"},

    {"constants fold through memory and branches", 5, {}, {"jz", "add"}, R"(
function <entry>
    ldi a, 40
    st a [x]
    ldi b, 2
    ld a [x]
    add a, b
    st a [x]
    ldi b, 42
    ld a [x]
    je a, b yes
    ldi a, 1
    jmp end
.yes
    ld a [x]
.end
    out a
    halt
object x owner=<entry>)"},

    {"operands need no stack", 16, {}, {"push", "pop"}, R"(
function <entry>
    ld a [g]
    push a #1
    ld a [h]
    mov b, a
    pop a #1
    add a, b
    out a
    halt
object g global init 7
object h global init 9)"},

    // The load of the second operand destroys d, whichever register it loads.
    {"a load destroys the address registers", 38, {}, {}, R"(
function <entry>
    ldptr a [p]
    mov a, d
    ld d [g]
    add a, d
    st a [g]
    ldptr a [p]
    ld a [g]
    ldptr b [p]
    mov b, d
    ld d [h]
    sub b, d
    xor a, b
    st a [h]
    halt
object p size=2 global init 3, 4
object g global init 7
object h global init 9)"},

    {"a load destroys the address registers, symmetric branch", 22, {}, {}, R"(
function <entry>
    ldptr a [p]
    mov c, d
    mov a, c
    ld b [g]
    je a, b same
    ldptr a [p]
    mov a, d
    ld d [g]
    xor a, d
    out a
.same
    halt
object p size=2 global init 3, 4
object g global init 7)"},

    {"immediate operands", 14, {"dec a"}, {"ldi", "xor"}, R"(
function <entry>
    ld a [g]
    ldi b, 1
    sub a, b
    out a
    ldi b, 128
    xor a, b
    ldi b, 3
    add a, b
    out a
    halt
object g global init 7)"},

    // dec, inc, sbc: inc sets the carry if the low byte was zero.
    {"a 16-bit decrement keeps its carry", 43, {"inc d", "sbc c"}, {}, R"(
function <entry>
    ldptr a [p]
    dec d
    inc d
    sbc c
    dec d
    out c
    out d
    ldptr a [q]
    dec d
    inc d
    sbc c
    dec d
    out c
    out d
    halt
object p size=2 global init 0, 4
object q size=2 global init 1, 4)"},

    {"address steps cancel", 11, {"ld a [t+2]"}, {"adc", "sbc"}, R"(
function <entry>
    ldi c, >t+1
    ldi d, <t+1
    inc d
    adc c
    inc d
    adc c
    dec d
    inc d
    sbc c
    dec d
    ldind a
    out a
    halt
object t size=3 global init 1, 2, 3)"},

    {"a test of a truth value is a branch", 23, {}, {"ldi a, 0"}, R"(
function <entry>
    ld a [g]
    ld b [h]
    jl a, b yes
    jmp no
.yes
    ldi a, 1
    jmp end
.no
    ldi a, 0
.end
    jz a skip
    ldi a, 65
    out a
.skip
    halt
object g global init 7
object h global init 9)"},

    {"the first test of a loop goes away", 13, {}, {"jmp"}, R"(
function <entry>
    ldi a, 0
    st a [i]
.head
    ld a [i]
    ldi b, 10
    jl a, b body
    jmp end
.body
    ld a [i]
    out a
    ld a [i]
    inc a
    st a [i]
    jmp head
.end
    halt
object i owner=<entry>)"},

    {"loops without effect stay", 11, {"jl"}, {}, R"(
function <entry>
    ldi a, 0
.head
    inc a
    ldi b, 100
    jl a, b head
    halt)"},

    {"equal endings are shared", 50, {"jmp __tail"}, {}, R"(
function <entry>
    ld a [g]
    jz a no
    ld a [h]
    inc a
    st a [k]
    ld b [i]
    add a, b
    st a [i]
    out a
    halt
.no
    ld a [j]
    st a [k]
    ld b [i]
    add a, b
    st a [i]
    out a
    halt
object g global init 7
object h global init 1
object i global init 2
object j global init 3
object k global)"},

    // The jump to the shared ending would destroy the address.
    {"shared endings do not need c:d", 38, {}, {}, R"(
function <entry>
    ld a [g]
    jz a no
    ldi c, >t
    ldi d, <t
    add d, a
    ldi a, 5
    stind a
    jmp end
.no
    ld a [h]
    ldi c, >t
    ldi d, <t+1
    add d, a
    ldi a, 5
    stind a
.end
    halt
object g global init 1
object h global init 2
object t size=4 global pagelocal)"},

    {"stores to globals stay", 16, {"st a [g+0]"}, {}, R"(
function <entry>
    ldi a, 1
    st a [g]
    ldi a, 2
    st a [g]
    halt
object g global)"},

    {"unused functions, arguments and results go", 73, {"args=2 ret=0"},
     {"function unused", "ldi a, 1", "ldi a, 3"}, R"(
function <entry>
    ldi a, 1
    ldi b, 7
    call f
    ldi a, 1
    ldi b, 8
    call f
    ldi a, 1
    ldi b, 9
    call f
    halt
function f args=ab ret=a
    st a [x]
    out b
    ld a [g]
    add b, a
    st b [g]
    out b
    ld a [h]
    xor b, a
    st b [h]
    out b
    ldi a, 3
    ret
function unused
    call f
    ret
object g global init 7
object h global init 9
object x owner=f)"},

    {"a single call is inlined", 10, {}, {"call", "function f"}, R"(
function <entry>
    ld a [g]
    call f
    out a
    halt
function f args=a ret=a
    st a [x]
    ld a [x]
    inc a
    ret
object g global init 7
object x owner=f)"},

    {"a call in tail position is a jump", 50, {"jmp __fn_g"}, {}, R"(
function <entry>
    call f
    call g
    call f
    halt
function f noinline
    ldi a, 1
    out a
    call g
    ret
function g noinline
    ldi a, 2
    out a
    ret)"},

    {"recursion in tail position is a loop", 16, {}, {"call", "push"}, R"(
function <entry>
    ldi a, 5
    call f
    halt
function f args=a
    st a [n]
    jnz a go
    ret
.go
    ld a [n]
    out a
    ld a [n]
    dec a
    framesave #1
    call f
    framerestore #1
    ret
object n owner=f)"},

    {"recursion saves what is needed afterwards", 46, {"push"}, {"[dead"}, R"(
function <entry>
    ldi a, 5
    call f
    out a
    halt
function f args=a ret=a
    st a [n]
    ldi b, 2
    jl a, b one
    ld a [n]
    st a [dead]
    dec a
    framesave #1
    call f
    framerestore #1
    ld b [n]
    add a, b
    ret
.one
    ldi a, 1
    ret
object n owner=f
object dead owner=f)"},

    {"both result registers survive a frame", 91, {"[__stash"}, {}, R"(
function <entry>
    ldi a, 5
    call f
    out a
    out b
    halt
function f args=a ret=ab
    jz a zero
    st a [n]
    inc a
    st a [k]
    ld a [n]
    dec a
    framesave #1
    call f
    framerestore #1
    st a [r]
    ld a [n]
    add b, a
    ld a [k]
    xor b, a
    ld a [n]
    out a
    ld a [r]
    ret
.zero
    ldi a, 9
    ldi b, 4
    ret
object n owner=f
object k owner=f
object r owner=f)"},

    // Without the restore, p would be the constant passed to the inner call.
    {"a frame restores parameters", 95, {}, {}, R"(
function <entry>
    ld a [g]
    st a [p]
    call f
    ld a [g]
    st a [p]
    call f
    halt
function f noinline
    ld a [fuel]
    jnz a go
    ret
.go
    dec a
    st a [fuel]
    framesave #1
    ldi a, 5
    st a [p]
    call f
    framerestore #1
    ld a [p]
    out a
    ret
object g global init 7
object fuel global init 3
object p owner=f)"},

    {"recursion saves large arrays in a loop", 498, {"raw"}, {}, R"(
function <entry>
    ldi a, 3
    call f
    halt
function f args=a
    jnz a go
    ret
.go
    st a [n]
    ldi c, >t+290
    ldi d, <t+290
    stind a
    ldi c, >t
    ldi d, <t
    stind a
    ldi c, >t+255
    ldi d, <t+255
    stind a
    dec a
    framesave #1
    call f
    framerestore #1
    ldi c, >t+290
    ldi d, <t+290
    ldind a
    out a
    ldi c, >t
    ldi d, <t
    ldind a
    out a
    ldi c, >t+255
    ldi d, <t+255
    ldind a
    out a
    ldi c, >t+100
    ldi d, <t+100
    ldind a
    out a
    ldptr a [p]
    ldind a
    out a
    ret
object n owner=f
object t size=300 owner=f escaped
object p size=2 init <t+290, >t+290)"},

    {"locals keep their value between calls", 51, {}, {}, R"(
function <entry>
    call f
    call f
    call f
    halt
function f noinline
    ld a [count]
    inc a
    st a [count]
    out a
    ret
object count owner=f init 65)"},

    {"locals live on the stack", 47, {"push"}, {"[x"}, R"(
function <entry>
    ld a [g]
    st a [x]
    call f
    call f
    ld a [x]
    out a
    halt
function f noinline
    ld a [g]
    inc a
    st a [g]
    ret
object g global init 7
object x owner=<entry>)"},

    // x is needed after one direction of the branch only. The other one may
    // return only if x is not on the stack by then.
    {"early returns leave nothing on the stack", 84, {}, {}, R"(
function <entry>
    call f
    call f
    call f
    halt
function f noinline
    ld a [g]
    st a [x]
    dec a
    st a [g]
    jnz a go
    ret
.go
    call h
    ld b [x]
    out b
    ret
function h noinline
    ldi a, 1
    ldi b, 1
    ret
object g global init 3
object x owner=f)"},

    {"halting may leave something on the stack", 52, {"push"}, {}, R"(
function <entry>
.again
    ld a [g]
    st a [x]
    dec a
    st a [g]
    jnz a go
    halt
.go
    call h
    ld b [x]
    out b
    call h
    jmp again
function h noinline
    ldi a, 1
    ldi b, 1
    ret
object g global init 3
object x owner=<entry>)"},

    {"pointers live on the stack", 102, {"push"}, {"[p"}, R"(
function <entry>
    call next
    ldptr a [q]
    mov a, d
    mov b, c
    st a [p]
    st b [p+1]
    call next
    ldptr a [p]
    ldind a
    out a
    call next
    ldptr a [q]
    ldind a
    out a
    halt
function next noinline
    ldptr a [q]
    inc d
    adc c
    mov a, d
    mov b, c
    st a [q]
    st b [q+1]
    ret
object q size=2 init <t, >t
object t size=6 global init 5, 6, 7, 8, 9, 10
object p size=2 owner=<entry>)"},

    {"the image holds initial values", 56, {}, {"ldi a, 65", "ldi a, <t"},
     R"(
function <entry>
    ldi a, 65
    st a [x]
    ldi a, <t
    st a [p]
    ldi a, >t
    st a [p+1]
.again
    call f
    ldptr a [p]
    ldind b
    inc d
    adc c
    mov a, d
    st a [p]
    mov a, b
    out a
    ld a [x]
    out a
    inc a
    st a [x]
    ldi b, 67
    jl a, b again
    halt
function f noinline
    ret
object t size=2 global pagelocal init 5, 6
object x owner=<entry>
object p size=2 owner=<entry>)"},

    // The inner loop runs twice, so i has to be reset.
    {"only the first store initializes", 60, {"st a [i"}, {}, R"(
function <entry>
.outer
    ldi a, 0
    st a [i]
.inner
    call f
    ld a [i]
    out a
    inc a
    st a [i]
    ldi b, 3
    jl a, b inner
    ld a [g]
    dec a
    st a [g]
    jnz a outer
    halt
function f noinline
    ldi a, 9
    ret
object g global init 2
object i owner=<entry>)"},

    // The second byte of p must not be called p_1, nor like that of p_1.
    {"parts of locals have names of their own", 80, {"[p_1"}, {}, R"(
function <entry>
    ld a [g]
    st a [p+1]
    inc a
    st a [p_1+1]
.again
    call f
    ld a [p+1]
    out a
    inc a
    st a [p+1]
    call f
    ld a [p_1+1]
    out a
    dec a
    st a [p_1+1]
    ldi b, 4
    jg a, b again
    halt
function f noinline
    ret
object g global init 7
object p size=2 owner=<entry>
object p_1 size=2 owner=<entry>)"},

    // The start of the loop in f must not get the label of f_2.
    {"loops are not mistaken for functions", 76, {}, {"call f\n    ret"}, R"(
function <entry>
    ldi a, 3
    call f
    ldi a, 4
    call f_2
    out a
    ldi a, 2
    call f
    halt
function f args=a noinline
    st a [n]
    jnz a go
    ret
.go
    ld a [n]
    call f_2
    out a
    ld a [n]
    dec a
    framesave #1
    call f
    framerestore #1
    ret
function f_2 args=a ret=a noinline
    ldi b, 65
    add a, b
    ret
object n owner=f)"},

    {"an index within a small object needs no carry", 22, {}, {"adc", "shr"}, R"(
function <entry>
    ld a [i]
    ldi c >t
    ldi d <t
    index 8
    ldind a
    out a
    halt
object t size=8 escaped init 1 2 3 4 5 6 7 8
object i global init 5)"},

    // The address may lead anywhere without the mark on index.
    {"an address is not assumed to stay in its object", 60, {"sub c"}, {}, R"(
function <entry>
    ld a [i]
    ldi c >t
    ldi d <t
    index 0
    mov b c
    ldi a >t+20
    je a b x
    halt
.x
    ldi a 65
    out a
    halt
object t size=8 escaped init 1 2 3 4 5 6 7 8
object i global init 20)"},

    {"a long object needs the carry", 426, {"sub c"}, {}, R"(
function <entry>
    ld a [i]
    ldi c >t+200
    ldi d <t+200
    index 0
    ldind a
    out a
    halt
object t size=400 escaped
object i global init 150)"},

    {"a neighbor is one step away", 22, {"inc d"}, {}, R"(
function <entry>
    ld d [i]
    adi d <t
    ldi c >t
    ldind a
    ld d [i]
    adi d <t+1
    ldi c >t
    ldind b
    out a
    out b
    halt
object t size=4 escaped pagelocal init 9 8 7 6
object i global init 2)"},

    // The second addition would be the first one again, but for its carry.
    {"a carry that is needed is not dropped", 310, {}, {}, R"(
function <entry>
    ldi c >t+3
    ldi d <t+3
    ldind a
    out a
    ldptr [p]
    inc d
    adc c
    inc d
    adc c
    ldind a
    out a
    halt
object t size=300 escaped init 1 2 3 4 5 6
object p size=2 escaped init <t+1 >t+1)"},

    {"a comparison is only inverted if an operand is free", 40, {}, {}, R"(
function <entry>
    ld a [g]
    ld b [h]
    je a b x
    jmp y
.x
    out a
    out b
    halt
.y
    out b
    out a
    out b
    halt
object g global init 3
object h global init 5)"},

    {"user code is not changed", 24, {"raw {ldi b\ndb 5\n.loop"}, {}, R"(
function <entry>
    ld a [g]
    raw a -> abcd: ldi b|db 5|.loop|out a|db 0|dec b|:loop|jnz b
    ld a [g]
    out a
    halt
object g global init 65)"},
};

// Runs the cases above and checks what only shows in the text of the result.
void runCases() {
  for (const auto &c : cases) {
    Module module = parse(c.source);
    // Pages are crossed at different places for different seeds.
    for (unsigned seed = 1; seed <= 20; ++seed) {
      bool valid = false;
      Module optimized;
      auto problem = compare(module, seed, valid, &optimized, 3, true);
      if (!valid)
        problem = "invalid test: " + problem;
      const auto text = dump(optimized);
      for (const auto &part : c.present)
        if (problem.empty() && text.find(part) == std::string::npos)
          problem = "missing: " + part;
      for (const auto &part : c.absent)
        if (problem.empty() && text.find(part) != std::string::npos)
          problem = "not expected: " + part;
      if (problem.empty() && bytes(optimized) > c.maximum)
        problem = std::to_string(bytes(optimized)) + " bytes, expected " +
                  std::to_string(c.maximum);
      if (!problem.empty()) {
        report(c.name, problem + "\n" + text);
        break;
      }
    }
  }
}

// Raw code that jumps elsewhere cannot be interpreted here, but what it relies
// on must still be there.
void checkOpenRaw() {
  auto optimized = [](const char *source) {
    Module m = parse(source);
    optimize(m);
    return dump(m);
  };
  auto expect = [](const std::string &name, const std::string &text,
                   const std::vector<std::string> &parts) {
    std::size_t at = 0;
    for (const auto &part : parts) {
      at = text.find(part, at);
      if (at == std::string::npos) {
        report(name, "missing: " + part + "\n" + text);
        return;
      }
    }
  };
  // x is only read behind the label, which only the second fragment reaches.
  expect("jumps between fragments", optimized(R"(
function <entry>
    ldi a, 5
    st a [x]
    ldi b, 6
    jmp over
    raw -> : .back
    ld a [x]
    out a
    out b
    halt
.over
    ldi a, 7
    raw -> cd: :back|jmp
    halt
object x owner=<entry>)"),
         {"ldi a, 5", "st a [x+0]", "ldi b, 6", "raw {.back}", "ld a [x+0]",
          "out a", "out b", "raw {:back"});
  // Called by hand, so nothing is known about its arguments or about who
  // needs its result and its variable.
  expect("functions known to user code", optimized(R"(
function <entry>
    raw -> abcd: .ret|:ret|:__fn_f|jmp
    halt
function f args=a ret=b noinline
    ld b [count]
    add b, a
    st b [count]
    ret
object count owner=f)"),
         {"function f args=1 ret=2 noinline", "add b, a", "st b [count+0]"});
  // The user's carry chain.
  expect("carry between user instructions", optimized(R"(
function <entry>
    ldi a, 200
    ldi b, 100
    add a, b
    ld a [g]
    adc a
    out a
    halt
object g global init 1)"),
         {"ldi a, 200", "ldi b, 100", "add a, b", "adc a"});
}

// Which locals may share a byte. They are changed in loops with calls, so that
// they have to stay in memory.
void checkConflicts() {
  const Module module = parse(R"(
function <entry>
.first
    call f
    ld a [x]
    out a
    inc a
    st a [x]
    ldi b, 70
    jl a, b first
    ld a [g]
    st a [y]
.second
    call f
    ld a [y]
    out a
    dec a
    st a [y]
    jnz a second
    halt
function f noinline
    ld a [g]
    st a [z]
.again
    call h
    ld a [z]
    dec a
    st a [z]
    jnz a again
    ret
function h noinline
    ret
object g global init 7
object x owner=<entry> init 65
object y owner=<entry>
object z owner=f
object unused init 1)");
  bool valid = false;
  Module m;
  const auto problem = compare(module, 1, valid, &m, 3, true);
  if (!problem.empty()) {
    report("conflicts", problem);
    return;
  }
  auto conflict = [&](const std::string &a, const std::string &b) {
    int x = -1, y = -1;
    for (int o = 0; o < int(m.objects.size()); ++o) {
      if (m.objects[o].name == a)
        x = o;
      if (m.objects[o].name == b)
        y = o;
    }
    if (x < 0 || y < 0) {
      report("conflicts", "not in memory any more: " + a + " or " + b);
      return false;
    }
    if (m.conflicts[x].count(y) != m.conflicts[y].count(x))
      report("conflicts", "not symmetric: " + a + " and " + b);
    return m.conflicts[x].count(y) > 0;
  };
  if (conflict("x", "y"))
    report("conflicts", "x is not needed any more when y is set");
  if (!conflict("x", "z") || !conflict("y", "z"))
    report("conflicts", "f overwrites a local of its caller");
  for (const char *local : {"x", "y", "z"})
    if (!conflict("g", local))
      report("conflicts", "a global shares its byte");
  if (dump(m).find("unused") != std::string::npos)
    report("conflicts", "an unused object takes space");
}

void fuzz(int iterations, unsigned firstSeed) {
  long before = 0, after = 0;
  int valid = 0, recursive = 0;
  for (unsigned seed = firstSeed; seed < firstSeed + unsigned(iterations);
       ++seed) {
    const Module module = Generator(seed).run();
    bool isValid = false;
    Module optimized;
    const auto problem = compare(module, seed, isValid, &optimized);
    if (!isValid) {
      if (std::getenv("SHOW_INVALID"))
        std::cerr << "seed " << seed << " is invalid: " << problem << '\n';
      continue;
    }
    ++valid;
    if (!problem.empty()) {
      report("seed " + std::to_string(seed), problem);
      if (failures == 1) {
        const auto small = reduce(module, seed);
        bool ignored = false;
        Module result;
        std::cerr << compare(small, seed, ignored, &result) << '\n'
                  << dump(small) << "=>\n"
                  << dump(result);
      }
      if (failures > 5)
        return;
      continue;
    }
    before += bytes(module);
    after += bytes(optimized);
    for (const auto &f : module.functions)
      for (const auto &i : f.code)
        recursive += i.op == Op::FrameSave;
  }
  std::cout << valid << " of " << iterations << " random programs ran, "
            << recursive << " recursive calls, " << before << " -> " << after
            << " bytes\n";
  if (valid < iterations * 9 / 10)
    report("fuzz", "too many invalid programs");
}

} // namespace

int main(int argc, char **argv) {
  const int iterations = argc > 1 ? std::atoi(argv[1]) : 1000;
  const unsigned seed = argc > 2 ? unsigned(std::atoi(argv[2])) : 1;
  runCases();
  checkOpenRaw();
  checkConflicts();
  fuzz(iterations, seed);
  if (failures == 0)
    std::cout << "All optimizer tests passed.\n";
  return failures != 0;
}
