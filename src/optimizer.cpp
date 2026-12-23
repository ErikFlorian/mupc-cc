// Shrinks the program. The code generator emits straightforward code: it loads
// a variable whenever it is mentioned, stores arguments and reloads them, and
// jumps to jumps. The passes here turn that into what one would write by hand.
//
// There are two kinds of rewrites, and they are kept in separate passes:
//
//  * Forward passes know which locations hold which values and replace an
//    instruction by a cheaper one with the same result. They may start to rely
//    on a value that nothing needed before.
//  * Backward passes know which values are still needed and drop the rest.
//
// A pass of one kind invalidates the facts of the other, so each pass computes
// its facts from scratch. That costs compile time but keeps the passes
// independent of each other.
#include "mupc/ir.hpp"
#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
namespace mupc::ir {
namespace {

using Code = std::vector<Ins>;

// ---------------------------------------------------------------------------
// Instructions

constexpr int CarryBit = 4; // MaskCarry == 1 << CarryBit

Ins make(Op op, int r1 = NoReg, int r2 = NoReg) {
  Ins i{};
  i.op = op;
  i.r1 = r1;
  i.r2 = r2;
  return i;
}
Ins makeImm(Op op, int r1, const Imm &imm) {
  Ins i = make(op, r1);
  i.imm = imm;
  return i;
}
Ins makeSym(Op op, const std::string &sym, int r1 = NoReg, int off = 0) {
  Ins i = make(op, r1);
  i.sym = sym;
  i.off = off;
  return i;
}
Imm constant(int value) { return {Imm::Const, value & 255, {}}; }

// A deleted instruction, until compact() removes it: a label without a name.
Ins nop() { return make(Op::Label); }
bool isNop(const Ins &i) { return i.op == Op::Label && i.sym.empty(); }
bool isLabel(const Ins &i) { return i.op == Op::Label && !i.sym.empty(); }

void compact(Code &code) {
  code.erase(std::remove_if(code.begin(), code.end(), isNop), code.end());
}

bool isAlu(Op op) { // r1 = r1 op r2
  return op == Op::Add || op == Op::Sub || op == Op::And || op == Op::Or ||
         op == Op::Xor || op == Op::Shr;
}
bool isCommutative(Op op) {
  return op == Op::Add || op == Op::And || op == Op::Or || op == Op::Xor;
}
// Instructions that change registers and nothing else, so that they can be
// skipped if nobody needs the result.
bool isPure(Op op) {
  switch (op) {
  case Op::Mov: case Op::Add: case Op::Sub: case Op::And: case Op::Or:
  case Op::Xor: case Op::Shr: case Op::Inc: case Op::Dec: case Op::Adc:
  case Op::Sbc: case Op::Ldi: case Op::Adi: case Op::Ld: case Op::LdPtr:
  case Op::LdInd:
    return true;
  default:
    return false;
  }
}
bool endsFlow(Op op) {
  return op == Op::Jmp || op == Op::Ret || op == Op::Halt;
}
bool isBlockEnd(Op op) { return isBranch(op) || endsFlow(op); }
bool opensPair(Op op) { return op == Op::Push || op == Op::FrameSave; }
bool isPairOp(Op op) {
  return op == Op::Push || op == Op::Pop || op == Op::FrameSave ||
         op == Op::FrameRestore;
}
// Whether the instruction may name any register, or only a and b.
bool registersAllowed(const Ins &i) {
  auto general = [](int r) { return r == A || r == B || r == NoReg; };
  switch (i.op) {
  case Op::St: case Op::LdPtr:
  case Op::Jz: case Op::Jnz: case Op::Je: case Op::Jg: case Op::Jl:
    return general(i.r1) && general(i.r2);
  default:
    return true;
  }
}
// Only changes the operands: a load into another register still destroys c:d.
Ins renamed(Ins i, int from, int to) {
  if (i.r1 == from)
    i.r1 = to;
  if (i.r2 == from)
    i.r2 = to;
  return i;
}

// Whether the instruction reads `r` as an address, where renaming its operands
// has no effect.
bool readsAsAddress(const Ins &i, int r) {
  return (i.op == Op::LdInd || i.op == Op::StInd) && (r == C || r == D);
}

// Expected size. nominalSize() is the worst case; the backend usually gets
// away with loading one half of an address, and leaves out what c:d holds.
int expectedSize(const Ins &i) {
  switch (i.op) {
  case Op::Ld: case Op::St:
    return 3;
  case Op::LdPtr:
    return 8;
  case Op::Call:
    return 9;
  default:
    return nominalSize(i);
  }
}
int expectedSize(const Code &code) {
  int size = 0;
  for (const auto &i : code)
    size += expectedSize(i);
  return size;
}

// Positions of the two halves of every Push/Pop and FrameSave/FrameRestore.
std::map<int, std::pair<int, int>> findPairs(const Code &code) {
  std::map<int, std::pair<int, int>> pairs;
  for (int i = 0; i < int(code.size()); ++i)
    if (isPairOp(code[i].op)) {
      auto &p = pairs.emplace(code[i].id, std::make_pair(-1, -1)).first->second;
      (opensPair(code[i].op) ? p.first : p.second) = i;
    }
  return pairs;
}

// Whether every pair with one half in [from, to) has the other half there too.
bool isBalanced(const Code &code, int from, int to) {
  std::unordered_set<int> open;
  for (int i = from; i < to; ++i)
    if (isPairOp(code[i].op) && !open.insert(code[i].id).second)
      open.erase(code[i].id);
  return open.empty();
}

// ---------------------------------------------------------------------------
// Sets of small integers

class Bits {
  std::vector<std::uint64_t> words;

public:
  explicit Bits(std::size_t size = 0) : words((size + 63) / 64) {}
  bool test(int i) const { return words[i >> 6] >> (i & 63) & 1; }
  void set(int i) { words[i >> 6] |= std::uint64_t(1) << (i & 63); }
  void reset(int i) { words[i >> 6] &= ~(std::uint64_t(1) << (i & 63)); }
  bool merge(const Bits &o) { // returns whether anything was added
    std::uint64_t added = 0;
    for (std::size_t i = 0; i < words.size(); ++i) {
      added |= o.words[i] & ~words[i];
      words[i] |= o.words[i];
    }
    return added != 0;
  }
  void subtract(const Bits &o) {
    for (std::size_t i = 0; i < words.size(); ++i)
      words[i] &= ~o.words[i];
  }
  void intersect(const Bits &o) {
    for (std::size_t i = 0; i < words.size(); ++i)
      words[i] &= o.words[i];
  }
  bool any() const {
    return std::any_of(words.begin(), words.end(),
                       [](std::uint64_t w) { return w != 0; });
  }
};

// ---------------------------------------------------------------------------
// User-written assembly

struct RawInfo {
  std::vector<std::string> defined, names; // labels; all symbols referenced
  bool jumps = false;  // contains a jump, or bytes that could be one
  bool stack = false;  // may use the hardware stack
  bool closed = false; // its jumps stay inside the fragment
};

RawInfo parseRaw(const std::string &text) {
  static const std::unordered_set<std::string> jumps{
      "jmp", "jz", "jnz", "jc", "je", "jg", "jl", "sjm"};
  static const std::unordered_set<std::string> payload{"ldi", "adi", "in",
                                                       "out"};
  const auto fragment = inspect(text);
  RawInfo info;
  info.defined = fragment.defined;
  info.names = fragment.referenced;
  int size = 4 * int(fragment.referenced.size());
  for (const auto &name : fragment.mnemonics) {
    size += payload.count(name) ? 2 : 1;
    info.jumps = info.jumps || jumps.count(name);
    info.stack = info.stack || name == "push" || name == "pop" || name == "mst";
  }
  // Data may be executed, so it may be anything.
  if (assembledSize(text) != size)
    info.jumps = info.stack = true;
  const auto isDefined = [&](const std::string &name) {
    return std::count(info.defined.begin(), info.defined.end(), name) > 0;
  };
  info.closed = !info.names.empty() &&
                std::all_of(info.names.begin(), info.names.end(), isDefined);
  // "db <label+1" is an address too. A match inside a string or comment only
  // makes the result more careful.
  for (std::size_t i = 0; i < text.size(); ++i)
    if (text[i] == '<' || text[i] == '>') {
      std::size_t end = i + 1;
      while (end < text.size() &&
             (std::isalnum(static_cast<unsigned char>(text[end])) ||
              text[end] == '_'))
        ++end;
      info.names.push_back(text.substr(i + 1, end - i - 1));
    }
  return info;
}

// ---------------------------------------------------------------------------
// Control flow graph

struct Block {
  int begin = 0, end = 0;
  int taken = -1, fall = -1; // successors by block index
  bool runsOff = false;      // may run past the end of the function
};

struct Flow {
  std::vector<Block> blocks;
  std::unordered_map<std::string, int> labels; // block by label

  template <class F> void eachNext(int b, F f) const {
    if (blocks[b].taken >= 0)
      f(blocks[b].taken);
    if (blocks[b].fall >= 0)
      f(blocks[b].fall);
  }
};

// One byte of RAM that some instruction names.
struct Cell {
  int object = -1; // index in Module::objects, or -1 if unknown
  int off = 0;
  bool tracked = false;   // liveness is known: a local that is only accessed
                          // by name
  bool aliasable = false; // may be accessed through pointers or by Raw
};

// What a function and everything it calls may write.
struct Effects {
  Bits cells;
  bool pointers = false;   // stores through pointers, or Raw that may
  bool everything = false; // leaves the function in ways that are not followed
};

// Facts about the whole module that stay true (if pessimistic) while passes
// remove code from it.
struct Summary {
  std::vector<Cell> cells;
  std::unordered_map<std::uint64_t, int> cellIndex;
  std::vector<Effects> effects; // by function
  Bits written;                 // cells written anywhere
};

struct Live {
  unsigned regs = 0;
  Bits cells;
};

// ---------------------------------------------------------------------------
// The module with its indexes

class Program {
public:
  Module &m;

  explicit Program(Module &module) : m(module) {
    names.insert("__entry"); // the backend's label for the first function
    for (const auto &o : m.objects)
      names.insert(o.name);
    for (const auto &f : m.functions) {
      names.insert("__fn_" + f.name);
      for (const auto &i : f.code) {
        nextId = std::max(nextId, i.id + 1);
        if (i.op == Op::Label)
          names.insert(i.sym);
        if (i.op == Op::Raw)
          addRaw(i);
      }
    }
    // A goto to a label inside Raw enters it like a jump from other Raw.
    for (const auto &f : m.functions)
      for (const auto &i : f.code)
        if (isBranch(i.op) && rawDefinitions.count(i.sym))
          rawNames[i.sym].insert("");
    refresh();
    findCycles();
  }
  // A copy to try something out on.
  Program(const Program &other, Module &module) : m(module) {
    nextId = other.nextId;
    names = other.names;
    rawInfo = other.rawInfo;
    rawNames = other.rawNames;
    rawDefinitions = other.rawDefinitions;
    openJumps = other.openJumps;
    cycles = other.cycles;
    refresh();
  }

  // Takes over the result of a successful trial.
  void adopt(const Program &trial) {
    nextId = trial.nextId;
    names = trial.names;
    m = trial.m;
    refresh();
  }

  // Call after functions or objects were added or removed.
  void refresh() {
    functionIndex.clear();
    for (std::size_t f = 1; f < m.functions.size(); ++f)
      functionIndex[m.functions[f].name] = int(f);
    objectIndex.clear();
    for (std::size_t o = 0; o < m.objects.size(); ++o)
      objectIndex[m.objects[o].name] = int(o);
  }

  int newId() { return nextId++; }
  // Every name made here has to come from this function. The assembly has a
  // single name space for labels, functions, objects and the names in Raw, and
  // names of the source may look like names made here: a program can have both
  // f and f_2, or p and p_1. A name stays taken when its owner is gone.
  std::string newName(const std::string &like) {
    auto name = like;
    for (int n = 2; !names.insert(name).second; ++n)
      name = like + "_" + std::to_string(n);
    return name;
  }

  int symbol(const std::string &name) {
    const auto [at, added] = symbols.emplace(name, int(symbolNames.size()));
    if (added)
      symbolNames.push_back(name);
    return at->second;
  }
  const std::string &symbolName(int symbol) const { return symbolNames[symbol]; }

  int object(const std::string &name) const {
    const auto at = objectIndex.find(name);
    return at == objectIndex.end() ? -1 : at->second;
  }
  int function(const std::string &name) const {
    const auto at = functionIndex.find(name);
    return at == functionIndex.end() ? -1 : at->second;
  }
  // The function a tail call jumps to, or -1 for any other instruction.
  int tailCallee(const Ins &i) const {
    return i.op == Op::Jmp && i.sym.compare(0, 5, "__fn_") == 0
               ? function(i.sym.substr(5))
               : -1;
  }
  // The function that a Call or a tail call transfers to, or -1.
  int callee(const Ins &i) const {
    return i.op == Op::Call ? function(i.sym) : tailCallee(i);
  }

  // ---- Registers

  // Like uses() and defs(), but aware of tail calls.
  unsigned used(const Ins &i, const Function &f) const {
    const int g = tailCallee(i);
    return g >= 0 ? m.functions[g].argRegs : uses(i, f, m);
  }
  unsigned defined(const Ins &i, const Function &f) const {
    return defs(i, f, m);
  }
  // Instructions whose registers are fixed by the ABI, by the user or by
  // definition.
  bool hasFixedRegisters(const Ins &i) const {
    return i.op == Op::Call || i.op == Op::Raw || i.op == Op::Ret ||
           i.op == Op::Index || tailCallee(i) >= 0;
  }

  // ---- Objects within a page
  //
  // The high byte of a pointer never changes while it moves over an object
  // that does not cross a page. Any object of up to 255 bytes can be placed
  // like that. Facts rely on it freely; whoever changes code because of them
  // has to make it true.

  bool canBePageLocal(int o) const {
    return o >= 0 && (m.objects[o].pageLocal || m.objects[o].size <= 255);
  }
  void assumePageLocal(int o) { assumed.insert(o); }
  void forgetAssumptions() { assumed.clear(); }
  void enforceAssumptions() {
    for (const int o : assumed)
      m.objects[o].pageLocal = true;
    assumed.clear();
  }

  // ---- Raw

  // Raw that control may leave or enter in ways the flow graph does not show.
  bool isJumper(const Ins &i) const {
    const auto &info = rawInfo.at(i.text);
    return info.jumps && (!info.closed || (i.uses & MaskCD));
  }
  bool isEntry(const Ins &i) const {
    const auto &info = rawInfo.at(i.text);
    if (info.defined.empty())
      return false;
    return openJumps ||
           std::any_of(info.defined.begin(), info.defined.end(),
                       [&](const std::string &label) {
                         const auto at = rawNames.find(label);
                         return at != rawNames.end() &&
                                (at->second.size() > 1 ||
                                 !at->second.count(i.text));
                       });
  }
  const RawInfo &raw(const Ins &i) const { return rawInfo.at(i.text); }
  bool isNamedByRaw(const std::string &name) const {
    return rawNames.count(name) > 0;
  }
  bool isOpenRaw(const Ins &i) const {
    return i.op == Op::Raw && (isEntry(i) || isJumper(i));
  }
  bool hasOpenRaw(int f) const {
    return std::any_of(m.functions[f].code.begin(), m.functions[f].code.end(),
                       [&](const Ins &i) { return isOpenRaw(i); });
  }
  // A label of the code generator that Raw knows the address of.
  bool isAddressTaken(const std::string &label) const {
    return isNamedByRaw(label) && !rawDefinitions.count(label);
  }
  // Called by, or jumped to from, places the call graph does not show.
  bool isExposed(int f) const {
    if (rawNames.count("__fn_" + m.functions[f].name))
      return true;
    return std::any_of(m.functions[f].code.begin(), m.functions[f].code.end(),
                       [&](const Ins &i) {
                         return i.op == Op::Raw && isEntry(i);
                       });
  }
  void addRaw(const Ins &i) {
    if (!rawInfo.count(i.text)) {
      const auto info = parseRaw(i.text);
      for (const auto &name : info.names)
        rawNames[name].insert(i.text);
      rawDefinitions.insert(info.defined.begin(), info.defined.end());
      names.insert(info.names.begin(), info.names.end());
      names.insert(info.defined.begin(), info.defined.end());
      rawInfo[i.text] = info;
    }
    openJumps = openJumps || isJumper(i);
  }

  // ---- Recursion

  bool inSameCycle(const std::string &f, const std::string &g) const {
    const auto a = cycles.find(f), b = cycles.find(g);
    return a != cycles.end() && b != cycles.end() && a->second == b->second;
  }

  // Strongly connected components of the call graph: component by function,
  // -1 for a function that cannot call itself.
  std::vector<int> components() const {
    const int n = int(m.functions.size());
    std::vector<std::vector<int>> calls(n);
    std::vector<char> selfCall(n);
    for (int f = 0; f < n; ++f)
      for (const auto &i : m.functions[f].code)
        if (const int g = callee(i); g >= 0) {
          calls[f].push_back(g);
          selfCall[f] = selfCall[f] || f == g;
        }
    std::vector<int> order(n, -1), low(n), component(n, -1), stack;
    std::vector<char> onStack(n);
    int counter = 0;
    std::function<void(int)> visit = [&](int f) {
      order[f] = low[f] = counter++;
      stack.push_back(f);
      onStack[f] = true;
      for (int g : calls[f]) {
        if (order[g] < 0) {
          visit(g);
          low[f] = std::min(low[f], low[g]);
        } else if (onStack[g]) {
          low[f] = std::min(low[f], order[g]);
        }
      }
      if (low[f] != order[f])
        return;
      const bool alone = stack.back() == f;
      for (int g = -1; g != f;) {
        g = stack.back();
        stack.pop_back();
        onStack[g] = false;
        component[g] = alone && !selfCall[f] ? -1 : f;
      }
    };
    for (int f = 0; f < n; ++f)
      if (order[f] < 0)
        visit(f);
    return component;
  }

  // ---- Flow and registers

  Flow flow(const Code &code) const {
    Flow flow;
    const int n = int(code.size());
    for (int i = 0; i < n;) {
      const int b = int(flow.blocks.size());
      Block block;
      block.begin = i;
      while (i < n && code[i].op == Op::Label)
        flow.labels[code[i++].sym] = b;
      bool first = true;
      for (; i < n && code[i].op != Op::Label; ++i) {
        // goto may name a label that Raw defines.
        if (code[i].op == Op::Raw && !raw(code[i]).defined.empty()) {
          if (!first)
            break;
          for (const auto &label : raw(code[i]).defined)
            flow.labels[label] = b;
        }
        first = false;
        if (isBlockEnd(code[i].op)) {
          ++i;
          break;
        }
      }
      block.end = i;
      flow.blocks.push_back(block);
    }
    for (int b = 0; b < int(flow.blocks.size()); ++b) {
      auto &block = flow.blocks[b];
      const auto &last = code[block.end - 1];
      if (isBranch(last.op) && tailCallee(last) < 0) {
        const auto at = flow.labels.find(last.sym);
        if (at != flow.labels.end())
          block.taken = at->second;
      }
      if (!endsFlow(last.op)) {
        block.fall = block.end < n ? b + 1 : -1;
        block.runsOff = block.end >= n;
      }
    }
    return flow;
  }

  // Liveness of registers and carry across one instruction. Independent of
  // memory, because calls only pass registers named by argRegs and retRegs.
  unsigned regsBefore(const Ins &i, const Function &f, unsigned after) const {
    if (i.op == Op::Raw) {
      if (isJumper(i))
        return MaskAll;
      if (isEntry(i)) // may be entered behind the definitions
        return after | i.uses;
    }
    if (tailCallee(i) >= 0)
      return used(i, f);
    return (after & ~defined(i, f)) | used(i, f);
  }
  static unsigned regsAfterEnd(const Block &block) {
    return block.runsOff ? unsigned(MaskAll) : 0u;
  }

  // Registers live after each instruction.
  std::vector<unsigned> liveRegs(const Function &f) const {
    const auto graph = flow(f.code);
    std::vector<unsigned> in(graph.blocks.size());
    std::vector<unsigned> after(f.code.size());
    for (bool changed = true; changed;) {
      changed = false;
      for (int b = int(graph.blocks.size()); b-- > 0;) {
        const auto &block = graph.blocks[b];
        unsigned live = regsAfterEnd(block);
        graph.eachNext(b, [&](int next) { live |= in[next]; });
        for (int i = block.end; i-- > block.begin;) {
          after[i] = live;
          live = regsBefore(f.code[i], f, live);
        }
        changed = changed || live != in[b];
        in[b] = live;
      }
    }
    return after;
  }

  // ---- Memory

  static std::uint64_t cellKey(int symbol, int off) {
    return std::uint64_t(symbol) << 16 | (off & 65535);
  }
  int cell(const Summary &s, const std::string &sym, int off) {
    const auto at = s.cellIndex.find(cellKey(symbol(sym), off));
    return at == s.cellIndex.end() ? -1 : at->second;
  }
  static bool isTracked(const Object &o) {
    return !o.global && !o.escaped && !o.owner.empty();
  }

  Summary summarize() {
    Summary s;
    auto add = [&](const std::string &sym, int off) {
      const auto added = s.cellIndex.emplace(cellKey(symbol(sym), off),
                                             int(s.cells.size()));
      if (!added.second)
        return;
      Cell cell;
      cell.object = object(sym);
      cell.off = off & 65535;
      cell.aliasable = cell.object < 0 || m.objects[cell.object].global ||
                       m.objects[cell.object].escaped;
      cell.tracked = cell.object >= 0 && isTracked(m.objects[cell.object]);
      s.cells.push_back(cell);
    };
    for (const auto &f : m.functions)
      for (const auto &i : f.code)
        if (i.op == Op::Ld || i.op == Op::St || i.op == Op::LdPtr) {
          add(i.sym, i.off);
          if (i.op == Op::LdPtr)
            add(i.sym, i.off + 1);
        }
    const std::size_t n = m.functions.size();
    s.written = Bits(s.cells.size());
    s.effects.assign(n, {Bits(s.cells.size())});
    for (std::size_t f = 0; f < n; ++f) {
      auto &e = s.effects[f];
      for (const auto &i : m.functions[f].code) {
        if (i.op == Op::St)
          e.cells.set(cell(s, i.sym, i.off));
        if (i.op == Op::StInd || (i.op == Op::Raw && i.touchesMemory))
          e.pointers = true;
        if (i.op == Op::Raw && isJumper(i))
          e.everything = true;
      }
      s.written.merge(e.cells);
    }
    for (bool changed = true; changed;) {
      changed = false;
      for (std::size_t f = n; f-- > 0;)
        for (const auto &i : m.functions[f].code)
          if (const int g = callee(i); g >= 0) {
            auto &e = s.effects[f];
            const auto &o = s.effects[g];
            changed |= e.cells.merge(o.cells);
            changed |= (o.pointers && !e.pointers) ||
                       (o.everything && !e.everything);
            e.pointers = e.pointers || o.pointers;
            e.everything = e.everything || o.everything;
          }
    }
    return s;
  }

  // The value a byte of the image starts with.
  static Imm initialValue(const Object &o, int off) {
    for (const auto &[at, imm] : o.addressInit)
      if (at == off)
        return imm;
    return constant(off < int(o.init.size()) ? o.init[off] : 0);
  }

private:
  int nextId = 1;
  std::set<int> assumed; // objects that are expected to become page-local
  std::unordered_set<std::string> names; // all that are or were in use
  std::unordered_map<std::string, RawInfo> rawInfo; // by text
  std::map<std::string, std::set<std::string>> rawNames; // texts by symbol
  std::set<std::string> rawDefinitions;
  bool openJumps = false; // some Raw is a jumper
  std::unordered_map<std::string, int> functionIndex, objectIndex, symbols;
  std::vector<std::string> symbolNames{1}; // 0 stands for no symbol
  // Recursion in the program as written, by function name. Inlining and tail
  // calls change the call graph, but not whose locals a call may overwrite.
  std::unordered_map<std::string, int> cycles;

  void findCycles() {
    const auto component = components();
    for (std::size_t f = 0; f < component.size(); ++f)
      if (component[f] >= 0)
        cycles[m.functions[f].name] = component[f];
  }
};

// ---------------------------------------------------------------------------
// Which registers and bytes of locals are needed later
//
// A local that is not accessed through pointers is live like a register, but
// across functions: a callee's local that is read before it is written keeps
// its value from the previous call. The analysis distinguishes the callers of
// a function: first it finds what each function may read of the values present
// on entry (`needs`), then what is live when it returns (`exits`).

class Liveness {
public:
  Liveness(Program &program, const Summary &summary) : p(program), s(summary) {
    const std::size_t n = p.m.functions.size(), cells = s.cells.size();
    all = Bits(cells);
    for (std::size_t c = 0; c < cells; ++c)
      if (s.cells[c].tracked)
        all.set(int(c));
    needs.assign(n, Bits(cells));
    exits.assign(n, Bits(cells));
    for (std::size_t f = 0; f < n; ++f) {
      flows.push_back(p.flow(p.m.functions[f].code));
      exposed.push_back(p.isExposed(int(f)));
    }
    solve(true);
    for (std::size_t f = 0; f < n; ++f)
      if (exposed[f])
        exits[f] = all;
    solve(false);
  }

  const Flow &flow(int f) const { return flows[f]; }

  // Calls visit(i, live after i) backwards for each instruction. visit returns
  // whether the instruction stays; what it needs is only counted if it does.
  template <class Visit> void walk(int f, Visit visit) {
    for (int b = int(flows[f].blocks.size()); b-- > 0;) {
      Live live = atEnd(f, b);
      const auto &block = flows[f].blocks[b];
      for (int i = block.end; i-- > block.begin;)
        if (visit(i, live))
          step(f, p.m.functions[f].code[i], live);
    }
  }
  const Live &atStart(int f, int b) const { return in[f][b]; }
  // Cells that a FrameRestore must put back.
  const Bits &savedBy(int id) { return saved.at(id); }
  // Cells of locals that a call within the recursion of `f` may overwrite.
  Bits recursiveCells(int f) const {
    Bits cells(s.cells.size());
    for (std::size_t c = 0; c < s.cells.size(); ++c)
      if (s.cells[c].tracked &&
          p.inSameCycle(p.m.functions[f].name,
                        p.m.objects[s.cells[c].object].owner))
        cells.set(int(c));
    return cells;
  }

private:
  Program &p;
  const Summary &s;
  Bits all; // tracked cells
  std::vector<Flow> flows;
  std::vector<char> exposed;
  std::vector<Bits> needs, exits;     // by function
  std::vector<std::vector<Live>> in;  // by function and block
  std::map<int, Bits> saved;          // by FrameSave id
  std::map<int, Bits> recursive;      // by function, computed on demand
  bool changed = false;
  bool entryOnly = false; // computing `needs`

  Live atEnd(int f, int b) const {
    const auto &block = flows[f].blocks[b];
    Live live{Program::regsAfterEnd(block), Bits(s.cells.size())};
    if (block.runsOff)
      live.cells = all;
    flows[f].eachNext(b, [&](int next) {
      live.regs |= in[f][next].regs;
      live.cells.merge(in[f][next].cells);
    });
    return live;
  }

  void step(int f, const Ins &i, Live &live) {
    live.regs = p.regsBefore(i, p.m.functions[f], live.regs);
    switch (i.op) {
    case Op::St: {
      const int c = p.cell(s, i.sym, i.off);
      if (c >= 0 && s.cells[c].tracked)
        live.cells.reset(c);
      break;
    }
    case Op::Ld: case Op::LdPtr:
      for (int k = 0; k <= (i.op == Op::LdPtr); ++k) {
        const int c = p.cell(s, i.sym, i.off + k);
        if (c >= 0 && s.cells[c].tracked)
          live.cells.set(c);
      }
      break;
    case Op::Call:
      if (const int g = p.callee(i); g >= 0) {
        if (!entryOnly)
          changed |= exits[g].merge(live.cells);
        live.cells.merge(needs[g]);
      }
      break;
    case Op::Jmp:
      if (const int g = p.tailCallee(i); g >= 0) {
        if (!entryOnly)
          changed |= exits[g].merge(exits[f]);
        live.cells = exits[f];
        live.cells.merge(needs[g]);
      }
      break;
    case Op::Ret:
      live.cells = exits[f];
      break;
    case Op::Halt:
      live.cells = Bits(s.cells.size());
      break;
    case Op::FrameRestore: {
      auto own = recursive.find(f);
      if (own == recursive.end())
        own = recursive.emplace(f, recursiveCells(f)).first;
      Bits restored = live.cells;
      restored.intersect(own->second);
      changed |= saved.emplace(i.id, Bits(s.cells.size()))
                     .first->second.merge(restored);
      live.cells.subtract(own->second);
      break;
    }
    case Op::FrameSave:
      if (const auto at = saved.find(i.id); at != saved.end())
        live.cells.merge(at->second);
      break;
    case Op::Raw:
      if (p.isJumper(i))
        live.cells = all;
      break;
    default:
      break;
    }
  }

  // For `needs`, exits stay empty, so whatever is live on entry is read by the
  // function itself or by something it calls.
  void solve(bool computeNeeds) {
    entryOnly = computeNeeds;
    const int n = int(p.m.functions.size());
    in.assign(n, {});
    saved.clear();
    for (int f = 0; f < n; ++f)
      in[f].assign(flows[f].blocks.size(), {0, Bits(s.cells.size())});
    do {
      changed = false;
      for (int k = 0; k < n; ++k) {
        const int f = entryOnly ? n - 1 - k : k;
        for (int b = int(flows[f].blocks.size()); b-- > 0;) {
          Live live = atEnd(f, b);
          const auto &block = flows[f].blocks[b];
          for (int i = block.end; i-- > block.begin;)
            step(f, p.m.functions[f].code[i], live);
          changed |= in[f][b].cells.merge(live.cells);
          changed |= (live.regs & ~in[f][b].regs) != 0;
          in[f][b].regs |= live.regs;
        }
        if (entryOnly && !in[f].empty())
          changed |= needs[f].merge(in[f][0].cells);
      }
    } while (changed);
  }
};

// ---------------------------------------------------------------------------
// Which locations hold which values
//
// A state maps every location (registers, carry, the cells the function names,
// and the hardware stack slot of every Push) to a value. Two locations with
// the same value hold the same byte.
//
// Most values are sums of up to three parts, modulo 256: an unknown byte, the
// low byte of a symbol's address, and a constant. That way a[i] and a[i+1]
// are known to be neighbors although i is unknown. Unknown bytes are numbered;
// the numbers mean nothing outside of one state.

using Value = std::int64_t;
using State = std::vector<Value>;

struct Sum {
  int unknown = 0;  // number of an unknown byte, or 0
  int symbol = 0;   // number of a symbol, or 0
  int constant = 0; // of 16 bits if there is only a symbol: an exact address
};

class Facts {
public:
  // `entry` lists what holds at every call of the function.
  using Entry = std::map<std::uint64_t, Value>; // by entryKey()

  Facts(Program &program, const Summary &summary, int function,
        const Entry &entry)
      : p(program), s(summary), f(function), code(p.m.functions[f].code),
        graph(p.flow(code)) {
    locations = CarryBit + 1;
    for (const auto &i : code) {
      if (i.op == Op::Ld || i.op == Op::St || i.op == Op::LdPtr)
        for (int k = 0; k <= (i.op == Op::LdPtr); ++k)
          if (const int c = p.cell(s, i.sym, i.off + k); c >= 0)
            if (cellLocations.emplace(c, locations).second)
              ++locations;
      if (i.op == Op::Push)
        slots[i.id] = locations++;
    }
    solve(entry);
  }

  const Flow &flow() const { return graph; }
  bool isReached(int block) const { return !in[block].empty(); }
  State at(int block) {
    nextUnknown = locations + 1;
    calculated.clear();
    return in[block];
  }
  // Location of what a Push saves, or -1 if the Push cannot be reached.
  int slot(int id) const {
    const auto at = slots.find(id);
    return at == slots.end() ? -1 : at->second;
  }
  // Location of a cell, or -1 if there is none.
  int cell(const std::string &sym, int off) const {
    const auto at = cellLocations.find(p.cell(s, sym, off));
    return at == cellLocations.end() ? -1 : at->second;
  }

  // ---- Values

  // Known at compile time, at least up to layout.
  static bool isKnown(Value v) { return !isSum(v) || !parts(v).unknown; }
  static bool isConstant(Value v) { return v >= 0 && v < 256; }
  static bool isByte(Value v, int byte) { return v == byte; }

  Value valueOf(const Imm &imm) const {
    if (imm.kind == Imm::Const)
      return byte(imm.value);
    const int symbol = p.symbol(imm.sym);
    return imm.kind == Imm::Lo ? sum(0, symbol, imm.value)
                               : high(symbol, imm.value);
  }
  // Whether the value can be written as an immediate operand.
  static bool isImmediate(Value v) {
    return isKnown(v) && (isSum(v) || kindOf(v) == High);
  }
  Imm immediate(Value v) const {
    if (isConstant(v))
      return constant(int(v));
    return {isSum(v) ? Imm::Lo : Imm::Hi, offsetOf(v),
            p.symbolName(symbolOf(v))};
  }
  // The constant k with x + k == y, if that is certain.
  static std::optional<int> distance(Value x, Value y) {
    if (!isSum(x) || !isSum(y))
      return x == y ? std::optional<int>(0) : std::nullopt;
    const Sum a = parts(x), b = parts(y);
    if (a.unknown != b.unknown || a.symbol != b.symbol)
      return std::nullopt;
    return (b.constant - a.constant) & 255;
  }

  // If c:d hold the address of a byte of a known object, sets sym and off.
  bool pointee(const State &st, std::string &sym, int &off) const {
    if (!isHigh(st[C]) || !isKnown(st[D]) || !isSum(st[D]) ||
        symbolOf(st[C]) != symbolOf(st[D]))
      return false;
    sym = p.symbolName(symbolOf(st[D]));
    off = offsetOf(st[D]);
    const int o = p.object(sym);
    if (o < 0)
      return false;
    const auto &object = p.m.objects[o];
    if (object.pageLocal)
      off &= 255;
    return off < object.size &&
           (object.pageLocal || offsetOf(st[C]) == off);
  }
  // Adding 254 to the address byte of x[5] leads to x[3].
  Value inObject(Value v) const {
    if (!isKnown(v) || !symbolOf(v))
      return v;
    const int o = p.object(p.symbolName(symbolOf(v)));
    const int off = offsetOf(v) - 256;
    return p.canBePageLocal(o) && off >= 0 && off <= p.m.objects[o].size
               ? sum(0, symbolOf(v), off)
               : v;
  }
  bool isWithin(int o, int off) const {
    return off >= 0 && off <= p.m.objects[o].size;
  }
  // The object c:d points into (or to the end of), if adding to d alone leads
  // from any byte of it to any other. Otherwise -1.
  int pageOf(const State &st) const {
    if (!isHigh(st[C]) || !isSum(st[D]) || symbolOf(st[C]) != symbolOf(st[D]))
      return -1;
    const int o = p.object(p.symbolName(symbolOf(st[D])));
    if (!p.canBePageLocal(o) || !isWithin(o, offsetOf(st[C])) ||
        (isKnown(st[D]) && !isWithin(o, offsetOf(st[D]))))
      return -1;
    p.assumePageLocal(o);
    return o;
  }
  // The low half of the address in c:d, if that is known up to layout.
  std::optional<Imm> addressIn(const State &st) const {
    if (!isHigh(st[C]) || !isKnown(st[D]) || !isSum(st[D]) ||
        symbolOf(st[C]) != symbolOf(st[D]) ||
        offsetOf(st[C]) != offsetOf(st[D]))
      return std::nullopt;
    return immediate(st[D]);
  }
  // What Index adds to c:d, if that is known.
  static std::optional<int> indexOf(const State &st, const Ins &i) {
    const int how = i.imm.value;
    if (!isConstant(st[A]) || ((how & IndexWord) && !isConstant(st[B])))
      return std::nullopt;
    int index = int(st[A]);
    if (how & IndexWord)
      index = std::int16_t(index | int(st[B]) << 8);
    else if (how & IndexSigned)
      index = std::int8_t(index);
    return how & IndexDown ? -index : index;
  }

  // The result of x op y, if it can be expressed by the operands.
  std::optional<Value> evaluate(Op op, Value x, Value y) const {
    if (isConstant(x) && isConstant(y)) {
      const int a = int(x), b = int(y);
      switch (op) {
      case Op::Add: return byte(a + b);
      case Op::Sub: return byte(a - b);
      case Op::And: return byte(a & b);
      case Op::Or: return byte(a | b);
      case Op::Xor: return byte(a ^ b);
      case Op::Shr:
        if (b < 8)
          return byte(std::int8_t(a) >> b);
        return std::nullopt;
      default: return std::nullopt;
      }
    }
    if (x == y) {
      if (op == Op::Sub || op == Op::Xor)
        return byte(0);
      if (op == Op::And || op == Op::Or)
        return x;
    }
    if (isByte(y, 0))
      return op == Op::And ? byte(0) : x;
    if (isByte(x, 0) && op != Op::Sub)
      return op == Op::And || op == Op::Shr ? byte(0) : y;
    if (op == Op::And && isByte(y, 255))
      return x;
    if (op == Op::And && isByte(x, 255))
      return y;
    if (op == Op::Or && (isByte(x, 255) || isByte(y, 255)))
      return byte(255);
    if (!isSum(x) || !isSum(y))
      return std::nullopt;
    const Sum a = parts(x), b = parts(y);
    if (op == Op::Add && !(a.unknown && b.unknown) && !(a.symbol && b.symbol))
      return inObject(sum(a.unknown + b.unknown, a.symbol + b.symbol,
                          a.constant + b.constant));
    if (op == Op::Sub && (!b.unknown || b.unknown == a.unknown) &&
        (!b.symbol || b.symbol == a.symbol))
      return sum(a.unknown - b.unknown, a.symbol - b.symbol,
                 a.constant - b.constant);
    if (op == Op::Xor && (isByte(x, 128) || isByte(y, 128)))
      return evaluate(Op::Add, x, y); // flips the same bit
    return std::nullopt;
  }

  // Whether a branch is taken, if that is certain.
  std::optional<bool> outcome(const State &st, const Ins &i) const {
    if (i.op == Op::Jmp)
      return true;
    const Value x = st[i.r1];
    if (i.op == Op::Jz || i.op == Op::Jnz) {
      if (!isConstant(x))
        return std::nullopt;
      return (x == 0) == (i.op == Op::Jz);
    }
    const Value y = st[i.r2];
    if (x == y)
      return i.op == Op::Je;
    if (const auto k = distance(x, y); k && i.op == Op::Je)
      return *k == 0;
    if (!isConstant(x) || !isConstant(y))
      return std::nullopt;
    const int a = std::int8_t(x), b = std::int8_t(y);
    return i.op == Op::Jg ? a > b : i.op == Op::Jl && a < b;
  }

  // ---- The effect of one instruction

  void step(State &st, const Ins &i) {
    switch (i.op) {
    case Op::Mov:
      st[i.r1] = st[i.r2];
      break;
    case Op::Add: case Op::Sub: case Op::And: case Op::Or: case Op::Xor:
    case Op::Shr:
      st[i.r1] = calculate(i.op, st[i.r1], st[i.r2]);
      st[CarryBit] = fresh();
      break;
    case Op::Inc:
      st[i.r1] = calculate(Op::Add, st[i.r1], byte(1));
      st[CarryBit] = carryAt(st[i.r1]);
      break;
    case Op::Dec:
      st[i.r1] = calculate(Op::Sub, st[i.r1], byte(1));
      st[CarryBit] = fresh();
      break;
    case Op::Adc: case Op::Sbc:
      st[i.r1] = addCarry(i, st[i.r1], st[CarryBit]);
      st[CarryBit] = fresh();
      break;
    case Op::Ldi:
      st[i.r1] = valueOf(i.imm);
      break;
    case Op::Adi:
      st[i.r1] = calculate(Op::Add, st[i.r1], valueOf(i.imm));
      break;
    case Op::Ld: {
      const int c = cell(i.sym, i.off);
      const Value v = c >= 0 ? st[c] : fresh();
      forgetAddress(st);
      st[i.r1] = v;
      break;
    }
    case Op::St:
      if (const int c = cell(i.sym, i.off); c >= 0)
        st[c] = st[i.r1];
      forgetAddress(st);
      break;
    case Op::LdPtr: {
      const int lo = cell(i.sym, i.off), hi = cell(i.sym, i.off + 1);
      // The scratch register may end up with either byte.
      if (i.r1 != NoReg)
        st[i.r1] = fresh();
      st[D] = lo >= 0 ? st[lo] : fresh();
      st[C] = hi >= 0 ? st[hi] : fresh();
      break;
    }
    case Op::LdInd: {
      std::string sym;
      int off = 0;
      int c = -1;
      if (pointee(st, sym, off))
        c = cell(sym, off);
      st[i.r1] = c >= 0 ? st[c] : fresh();
      break;
    }
    case Op::StInd: {
      std::string sym;
      int off = 0;
      if (pointee(st, sym, off)) {
        if (const int c = cell(sym, off); c >= 0)
          st[c] = st[i.r1];
      } else {
        forgetAliasable(st);
      }
      break;
    }
    case Op::Index: {
      const bool inPage = (i.imm.value & StaysInside) && pageOf(st) >= 0;
      const Value page = st[C];
      const Value low = calculate(
          i.imm.value & IndexDown ? Op::Sub : Op::Add, st[D], st[A]);
      for (int r = A; r <= CarryBit; ++r)
        st[r] = fresh();
      if (inPage)
        st[C] = page;
      st[D] = low;
      break;
    }
    case Op::Push:
      st[slot(i.id)] = st[i.r1];
      break;
    case Op::Pop:
      st[i.r1] = slot(i.id) >= 0 ? st[slot(i.id)] : fresh();
      break;
    case Op::Label:
      break;
    case Op::Out: case Op::Halt: case Op::Ret:
      break;
    case Op::Jmp: case Op::Jz: case Op::Jnz: case Op::Je: case Op::Jg:
    case Op::Jl:
      forgetAddress(st);
      break;
    case Op::Call:
      for (int r = A; r <= CarryBit; ++r)
        st[r] = fresh();
      if (const int g = p.callee(i); g >= 0) {
        const auto &effects = s.effects[g];
        if (effects.everything)
          forgetAll(st);
        if (effects.pointers)
          forgetAliasable(st);
        for (const auto &[c, location] : cellLocations)
          if (effects.cells.test(c))
            st[location] = fresh();
      } else {
        forgetAll(st);
      }
      break;
    case Op::FrameSave:
      // The code this expands to uses c:d.
      forgetAddress(st);
      break;
    case Op::FrameRestore:
      forgetAddress(st);
      for (const auto &[c, location] : cellLocations) {
        const int o = s.cells[c].object;
        if (o < 0 || p.inSameCycle(p.m.functions[f].name,
                                   p.m.objects[o].owner))
          st[location] = fresh();
      }
      break;
    case Op::Raw:
      if (p.isEntry(i)) {
        forgetAll(st);
        break;
      }
      for (int r = A; r <= CarryBit; ++r)
        if (i.defs & bit(r))
          st[r] = fresh();
      if (i.touchesMemory)
        forgetAliasable(st);
      break;
    }
  }

  // Adds what the direction of a branch tells. False if it is impossible.
  bool refine(State &st, const State &before, const Ins &i, bool taken) const {
    if (const auto certain = outcome(before, i); certain && *certain != taken)
      return false;
    if ((i.op == Op::Jz && taken) || (i.op == Op::Jnz && !taken))
      equate(st, before[i.r1], byte(0));
    else if (i.op == Op::Je && taken)
      equate(st, before[i.r1], before[i.r2]);
    return true;
  }

  // What holds at the call `i`, for the locations the callee may ask for.
  Entry atCall(const State &st, const Ins &i) const {
    Entry entry;
    const int g = p.callee(i);
    for (int r = A; r <= D; ++r)
      if ((p.m.functions[g].argRegs & bit(r)) && isImmediate(st[r]))
        entry[entryKey(-1, r)] = st[r];
    for (const auto &[c, location] : cellLocations)
      if (isImmediate(st[location]) && s.cells[c].object >= 0)
        entry[entryKey(s.cells[c].object, s.cells[c].off)] = st[location];
    return entry;
  }
  static std::uint64_t entryKey(int object, int off) {
    return std::uint64_t(object + 1) << 16 | off;
  }

private:
  // What a value can be that is not a sum.
  enum Kind {
    High, // high byte of the address symbol+offset
    Step  // carry of the inc that stepped to symbol+offset
  };

  Program &p;
  const Summary &s;
  const int f;
  const Code &code;
  Flow graph;
  int locations = 0;
  std::unordered_map<int, int> cellLocations; // by index in Summary::cells
  std::unordered_map<int, int> slots;         // by Push id
  std::vector<State> in;                      // empty: not reached
  int nextUnknown = 1;
  std::map<std::tuple<Op, Value, Value>, Value> calculated;

  Value fresh() { return sum(nextUnknown++, 0, 0); }

  static Value sum(int unknown, int symbol, int constant) {
    // Only the low byte matters unless this is an exact address.
    constant &= unknown || !symbol ? 255 : 65535;
    return Value(unknown) << 36 | Value(symbol) << 16 | constant;
  }
  static bool isSum(Value v) { return !(v >> 62 & 1); }
  static Sum parts(Value v) {
    return {int(v >> 36), symbolOf(v), offsetOf(v)};
  }
  static Value byte(int value) { return value & 255; }
  static Value special(Kind kind, int symbol, int offset) {
    return Value(1) << 62 | Value(kind) << 60 | Value(symbol) << 16 |
           (offset & 65535);
  }
  static Kind kindOf(Value v) { return Kind(v >> 60 & 3); }
  static bool isHigh(Value v) { return !isSum(v) && kindOf(v) == High; }
  static int symbolOf(Value v) { return int(v >> 16 & 0xfffff); }
  static int offsetOf(Value v) { return int(v & 65535); }

  Value high(int symbol, int off) const {
    // All bytes of a page-local object have the same high byte.
    const int o = p.object(p.symbolName(symbol));
    if (o >= 0 && p.m.objects[o].pageLocal && off >= 0 &&
        off <= p.m.objects[o].size)
      off = 0;
    return special(High, symbol, off);
  }
  // The carry of an inc with this result, which is set if the result is zero.
  Value carryAt(Value result) {
    if (isConstant(result))
      return byte(result == 0);
    if (!isSum(result) || !symbolOf(result) || !isKnown(result))
      return fresh();
    const int symbol = symbolOf(result);
    const int o = p.object(p.symbolName(symbol));
    const int off = offsetOf(result);
    if (!p.canBePageLocal(o) || off < 1 || off > p.m.objects[o].size)
      return special(Step, symbol, off);
    p.assumePageLocal(o);
    return byte(0);
  }
  // The result of adc or sbc.
  Value addCarry(const Ins &i, Value v, Value carry) {
    if (isByte(carry, 0))
      return v;
    const int sign = i.op == Op::Adc ? 1 : -1;
    if (isByte(carry, 1))
      if (const auto sum = evaluate(Op::Add, v, byte(sign)))
        return *sum;
    if (isHigh(v)) {
      // The carry of a 16-bit step belongs to the high byte of its address.
      const int symbol = symbolOf(v);
      if (!isSum(carry) && symbolOf(carry) == symbol) {
        const int to = offsetOf(carry), from = i.op == Op::Adc ? to - 1 : to;
        if (high(symbol, from & 65535) == v)
          return high(symbol, (from + sign) & 65535);
      }
      const int o = p.object(p.symbolName(symbol));
      if ((i.imm.value & StaysInside) && p.canBePageLocal(o) &&
          isWithin(o, offsetOf(v))) {
        p.assumePageLocal(o);
        return v;
      }
    }
    return calculate(i.op, v, carry);
  }
  // The value of x op y. The same operation on the same values always gets the
  // same number, so that a repeated calculation is recognized.
  Value calculate(Op op, Value x, Value y) {
    const bool usesCarry = op == Op::Adc || op == Op::Sbc;
    if (const auto v = usesCarry ? std::nullopt : evaluate(op, x, y))
      return *v;
    if ((op == Op::Add || op == Op::Sub) && isSum(x) && isSum(y)) {
      const Sum a = parts(x), b = parts(y);
      const bool isAdd = op == Op::Add;
      if (a.unknown && b.unknown && (!b.symbol || (isAdd && !a.symbol)) &&
          (a.symbol || a.constant || b.symbol || b.constant))
        return *evaluate(Op::Add,
                         calculate(op, sum(a.unknown, 0, 0),
                                   sum(b.unknown, 0, 0)),
                         sum(0, a.symbol + b.symbol,
                             isAdd ? a.constant + b.constant
                                   : a.constant - b.constant));
    }
    if (isCommutative(op) && y < x)
      std::swap(x, y);
    const auto [at, added] = calculated.emplace(std::make_tuple(op, x, y), 0);
    if (added)
      at->second = fresh();
    return at->second;
  }

  void forgetAddress(State &st) { st[C] = fresh(), st[D] = fresh(); }
  void forgetAll(State &st) {
    // Pushed values stay: whatever happens in between is balanced.
    for (int r = A; r <= CarryBit; ++r)
      st[r] = fresh();
    for (const auto &[c, location] : cellLocations)
      st[location] = fresh();
  }
  void forgetAliasable(State &st) {
    for (const auto &[c, location] : cellLocations)
      if (s.cells[c].aliasable)
        st[location] = fresh();
  }

  State unknown() const {
    State st(locations);
    for (int l = 0; l < locations; ++l)
      st[l] = sum(l + 1, 0, 0);
    // What nobody writes keeps its initial value.
    for (const auto &[c, location] : cellLocations)
      if (!s.cells[c].aliasable && !s.written.test(c))
        st[location] = initial(c);
    return st;
  }
  Value initial(int c) const {
    const auto &cell = s.cells[c];
    return valueOf(Program::initialValue(p.m.objects[cell.object], cell.off));
  }

  State atFunctionEntry(const Entry &entry) const {
    State st = unknown();
    const bool exposed = p.isExposed(f);
    if (exposed)
      return st;
    for (const auto &[c, location] : cellLocations) {
      const auto &cell = s.cells[c];
      // The program starts with the contents of the image. Globals are left
      // out: the store that initializes one is meant to be there.
      if (f == 0 && !cell.aliasable)
        st[location] = initial(c);
      if (const auto at = entry.find(entryKey(cell.object, cell.off));
          cell.object >= 0 && at != entry.end())
        st[location] = at->second;
    }
    for (int r = A; r <= D; ++r)
      if (const auto at = entry.find(entryKey(-1, r)); at != entry.end())
        st[r] = at->second;
    return st;
  }

  struct Relation {
    Value x, y; // what is unknown in either state
    int distance;
    bool operator==(const Relation &o) const {
      return x == o.x && y == o.y && distance == o.distance;
    }
  };
  struct RelationHash {
    std::size_t operator()(const Relation &r) const {
      constexpr std::uint64_t Factor = 1000003;
      return std::hash<std::uint64_t>()(
          (std::uint64_t(r.x) * Factor ^ std::uint64_t(r.y)) * Factor ^
          std::uint64_t(r.distance));
    }
  };
  // Keeps what holds in both states. Locations that differ by the same
  // constant in both still do so. Each group of related locations is numbered
  // by its first one, so that equal facts give equal states.
  static State meet(const State &x, const State &y) {
    State result(x.size());
    std::unordered_map<Relation, std::pair<int, int>, RelationHash> groups;
    for (std::size_t l = 0; l < x.size(); ++l) {
      if (x[l] == y[l] && isKnown(x[l])) {
        result[l] = x[l];
        continue;
      }
      const Sum a = isSum(x[l]) ? parts(x[l]) : Sum{};
      const Sum b = isSum(y[l]) ? parts(y[l]) : Sum{};
      const bool sameSymbol = a.symbol == b.symbol;
      const auto rest = [&](Value v, const Sum &part) {
        return isSum(v) ? sum(part.unknown, sameSymbol ? 0 : part.symbol, 0)
                        : v;
      };
      const Relation relation{rest(x[l], a), rest(y[l], b),
                              (a.constant - b.constant) & 255};
      const auto [first, constant] =
          groups.emplace(relation, std::make_pair(int(l), a.constant))
              .first->second;
      result[l] = sum(first + 1, sameSymbol ? a.symbol : 0,
                      a.constant - constant);
    }
    return result;
  }

  // Makes use of x and y being the same.
  static void equate(State &st, Value x, Value y) {
    if (isKnown(x))
      std::swap(x, y);
    if (isKnown(x) || x == y)
      return;
    if (!isSum(y)) {
      std::replace(st.begin(), st.end(), x, y);
      return;
    }
    const Sum a = parts(x), b = parts(y);
    if (a.unknown == b.unknown)
      return;
    // The unknown part of x is y - a.symbol - a.constant.
    for (Value &v : st) {
      if (!isSum(v) || parts(v).unknown != a.unknown)
        continue;
      const Sum c = parts(v);
      const int constant = b.constant + c.constant - a.constant;
      if (c.symbol == a.symbol)
        v = sum(b.unknown, b.symbol, constant);
      else if (b.symbol == a.symbol)
        v = sum(b.unknown, c.symbol, constant);
    }
  }
  void solve(const Entry &entry) {
    const int n = int(graph.blocks.size());
    in.assign(n, {});
    if (n == 0)
      return;
    // Blocks that something outside of the graph may jump to.
    std::vector<char> pinned(n);
    for (const auto &[label, b] : graph.labels)
      pinned[b] = pinned[b] || p.isAddressTaken(label);
    for (int b = 0; b < n; ++b)
      for (int i = graph.blocks[b].begin; i < graph.blocks[b].end; ++i)
        if (code[i].op == Op::Raw && p.isEntry(code[i]))
          pinned[b] = true;
    const State entryState = atFunctionEntry(entry);
    std::vector<char> dirty(n);
    auto enter = [&](int b, const State &st) {
      State met = in[b].empty() ? meet(st, st) : meet(in[b], st);
      if (met != in[b]) {
        in[b] = std::move(met);
        dirty[b] = true;
      }
    };
    enter(0, entryState);
    for (int b = 0; b < n; ++b)
      if (pinned[b])
        enter(b, unknown());
    // Facts only get weaker, so this ends by itself; the limit is there to
    // bound compile time, and gives up on the function.
    for (int round = 0; std::count(dirty.begin(), dirty.end(), 1); ++round) {
      if (round > 200) {
        in.assign(n, meet(unknown(), unknown()));
        return;
      }
      for (int b = 0; b < n; ++b) {
        if (!dirty[b])
          continue;
        dirty[b] = false;
        State st = at(b);
        const auto &block = graph.blocks[b];
        const auto &last = code[block.end - 1];
        for (int i = block.begin; i < block.end - 1; ++i)
          step(st, code[i]);
        if (!isBranch(last.op)) {
          step(st, last);
          if (block.fall >= 0)
            enter(block.fall, st);
          continue;
        }
        for (const bool taken : {true, false}) {
          const int next = taken ? block.taken : block.fall;
          State out = st;
          if (next < 0 || !refine(out, st, last, taken))
            continue;
          step(out, last);
          enter(next, out);
        }
      }
    }
  }
};

// ---------------------------------------------------------------------------
// Forward pass: the same values for fewer bytes

class Propagation {
public:
  Propagation(Program &program, int function, Facts &facts)
      : p(program), f(p.m.functions[function]), facts(facts), code(f.code),
        live(p.liveRegs(f)), result(code.size()), changed(code.size()) {}

  bool run() {
    const auto &blocks = facts.flow().blocks;
    for (int i = 0; i < int(code.size()); ++i)
      if (code[i].op == Op::Push)
        pushes[code[i].id] = i;
    for (int b = 0; b < int(blocks.size()); ++b) {
      if (!facts.isReached(b))
        continue;
      State st = facts.at(b);
      for (int i = blocks[b].begin; i < blocks[b].end; ++i) {
        simplify(i, st);
        facts.step(st, code[i]);
      }
    }
    if (!std::count(changed.begin(), changed.end(), 1))
      return false;
    Code out;
    for (std::size_t i = 0; i < code.size(); ++i) {
      if (!changed[i])
        out.push_back(std::move(code[i]));
      for (auto &ins : result[i]) {
        ins.line = code[i].line;
        out.push_back(std::move(ins));
      }
    }
    code = std::move(out);
    return true;
  }

private:
  Program &p;
  Function &f;
  Facts &facts;
  Code &code; // stays as it was until the end of run()
  const std::vector<unsigned> live;
  std::vector<Code> result;
  std::vector<char> changed;
  std::unordered_map<int, int> pushes;
  // Registers that a rewrite reads although nothing may have needed them
  // before, and registers that a rewrite destroys because nothing needed
  // them. The facts are only true for registers that are in neither or one.
  unsigned extended = 0, clobbered = 0;

  void replace(int i, Code by) {
    result[i] = std::move(by);
    changed[i] = true;
  }
  bool rely(int r) {
    if (clobbered & bit(r))
      return false;
    extended |= bit(r);
    return true;
  }
  bool clobberAddress(int i) {
    if ((live[i] | extended) & MaskCD)
      return false;
    clobbered |= MaskCD;
    return true;
  }
  bool isDead(int i, int r) const { return !(live[i] & bit(r)); }

  // A register other than `r` that holds the value, or NoReg. Prefers one that
  // is needed later anyway.
  int holder(const State &st, Value v, int i, int r, bool onlyLive = false) {
    for (const bool needed : {true, false}) {
      if (!needed && onlyLive)
        break;
      for (int q = A; q <= D; ++q)
        if (q != r && st[q] == v && !isDead(i, q) == needed && rely(q))
          return q;
    }
    return NoReg;
  }

  // Whether the value `r` holds before `i` was computed only for `i`, so that
  // the instruction computing it goes away when `i` stops reading it.
  bool isOnlyFor(int i, int r) const {
    const unsigned mask = bit(r);
    if (!isDead(i, r) && !(p.defined(code[i], f) & mask))
      return false;
    for (int j = i; j-- > 0;) {
      if (code[j].op == Op::Label || isBlockEnd(code[j].op))
        return false;
      if (p.used(code[j], f) & mask)
        return false;
      if (p.defined(code[j], f) & mask)
        return !p.hasFixedRegisters(code[j]);
    }
    return false;
  }

  void simplify(int i, const State &st) {
    const Ins &ins = code[i];
    switch (ins.op) {
    case Op::Mov:
      if (st[ins.r1] == st[ins.r2] && rely(ins.r1))
        replace(i, {});
      break;
    case Op::Ldi: {
      const Value v = facts.valueOf(ins.imm);
      if (st[ins.r1] == v && rely(ins.r1))
        replace(i, {});
      else if (const int q = holder(st, v, i, ins.r1, true); q != NoReg)
        replace(i, {make(Op::Mov, ins.r1, q)});
      break;
    }
    case Op::Ld:
      load(i, st);
      break;
    case Op::St:
      if (const int c = facts.cell(ins.sym, ins.off);
          c >= 0 && st[c] == st[ins.r1])
        replace(i, {});
      break;
    case Op::LdPtr:
      loadPointer(i, st);
      break;
    case Op::LdInd: case Op::StInd: {
      std::string sym;
      int off = 0;
      if (facts.pointee(st, sym, off) &&
          (ins.op == Op::LdInd || ins.r1 == A || ins.r1 == B)) {
        // Loading c or d itself leaves only the other one to worry about, but
        // that is rare enough not to matter.
        if (clobberAddress(i))
          replace(i, {makeSym(ins.op == Op::LdInd ? Op::Ld : Op::St, sym,
                              ins.r1, off)});
      }
      break;
    }
    case Op::Pop:
      pop(i, st);
      break;
    case Op::Index:
      addIndex(i, st);
      break;
    case Op::Add: case Op::Sub: case Op::And: case Op::Or: case Op::Xor:
    case Op::Shr: case Op::Inc: case Op::Dec: case Op::Adc: case Op::Sbc:
      if (isDead(i, CarryBit))
        compute(i, st);
      break;
    case Op::Adi: {
      const Value imm = facts.valueOf(ins.imm);
      const auto v = facts.evaluate(Op::Add, st[ins.r1], imm);
      if (v && *v == st[ins.r1])
        replace(i, {});
      else if (v && Facts::isImmediate(*v))
        replace(i, {makeImm(Op::Ldi, ins.r1, facts.immediate(*v))});
      break;
    }
    case Op::Jz: case Op::Jnz: case Op::Je: case Op::Jg: case Op::Jl:
      if (const auto taken = facts.outcome(st, ins)) {
        if (*taken)
          replace(i, {makeSym(Op::Jmp, ins.sym)});
        else
          replace(i, {});
      } else if (ins.op == Op::Je && Facts::isByte(st[ins.r2], 0)) {
        replace(i, {makeSym(Op::Jz, ins.sym, ins.r1)});
      } else if (ins.op == Op::Je && Facts::isByte(st[ins.r1], 0)) {
        replace(i, {makeSym(Op::Jz, ins.sym, ins.r2)});
      }
      break;
    default:
      break;
    }
  }

  void load(int i, const State &st) {
    const Ins &ins = code[i];
    const int c = facts.cell(ins.sym, ins.off);
    if (c < 0)
      return;
    const Value v = st[c];
    if (st[ins.r1] == v && rely(ins.r1)) {
      replace(i, {});
    } else if (const int q =
                   holder(st, v, i, ins.r1, Facts::isImmediate(v));
               q != NoReg) {
      replace(i, {make(Op::Mov, ins.r1, q)});
    } else if (Facts::isImmediate(v)) {
      replace(i, {makeImm(Op::Ldi, ins.r1, facts.immediate(v))});
    }
  }

  // Finds out where an index can be added without working out the carry.
  void addIndex(int i, const State &st) {
    const Ins &ins = code[i];
    if (const auto index = facts.indexOf(st, ins)) {
      if (const auto at = facts.addressIn(st)) {
        const Imm to{Imm::Lo, (at->value + *index) & 65535, at->sym};
        replace(i, {makeImm(Op::Ldi, C, {Imm::Hi, to.value, to.sym}),
                    makeImm(Op::Ldi, D, to)});
        return;
      }
      if (*index >= 0 && *index <= 5) {
        Code steps;
        for (int k = 0; k < *index; ++k) {
          steps.push_back(make(Op::Inc, D));
          steps.push_back(make(Op::Adc, C));
          steps.back().imm.value = ins.imm.value & StaysInside;
        }
        replace(i, std::move(steps));
        return;
      }
    }
    if ((ins.imm.value & StaysInside) && facts.pageOf(st) >= 0) {
      const bool down = ins.imm.value & IndexDown;
      replace(i, {make(down ? Op::Sub : Op::Add, D, A)});
    } else if (Facts::isByte(st[D], 0) &&
               (ins.imm.value & ~StaysInside) == IndexByte) {
      replace(i, {make(Op::Mov, D, A)});
    }
  }

  void loadPointer(int i, const State &st) {
    const Ins &ins = code[i];
    const int cells[2] = {facts.cell(ins.sym, ins.off),
                          facts.cell(ins.sym, ins.off + 1)};
    const int targets[2] = {D, C};
    if (cells[0] < 0 || cells[1] < 0)
      return;
    if (st[D] == st[cells[0]] && st[C] == st[cells[1]] && rely(D) && rely(C)) {
      replace(i, {});
      return;
    }
    // Take what is known from a, b or immediates. A load must come first
    // because it destroys c:d.
    Code loads, rest;
    for (int k = 0; k < 2; ++k) {
      const Value v = st[cells[k]];
      if (Facts::isImmediate(v)) {
        rest.push_back(makeImm(Op::Ldi, targets[k], facts.immediate(v)));
      } else if (st[A] == v && rely(A)) {
        rest.push_back(make(Op::Mov, targets[k], A));
      } else if (st[B] == v && rely(B)) {
        rest.push_back(make(Op::Mov, targets[k], B));
      } else {
        loads.push_back(makeSym(Op::Ld, ins.sym, targets[k], ins.off + k));
      }
    }
    if (rest.empty())
      return;
    loads.insert(loads.end(), rest.begin(), rest.end());
    replace(i, std::move(loads));
  }

  // Replaces a Pop by something that does not need the Push.
  void pop(int i, const State &st) {
    const Ins &ins = code[i];
    if (facts.slot(ins.id) < 0)
      return;
    const int push = pushes.at(ins.id);
    const Value v = st[facts.slot(ins.id)];
    if (st[ins.r1] == v && rely(ins.r1)) {
      replace(i, {});
    } else if (const int q = holder(st, v, i, ins.r1); q != NoReg) {
      replace(i, {make(Op::Mov, ins.r1, q)});
    } else if (Facts::isImmediate(v)) {
      replace(i, {makeImm(Op::Ldi, ins.r1, facts.immediate(v))});
    } else {
      // A value that was loaded just to be pushed can be loaded here instead.
      const int r = code[push].r1;
      const Ins *source = nullptr;
      if (isDead(push, r) && isOnlyFor(push, r))
        for (int j = push; !source; --j)
          if (p.defined(code[j - 1], f) & bit(r))
            source = &code[j - 1];
      if (!source || source->op != Op::Ld || source->r1 != r)
        return;
      const int c = facts.cell(source->sym, source->off);
      if (c < 0 || st[c] != v || !clobberAddress(i))
        return;
      replace(i, {makeSym(Op::Ld, source->sym, ins.r1, source->off)});
    }
    replace(push, {});
  }

  void compute(int i, const State &st) {
    const Ins &ins = code[i];
    std::optional<Value> v;
    if (isAlu(ins.op)) {
      v = facts.evaluate(ins.op, st[ins.r1], st[ins.r2]);
    } else {
      State after = st;
      facts.step(after, ins);
      v = after[ins.r1];
    }
    if (!v)
      return;
    if (*v == st[ins.r1]) {
      replace(i, {});
    } else if (isAlu(ins.op) && *v == st[ins.r2]) {
      replace(i, {make(Op::Mov, ins.r1, ins.r2)});
    } else if (Facts::isImmediate(*v) &&
               (isOnlyFor(i, ins.r1) ||
                (isAlu(ins.op) && ins.r2 != ins.r1 && isDead(i, ins.r2) &&
                 isOnlyFor(i, ins.r2)))) {
      // One byte more than the computation, but it no longer needs operands.
      replace(i, {makeImm(Op::Ldi, ins.r1, facts.immediate(*v))});
    }
  }
};

// ---------------------------------------------------------------------------
// Values that need not be calculated again
//
// After a[i], the address of a[i+1] is one step away, but the code for it
// starts from scratch. Where a register held nearly the same value before such
// a calculation, that value is adjusted instead. The calculation then goes
// away, and with it the loads that would have destroyed the register.

class Reuse {
public:
  Reuse(Program &program, int function, Facts &facts)
      : p(program), f(p.m.functions[function]), facts(facts), code(f.code),
        live(p.liveRegs(f)) {}

  bool run() {
    bool any = false;
    for (int b = 0; b < int(facts.flow().blocks.size()); ++b)
      while (facts.isReached(b) && improve(b))
        any = true;
    if (any)
      compact(code);
    return any;
  }

private:
  static constexpr int Window = 40; // instructions to look back

  Program &p;
  Function &f;
  Facts &facts;
  Code &code;
  std::vector<unsigned> live;

  // The registers an instruction is there to set, if it does nothing else;
  // it may destroy others on the way.
  static unsigned results(const Ins &i) {
    switch (i.op) {
    case Op::Mov: case Op::Ldi: case Op::Adi: case Op::Ld: case Op::LdInd:
      return bit(i.r1);
    case Op::Add: case Op::Sub: case Op::And: case Op::Or: case Op::Xor:
    case Op::Shr: case Op::Inc: case Op::Dec: case Op::Adc: case Op::Sbc:
      return bit(i.r1) | MaskCarry;
    case Op::LdPtr: case Op::Index:
      return MaskCD;
    default:
      return 0;
    }
  }

  bool improve(int b) {
    const auto &block = facts.flow().blocks[b];
    struct Known {
      Value value = 0;
      bool isLocal = false; // set within this block
    };
    std::vector<std::array<Known, 4>> before; // registers by instruction
    std::array<Known, 4> now;
    State st = facts.at(b);
    for (int i = block.begin; i < block.end; ++i) {
      before.push_back(now);
      facts.step(st, code[i]);
      const unsigned defined = p.defined(code[i], f);
      for (int r = A; r <= D; ++r)
        if (defined & bit(r))
          now[r] = {st[r], true};
      const int r = code[i].r1;
      if (!(results(code[i]) & MaskRegs) || r == NoReg || Facts::isKnown(st[r]))
        continue;
      for (int j = i; j >= std::max(block.begin, i - Window); --j) {
        const Known &then = before[j - block.begin][r];
        if (!then.isLocal)
          break;
        if (const auto k = Facts::distance(then.value, st[r]))
          if (adjust(j, i, r, *k)) {
            for (int k = i; k-- > block.begin;)
              live[k] = p.regsBefore(code[k + 1], f, live[k + 1]);
            return true;
          }
      }
    }
    return false;
  }

  // Makes instruction i add k to what r holds before instruction `from`, and
  // drops what that leaves without a purpose.
  bool adjust(int from, int i, int r, int k) {
    unsigned needed = live[i] & ~bit(r);
    if (results(code[i]) & needed)
      return false; // the carry matters as well
    Ins step = k ? makeImm(Op::Adi, r, constant(k)) : nop();
    if ((k == 1 || k == 255) && !(live[i] & MaskCarry))
      step = make(k == 1 ? Op::Inc : Op::Dec, r);
    // Every change has to save something, or this would never end.
    int gain = expectedSize(code[i]) - expectedSize(step);
    std::vector<int> removed;
    for (int j = i; j-- > from;) {
      const Ins &ins = code[j];
      if (isNop(ins))
        continue;
      if (p.isOpenRaw(ins))
        return false;
      if (results(ins) && !(results(ins) & needed)) {
        removed.push_back(j);
        gain += expectedSize(ins);
        continue;
      }
      if (p.defined(ins, f) & bit(r))
        return false;
      needed = p.regsBefore(ins, f, needed);
    }
    if (gain <= 0)
      return false;
    for (const int j : removed)
      code[j] = nop();
    step.line = code[i].line;
    code[i] = step;
    return true;
  }
};

// ---------------------------------------------------------------------------
// Peepholes within a basic block
//
// Every rewrite replaces instructions in place and leaves the liveness outside
// of the rewritten stretch as it was, so one table of liveness serves the
// whole pass.

class Peephole {
public:
  Peephole(Program &program, Function &function)
      : p(program), f(function), code(f.code), live(p.liveRegs(f)) {}

  bool run() {
    bool any = false;
    for (int i = 0; i < int(code.size()); ++i)
      while (rewrite(i))
        any = true;
    if (any)
      compact(code);
    return any;
  }

private:
  Program &p;
  Function &f;
  Code &code;
  std::vector<unsigned> live; // registers live after each instruction

  // Where control may enter or leave, so that a rewrite must not reach across.
  bool isBarrier(const Ins &i) const {
    return i.op == Op::Label || isBlockEnd(i.op) || p.isOpenRaw(i);
  }
  unsigned used(int i) const { return p.used(code[i], f); }
  unsigned defined(int i) const { return p.defined(code[i], f); }
  bool isDead(int i, int r) const { return !(live[i] & bit(r)); }

  // Recomputes liveness inside of [from, to].
  void update(int from, int to) {
    for (int i = to; i-- > from;)
      live[i] = p.regsBefore(code[i + 1], f, live[i + 1]);
  }

  bool rewrite(int i) {
    const Ins &ins = code[i];
    if (isNop(ins))
      return false;
    if (ins.op == Op::Mov) {
      if (ins.r1 == ins.r2 || isDead(i, ins.r1)) {
        code[i] = nop();
        // What was kept alive only for the copy is no longer live before it.
        return true;
      }
      return computeInPlace(i) || readOriginal(i) || keepRegister(i) ||
             exchange(i);
    }
    if (isAlu(ins.op))
      return useImmediate(i);
    if (ins.op == Op::Adi || ins.op == Op::Inc || ins.op == Op::Dec)
      return mergeAdditions(i);
    if (ins.op == Op::Je)
      return compareByStep(i);
    return false;
  }

  // The instruction before `i` in the block that defines `r`, provided nothing
  // in between reads it, or -1.
  int definition(int i, int r) const {
    for (int j = i; j-- > 0;) {
      if (isNop(code[j]))
        continue;
      if (isBarrier(code[j]))
        return -1;
      if (defined(j) & bit(r))
        return j;
      if (used(j) & bit(r))
        return -1;
    }
    return -1;
  }

  void commit(const std::vector<std::pair<int, Ins>> &edits, int from,
              int to) {
    for (const auto &[at, ins] : edits)
      code[at] = ins;
    update(from, to);
  }

  // x s; ...; mov t, s   =>   x t; ...            (s is not needed afterwards)
  bool computeInPlace(int i) {
    const int t = code[i].r1, s = code[i].r2;
    if (!isDead(i, s))
      return false;
    std::vector<std::pair<int, Ins>> edits{{i, nop()}};
    for (int j = i; j-- > 0;) {
      const Ins &ins = code[j];
      if (isNop(ins))
        continue;
      if (isBarrier(ins))
        return false;
      const unsigned u = used(j), d = defined(j);
      const bool mentionsT = (u | d) & bit(t);
      if (p.hasFixedRegisters(ins) || ins.op == Op::FrameSave ||
          ins.op == Op::FrameRestore) {
        if (((u | d) & bit(s)) || mentionsT || (MaskCD & bit(t)))
          return false;
        continue;
      }
      const Ins changed = renamed(ins, s, t);
      if (d & bit(s)) {
        if (ins.r1 != s || ins.op == Op::LdPtr || !registersAllowed(changed))
          return false;
        if (!(u & bit(s)) || ins.op == Op::LdInd) {
          edits.push_back({j, changed});
          commit(edits, j, i);
          return true;
        }
        if (isCommutative(ins.op) && ins.r2 == t) {
          // add s, t computes the sum in t just as well.
          edits.push_back({j, make(ins.op, t, s)});
          commit(edits, j, i);
          return true;
        }
        if (mentionsT)
          return false;
        edits.push_back({j, changed});
      } else if (mentionsT) {
        return false;
      } else if (u & bit(s)) {
        if (!registersAllowed(changed) || readsAsAddress(ins, s))
          return false;
        edits.push_back({j, changed});
      }
    }
    return false;
  }

  // mov t, s; ... t ...   =>   ... s ...          (while both are the same)
  bool readOriginal(int i) {
    const int t = code[i].r1, s = code[i].r2;
    std::vector<std::pair<int, Ins>> edits{{i, nop()}};
    for (int k = i + 1; k < int(code.size()); ++k) {
      const Ins &ins = code[k];
      if (isNop(ins))
        continue;
      const unsigned u = used(k), d = defined(k);
      if (u & bit(t)) {
        const Ins changed = renamed(ins, t, s);
        if (p.hasFixedRegisters(ins) || (d & bit(t) & bit(ins.r1)) ||
            readsAsAddress(ins, t) || !registersAllowed(changed))
          return false;
        edits.push_back({k, changed});
      }
      if ((d & bit(t)) || isDead(k, t)) {
        commit(edits, i, k);
        // The original now has to survive up to the last use.
        return true;
      }
      if ((d & bit(s)) || isBarrier(ins) || ins.op == Op::FrameSave ||
          ins.op == Op::FrameRestore)
        return false;
    }
    return false;
  }

  // mov t, s; f(t)   =>   f(s)                    (s is not needed afterwards)
  bool keepRegister(int i) {
    const int t = code[i].r1, s = code[i].r2;
    if (!isDead(i, s))
      return false;
    std::vector<std::pair<int, Ins>> edits{{i, nop()}};
    for (int k = i + 1; k < int(code.size()); ++k) {
      const Ins &ins = code[k];
      if (isNop(ins))
        continue;
      const unsigned u = used(k), d = defined(k);
      if (!(u & bit(t)) && (d & bit(t))) {
        commit(edits, i, k);
        return true;
      }
      if ((u | d) & bit(s))
        return false;
      if ((u | d) & bit(t)) {
        const Ins changed = renamed(ins, t, s);
        if (p.hasFixedRegisters(ins) || readsAsAddress(ins, t) ||
            !registersAllowed(changed))
          return false;
        edits.push_back({k, changed});
      }
      if (isDead(k, t)) {
        commit(edits, i, k);
        return true;
      }
      if (isBarrier(ins) || ins.op == Op::FrameSave ||
          ins.op == Op::FrameRestore)
        return false;
    }
    return false;
  }

  // mov b, a; x a; add a, b   =>   x b; add a, b
  // The copy only makes room for the second operand, which can as well be
  // computed in the free register if the operation does not mind the order.
  bool exchange(int i) {
    const int t = code[i].r1, s = code[i].r2;
    std::vector<std::pair<int, Ins>> edits{{i, nop()}};
    bool redefined = false; // s holds the second operand
    for (int k = i + 1; k < int(code.size()); ++k) {
      const Ins &ins = code[k];
      if (isNop(ins))
        continue;
      if (ins.op == Op::FrameSave || ins.op == Op::FrameRestore ||
          (isBarrier(ins) && !isBranch(ins.op)))
        return false;
      const unsigned u = used(k), d = defined(k);
      const bool mentionsS = (u | d) & bit(s), mentionsT = (u | d) & bit(t);
      if (p.hasFixedRegisters(ins) && (mentionsS || mentionsT))
        return false;
      if (mentionsT) {
        const bool both = (ins.r1 == s && ins.r2 == t) ||
                          (ins.r1 == t && ins.r2 == s);
        if (!redefined || !both)
          return false;
        if (isCommutative(ins.op)) {
          if (!isDead(k, ins.r2))
            return false;
        } else if (ins.op == Op::Je || ins.op == Op::Jg || ins.op == Op::Jl) {
          if (!isDead(k, s) || !isDead(k, t))
            return false;
          Ins swapped = ins;
          std::swap(swapped.r1, swapped.r2);
          edits.push_back({k, swapped});
        } else {
          return false;
        }
        commit(edits, i, k);
        return true;
      }
      if (isBlockEnd(ins.op))
        return false;
      if (!mentionsS)
        continue;
      if (!redefined) {
        if (!(d & bit(s)))
          continue; // still reads the first operand
        if ((u & bit(s)) || ins.r1 != s || ins.op == Op::LdPtr)
          return false;
        redefined = true;
      }
      const Ins changed = renamed(ins, s, t);
      // From here on s has to keep the first operand. A load destroys c and d
      // no matter which register it loads.
      if (!registersAllowed(changed) || readsAsAddress(ins, s) ||
          (p.defined(changed, f) & bit(s)))
        return false;
      edits.push_back({k, changed});
    }
    return false;
  }

  // ldi b, K; add a, b   =>   adi a, K
  bool useImmediate(int i) {
    const Ins ins = code[i];
    if (ins.r1 == ins.r2 || !isDead(i, CarryBit))
      return false;
    if (isDead(i, ins.r2))
      if (const int j = definition(i, ins.r2);
          j >= 0 && code[j].op == Op::Ldi) {
        const Imm imm = code[j].imm;
        const bool isConst = imm.kind == Imm::Const;
        std::optional<Imm> addend;
        if (ins.op == Op::Add)
          addend = imm;
        else if (ins.op == Op::Sub && isConst)
          addend = constant(-imm.value);
        else if (ins.op == Op::Xor && isConst && (imm.value & 255) == 128)
          addend = imm; // flips the same bit
        if (addend) {
          code[j] = nop();
          code[i] = makeImm(Op::Adi, ins.r1, *addend);
          code[i].line = ins.line;
          update(j, i);
          return true;
        }
      }
    // ldi a, K; add a, b   =>   mov a, b; adi a, K, where the copy is likely
    // to go away.
    if (ins.op == Op::Add && isDead(i, ins.r2))
      if (const int j = definition(i, ins.r1);
          j >= 0 && code[j].op == Op::Ldi) {
        // The two instructions go to the places of the addition and of the
        // instruction before it, which must not be in between them.
        if (j != previous(i))
          return false;
        const Imm imm = code[j].imm;
        code[j] = make(Op::Mov, ins.r1, ins.r2);
        code[i] = makeImm(Op::Adi, ins.r1, imm);
        code[i].line = ins.line;
        update(j, i);
        rewrite(j);
        return true;
      }
    return false;
  }
  int previous(int i) const {
    do
      --i;
    while (i >= 0 && isNop(code[i]));
    return i;
  }

  // The amount that an instruction adds to r1.
  static std::optional<Imm> addition(const Ins &i) {
    if (i.op == Op::Inc || i.op == Op::Dec)
      return constant(i.op == Op::Inc ? 1 : -1);
    if (i.op == Op::Adi)
      return i.imm;
    return std::nullopt;
  }
  bool mergeAdditions(int i) {
    const Ins ins = code[i];
    if (!isDead(i, CarryBit))
      return false;
    Imm sum = *addition(ins);
    int first = i;
    if (const int j = definition(i, ins.r1); j >= 0 && code[j].r1 == ins.r1)
      if (const auto other = addition(code[j]);
          other && isDead(j, CarryBit) &&
          (other->kind == Imm::Const || sum.kind == Imm::Const) &&
          other->kind != Imm::Hi && sum.kind != Imm::Hi) {
        const int value = sum.value + other->value;
        if (sum.kind == Imm::Const && other->kind == Imm::Const)
          sum = constant(value);
        else
          sum = {Imm::Lo, value & 65535,
                 sum.kind == Imm::Lo ? sum.sym : other->sym};
        first = j;
      }
    Ins merged = makeImm(Op::Adi, ins.r1, sum);
    if (sum == constant(0))
      merged = nop();
    else if (sum == constant(1))
      merged = make(Op::Inc, ins.r1);
    else if (sum == constant(-1))
      merged = make(Op::Dec, ins.r1);
    if (first == i && merged.op == ins.op)
      return false;
    merged.line = ins.line;
    code[first] = nop();
    code[i] = merged;
    update(first, i);
    return true;
  }

  // ldi b, 1; je a, b   =>   dec a; jz a
  bool compareByStep(int i) {
    const Ins ins = code[i];
    if (!isDead(i, ins.r1) || !isDead(i, ins.r2) || !isDead(i, CarryBit) ||
        ins.r1 == ins.r2)
      return false;
    for (const bool second : {true, false}) {
      const int k = second ? ins.r2 : ins.r1, x = second ? ins.r1 : ins.r2;
      const int j = definition(i, k);
      if (j < 0 || code[j].op != Op::Ldi || j != previous(i))
        continue;
      const Imm &imm = code[j].imm;
      if (!(imm == constant(1)) && !(imm == constant(255)))
        continue;
      code[j] = make(imm.value == 1 ? Op::Dec : Op::Inc, x);
      code[j].line = ins.line;
      code[i] = makeSym(Op::Jz, ins.sym, x);
      code[i].line = ins.line;
      update(j, i);
      return true;
    }
    return false;
  }
};

// ---------------------------------------------------------------------------
// Values kept on the hardware stack
//
// The stack is outside of the 64 KB, and Push and Pop take one byte each, but
// often a register is free and nothing has to be saved at all.

class PairRemoval {
public:
  PairRemoval(Program &program, Function &function)
      : p(program), f(function), code(f.code) {}

  bool run() {
    bool any = false;
    live = p.liveRegs(f);
    for (const auto &[id, at] : findPairs(code))
      if (at.first >= 0 && at.second >= 0 && code[at.first].op == Op::Push &&
          remove(at.first, at.second)) {
        any = true;
        live = p.liveRegs(f);
      }
    if (any)
      compact(code);
    return any;
  }

private:
  Program &p;
  Function &f;
  Code &code;
  std::vector<unsigned> live;

  bool remove(int push, int pop) {
    const int from = code[push].r1, to = code[pop].r1;
    if (!(live[pop] & bit(to))) {
      code[push] = code[pop] = nop();
      return true;
    }
    unsigned touched = 0, written = 0, fixed = 0;
    for (int i = push + 1; i < pop; ++i) {
      const bool open = p.isOpenRaw(code[i]);
      const unsigned d = open ? unsigned(MaskAll) : p.defined(code[i], f);
      const unsigned all = d | p.used(code[i], f);
      written |= d;
      touched |= all;
      if (p.hasFixedRegisters(code[i]))
        fixed |= all;
      // These expand to code that uses c:d.
      if (code[i].op == Op::FrameSave || code[i].op == Op::FrameRestore) {
        written |= MaskCD;
        touched |= MaskCD;
      }
    }
    if (!(written & bit(from))) {
      code[pop] = from == to ? nop() : make(Op::Mov, to, from);
      code[push] = nop();
      return true;
    }
    if (!(touched & bit(to))) {
      code[push] = from == to ? nop() : make(Op::Mov, to, from);
      code[pop] = nop();
      return true;
    }
    // Let the code in between work in the other general register. (c and d are
    // also written implicitly, which renaming cannot change.)
    const int other = from == A ? B : A;
    if ((from != A && from != B) || (fixed & bit(from)) ||
        (live[push] & (bit(from) | bit(other))) || (touched & bit(other)) ||
        (from != to && (live[pop] & bit(from))))
      return false;
    for (int i = push + 1; i < pop; ++i)
      code[i] = renamed(code[i], from, other);
    code[pop] = from == to ? nop() : make(Op::Mov, to, from);
    code[push] = nop();
    return true;
  }
};

// ---------------------------------------------------------------------------
// Jumps and block order

class ControlFlow {
public:
  ControlFlow(Program &program, Function &function)
      : p(program), f(function), code(f.code) {}

  bool run() {
    bool any = false;
    while (removeUnreachable() || simplifyJumps() || invertBranches() ||
           removeLabels() || moveBlock() || rotateLoop())
      any = true;
    return any;
  }

private:
  Program &p;
  Function &f;
  Code &code;
  std::unordered_map<std::string, int> labelAt;

  int size() const { return int(code.size()); }
  void indexLabels() {
    labelAt.clear();
    for (int i = 0; i < size(); ++i)
      if (isLabel(code[i]))
        labelAt[code[i].sym] = i;
  }
  // Position of the label a branch goes to, or -1 if it leaves the function
  // or goes into Raw.
  int target(const Ins &i) const {
    if (!isBranch(i.op) || p.tailCallee(i) >= 0)
      return -1;
    const auto at = labelAt.find(i.sym);
    return at == labelAt.end() ? -1 : at->second;
  }
  int skipLabels(int i) const {
    while (i < size() && code[i].op == Op::Label)
      ++i;
    return i;
  }
  int firstLabel(int i) const { // of the group of labels before position i
    while (i > 0 && code[i - 1].op == Op::Label)
      --i;
    while (isNop(code[i]))
      ++i;
    return i;
  }
  // Whether the branch goes to one of the labels right behind position i.
  bool goesBehind(const Ins &branch, int i) const {
    const int t = target(branch);
    return t > i && t < skipLabels(i + 1);
  }

  bool removeUnreachable() {
    const auto flow = p.flow(code);
    std::vector<char> reached(flow.blocks.size());
    std::vector<int> work;
    auto reach = [&](int b) {
      if (!reached[b]) {
        reached[b] = true;
        work.push_back(b);
      }
    };
    if (!flow.blocks.empty())
      reach(0);
    for (const auto &[label, b] : flow.labels)
      if (p.isAddressTaken(label))
        reach(b);
    for (int b = 0; b < int(flow.blocks.size()); ++b)
      for (int i = flow.blocks[b].begin; i < flow.blocks[b].end; ++i)
        if (code[i].op == Op::Raw && p.isEntry(code[i]))
          reach(b);
    while (!work.empty()) {
      const int b = work.back();
      work.pop_back();
      flow.eachNext(b, reach);
    }
    bool any = false;
    for (int b = 0; b < int(flow.blocks.size()); ++b)
      for (int i = flow.blocks[b].begin; !reached[b] && i < flow.blocks[b].end;
           ++i)
        if (code[i].op != Op::Raw && !isNop(code[i])) {
          code[i] = nop();
          any = true;
        }
    if (any) {
      // A Push whose Pop can never be reached has no purpose either.
      for (const auto &[id, at] : findPairs(code))
        if (at.second < 0)
          code[at.first] = nop();
      compact(code);
    }
    return any;
  }

  // The code from position i up to Ret or Halt, if a copy of it is smaller
  // than a jump there.
  std::optional<Code> shortTail(int i) const {
    Code tail;
    int bytes = 0;
    for (; i < size() && bytes < 5; ++i) {
      const Op op = code[i].op;
      if (op == Op::Label)
        continue;
      if (isBranch(op) || isPairOp(op) || op == Op::Raw || op == Op::Call)
        break;
      tail.push_back(code[i]);
      bytes += nominalSize(code[i]);
      if (endsFlow(op))
        return bytes < 5 ? std::optional<Code>(tail) : std::nullopt;
    }
    return std::nullopt;
  }

  bool simplifyJumps() {
    indexLabels();
    bool any = false;
    std::map<int, Code> tails;
    for (int i = 0; i < size(); ++i) {
      Ins &ins = code[i];
      int t = target(ins);
      if (t < 0)
        continue;
      // Follow jumps to jumps. Endless loops of jumps lead back to a position
      // seen before.
      std::set<int> seen;
      t = skipLabels(t);
      while (t < size() && code[t].op == Op::Jmp && target(code[t]) >= 0 &&
             seen.insert(t).second)
        t = skipLabels(target(code[t]));
      const auto &name = code[firstLabel(t)].sym;
      if (ins.sym != name && !seen.count(t)) {
        ins.sym = name;
        any = true;
      }
      if (goesBehind(ins, i) || leadToTheSame(skipLabels(i + 1), t)) {
        ins = nop();
        any = true;
      } else if (ins.op == Op::Jmp && t < size()) {
        if (p.tailCallee(code[t]) >= 0) {
          ins.sym = code[t].sym;
          any = true;
        } else if (auto tail = shortTail(t)) {
          tails[i] = *tail;
          any = true;
        }
      }
    }
    Code out;
    for (int i = 0; i < size(); ++i)
      if (const auto tail = tails.find(i); tail != tails.end())
        out.insert(out.end(), tail->second.begin(), tail->second.end());
      else if (!isNop(code[i]))
        out.push_back(std::move(code[i]));
    code = std::move(out);
    return any;
  }
  bool leadToTheSame(int i, int k) const {
    if (i >= size() || k >= size() || code[i].op != code[k].op)
      return false;
    return code[i].op == Op::Ret || code[i].op == Op::Halt ||
           (code[i].op == Op::Jmp && code[i].sym == code[k].sym);
  }

  // Makes the branch at i go to `sym` exactly when it did not branch before.
  bool invert(int i, const std::string &sym, const std::vector<unsigned> &live,
              bool mayGrow) {
    Ins &ins = code[i];
    if (ins.op == Op::Jz || ins.op == Op::Jnz) {
      ins.op = ins.op == Op::Jz ? Op::Jnz : Op::Jz;
      ins.sym = sym;
      return true;
    }
    auto isDead = [&](int r) { return !(live[i] & bit(r)); };
    if (ins.op == Op::Je) {
      if (!mayGrow || !isDead(CarryBit) || ins.r1 == ins.r2 ||
          (!isDead(ins.r1) && !isDead(ins.r2)))
        return false;
      const int x = isDead(ins.r1) ? ins.r1 : ins.r2;
      Ins difference = make(Op::Xor, x, x == ins.r1 ? ins.r2 : ins.r1);
      difference.line = ins.line;
      ins = makeSym(Op::Jnz, sym, x);
      ins.line = difference.line;
      code.insert(code.begin() + i, difference);
      return true;
    }
    // x > K fails when x < K+1. The constant must be loaded right before.
    if (i == 0 || code[i - 1].op != Op::Ldi ||
        code[i - 1].imm.kind != Imm::Const || ins.r1 == ins.r2)
      return false;
    Ins &load = code[i - 1];
    if ((load.r1 != ins.r1 && load.r1 != ins.r2) || !isDead(load.r1))
      return false;
    const bool constantIsLarger = (ins.op == Op::Jl) == (load.r1 == ins.r2);
    const int value = std::int8_t(load.imm.value);
    if (value == (constantIsLarger ? -128 : 127))
      return false;
    load.imm = constant(value + (constantIsLarger ? -1 : 1));
    ins.op = ins.op == Op::Jl ? Op::Jg : Op::Jl;
    ins.sym = sym;
    return true;
  }

  // jz a, x; jmp y; .x   =>   jnz a, y; .x
  bool invertBranches() {
    indexLabels();
    bool any = false;
    std::vector<unsigned> live;
    for (int i = 0; i + 1 < size(); ++i) {
      if (!isBranch(code[i].op) || code[i].op == Op::Jmp ||
          code[i + 1].op != Op::Jmp || target(code[i + 1]) < 0 ||
          !goesBehind(code[i], i + 1))
        continue;
      if (live.empty())
        live = p.liveRegs(f);
      const auto sym = code[i + 1].sym;
      const int before = size();
      if (!invert(i, sym, live, true))
        continue;
      code.erase(code.begin() + i + 1 + (size() - before));
      any = true;
      indexLabels();
      live.clear();
    }
    return any;
  }

  bool removeLabels() {
    std::unordered_set<std::string> used;
    for (const auto &i : code)
      if (isBranch(i.op))
        used.insert(i.sym);
    const auto before = code.size();
    code.erase(std::remove_if(code.begin(), code.end(),
                              [&](const Ins &i) {
                                return i.op == Op::Label &&
                                       !used.count(i.sym) &&
                                       !p.isNamedByRaw(i.sym);
                              }),
               code.end());
    return code.size() != before;
  }

  bool containsRaw(int from, int to) const {
    return std::any_of(code.begin() + from, code.begin() + to,
                       [](const Ins &i) { return i.op == Op::Raw; });
  }

  // Replaces a jump by the code it jumps to if nothing falls into that code.
  bool moveBlock() {
    indexLabels();
    for (int i = 0; i < size(); ++i) {
      if (code[i].op != Op::Jmp || target(code[i]) < 0)
        continue;
      const int begin = firstLabel(target(code[i]));
      if (begin == 0 || !endsFlow(code[begin - 1].op))
        continue;
      int end = begin;
      while (end < size() && !endsFlow(code[end].op))
        ++end;
      if (end == size())
        continue;
      ++end;
      if ((begin <= i && i < end) || containsRaw(begin, end) ||
          !isBalanced(code, begin, end))
        continue;
      Code block(code.begin() + begin, code.begin() + end);
      Code out;
      for (int k = 0; k < size(); ++k)
        if (k == i)
          out.insert(out.end(), block.begin(), block.end());
        else if (k < begin || k >= end)
          out.push_back(std::move(code[k]));
      code = std::move(out);
      return true;
    }
    return false;
  }

  // Moves the condition of a loop to its end, which saves the jump back:
  //
  //   .h; test; jz a, e; body; jmp h; .e
  //   =>  jmp h; .b; body; .h; test; jnz a, b; .e
  //
  //   .h; test; jl a, b, b; way out; .b; body; jmp h
  //   =>  jmp h; .b; body; .h; test; jl a, b, b; way out
  //
  // The new jump in front goes away when the first test is known to succeed.
  // A test with effects cannot be skipped; there it is better to keep the way
  // of a value from the test to the body in plain sight of the other passes.
  bool rotateLoop() {
    indexLabels();
    for (int j = 0; j < size(); ++j) {
      if (code[j].op != Op::Jmp || target(code[j]) < 0)
        continue;
      const int head = firstLabel(target(code[j]));
      if (head > 0 && endsFlow(code[head - 1].op))
        continue;
      int branch = skipLabels(head);
      while (branch < j && isPure(code[branch].op))
        ++branch;
      if (branch >= j || !isBranch(code[branch].op) ||
          code[branch].op == Op::Jmp)
        continue;
      int body = branch + 1;
      const bool leavesAtEnd = goesBehind(code[branch], j);
      if (!leavesAtEnd) {
        const int t = target(code[branch]);
        if (t <= branch || t >= j)
          continue;
        body = firstLabel(t);
        if (body == branch + 1 || !endsFlow(code[body - 1].op))
          continue;
      }
      if (!isBalanced(code, branch + 1, body) || !isBalanced(code, body, j))
        continue;
      std::string bodyLabel;
      if (leavesAtEnd) {
        bodyLabel = p.newName(code[head].sym);
        if (!invert(branch, bodyLabel, p.liveRegs(f), false))
          continue;
      }
      Code out(code.begin(), code.begin() + head);
      out.push_back(makeSym(Op::Jmp, code[head].sym));
      out.back().line = code[branch].line;
      if (!bodyLabel.empty())
        out.push_back(makeSym(Op::Label, bodyLabel));
      out.insert(out.end(), code.begin() + body, code.begin() + j);
      out.insert(out.end(), code.begin() + head, code.begin() + body);
      out.insert(out.end(), code.begin() + j + 1, code.end());
      code = std::move(out);
      return true;
    }
    return false;
  }
};

// Lets a jump skip a branch whose outcome is certain when coming from there,
// as in the second test of `x == 0 || y == 0` or the first test of a loop.
class JumpThreading {
public:
  JumpThreading(Program &program, int function, Facts &facts)
      : p(program), f(p.m.functions[function]), facts(facts), code(f.code) {}

  bool run() {
    const auto &flow = facts.flow();
    live = p.liveRegs(f);
    std::vector<std::pair<int, std::string>> edits;
    for (int b = 0; b < int(flow.blocks.size()); ++b) {
      const auto &block = flow.blocks[b];
      const Ins &last = code[block.end - 1];
      if (!facts.isReached(b) || block.taken < 0)
        continue;
      State st = facts.at(b);
      for (int i = block.begin; i < block.end - 1; ++i)
        facts.step(st, code[i]);
      if (!facts.refine(st, State(st), last, true))
        continue;
      facts.step(st, last);
      const auto sym = follow(flow.blocks[block.taken], st);
      if (!sym.empty() && sym != last.sym)
        edits.push_back({block.end - 1, sym});
    }
    for (const auto &[at, sym] : edits)
      code[at].sym = sym;
    // From the back, so that positions stay valid.
    for (auto it = newLabels.rbegin(); it != newLabels.rend(); ++it)
      code.insert(code.begin() + it->first, makeSym(Op::Label, it->second));
    return !edits.empty();
  }

private:
  Program &p;
  Function &f;
  Facts &facts;
  Code &code;
  std::vector<unsigned> live;
  std::map<int, std::string> newLabels; // by position

  // Where control ends up after entering the block with these facts, if it
  // can go there directly; otherwise empty.
  std::string follow(const Block &block, const State &start) {
    State st = start;
    unsigned written = 0;
    for (int i = block.begin; i < block.end; ++i) {
      const Ins &ins = code[i];
      if (ins.op == Op::Label)
        continue;
      if (isPure(ins.op)) {
        facts.step(st, ins);
        written |= p.defined(ins, f);
        continue;
      }
      if (!isBranch(ins.op) || ins.op == Op::Jmp)
        return {};
      const auto taken = facts.outcome(st, ins);
      if (!taken || (!*taken && i + 1 >= int(code.size())))
        return {};
      if (*taken && (block.taken < 0 ||
                     code[facts.flow().blocks[block.taken].begin].op !=
                         Op::Label))
        return {};
      // Skipping the block must not be noticed.
      const unsigned needed =
          *taken ? live[facts.flow().blocks[block.taken].begin]
                 : p.regsBefore(code[i + 1], f, live[i + 1]);
      for (int r = A; r <= CarryBit; ++r)
        if ((needed & written & bit(r)) && st[r] != start[r])
          return {};
      if (*taken)
        return ins.sym;
      if (code[i + 1].op == Op::Label)
        return code[i + 1].sym;
      auto &label = newLabels[i + 1];
      if (label.empty())
        label = p.newName(ins.sym);
      return label;
    }
    return {};
  }
};

// ---------------------------------------------------------------------------
// Identical endings

// Where several paths end in the same instructions and then meet, return or
// halt, one copy is enough.
class TailMerging {
public:
  TailMerging(Program &program, Function &function)
      : p(program), f(function), code(function.code) {}

  bool run() {
    bool any = false;
    while (mergeBest())
      any = true;
    return any;
  }

private:
  Program &p;
  Function &f;
  Code &code;
  std::vector<unsigned> live;

  struct Ending {
    int end;    // behind the last instruction to compare
    bool falls; // reaches the meeting point without a jump
  };

  static bool equal(const Ins &x, const Ins &y) {
    return x.op == y.op && x.r1 == y.r1 && x.r2 == y.r2 && x.imm == y.imm &&
           x.sym == y.sym && x.off == y.off;
  }

  // Innermost pair around each position, or 0.
  std::vector<int> enclosingPairs() const {
    std::vector<int> result(code.size()), open;
    const auto pairs = findPairs(code);
    for (int i = 0; i < int(code.size()); ++i) {
      if (isPairOp(code[i].op) && !opensPair(code[i].op) && !open.empty())
        open.pop_back();
      result[i] = open.empty() ? 0 : open.back();
      if (opensPair(code[i].op) && pairs.at(code[i].id).second > i)
        open.push_back(code[i].id);
    }
    return result;
  }

  // Number of equal instructions before both positions. Pairs must be equal as
  // a whole.
  int commonLength(int x, int y) const {
    int length = 0, best = 0;
    std::map<int, int> open; // ids in the one copy -> ids in the other
    while (x - length > 0 && y - length > 0) {
      const Ins &i = code[x - length - 1], &k = code[y - length - 1];
      if (i.op == Op::Label || isBlockEnd(i.op) || i.op == Op::Raw ||
          !equal(i, k) || y - length - 1 == x || x - length - 1 == y)
        break;
      if (isPairOp(i.op)) {
        if (!opensPair(i.op))
          open[i.id] = k.id;
        else if (const auto at = open.find(i.id);
                 at != open.end() && at->second == k.id)
          open.erase(at);
        else
          break;
      }
      ++length;
      // One of the copies becomes a jump, which destroys c:d.
      if (open.empty() &&
          !(p.regsBefore(i, f, live[x - length]) & MaskCD))
        best = length;
    }
    return best;
  }

  bool mergeBest() {
    std::map<std::string, std::vector<Ending>> meetings;
    std::unordered_map<std::string, std::string> group; // label -> first label
    for (std::size_t i = 0; i < code.size(); ++i)
      if (code[i].op == Op::Label) {
        const bool first = i == 0 || code[i - 1].op != Op::Label;
        group[code[i].sym] = first ? code[i].sym : group[code[i - 1].sym];
        if (first && i > 0 && !endsFlow(code[i - 1].op))
          meetings[code[i].sym].push_back({int(i), true});
      }
    for (int i = 0; i < int(code.size()); ++i) {
      if (code[i].op == Op::Jmp) {
        const auto at = group.find(code[i].sym);
        meetings[at == group.end() ? code[i].sym : at->second].push_back(
            {i, false});
      } else if (code[i].op == Op::Ret) {
        meetings[".ret"].push_back({i, false});
      } else if (code[i].op == Op::Halt) {
        meetings[".halt"].push_back({i, false});
      }
    }
    const auto enclosing = enclosingPairs();
    live = p.liveRegs(f);
    int bestGain = 0, bestLength = 0;
    Ending keep{}, drop{};
    for (const auto &[name, endings] : meetings)
      for (std::size_t x = 0; x < endings.size(); ++x)
        for (std::size_t y = x + 1; y < endings.size(); ++y) {
          Ending a = endings[x], b = endings[y];
          if (b.falls)
            std::swap(a, b);
          if (b.falls || enclosing[b.end] != enclosing[a.falls ? a.end - 1
                                                              : a.end])
            continue;
          const int length = commonLength(a.end, b.end);
          int gain = 0;
          for (int k = 1; k <= length; ++k)
            gain += expectedSize(code[b.end - k]);
          // The end itself is replaced by a jump, which a jump already pays
          // for. Joining paths also makes the backend forget what c:d holds.
          gain += nominalSize(code[b.end]) - 5 - 1;
          if (length > 0 && gain > bestGain) {
            bestGain = gain;
            bestLength = length;
            keep = a;
            drop = b;
          }
        }
    if (bestGain <= 0)
      return false;
    const auto label = p.newName("__tail");
    Code out;
    for (int i = 0; i < int(code.size()); ++i) {
      if (i == keep.end - bestLength)
        out.push_back(makeSym(Op::Label, label));
      if (i == drop.end - bestLength) {
        out.push_back(makeSym(Op::Jmp, label));
        out.back().line = code[drop.end].line;
      }
      if (i < drop.end - bestLength || i > drop.end)
        out.push_back(code[i]);
    }
    code = std::move(out);
    return true;
  }
};

// ---------------------------------------------------------------------------
// Locals on the hardware stack
//
// The stack is separate from the 64 KB that hold code and data, and Push and
// Pop take one byte while a store or load takes about three. So a local whose
// accesses follow each other like this
//
//   st [x], a; ...; ld a, [x]; ...; ld b, [x]
//
// becomes `push a; ...; pop a; push a; ...; pop b`, provided that control
// always passes from one access to the next and the stack is balanced between.

class StackAllocation {
public:
  StackAllocation(Program &program, int function)
      : p(program), code(p.m.functions[function].code) {}

  // `isPrivate` tells whether only this function accesses an object.
  bool run(const std::function<bool(const std::string &)> &isPrivate) {
    bool any = false;
    while (convertOne(isPrivate))
      any = true;
    return any;
  }

private:
  Program &p;
  Code &code;
  using Accesses = std::vector<int>; // positions
  std::unordered_map<std::string, Accesses> jumps; // by label

  // Whether control that passes `from` always arrives at `to` (or never leaves
  // the code in between) with a balanced stack, and nothing jumps in between.
  bool isClosed(int from, int to) const {
    auto inside = [&](int i) { return from < i && i < to; };
    std::unordered_set<std::string> labels;
    for (int i = from + 1; i < to; ++i)
      if (code[i].op == Op::Label) {
        if (p.isNamedByRaw(code[i].sym))
          return false;
        labels.insert(code[i].sym);
        if (const auto at = jumps.find(code[i].sym);
            at != jumps.end() &&
            !std::all_of(at->second.begin(), at->second.end(), inside))
          return false;
      }
    for (int i = from + 1; i < to; ++i) {
      const Ins &ins = code[i];
      if (ins.op == Op::Ret || (isBranch(ins.op) && !labels.count(ins.sym)))
        return false;
      if (ins.op == Op::Raw &&
          (p.isEntry(ins) || p.isJumper(ins) || p.raw(ins).stack))
        return false;
    }
    return isBalanced(code, from + 1, to);
  }

  bool convertOne(const std::function<bool(const std::string &)> &isPrivate) {
    jumps.clear();
    std::map<std::pair<std::string, int>, Accesses> bytes, pointers;
    for (int i = 0; i < int(code.size()); ++i) {
      const Ins &ins = code[i];
      if (isBranch(ins.op))
        jumps[ins.sym].push_back(i);
      if (ins.op == Op::Ld || ins.op == Op::St)
        bytes[{ins.sym, ins.off}].push_back(i);
      if (ins.op == Op::LdPtr)
        pointers[{ins.sym, ins.off}].push_back(i);
    }
    struct Candidate {
      Accesses at;
      bool isPointer;
    };
    std::vector<Candidate> candidates;
    for (const auto &[cell, at] : bytes) {
      const auto &[sym, off] = cell;
      const int o = p.object(sym);
      if (o < 0 || !Program::isTracked(p.m.objects[o]) || !isPrivate(sym) ||
          pointers.count({sym, off - 1}))
        continue;
      const auto pointer = pointers.find({sym, off});
      if (pointer == pointers.end()) {
        if (at.size() > 1 && code[at[0]].op == Op::St)
          candidates.push_back({at, false});
        continue;
      }
      // A pointer: both halves are stored once, then only used together.
      const auto high = bytes.find({sym, off + 1});
      if (high == bytes.end() || pointers.count({sym, off + 1}) ||
          at.size() != 1 || high->second.size() != 1 ||
          code[at[0]].op != Op::St || code[high->second[0]].op != Op::St)
        continue;
      Accesses all{at[0], high->second[0]};
      std::sort(all.begin(), all.end());
      if (all[1] > pointer->second[0])
        continue;
      all.insert(all.end(), pointer->second.begin(), pointer->second.end());
      candidates.push_back({all, true});
    }
    // Short stretches first: they nest inside of the longer ones.
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const Candidate &x, const Candidate &y) {
                       return x.at.back() - x.at.front() <
                              y.at.back() - y.at.front();
                     });
    for (const auto &c : candidates) {
      bool closed = true;
      for (std::size_t k = 1; closed && k < c.at.size(); ++k)
        closed = isClosed(c.at[k - 1], c.at[k]);
      if (closed) {
        convert(c.at, c.isPointer);
        return true;
      }
    }
    return false;
  }

  void convert(const Accesses &at, bool isPointer) {
    std::map<int, Code> replacement;
    std::vector<std::pair<int, int>> stack; // pushed: id, offset
    const int base = code[at.back()].off;
    for (std::size_t k = 0; k < at.size(); ++k) {
      const Ins &ins = code[at[k]];
      const bool last = k + 1 == at.size();
      Code &out = replacement[at[k]];
      auto push = [&](int r, int off) {
        stack.push_back({p.newId(), off});
        out.push_back(make(Op::Push, r));
        out.back().id = stack.back().first;
      };
      auto pop = [&](int r) {
        out.push_back(make(Op::Pop, r));
        out.back().id = stack.back().first;
        stack.pop_back();
      };
      if (ins.op == Op::LdPtr) {
        const int top = stack.back().second == base ? D : C;
        const int below = top == D ? C : D;
        pop(top);
        pop(below);
        if (!last) {
          push(below, below == D ? base : base + 1);
          push(top, top == D ? base : base + 1);
        }
        continue;
      }
      if (k > 0 && !isPointer)
        pop(ins.op == Op::Ld ? ins.r1 : int(C)); // a store leaves c undefined
      if (!last)
        push(ins.r1, ins.off);
    }
    Code out;
    for (int i = 0; i < int(code.size()); ++i)
      if (const auto by = replacement.find(i); by != replacement.end())
        for (auto &ins : by->second) {
          ins.line = code[i].line;
          out.push_back(std::move(ins));
        }
      else
        out.push_back(std::move(code[i]));
    code = std::move(out);
  }
};

// ---------------------------------------------------------------------------
// The order of things

class Optimizer {
public:
  explicit Optimizer(Program &program) : p(program), m(program.m) {}

  void run() {
    prune();
    simplify();
    inlineFunctions();
    if (expandIndexes())
      simplify();
    sinkStores();
    allocateOnStack();
    simplify();
    if (expandFrames())
      simplify();
    if (jumpToCallees())
      simplify();
    // What the last steps expose for each other.
    for (int round = 0; round < 8; ++round) {
      bool changed = sinkStores();
      changed |= allocateOnStack();
      changed |= jumpToCallees();
      for (auto &f : m.functions)
        changed |= TailMerging(p, f).run();
      if (!changed)
        break;
      simplify();
    }
    if (initializeStatically())
      simplify();
    chooseScratchRegisters();
    splitObjects();
    removeObjects();
    findConflicts();
  }

private:
  Program &p;
  Module &m;

  int functionCount() const { return int(m.functions.size()); }

  // ---- Cleanup, after which every other step starts from tidy code

  void simplify() {
    // Every rewrite is supposed to make progress. The limit only guards
    // against two of them undoing each other.
    for (int round = 0; round < 60; ++round) {
      bool changed = propagate();
      changed |= reuseValues();
      for (int f = 0; f < functionCount(); ++f) {
        changed |= ControlFlow(p, m.functions[f]).run();
        changed |= Peephole(p, m.functions[f]).run();
        changed |= PairRemoval(p, m.functions[f]).run();
      }
      changed |= threadJumps();
      changed |= eliminateDead();
      changed |= findPrivateObjects();
      prune();
      changed |= loopTailRecursion();
      if (!changed)
        break;
    }
  }

  bool propagate() {
    p.forgetAssumptions();
    const auto summary = p.summarize();
    // First what is known at the calls, then again with that knowledge.
    std::vector<std::optional<Facts::Entry>> entries(m.functions.size());
    std::vector<std::unique_ptr<Facts>> facts;
    for (int f = 0; f < functionCount(); ++f) {
      facts.push_back(
          std::make_unique<Facts>(p, summary, f, Facts::Entry{}));
      const auto &code = m.functions[f].code;
      const auto &blocks = facts[f]->flow().blocks;
      for (int b = 0; b < int(blocks.size()); ++b) {
        if (!facts[f]->isReached(b))
          continue;
        State st = facts[f]->at(b);
        for (int i = blocks[b].begin; i < blocks[b].end; ++i) {
          if (const int g = p.callee(code[i]); g >= 0) {
            auto here = facts[f]->atCall(st, code[i]);
            if (!entries[g]) {
              entries[g] = std::move(here);
            } else {
              for (auto it = entries[g]->begin(); it != entries[g]->end();) {
                const auto at = here.find(it->first);
                it = at == here.end() || at->second != it->second
                         ? entries[g]->erase(it)
                         : std::next(it);
              }
            }
          }
          facts[f]->step(st, code[i]);
        }
      }
    }
    for (int f = 1; f < functionCount(); ++f)
      if (entries[f] && !entries[f]->empty())
        facts[f] = std::make_unique<Facts>(p, summary, f, *entries[f]);
    bool changed = false;
    for (int f = 0; f < functionCount(); ++f)
      changed |= Propagation(p, f, *facts[f]).run();
    if (changed)
      p.enforceAssumptions();
    return changed;
  }

  bool reuseValues() {
    p.forgetAssumptions();
    const auto summary = p.summarize();
    bool changed = false;
    for (int f = 0; f < functionCount(); ++f) {
      Facts facts(p, summary, f, {});
      changed |= Reuse(p, f, facts).run();
    }
    if (changed)
      p.enforceAssumptions();
    return changed;
  }

  bool threadJumps() {
    p.forgetAssumptions();
    const auto summary = p.summarize();
    bool changed = false;
    for (int f = 0; f < functionCount(); ++f) {
      Facts facts(p, summary, f, {});
      changed |= JumpThreading(p, f, facts).run();
    }
    if (changed)
      p.enforceAssumptions();
    return changed;
  }

  // Deletes what computes values nobody needs, including stores to locals.
  bool eliminateDead() {
    const auto summary = p.summarize();
    Liveness liveness(p, summary);
    bool changed = false;
    std::vector<unsigned> results(m.functions.size());
    std::set<int> emptyFrames;
    for (int f = 0; f < functionCount(); ++f) {
      auto &code = m.functions[f].code;
      const bool savesObjects = !escapedInCycle(f).empty();
      liveness.walk(f, [&](int i, const Live &after) {
        Ins &ins = code[i];
        auto remove = [&] {
          ins = nop();
          changed = true;
          return false;
        };
        switch (ins.op) {
        case Op::Mov: case Op::Ldi: case Op::Adi: case Op::Ld: case Op::LdInd:
          return (after.regs & bit(ins.r1)) || remove();
        case Op::Add: case Op::Sub: case Op::And: case Op::Or: case Op::Xor:
        case Op::Shr: case Op::Inc: case Op::Dec: case Op::Adc: case Op::Sbc:
          return (after.regs & (bit(ins.r1) | MaskCarry)) || remove();
        case Op::Index:
          if (!(after.regs & MaskCD))
            return remove();
          if (!(after.regs & MaskC)) {
            const int line = ins.line;
            ins = make(ins.imm.value & IndexDown ? Op::Sub : Op::Add, D, A);
            ins.line = line;
            changed = true;
          }
          return true;
        case Op::LdPtr: {
          const unsigned needed = after.regs & MaskCD;
          if (!needed)
            return remove();
          if (needed != MaskCD) {
            const int line = ins.line;
            ins = needed == MaskD ? makeSym(Op::Ld, ins.sym, D, ins.off)
                                  : makeSym(Op::Ld, ins.sym, C, ins.off + 1);
            ins.line = line;
            changed = true;
          }
          return true;
        }
        case Op::St: {
          const int c = p.cell(summary, ins.sym, ins.off);
          return !summary.cells[c].tracked || after.cells.test(c) || remove();
        }
        case Op::FrameRestore:
          if (savesObjects || liveness.savedBy(ins.id).any())
            return true;
          emptyFrames.insert(ins.id);
          return remove();
        case Op::Call: case Op::Jmp:
          if (const int g = p.callee(ins); g >= 0)
            results[g] |= ins.op == Op::Call ? after.regs
                                             : m.functions[f].retRegs;
          return true;
        default:
          return true;
        }
      });
    }
    for (int f = 0; f < functionCount(); ++f) {
      auto &function = m.functions[f];
      if (!emptyFrames.empty())
        for (auto &i : function.code)
          if (i.op == Op::FrameSave && emptyFrames.count(i.id))
            i = nop();
      // Arguments and results that nobody looks at.
      if (f > 0 && !function.noInline && !p.isExposed(f)) {
        const unsigned args = function.argRegs & liveness.atStart(f, 0).regs;
        const unsigned rets = function.retRegs & results[f];
        changed |= args != function.argRegs || rets != function.retRegs;
        function.argRegs = args;
        function.retRegs = rets;
      }
      compact(function.code);
    }
    return changed;
  }

  // Names that occur as addresses rather than as operands of Ld and St.
  std::set<std::string> addressesTaken() const {
    std::set<std::string> names;
    for (const auto &f : m.functions)
      for (const auto &i : f.code)
        if ((i.op == Op::Ldi || i.op == Op::Adi) && i.imm.kind != Imm::Const)
          names.insert(i.imm.sym);
    for (const auto &o : m.objects)
      for (const auto &[at, imm] : o.addressInit)
        names.insert(imm.sym);
    return names;
  }

  // An object whose address no longer occurs cannot be pointed to.
  bool findPrivateObjects() {
    const auto taken = addressesTaken();
    bool changed = false;
    for (auto &o : m.objects)
      if (o.escaped && !o.global && !taken.count(o.name) &&
          !p.isNamedByRaw(o.name)) {
        o.escaped = false;
        changed = true;
      }
    return changed;
  }

  // Drops functions that cannot be reached from the entry.
  void prune() {
    std::vector<char> kept(m.functions.size());
    std::vector<int> work{0};
    kept[0] = true;
    auto keep = [&](int g) {
      if (g >= 0 && !kept[g]) {
        kept[g] = true;
        work.push_back(g);
      }
    };
    auto keepNamed = [&](const std::string &name) {
      if (name.compare(0, 5, "__fn_") == 0)
        keep(p.function(name.substr(5)));
    };
    for (const auto &name : addressesTaken())
      keepNamed(name);
    while (!work.empty()) {
      const int f = work.back();
      work.pop_back();
      for (const auto &i : m.functions[f].code) {
        keep(p.callee(i));
        if (i.op == Op::Raw)
          for (const auto &name : p.raw(i).names)
            keepNamed(name);
      }
    }
    std::vector<Function> functions;
    for (std::size_t f = 0; f < kept.size(); ++f)
      if (kept[f])
        functions.push_back(std::move(m.functions[f]));
    m.functions = std::move(functions);
    p.refresh();
  }

  // ---- Calls

  // Positions of calls that are directly followed by a return.
  std::vector<int> tailCalls(const Code &code) const {
    std::vector<int> result;
    int depth = 0;
    for (int i = 0; i < int(code.size()); ++i) {
      if (isPairOp(code[i].op))
        depth += opensPair(code[i].op) ? 1 : -1;
      if (code[i].op != Op::Call || depth > 0 || p.callee(code[i]) < 0)
        continue;
      std::size_t next = i + 1;
      while (next < code.size() && code[next].op == Op::Label)
        ++next;
      if (next < code.size() && code[next].op == Op::Ret)
        result.push_back(i);
    }
    return result;
  }

  // A function that ends by calling itself is a loop.
  bool loopTailRecursion() {
    bool changed = false;
    for (int f = 1; f < functionCount(); ++f) {
      auto &code = m.functions[f].code;
      std::string start;
      for (const int i : tailCalls(code)) {
        if (p.callee(code[i]) != f)
          continue;
        if (start.empty())
          start = p.newName("__loop_" + m.functions[f].name);
        const int line = code[i].line;
        code[i] = makeSym(Op::Jmp, start);
        code[i].line = line;
      }
      if (start.empty())
        continue;
      code.insert(code.begin(), makeSym(Op::Label, start));
      changed = true;
    }
    return changed;
  }

  // call f; ret   =>   jmp f
  bool jumpToCallees() {
    bool changed = false;
    for (int f = 1; f < functionCount(); ++f) {
      auto &code = m.functions[f].code;
      for (const int i : tailCalls(code)) {
        const int line = code[i].line;
        code[i] = makeSym(Op::Jmp, "__fn_" + code[i].sym);
        code[i].line = line;
        changed = true;
      }
    }
    return changed;
  }

  void inlineCall(Function &caller, int at, const Function &callee) {
    std::unordered_map<std::string, std::string> labels;
    std::unordered_map<int, int> ids;
    for (const auto &i : callee.code)
      if (i.op == Op::Label)
        labels[i.sym] = p.newName(i.sym);
    const auto end = p.newName("__end_" + callee.name);
    Code body;
    for (Ins i : callee.code) {
      if (i.id) {
        auto &id = ids[i.id];
        if (!id)
          id = p.newId();
        i.id = id;
      }
      if (const int g = p.tailCallee(i); g >= 0) {
        i.op = Op::Call;
        i.sym = m.functions[g].name;
        body.push_back(i);
        i.op = Op::Ret;
      }
      if (i.op == Op::Ret)
        i = makeSym(Op::Jmp, end);
      else if (const auto label = labels.find(i.sym);
               label != labels.end() &&
               (i.op == Op::Label || isBranch(i.op)))
        i.sym = label->second;
      body.push_back(std::move(i));
    }
    body.push_back(makeSym(Op::Label, end));
    auto &code = caller.code;
    code.erase(code.begin() + at);
    code.insert(code.begin() + at, body.begin(), body.end());
  }

  void inlineEverywhere(const std::string &name) {
    const Function callee = m.functions[p.function(name)];
    for (auto &f : m.functions)
      for (int i = int(f.code.size()); i-- > 0;)
        if (f.code[i].op == Op::Call && f.code[i].sym == name)
          inlineCall(f, i, callee);
    prune();
  }

  // Number of copies inlining would make, or 0 if it is not possible.
  int copiesIfInlined(int g, const std::vector<int> &components) const {
    const auto &f = m.functions[g];
    if (g == 0 || f.noInline || components[g] >= 0 || f.code.empty() ||
        !endsFlow(f.code.back().op) ||
        p.isNamedByRaw("__fn_" + f.name))
      return 0;
    int calls = 0;
    for (const auto &caller : m.functions)
      for (const auto &i : caller.code) {
        if (p.tailCallee(i) == g)
          return 0;
        calls += i.op == Op::Call && i.sym == f.name;
      }
    for (const auto &i : f.code)
      if (i.op == Op::FrameSave ||
          (i.op == Op::Raw && calls > 1 && !p.raw(i).defined.empty()))
        return 0;
    // Raw that jumps between functions relies on what is on the stack.
    if (p.hasOpenRaw(g))
      for (int other = 0; other < functionCount(); ++other)
        if (other != g && p.hasOpenRaw(other))
          return 0;
    return calls;
  }

  int totalSize() const {
    std::unordered_set<std::string> named;
    int size = 0;
    for (const auto &f : m.functions)
      for (const auto &i : f.code) {
        size += expectedSize(i);
        named.insert(i.imm.sym);
        named.insert(i.sym);
      }
    for (const auto &o : m.objects)
      if (named.count(o.name))
        size += o.size;
    return size;
  }

  // Functions with one call always go in. Others are tried out: how much of
  // the body disappears for the arguments at hand is hard to tell beforehand.
  void inlineFunctions() {
    long budget = 3000000; // instructions simplified in trials
    std::set<std::string> rejected;
    for (;;) {
      auto components = p.components();
      bool single = false;
      for (int g = 1; g < functionCount();) {
        if (copiesIfInlined(g, components) != 1) {
          ++g;
          continue;
        }
        inlineEverywhere(m.functions[g].name);
        components = p.components();
        single = true;
        g = 1;
      }
      if (single)
        simplify();
      components = p.components();
      const auto name = nextCandidate(components, rejected);
      if (name.empty()) {
        if (single)
          continue;
        return;
      }
      rejected.insert(name);
      const int g = p.function(name);
      const int copies = copiesIfInlined(g, components);
      const int body = expectedSize(m.functions[g].code) - 3;
      const int calls = copies * 9;
      if (copies * body > 3 * (calls + body))
        continue;
      long work = 0;
      for (const auto &f : m.functions)
        work += 20 * long(f.code.size());
      if (budget < work)
        continue;
      budget -= work;
      Module copy = m;
      Program trialProgram(p, copy);
      Optimizer trial(trialProgram);
      trial.inlineEverywhere(name);
      trial.simplify();
      if (trial.totalSize() < totalSize())
        p.adopt(trialProgram);
    }
  }
  // A function not tried yet, callees before callers.
  std::string nextCandidate(const std::vector<int> &components,
                            const std::set<std::string> &tried) const {
    std::vector<char> visited(m.functions.size());
    std::string found;
    std::function<void(int)> visit = [&](int f) {
      if (visited[f] || !found.empty())
        return;
      visited[f] = true;
      for (const auto &i : m.functions[f].code)
        if (const int g = p.callee(i); g >= 0)
          visit(g);
      if (found.empty() && !tried.count(m.functions[f].name) &&
          copiesIfInlined(f, components) > 0)
        found = m.functions[f].name;
    };
    for (int f = 0; f < functionCount(); ++f)
      visit(f);
    return found;
  }

  // Replaces every Index that is left by a full 16-bit addition.
  bool expandIndexes() {
    bool changed = false;
    for (auto &f : m.functions) {
      Code out;
      for (auto &ins : f.code) {
        if (ins.op != Op::Index) {
          out.push_back(std::move(ins));
          continue;
        }
        for (auto &part : longAddition(ins.imm.value)) {
          part.line = ins.line;
          out.push_back(std::move(part));
        }
        changed = true;
      }
      f.code = std::move(out);
    }
    return changed;
  }
  // The carry the CPU leaves after add is not reliable, so it is worked out
  // from the operands: x + y = (x | y) + (x & y), and the carry of that is the
  // sign bit of (x & y) | ((x | y) & ~sum).
  Code longAddition(int how) {
    const bool down = how & IndexDown;
    Code out;
    auto emit = [&](Op op, int r1, int r2 = NoReg) {
      out.push_back(make(op, r1, r2));
    };
    auto load = [&](int r, int value) {
      out.push_back(makeImm(Op::Ldi, r, constant(value)));
    };
    auto complement = [&] { // p - i == ~(~p + i)
      if (down) {
        load(B, 255);
        emit(Op::Xor, D, B);
      }
    };
    const bool hasHigh = how & (IndexWord | IndexSigned);
    const int id = hasHigh ? p.newId() : 0;
    if (hasHigh) {
      emit(Op::Push, how & IndexWord ? B : A);
      out.back().id = id;
    }
    complement();
    emit(Op::Mov, B, A);
    emit(Op::And, B, D);
    emit(Op::Or, A, D);
    emit(Op::Mov, D, A);
    emit(Op::Add, D, B);
    emit(Op::Or, A, D);
    emit(Op::Xor, A, D);
    emit(Op::Or, A, B);
    load(B, 7);
    emit(Op::Shr, A, B); // minus the carry
    emit(down ? Op::Add : Op::Sub, C, A);
    complement();
    if (hasHigh) {
      emit(Op::Pop, A);
      out.back().id = id;
      if (how & IndexSigned) {
        load(B, 7);
        emit(Op::Shr, A, B);
      }
      emit(down ? Op::Sub : Op::Add, C, A);
    }
    return out;
  }

  // ---- Locals

  // Moves a store behind a branch if only one direction needs it. On its own
  // that saves nothing, but the other direction may then leave the function
  // while the local is on the stack.
  bool sinkStores() {
    bool changed = false;
    while (sinkOneStore())
      changed = true;
    return changed;
  }
  bool sinkOneStore() {
    const auto summary = p.summarize();
    const Liveness liveness(p, summary);
    for (int f = 0; f < functionCount(); ++f) {
      auto &code = m.functions[f].code;
      std::unordered_map<std::string, int> references;
      for (const auto &i : code)
        if (isBranch(i.op))
          ++references[i.sym];
      const auto &blocks = liveness.flow(f).blocks;
      for (const auto &block : blocks) {
        const int end = block.end - 1;
        if (!isBranch(code[end].op) || block.taken < 0 || block.fall < 0)
          continue;
        for (int i = block.begin; i < end; ++i) {
          if (code[i].op != Op::St)
            continue;
          const int c = p.cell(summary, code[i].sym, code[i].off);
          if (!summary.cells[c].tracked || !canMove(f, i, end))
            continue;
          const bool taken = liveness.atStart(f, block.taken).cells.test(c);
          const bool fall = liveness.atStart(f, block.fall).cells.test(c);
          if (taken == fall)
            continue;
          int to = end + 1;
          if (taken) {
            to = blocks[block.taken].begin;
            // The store must only be reached through this branch.
            if (to <= end || !endsFlow(code[to - 1].op) ||
                code[to].op != Op::Label ||
                (to + 1 < int(code.size()) && code[to + 1].op == Op::Label) ||
                references[code[to].sym] != 1 ||
                p.isNamedByRaw(code[to].sym))
              continue;
            ++to;
          }
          const Ins store = code[i];
          code.insert(code.begin() + to, store);
          code.erase(code.begin() + i);
          return true;
        }
      }
    }
    return false;
  }
  // Whether the store at i can wait until after position `end`.
  bool canMove(int f, int i, int end) const {
    const auto &function = m.functions[f];
    const Ins &store = function.code[i];
    for (int k = i + 1; k <= end; ++k) {
      const Ins &ins = function.code[k];
      if (p.hasFixedRegisters(ins) || ins.op == Op::FrameSave ||
          ins.op == Op::FrameRestore || ins.sym == store.sym ||
          (p.defined(ins, function) & bit(store.r1)))
        return false;
    }
    return true;
  }

  bool allocateOnStack() {
    std::unordered_map<std::string, int> users; // by object; -1 if several
    for (int f = 0; f < functionCount(); ++f)
      for (const auto &i : m.functions[f].code)
        if (i.op == Op::Ld || i.op == Op::St || i.op == Op::LdPtr) {
          const auto [at, added] = users.emplace(i.sym, f);
          if (!added && at->second != f)
            at->second = -1;
        }
    bool changed = false;
    for (int f = 0; f < functionCount(); ++f)
      changed |= StackAllocation(p, f).run([&](const std::string &name) {
        const auto at = users.find(name);
        return at == users.end() || at->second == f;
      });
    return changed;
  }

  // Escaped objects that a recursive call from f may overwrite.
  std::vector<int> escapedInCycle(int f) const {
    std::vector<int> result;
    for (std::size_t o = 0; o < m.objects.size(); ++o)
      if (m.objects[o].escaped && !m.objects[o].global &&
          p.inSameCycle(m.functions[f].name, m.objects[o].owner))
        result.push_back(int(o));
    return result;
  }

  // Turns FrameSave and FrameRestore into pushes and pops of the bytes that
  // are needed after the call.
  bool expandFrames() {
    const auto summary = p.summarize();
    Liveness liveness(p, summary);
    bool changed = false;
    std::vector<Object> stashes;
    std::vector<Ins> loops;
    for (int f = 0; f < functionCount(); ++f) {
      auto &function = m.functions[f];
      const auto live = p.liveRegs(function);
      Code out;
      std::map<int, std::vector<Ins>> pushed; // by frame id: Push, with address
      std::map<int, std::vector<int>> arrays;
      for (int i = 0; i < int(function.code.size()); ++i) {
        Ins &ins = function.code[i];
        if (ins.op != Op::FrameSave && ins.op != Op::FrameRestore) {
          out.push_back(std::move(ins));
          continue;
        }
        changed = true;
        const std::size_t begin = out.size();
        const bool saving = ins.op == Op::FrameSave;
        auto isFree = [&](int r) { return !(live[i] & bit(r)); };
        // Registers in use wait in memory while a loop needs all of them.
        std::vector<std::pair<int, std::string>> waiting;
        auto stash = [&](int r) {
          Object o;
          o.name = p.newName("__stash");
          o.size = 1;
          o.owner = function.name;
          stashes.push_back(o);
          waiting.push_back({r, o.name});
          out.push_back(makeSym(Op::St, o.name, r));
        };
        auto &cells = pushed[ins.id];
        auto &large = arrays[ins.id];
        if (saving) {
          for (int o : escapedInCycle(f)) {
            if (m.objects[o].size > 12) {
              large.push_back(o);
              continue;
            }
            for (int off = 0; off < m.objects[o].size; ++off)
              cells.push_back(makeSym(Op::Ld, m.objects[o].name, A, off));
          }
          const Bits &saved = liveness.savedBy(ins.id);
          std::map<std::pair<int, int>, bool> sorted;
          for (std::size_t c = 0; c < summary.cells.size(); ++c)
            if (saved.test(int(c)))
              sorted[{summary.cells[c].object, summary.cells[c].off}] = true;
          for (const auto &[at, unused] : sorted)
            cells.push_back(
                makeSym(Op::Ld, m.objects[at.first].name, A, at.second));
          for (int o : large)
            for (int r : {int(A), int(B)})
              if (o == large.front() && !isFree(r))
                stash(r);
          for (int o : large)
            copyArray(out, m.objects[o], true);
          for (const auto &[r, name] : waiting)
            out.push_back(makeSym(Op::Ld, name, r));
          const int r = isFree(A) ? A : isFree(B) ? B : D;
          for (auto &cell : cells) {
            cell.r1 = r;
            out.push_back(cell);
            out.push_back(make(Op::Push, r));
            out.back().id = cell.id = p.newId();
          }
        } else if (!cells.empty() || !large.empty()) {
          if (!isFree(A) && (!isFree(B) || !large.empty()))
            stash(A);
          if (!isFree(B) && !large.empty())
            stash(B);
          const int r = isFree(A) || !isFree(B) || !large.empty() ? A : B;
          for (std::size_t k = cells.size(); k-- > 0;) {
            out.push_back(make(Op::Pop, r));
            out.back().id = cells[k].id;
            out.push_back(makeSym(Op::St, cells[k].sym, r, cells[k].off));
          }
          for (std::size_t k = large.size(); k-- > 0;)
            copyArray(out, m.objects[large[k]], false);
          for (const auto &[reg, name] : waiting)
            out.push_back(makeSym(Op::Ld, name, reg));
        }
        for (std::size_t k = begin; k < out.size(); ++k)
          out[k].line = ins.line;
      }
      function.code = std::move(out);
    }
    m.objects.insert(m.objects.end(), stashes.begin(), stashes.end());
    p.refresh();
    return changed;
  }

  // Pushes or pops a whole object in a loop. The number of values on the stack
  // changes in the loop, which Push and Pop cannot express, so this is Raw.
  // It uses all registers: c:d for the address, b for the count.
  void copyArray(Code &out, const Object &o, bool save) {
    auto loop = [&](int from, int count) {
      const auto label = p.newName("__frame");
      const int first = save ? from : from + count - 1;
      auto address = [&](char half) {
        return std::string("db ") + half + o.name + "+" +
               std::to_string(first) + "\n";
      };
      Ins raw = make(Op::Raw);
      raw.text = "ldi c\n" + address('>') + "ldi d\n" + address('<') +
                 "ldi b\ndb " + std::to_string(count & 255) +
                 "\npush c\npush d\n." + label + "\npop d\npop c\n";
      if (save)
        raw.text += "rdm a\npush a\ninc d\nadc c\n";
      else // inc sets the carry if d was 0 before, so that c needs a borrow
        raw.text += "pop a\nwrm a\ndec d\nmov a, d\ninc a\nsbc c\n";
      raw.text += "push c\npush d\ndec b\n:" + label +
                  "\njnz b\npop d\npop c\n";
      raw.defs = MaskAll;
      raw.touchesMemory = true;
      p.addRaw(raw);
      out.push_back(raw);
    };
    std::vector<std::pair<int, int>> parts;
    for (int from = 0; from < o.size; from += 256)
      parts.push_back({from, std::min(256, o.size - from)});
    if (!save)
      std::reverse(parts.begin(), parts.end());
    for (const auto &[from, count] : parts)
      loop(from, count);
  }

  // ---- Data

  // The entry function runs once, so the first store of a constant to a local
  // can as well be part of the image.
  bool initializeStatically() {
    bool changed = false;
    while (initializeOne())
      changed = true;
    return changed;
  }
  bool initializeOne() {
    if (p.isExposed(0))
      return false;
    p.forgetAssumptions();
    const auto summary = p.summarize();
    const Liveness liveness(p, summary);
    Facts facts(p, summary, 0, {});
    auto &code = m.functions[0].code;
    const auto &flow = facts.flow();
    const int n = int(flow.blocks.size());
    if (n == 0 || p.hasOpenRaw(0))
      return false;
    // before[b]: blocks that may run before block b.
    std::vector<std::vector<char>> before(n, std::vector<char>(n));
    for (int from = 0; from < n; ++from) {
      std::vector<int> work;
      auto reach = [&](int b) {
        if (!before[b][from]) {
          before[b][from] = true;
          work.push_back(b);
        }
      };
      flow.eachNext(from, reach);
      while (!work.empty()) {
        const int b = work.back();
        work.pop_back();
        flow.eachNext(b, reach);
      }
    }
    auto writes = [&](const Ins &i, int cell) {
      if (i.op == Op::St)
        return p.cell(summary, i.sym, i.off) == cell;
      if (const int g = p.callee(i); g >= 0)
        return summary.effects[g].everything ||
               summary.effects[g].cells.test(cell);
      return false;
    };
    for (int b = 0; b < n; ++b) {
      if (!facts.isReached(b) || before[b][b])
        continue;
      State st = facts.at(b);
      for (int i = flow.blocks[b].begin; i < flow.blocks[b].end; ++i) {
        const Ins ins = code[i];
        const int c =
            ins.op == Op::St ? p.cell(summary, ins.sym, ins.off) : -1;
        if (c < 0 || !summary.cells[c].tracked ||
            !Facts::isImmediate(st[ins.r1]) ||
            liveness.atStart(0, 0).cells.test(c)) {
          facts.step(st, ins);
          continue;
        }
        bool first = true;
        for (int other = 0; other < n; ++other)
          if (other == b || before[b][other])
            for (int k = flow.blocks[other].begin;
                 k < (other == b ? i : flow.blocks[other].end); ++k)
              first = first && !writes(code[k], c);
        auto &object = m.objects[summary.cells[c].object];
        const int off = summary.cells[c].off;
        if (first && off < object.size) {
          setInitialValue(object, off, facts.immediate(st[ins.r1]));
          code.erase(code.begin() + i);
          p.enforceAssumptions();
          return true;
        }
        facts.step(st, ins);
      }
    }
    return false;
  }
  void setInitialValue(Object &o, int off, const Imm &imm) {
    o.addressInit.erase(
        std::remove_if(o.addressInit.begin(), o.addressInit.end(),
                       [&](const auto &entry) { return entry.first == off; }),
        o.addressInit.end());
    if (imm.kind != Imm::Const) {
      o.addressInit.push_back({off, imm});
      if (const int target = p.object(imm.sym); target >= 0)
        m.objects[target].escaped = true;
      return;
    }
    if (int(o.init.size()) <= off)
      o.init.resize(off + 1);
    o.init[off] = std::uint8_t(imm.value);
  }

  // Loading a pointer is a byte shorter if it may destroy a or b.
  void chooseScratchRegisters() {
    for (auto &f : m.functions) {
      const auto live = p.liveRegs(f);
      for (std::size_t i = 0; i < f.code.size(); ++i)
        if (f.code[i].op == Op::LdPtr && f.code[i].r1 == NoReg)
          f.code[i].r1 = !(live[i] & MaskA)   ? int(A)
                         : !(live[i] & MaskB) ? int(B)
                                              : int(NoReg);
    }
  }

  // Splits locals into the bytes that are used, so that the rest takes no
  // space and each part can share its place on its own.
  void splitObjects() {
    struct Use {
      std::set<int> bytes;
      std::set<int> joined; // offsets that must stay next to their successor
    };
    std::map<std::string, Use> used;
    const auto taken = addressesTaken();
    for (const auto &f : m.functions)
      for (const auto &i : f.code)
        if (i.op == Op::Ld || i.op == Op::St || i.op == Op::LdPtr) {
          auto &use = used[i.sym];
          use.bytes.insert(i.off);
          if (i.op == Op::LdPtr) {
            use.bytes.insert(i.off + 1);
            use.joined.insert(i.off);
          }
        }
    // The parts by name and offset of the whole.
    std::map<std::pair<std::string, int>, std::pair<std::string, int>> parts;
    std::vector<Object> objects;
    for (auto &o : m.objects) {
      const auto at = used.find(o.name);
      if (o.size < 2 || !Program::isTracked(o) || at == used.end() ||
          taken.count(o.name) || p.isNamedByRaw(o.name) ||
          *at->second.bytes.begin() < 0 ||
          *at->second.bytes.rbegin() >= o.size) {
        objects.push_back(std::move(o));
        continue;
      }
      const auto &[bytes, joined] = at->second;
      for (auto it = bytes.begin(); it != bytes.end();) {
        Object part;
        const int from = *it;
        part.name = from == 0 ? o.name
                              : p.newName(o.name + "_" + std::to_string(from));
        part.owner = o.owner;
        part.pageLocal = o.pageLocal;
        int off = from;
        for (;; ++off) {
          const auto initial = Program::initialValue(o, off);
          if (initial.kind != Imm::Const)
            part.addressInit.push_back({off - from, initial});
          part.init.push_back(
              initial.kind == Imm::Const ? std::uint8_t(initial.value) : 0);
          parts[{o.name, off}] = {part.name, off - from};
          if (!joined.count(off))
            break;
        }
        part.size = off - from + 1;
        if (std::all_of(part.init.begin(), part.init.end(),
                        [](int byte) { return byte == 0; }))
          part.init.clear();
        it = bytes.upper_bound(off);
        objects.push_back(std::move(part));
      }
    }
    m.objects = std::move(objects);
    for (auto &f : m.functions)
      for (auto &i : f.code)
        if (i.op == Op::Ld || i.op == Op::St || i.op == Op::LdPtr)
          if (const auto part = parts.find({i.sym, i.off});
              part != parts.end())
            std::tie(i.sym, i.off) = part->second;
    p.refresh();
  }

  void removeObjects() {
    std::set<std::string> named;
    std::vector<int> work;
    std::vector<char> kept(m.objects.size());
    auto keep = [&](const std::string &name) {
      if (const int o = p.object(name); o >= 0 && !kept[o]) {
        kept[o] = true;
        work.push_back(o);
      }
    };
    for (const auto &o : m.objects)
      if (o.global)
        keep(o.name);
    for (const auto &f : m.functions)
      for (const auto &i : f.code) {
        keep(i.sym);
        keep(i.imm.sym);
        if (i.op == Op::Raw)
          for (const auto &name : p.raw(i).names)
            keep(name);
      }
    while (!work.empty()) {
      const int o = work.back();
      work.pop_back();
      for (const auto &[at, imm] : m.objects[o].addressInit)
        keep(imm.sym);
    }
    std::vector<Object> objects;
    for (std::size_t o = 0; o < kept.size(); ++o)
      if (kept[o])
        objects.push_back(std::move(m.objects[o]));
    m.objects = std::move(objects);
    p.refresh();
  }

  // Two locals may share RAM if neither is written while the other is needed.
  void findConflicts() {
    const int n = int(m.objects.size());
    m.conflicts.assign(n, {});
    auto conflict = [&](int x, int y) {
      if (x != y) {
        m.conflicts[x].insert(y);
        m.conflicts[y].insert(x);
      }
    };
    for (int x = 0; x < n; ++x)
      if (!Program::isTracked(m.objects[x]))
        for (int y = 0; y < n; ++y)
          conflict(x, y);
    const auto summary = p.summarize();
    Liveness liveness(p, summary);
    std::vector<int> tracked;
    for (std::size_t c = 0; c < summary.cells.size(); ++c)
      if (summary.cells[c].tracked)
        tracked.push_back(int(c));
    auto conflictWithLive = [&](int o, const Bits &live) {
      for (int c : tracked)
        if (live.test(c))
          conflict(o, summary.cells[c].object);
    };
    for (int f = 0; f < functionCount(); ++f)
      liveness.walk(f, [&](int i, const Live &after) {
        const Ins &ins = m.functions[f].code[i];
        if (ins.op == Op::St)
          if (const int c = p.cell(summary, ins.sym, ins.off);
              summary.cells[c].tracked)
            conflictWithLive(summary.cells[c].object, after.cells);
        return true;
      });
    // What is live at the start needs its place from the beginning.
    std::vector<char> liveAtStart(n);
    if (!liveness.flow(0).blocks.empty()) {
      const Bits &live = liveness.atStart(0, 0).cells;
      for (int c : tracked)
        if (live.test(c)) {
          liveAtStart[summary.cells[c].object] = true;
          conflictWithLive(summary.cells[c].object, live);
        }
    }
    for (int o = 0; o < n; ++o)
      if (Program::isTracked(m.objects[o]) && !liveAtStart[o]) {
        m.objects[o].init.clear();
        m.objects[o].addressInit.clear();
      }
  }
};

} // namespace

void optimize(Module &m) {
  if (m.functions.empty())
    return;
  Program program(m);
  Optimizer(program).run();
}

} // namespace mupc::ir
