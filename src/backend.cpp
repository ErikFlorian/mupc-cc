// Layout and emission: the last stage of the compiler.
//
// Nearly every instruction needs an address in c:d, and loading one from
// scratch costs four bytes. What the registers already hold makes most of
// those bytes unnecessary (`inc d` instead of `ldi d` + payload, or nothing at
// all), but that depends on the concrete addresses, which depend on the size
// of the code. So the backend iterates:
//
//   sizes -> addresses -> known register values -> shortest forms -> sizes
//
// until nothing changes. Around that fixpoint, a small local search tries
// different orders of functions and objects and keeps the smallest image.
#include "mupc/ir.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <numeric>
#include <initializer_list>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace mupc::ir {
namespace {

constexpr int AddressSpace = 65536;
constexpr int Unknown = -1;

int lowByte(int address) { return address & 255; }
int highByte(int address) { return (address >> 8) & 255; }

// What is known about a..d at one program point.
struct Regs {
  std::array<int, 4> value{Unknown, Unknown, Unknown, Unknown};
  int &operator[](int r) { return value[r]; }
  int operator[](int r) const { return value[r]; }
  void setAddress(int address) {
    value[C] = highByte(address);
    value[D] = lowByte(address);
  }
};

// The meet over all paths that lead to a point.
struct FlowState {
  Regs regs;
  bool reached = false;
  bool merge(const Regs &in) {
    if (!reached) {
      reached = true;
      regs = in;
      return true;
    }
    bool changed = false;
    for (int r = A; r <= D; ++r)
      if (regs[r] != Unknown && regs[r] != in[r]) {
        regs[r] = Unknown;
        changed = true;
      }
    return changed;
  }
};

inline int evaluate(Op op, int x, int y) {
  switch (op) {
  case Op::Add: return (x + y) & 255;
  case Op::Sub: return (x - y) & 255;
  case Op::And: return x & y;
  case Op::Or: return x | y;
  case Op::Xor: return x ^ y;
  case Op::Shr:
    // Implementations disagree about counts beyond the register width.
    return y > 7 ? Unknown : (((x ^ 128) - 128) >> y) & 255;
  default: return Unknown;
  }
}

const char *mnemonic(Op op) {
  switch (op) {
  case Op::Mov: return "mov";
  case Op::Add: return "add";
  case Op::Sub: return "sub";
  case Op::And: return "and";
  case Op::Or: return "or";
  case Op::Xor: return "xor";
  case Op::Shr: return "shr";
  case Op::Inc: return "inc";
  case Op::Dec: return "dec";
  case Op::Adc: return "adc";
  case Op::Sbc: return "sbc";
  case Op::Ld: case Op::LdPtr: case Op::LdInd: return "rdm";
  case Op::St: case Op::StInd: return "wrm";
  case Op::Push: return "push";
  case Op::Pop: return "pop";
  case Op::Out: return "out";
  case Op::Halt: return "sdw";
  case Op::Jmp: case Op::Call: case Op::Ret: return "jmp";
  case Op::Jz: return "jz";
  case Op::Jnz: return "jnz";
  case Op::Je: return "je";
  case Op::Jg: return "jg";
  case Op::Jl: return "jl";
  default: throw std::logic_error("internal error: no mnemonic");
  }
}

char regName(int r) { return "abcd"[r]; }

// ---------------------------------------------------------------------------
// Listing

struct Listing {
  std::string text;

  void blank() { text += '\n'; }
  void label(const std::string &name) { text += '.' + name + '\n'; }
  void comment(const std::string &what) { text += "; " + what + '\n'; }
  void line(std::string code, const std::string &note = {}) {
    if (!note.empty()) {
      code.resize(std::max<std::size_t>(code.size() + 1, 12), ' ');
      code += "; " + note;
    }
    text += "    " + code + '\n';
  }
  void instruction(Op op, int r1 = NoReg, int r2 = NoReg,
                   const std::string &note = {}) {
    std::string code = mnemonic(op);
    if (r1 != NoReg)
      code += std::string(" ") + regName(r1);
    if (r2 != NoReg)
      code += std::string(", ") + regName(r2);
    line(std::move(code), note);
  }
  // User text need not end in a newline, and may end in a comment.
  void verbatim(const std::string &code) {
    text += code;
    if (!code.empty() && code.back() != '\n')
      text += '\n';
  }
};

// sym+offset as the assembler spells it.
std::string spell(const std::string &sym, int offset) {
  return offset ? sym + '+' + std::to_string(offset) : sym;
}

// ---------------------------------------------------------------------------
// The program with symbols resolved to indexes and split into basic blocks

struct Symbol {
  std::string name;
  int block = -1;    // code: the block that starts here
  int function = -1; // code: set when this is a function's own label
  int object = -1;   // data
};

struct MachineIns {
  Op op = Op::Halt;
  int r1 = NoReg, r2 = NoReg;
  Imm::Kind immKind = Imm::Const;
  int sym = -1;
  int offset = 0;          // immediate value, or offset added to sym
  int returnSym = -1;      // Call: where the callee returns to
  bool carryFree = false;  // nothing reads the carry present after this one
  bool forgetsAll = false; // Raw: other code can jump into the middle of it
  // Bytes besides the "slots". A slot is one register load whose length
  // depends on the addresses: 0..2 bytes, 2 in its full form.
  int fixedSize = 0;
  int slots = 0;
  const Ins *source = nullptr;
};

struct Block {
  int begin = 0, end = 0; // range in Program::code
  std::vector<int> labels;
};

struct FunctionInfo {
  int firstBlock = 0, lastBlock = 0; // inclusive
  int tailCallee = -1;               // function reached by the final Jmp
  // Where control continues after this function's Ret: the return points of
  // its callers, and those of the functions that tail-call it.
  std::vector<int> returnSyms;
  std::vector<int> tailCallers;
};

bool endsBlock(Op op) {
  return isBranch(op) || op == Op::Call || op == Op::Ret || op == Op::Halt;
}
bool fallsThrough(Op op) {
  return op != Op::Jmp && op != Op::Call && op != Op::Ret && op != Op::Halt;
}

struct RawFacts {
  bool simple = true; // straight-line: no labels, jumps or hidden opcodes
  bool definesLabels = false;
  bool readsCarry = false, writesCarry = false;
  int size = 0;
};

RawFacts analyzeRaw(const Ins &ins, const FragmentInfo &info) {
  using Names = std::unordered_set<std::string>;
  static const Names jumps{"jmp", "jz", "jnz", "jc",  "je", "jg",
                           "jl",  "sjm", "sdw", "rbt", "msc"};
  static const Names payload{"ldi", "adi", "in", "out"};
  static const Names carryReaders{"adc", "sbc", "jc", "idc", "sjm"};
  static const Names carryWriters{"add", "sub", "and", "or",  "xor", "shr",
                                  "inc", "dec", "adc", "sbc", "idc"};
  RawFacts facts;
  facts.size = assembledSize(ins.text);
  facts.readsCarry = ins.uses & MaskCarry;
  int size = 0;
  for (const auto &name : info.mnemonics) {
    size += payload.count(name) ? 2 : 1;
    if (jumps.count(name))
      facts.simple = false;
    if (carryReaders.count(name))
      facts.readsCarry = true;
    if (carryWriters.count(name))
      facts.writesCarry = true;
  }
  facts.definesLabels = !info.defined.empty();
  // Left-over bytes are `db` data that may well be executed.
  if (size != facts.size || facts.definesLabels || !info.referenced.empty())
    facts.simple = false;
  return facts;
}

struct Program {
  const Module &module;
  int origin = 0;
  std::vector<Symbol> symbols; // the functions come first, in module order
  std::unordered_map<std::string, int> symbolIndex;
  std::vector<MachineIns> code;
  std::vector<Block> blocks;
  std::vector<FunctionInfo> functions;
  std::vector<int> objectSyms;   // by object
  std::vector<int> externalSyms; // code that something unseen may jump to
  bool opaque = false;           // some Raw may leave its function by itself
  bool rawReadsCarry = false;
  std::unordered_map<const Ins *, RawFacts> rawFacts;

  explicit Program(const Module &m) : module(m), origin(m.origin) {
    if (m.functions.empty())
      throw std::logic_error("backend: module has no entry function");
    declare();
    for (std::size_t f = 0; f < m.functions.size(); ++f)
      lower(static_cast<int>(f));
    linkReturns();
    findDeadCarry();
  }

  const MachineIns *last(int block) const {
    const auto &b = blocks[block];
    return b.begin == b.end ? nullptr : &code[b.end - 1];
  }

  bool usesObject(const MachineIns &ins) const {
    return ins.sym >= 0 && symbols[ins.sym].object >= 0;
  }

private:
  std::unordered_set<std::string> rawNames;
  int returnLabels = 0;

  int addSymbol(const std::string &name) {
    const int id = static_cast<int>(symbols.size());
    if (!symbolIndex.emplace(name, id).second)
      throw std::logic_error("backend: duplicate symbol: " + name);
    symbols.push_back({name});
    return id;
  }

  int lookup(const std::string &name) const {
    const auto found = symbolIndex.find(name);
    if (found == symbolIndex.end())
      throw std::logic_error("backend: undefined symbol: " + name);
    return found->second;
  }

  // Once the address of code is known to something other than a branch,
  // anything may jump there.
  void addressTaken(int sym) {
    if (symbols[sym].object < 0)
      externalSyms.push_back(sym);
  }

  // All names first, so that code can refer to them in any order.
  void declare() {
    functions.resize(module.functions.size());
    for (std::size_t f = 0; f < functions.size(); ++f) {
      addSymbol(f == 0 ? "__entry" : "__fn_" + module.functions[f].name);
      symbols.back().function = static_cast<int>(f);
    }
    std::vector<std::string> referenced;
    for (const auto &f : module.functions)
      for (const auto &ins : f.code) {
        if (ins.op == Op::Label)
          addSymbol(ins.sym);
        if (ins.op != Op::Raw)
          continue;
        const auto info = inspect(ins.text);
        const auto facts = analyzeRaw(ins, info);
        rawFacts[&ins] = facts;
        opaque = opaque || !facts.simple;
        rawReadsCarry = rawReadsCarry || facts.readsCarry;
        rawNames.insert(info.defined.begin(), info.defined.end());
        referenced.insert(referenced.end(), info.referenced.begin(),
                          info.referenced.end());
        if (info.origin >= 0 && module.origin == 0)
          origin = info.origin;
      }
    for (std::size_t i = 0; i < module.objects.size(); ++i) {
      const auto &object = module.objects[i];
      if (object.size < 0 ||
          object.init.size() > static_cast<std::size_t>(object.size))
        throw std::logic_error("backend: bad initializer: " + object.name);
      if (object.pageLocal && object.size > 255)
        throw std::logic_error("backend: page-local object is too large: " +
                               object.name);
      objectSyms.push_back(addSymbol(object.name));
      symbols.back().object = static_cast<int>(i);
    }
    for (const auto &name : referenced) {
      const auto found = symbolIndex.find(name);
      if (found != symbolIndex.end())
        addressTaken(found->second);
    }
    for (const auto &object : module.objects)
      for (const auto &[at, imm] : object.addressInit) {
        if (at < 0 || at >= object.size)
          throw std::logic_error("backend: bad initializer: " + object.name);
        if (imm.kind != Imm::Const)
          addressTaken(lookup(imm.sym));
      }
  }

  int startBlock() {
    const int at = static_cast<int>(code.size());
    blocks.push_back({at, at, {}});
    return static_cast<int>(blocks.size()) - 1;
  }

  void bindLabel(int sym) {
    if (blocks.back().begin != blocks.back().end)
      startBlock();
    symbols[sym].block = static_cast<int>(blocks.size()) - 1;
    blocks.back().labels.push_back(sym);
  }

  int freshReturnLabel() {
    std::string name;
    do
      name = "__ret_" + std::to_string(++returnLabels);
    while (symbolIndex.count(name) || rawNames.count(name));
    return addSymbol(name);
  }

  void lower(int f) {
    const auto &source = module.functions[f].code;
    auto &info = functions[f];
    info.firstBlock = startBlock();
    bindLabel(f);
    for (std::size_t i = 0; i < source.size(); ++i) {
      const auto &ins = source[i];
      if (ins.op == Op::Label) {
        bindLabel(lookup(ins.sym));
        continue;
      }
      MachineIns out = translate(ins);
      int newLabel = -1;
      if (ins.op == Op::Call) {
        std::size_t next = i + 1;
        while (next < source.size() && source[next].op == Op::Label)
          ++next;
        if (next < source.size() && source[next].op == Op::Jmp) {
          // Let the callee return straight to where that Jmp goes.
          out.returnSym = lookup(source[next].sym);
          if (next == i + 1)
            ++i; // no label in between, so the Jmp is now unreachable
        } else if (next > i + 1) {
          out.returnSym = lookup(source[i + 1].sym);
        } else {
          out.returnSym = newLabel = freshReturnLabel();
        }
      }
      code.push_back(out);
      blocks.back().end = static_cast<int>(code.size());
      if (endsBlock(ins.op))
        startBlock();
      if (newLabel >= 0)
        bindLabel(newLabel);
    }
    info.lastBlock = static_cast<int>(blocks.size()) - 1;

    // Running off the end is only legal behind a Raw that jumps by itself.
    if (!blocks.back().labels.empty())
      opaque = true;
    const auto *end = code.empty() ? nullptr : &code.back();
    if (blocks.back().begin != blocks.back().end && fallsThrough(end->op))
      opaque = true;
    if (!source.empty() && source.back().op == Op::Jmp && end &&
        end->op == Op::Jmp)
      info.tailCallee = symbols[end->sym].function;
  }

  MachineIns translate(const Ins &ins) {
    MachineIns out;
    out.op = ins.op;
    out.r1 = ins.r1;
    out.r2 = ins.r2;
    out.source = &ins;
    switch (ins.op) {
    case Op::FrameSave: case Op::FrameRestore:
      throw std::logic_error("backend: FrameSave/FrameRestore not expanded");
    case Op::Ldi: case Op::Adi:
      out.immKind = ins.imm.kind;
      if (ins.imm.kind == Imm::Const) {
        out.offset = ins.imm.value & 255;
      } else {
        out.offset = ins.imm.value & 65535;
        out.sym = lookup(ins.imm.sym);
        addressTaken(out.sym);
      }
      out.slots = 1;
      break;
    case Op::Ld: case Op::St:
      out.sym = lookup(ins.sym);
      out.offset = ins.off;
      out.slots = 2;
      out.fixedSize = 1;
      break;
    case Op::LdPtr:
      out.sym = lookup(ins.sym);
      out.offset = ins.off;
      out.slots = 4;
      out.fixedSize = ins.r1 == NoReg ? 4 : 3;
      break;
    case Op::Jmp: case Op::Jz: case Op::Jnz: case Op::Je: case Op::Jg:
    case Op::Jl:
      out.sym = lookup(ins.sym);
      out.slots = 2;
      out.fixedSize = 1;
      break;
    case Op::Call:
      out.sym = lookup("__fn_" + ins.sym);
      out.slots = 4;
      out.fixedSize = 3;
      break;
    case Op::Raw: {
      const auto &facts = rawFacts.at(&ins);
      out.fixedSize = facts.size;
      out.forgetsAll = facts.definesLabels;
      break;
    }
    default:
      out.fixedSize = nominalSize(ins);
      break;
    }
    return out;
  }

  void linkReturns() {
    for (std::size_t f = 0; f < functions.size(); ++f)
      for (int b = functions[f].firstBlock; b <= functions[f].lastBlock; ++b) {
        const auto *ins = last(b);
        if (!ins)
          continue;
        int tail = -1;
        if (ins->op == Op::Call) {
          functions[symbols[ins->sym].function].returnSyms.push_back(
              ins->returnSym);
          // Returning into another function amounts to a tail call of it.
          tail = symbols[ins->returnSym].function;
        } else if (isBranch(ins->op)) {
          tail = symbols[ins->sym].function;
        }
        if (tail >= 0)
          functions[tail].tailCallers.push_back(static_cast<int>(f));
      }
  }

  // inc, dec, xor and the like are only usable as short register loads where
  // the carry they destroy is dead. Within the IR a carry never crosses a
  // call, but Raw code may do that, so liveness is computed over all edges.
  void findDeadCarry() {
    const bool unseenReader = opaque && rawReadsCarry;
    std::vector<char> liveIn(blocks.size(), 0);
    std::vector<char> liveExit(functions.size(), unseenReader);
    for (bool changed = true; changed;) {
      changed = false;
      auto update = [&](char &fact, bool live) {
        if (live && !fact)
          fact = changed = true;
      };
      for (std::size_t f = functions.size(); f-- > 0;) {
        const auto &info = functions[f];
        for (int sym : info.returnSyms)
          update(liveExit[f], liveIn[symbols[sym].block]);
        for (int caller : info.tailCallers)
          update(liveExit[f], liveExit[caller]);
        for (int b = info.lastBlock; b >= info.firstBlock; --b) {
          const auto *end = last(b);
          bool live = false;
          if (end && end->op == Op::Ret)
            live = liveExit[f];
          if (end && (isBranch(end->op) || end->op == Op::Call))
            live = liveIn[symbols[end->sym].block];
          if (!end || fallsThrough(end->op))
            live = live || (b < info.lastBlock ? liveIn[b + 1] : unseenReader);
          update(liveIn[b], scanCarry(blocks[b], live));
        }
      }
    }
  }

  // Marks the instructions of one block and returns the liveness at its start.
  // Every block is scanned again after the last change, so the marks are final.
  bool scanCarry(const Block &block, bool live) {
    for (int i = block.end; i-- > block.begin;) {
      auto &ins = code[i];
      ins.carryFree = !live;
      switch (ins.op) {
      case Op::Adc: case Op::Sbc:
        live = true;
        break;
      case Op::Add: case Op::Sub: case Op::And: case Op::Or: case Op::Xor:
      case Op::Shr: case Op::Inc: case Op::Dec:
        live = false;
        break;
      case Op::Raw: {
        const auto &facts = rawFacts.at(ins.source);
        if (facts.readsCarry || (!facts.simple && rawReadsCarry))
          live = true;
        else if (facts.simple && facts.writesCarry)
          live = false;
        break;
      }
      default:
        break;
      }
    }
    return live;
  }
};

// ---------------------------------------------------------------------------
// Choosing instruction forms

// The cheapest way to make a register hold a known value.
struct ShortLoad {
  int size = 2;
  Op op = Op::Ldi; // Ldi with size 1 stands for ldo
  int from = NoReg;
  bool calculated = false; // from the values of two registers
};

ShortLoad shortLoad(const Regs &regs, int r, int value, bool carryFree) {
  if (regs[r] == value)
    return {0};
  if (value == 1)
    return {1};
  if (carryFree) {
    if (value == 0)
      return {1, Op::Xor, r};
    if (regs[r] != Unknown && ((regs[r] + 1) & 255) == value)
      return {1, Op::Inc};
    if (regs[r] != Unknown && ((regs[r] - 1) & 255) == value)
      return {1, Op::Dec};
  }
  for (int q = A; q <= D; ++q)
    if (regs[q] == value)
      return {1, Op::Mov, q};
  if (carryFree && regs[r] != Unknown)
    for (int q = A; q <= D; ++q)
      if (regs[q] != Unknown)
        for (Op op : {Op::Add, Op::Sub, Op::And, Op::Or, Op::Xor, Op::Shr})
          if (evaluate(op, regs[r], regs[q]) == value)
            return {1, op, q, true};
  return {};
}

// What a slot may still do while the layout settles, two bits per slot.
struct Limits {
  std::uint8_t floor = 0;       // least size
  std::uint8_t accident = 0xff; // nonzero: accidental forms are allowed

  // A slot that grew stays at that size, one in its full form has no accidents.
  void tighten(unsigned oldSizes, unsigned sizes) {
    for (unsigned mask = 3; mask < 256; mask <<= 2) {
      if ((sizes & mask) > (oldSizes & mask))
        floor = static_cast<std::uint8_t>((floor & ~mask) | (sizes & mask));
      if ((sizes & mask) == (0xaa & mask))
        accident = static_cast<std::uint8_t>(accident & ~mask);
    }
  }
};

// Selects the forms of one instruction for given register contents and
// addresses. With a listing, prints it; otherwise only measures it.
class Selector {
public:
  Selector(const Program &p, const std::vector<int> &addresses)
      : program(p), address(addresses) {}

  // Returns the slot sizes, two bits each.
  unsigned select(const MachineIns &ins, Regs regs, Limits allowed,
                  Listing *listing) {
    out = listing;
    limits = allowed;
    carryFree = ins.carryFree;
    sizes = 0;
    switch (ins.op) {
    case Op::Ldi:
      loadImmediate(ins, regs);
      break;
    case Op::Adi:
      addImmediate(ins, regs);
      break;
    case Op::Ld: case Op::St:
    case Op::Jmp: case Op::Jz: case Op::Jnz: case Op::Je: case Op::Jg:
    case Op::Jl:
      loadAddress(regs, ins.sym, ins.offset, 0);
      print(ins.op, ins.r1, ins.r2);
      break;
    case Op::LdPtr: {
      // Either byte may be fetched first. Both orders leave the same state.
      const unsigned lowFirst = trial(ins, regs, false);
      const unsigned highFirst = trial(ins, regs, true);
      loadPointer(ins, regs, total(highFirst) < total(lowFirst));
      break;
    }
    case Op::Call:
      loadAddress(regs, ins.returnSym, 0, 0);
      print(Op::Push, C);
      print(Op::Push, D);
      loadAddress(regs, ins.sym, 0, 2);
      print(Op::Jmp);
      break;
    case Op::Ret:
      print(Op::Pop, D);
      print(Op::Pop, C);
      print(Op::Jmp);
      break;
    case Op::Out:
      print(Op::Out, ins.r1);
      if (out)
        out->line("db 0");
      break;
    case Op::Raw:
      if (out)
        out->verbatim(ins.source->text);
      break;
    default:
      print(ins.op, ins.r1, ins.r2);
      break;
    }
    return sizes;
  }

  static int total(unsigned slotSizes) {
    return int(slotSizes & 3) + int(slotSizes >> 2 & 3) +
           int(slotSizes >> 4 & 3) + int(slotSizes >> 6 & 3);
  }

  int immediate(const MachineIns &ins) const {
    if (ins.immKind == Imm::Const)
      return ins.offset;
    const int target = address[ins.sym] + ins.offset;
    return ins.immKind == Imm::Lo ? lowByte(target) : highByte(target);
  }

private:
  const Program &program;
  const std::vector<int> &address;
  Listing *out = nullptr;
  std::string pendingNote; // the address just loaded, unless spelled out
  Limits limits;
  unsigned sizes = 0;
  bool carryFree = false;

  std::string place(int sym, int offset) const {
    return spell(program.symbols[sym].name, offset);
  }

  void print(Op op, int r1 = NoReg, int r2 = NoReg) {
    if (out)
      out->instruction(op, r1, r2, std::exchange(pendingNote, {}));
  }

  void printFull(const char *name, int r, Imm::Kind kind, int sym,
                 int offset) {
    out->line(std::string(name) + ' ' + regName(r));
    if (kind == Imm::Const)
      out->line("db " + std::to_string(offset));
    else
      out->line((kind == Imm::Lo ? "db <" : "db >") + place(sym, offset));
  }

  void printShort(const ShortLoad &how, int r, const std::string &note) {
    if (how.size == 0)
      return;
    if (how.op == Op::Ldi)
      out->line(std::string("ldo ") + regName(r), note);
    else
      out->instruction(how.op, r, how.from, note);
  }

  void record(int slot, int size) {
    sizes |= static_cast<unsigned>(size) << (2 * slot);
  }

  // The full form is valid whatever the registers hold, so it can replace any
  // form that is not allowed.
  //
  // Some short forms follow from the structure of the program: neighboring
  // bytes, addresses on one page. Others only fit because the numbers happen
  // to match, and break as soon as anything moves. The low byte of a code
  // address and anything calculated from two registers count as accidents.
  ShortLoad allow(const ShortLoad &how, int slot, bool codeLow = false) const {
    const bool accident = how.size == 1 && (codeLow || how.calculated);
    if (how.size < (limits.floor >> (2 * slot) & 3) ||
        (accident && !(limits.accident >> (2 * slot) & 3)))
      return {};
    return how;
  }

  // c:d := sym+offset. Uses two slots, c first.
  void loadAddress(Regs &regs, int sym, int offset, int slot) {
    const int target = address[sym] + offset;
    const int value[2] = {highByte(target), lowByte(target)};
    const bool code = program.symbols[sym].object < 0;
    auto choose = [&](const Regs &now, int half) {
      return allow(shortLoad(now, C + half, value[half], carryFree),
                   slot + half, code && half == 1);
    };
    // One half can be the source for the other, so the order matters.
    auto cost = [&](int first) {
      Regs after = regs;
      after[C + first] = value[first];
      return choose(regs, first).size + choose(after, 1 - first).size;
    };
    const bool orderMatters = regs[C] != value[0] && regs[D] != value[1];
    const int first = orderMatters && cost(1) < cost(0) ? 1 : 0;
    ShortLoad how[2];
    for (int half : {first, 1 - first}) {
      how[half] = choose(regs, half);
      record(slot + half, how[half].size);
      regs[C + half] = value[half];
    }
    if (!out)
      return;
    const bool full = how[0].size == 2 && how[1].size == 2;
    pendingNote = full ? std::string() : place(sym, offset);
    if (full && offset == 0) {
      out->line(":" + place(sym, 0));
      return;
    }
    for (int half : {first, 1 - first})
      if (how[half].size == 2)
        printFull("ldi", C + half, half ? Imm::Lo : Imm::Hi, sym, offset);
      else
        printShort(how[half], C + half, {});
  }

  void loadImmediate(const MachineIns &ins, const Regs &regs) {
    const auto how =
        allow(shortLoad(regs, ins.r1, immediate(ins), carryFree), 0);
    record(0, how.size);
    if (!out)
      return;
    if (how.size == 2)
      printFull("ldi", ins.r1, ins.immKind, ins.sym, ins.offset);
    else
      printShort(how, ins.r1, "= " + note(ins));
  }

  void addImmediate(const MachineIns &ins, const Regs &regs) {
    const int add = immediate(ins);
    ShortLoad how;
    if (add == 0) {
      how.size = 0;
    } else if (regs[ins.r1] != Unknown) {
      how = shortLoad(regs, ins.r1, (regs[ins.r1] + add) & 255, carryFree);
    } else if (carryFree) {
      if (add == 1)
        how = {1, Op::Inc};
      else if (add == 255)
        how = {1, Op::Dec};
      for (int q = A; q <= D && how.size == 2; ++q) {
        if (regs[q] == add)
          how = {1, Op::Add, q};
        else if (regs[q] == 256 - add)
          how = {1, Op::Sub, q};
      }
    }
    how = allow(how, 0);
    record(0, how.size);
    if (!out)
      return;
    if (how.size == 2)
      printFull("adi", ins.r1, ins.immKind, ins.sym, ins.offset);
    else
      printShort(how, ins.r1, "+ " + note(ins));
  }

  std::string note(const MachineIns &ins) const {
    if (ins.immKind == Imm::Const)
      return std::to_string(ins.offset);
    return (ins.immKind == Imm::Lo ? "<" : ">") + place(ins.sym, ins.offset);
  }

  unsigned trial(const MachineIns &ins, const Regs &regs, bool highFirst) {
    Listing *const saved = std::exchange(out, nullptr);
    loadPointer(ins, regs, highFirst);
    out = saved;
    return std::exchange(sizes, 0);
  }

  // d = [address], c = [address+1]. c:d hold the address during both reads, so
  // the byte read first waits in the scratch register or on the stack.
  void loadPointer(const MachineIns &ins, Regs regs, bool highFirst) {
    // Without a scratch register, reading into d keeps the page in c for the
    // second address.
    const int temporary = ins.r1 == NoReg ? int(D) : ins.r1;
    loadAddress(regs, ins.sym, ins.offset + (highFirst ? 1 : 0), 0);
    print(Op::LdPtr, temporary);
    regs[temporary] = Unknown;
    if (ins.r1 == NoReg)
      print(Op::Push, D);
    loadAddress(regs, ins.sym, ins.offset + (highFirst ? 0 : 1), 2);
    print(Op::LdPtr, highFirst ? D : C);
    if (ins.r1 == NoReg)
      print(Op::Pop, highFirst ? C : D);
    else
      print(Op::Mov, highFirst ? C : D, temporary);
  }
};

// The effect of an instruction on the known values, for everything that does
// not end a block. It does not depend on the form chosen.
void transfer(const MachineIns &ins, Regs &regs, const Selector &selector,
              const std::vector<int> &address) {
  switch (ins.op) {
  case Op::Mov:
    regs[ins.r1] = regs[ins.r2];
    break;
  case Op::Add: case Op::Sub: case Op::And: case Op::Or: case Op::Xor:
  case Op::Shr:
    if ((ins.op == Op::Xor || ins.op == Op::Sub) && ins.r1 == ins.r2)
      regs[ins.r1] = 0;
    else if (regs[ins.r1] != Unknown && regs[ins.r2] != Unknown)
      regs[ins.r1] = evaluate(ins.op, regs[ins.r1], regs[ins.r2]);
    else
      regs[ins.r1] = Unknown;
    break;
  case Op::Inc: case Op::Dec:
    if (regs[ins.r1] != Unknown)
      regs[ins.r1] = (regs[ins.r1] + (ins.op == Op::Inc ? 1 : 255)) & 255;
    break;
  case Op::Ldi:
    regs[ins.r1] = selector.immediate(ins);
    break;
  case Op::Adi:
    if (regs[ins.r1] != Unknown)
      regs[ins.r1] = (regs[ins.r1] + selector.immediate(ins)) & 255;
    break;
  case Op::Ld: case Op::St:
    regs.setAddress(address[ins.sym] + ins.offset);
    if (ins.op == Op::Ld)
      regs[ins.r1] = Unknown;
    break;
  case Op::LdPtr:
    regs[C] = regs[D] = Unknown;
    if (ins.r1 != NoReg)
      regs[ins.r1] = Unknown;
    break;
  case Op::Adc: case Op::Sbc: case Op::LdInd: case Op::Pop:
    regs[ins.r1] = Unknown;
    break;
  case Op::Raw:
    for (int r = A; r <= D; ++r)
      if (ins.forgetsAll || (ins.source->defs & bit(r)))
        regs[r] = Unknown;
    break;
  default:
    break;
  }
}

// ---------------------------------------------------------------------------
// Layout

// The free choices the search explores.
struct Plan {
  std::vector<int> functions; // the entry stays first
  std::vector<int> objects;   // first-fit placement order
  bool keepWordsWhole = true; // avoid small objects that straddle a page
  // Begin the small objects on a fresh page. Every change of page between two
  // accesses costs bytes, which can outweigh the gap, and others may fill it.
  bool alignSmall = false;
};

struct Solution {
  std::vector<int> functions;       // in layout order
  std::vector<int> address;         // by symbol
  std::vector<std::uint8_t> slots;  // by instruction: slot sizes
  std::vector<Limits> limits;       // by instruction
  std::vector<FlowState> entry;     // by block
  std::vector<char> elided;         // by block: its Jmp goes to the next one
  int codeEnd = 0, dataStart = 0, end = 0;
  int smallPages = 0; // distinct pages holding small objects

  bool betterThan(const Solution &o) const {
    return end != o.end ? end < o.end : smallPages < o.smallPages;
  }
};

bool isSmall(const Object &object) {
  return object.size <= 8 && !object.pageLocal;
}

bool hasContents(const Object &object) {
  return !object.addressInit.empty() ||
         std::any_of(object.init.begin(), object.init.end(),
                     [](int byte) { return byte != 0; });
}

class Layout {
public:
  explicit Layout(const Program &p) : program(p) {
    const auto &objects = program.module.objects;
    const auto &conflicts = program.module.conflicts;
    const std::size_t n = objects.size();
    if (conflicts.empty())
      return;
    if (conflicts.size() != n)
      throw std::logic_error("backend: conflicts do not match the objects");
    mayShare.assign(n, std::vector<char>(n, 1));
    for (std::size_t i = 0; i < n; ++i) {
      for (int j : conflicts[i])
        mayShare[i][j] = mayShare[j][i] = 0;
      // A byte of the image has one initial value, so objects with contents
      // keep their RAM to themselves.
      if (hasContents(objects[i]))
        for (std::size_t j = 0; j < n; ++j)
          mayShare[i][j] = mayShare[j][i] = 0;
    }
  }

  // Instructions processed so far: a reproducible measure of time spent.
  long work = 0;

  // `slots` is the first guess: the slot sizes of a similar solution, or
  // empty.
  Solution solve(const Plan &plan, std::vector<std::uint8_t> slots) {
    Solution s;
    s.functions = plan.functions;
    s.limits.assign(program.code.size(), {});
    s.address.assign(program.symbols.size(), 0);
    if (slots.empty())
      for (const auto &ins : program.code)
        slots.push_back(
            static_cast<std::uint8_t>(0xaa & ((1 << (2 * ins.slots)) - 1)));
    s.slots = std::move(slots);
    arrange(plan, s);
    // Usually a handful of rounds suffice, but addresses can oscillate around
    // a page boundary, and every move creates and destroys accidental matches.
    // After a while the layout must therefore settle: a slot that grows does
    // not shrink again, accidents may only disappear, and the data stays where
    // it is unless the code runs into it. Every slot then changes only
    // finitely often, and once no size changes the addresses are final.
    constexpr int FreeRounds = 4;
    int slack = 0;
    for (int round = 0;; ++round) {
      const bool settle = round >= FreeRounds;
      placeCode(s);
      if (!settle) {
        s.dataStart = s.codeEnd;
      } else if (s.codeEnd > s.dataStart) {
        // All accesses to data change now, so what was learned about them is
        // obsolete. The growing slack keeps this from happening often.
        s.dataStart = s.codeEnd + slack;
        slack = 2 * slack + 1;
        for (std::size_t i = 0; i < program.code.size(); ++i)
          if (program.usesObject(program.code[i]))
            s.limits[i].floor = 0;
      }
      placeObjects(plan, s);
      propagate(s);
      if (!measure(s, settle))
        return s;
    }
  }

private:
  const Program &program;
  std::vector<std::vector<char>> mayShare; // empty: nothing shares

  // Scratch storage, kept to avoid reallocation between rounds.
  std::vector<int> blockOrder;
  std::vector<int> nextBlock;   // by block; -1 after the last
  std::vector<FlowState> exits; // by function: what its Rets leave in a and b
  std::vector<char> dirty;
  std::vector<int> placed; // objects by address
  std::vector<int> objectAddress;

  void arrange(const Plan &plan, Solution &s) {
    blockOrder.clear();
    for (int f : plan.functions)
      for (int b = program.functions[f].firstBlock;
           b <= program.functions[f].lastBlock; ++b)
        blockOrder.push_back(b);
    nextBlock.assign(program.blocks.size(), -1);
    for (std::size_t i = 0; i + 1 < blockOrder.size(); ++i)
      nextBlock[blockOrder[i]] = blockOrder[i + 1];
    s.elided.assign(program.blocks.size(), 0);
    for (int b : blockOrder) {
      const auto *ins = program.last(b);
      if (!ins || ins->op != Op::Jmp)
        continue;
      const int target = program.symbols[ins->sym].block;
      int next = nextBlock[b];
      while (next >= 0 && next != target && !program.last(next))
        next = nextBlock[next];
      s.elided[b] = next == target;
    }
  }

  void placeCode(Solution &s) {
    int at = program.origin;
    for (int b : blockOrder) {
      const auto &block = program.blocks[b];
      for (int sym : block.labels)
        s.address[sym] = at;
      for (int i = block.begin; i < block.end - s.elided[b]; ++i)
        at += program.code[i].fixedSize + Selector::total(s.slots[i]);
    }
    s.codeEnd = at;
  }

  // First fit. Holes left by page constraints are filled by later objects.
  void placeObjects(const Plan &plan, Solution &s) {
    const auto &objects = program.module.objects;
    objectAddress.assign(objects.size(), 0);
    placed.clear();
    s.end = s.codeEnd;
    std::vector<int> pages;
    for (int o : plan.objects) {
      const auto &object = objects[o];
      auto legalize = [&](int at) {
        const int last = lowByte(at) + object.size;
        const bool crosses =
            object.pageLocal ? last > 255
                             : plan.keepWordsWhole && isSmall(object) &&
                                   last > 256;
        return crosses ? (at | 255) + 1 : at;
      };
      const bool align = plan.alignSmall && isSmall(object);
      int at = legalize(align ? (s.dataStart + 255) & ~255 : s.dataStart);
      for (int p : placed) {
        const int start = objectAddress[p], end = start + objects[p].size;
        if (start >= at + object.size)
          break;
        if (end > at && (mayShare.empty() || !mayShare[o][p]))
          at = legalize(end);
      }
      work += static_cast<long>(placed.size() / 8);
      objectAddress[o] = s.address[program.objectSyms[o]] = at;
      s.end = std::max(s.end, at + object.size);
      if (isSmall(object))
        pages.push_back(at >> 8);
      placed.insert(
          std::upper_bound(placed.begin(), placed.end(), at,
                           [&](int x, int p) { return x < objectAddress[p]; }),
          o);
    }
    std::sort(pages.begin(), pages.end());
    s.smallPages = static_cast<int>(
        std::unique(pages.begin(), pages.end()) - pages.begin());
  }

  // Forward constant propagation. Every jump goes to the address in c:d, so
  // whatever a jump reaches starts out with its own address in c:d.
  void propagate(Solution &s) {
    s.entry.assign(program.blocks.size(), {});
    exits.assign(program.functions.size(), {});
    dirty.assign(program.blocks.size(), 0);
    const Selector selector(program, s.address);
    bool pending = false;
    auto enter = [&](int block, const Regs &regs) {
      if (block >= 0 && s.entry[block].merge(regs))
        pending = dirty[block] = true;
    };
    auto jump = [&](int sym, Regs regs) {
      regs.setAddress(s.address[sym]);
      enter(program.symbols[sym].block, regs);
    };
    std::vector<int> leaving;
    auto leave = [&](int function, Regs regs) {
      regs[C] = regs[D] = Unknown; // the jump back sets them
      leaving.push_back(function);
      while (!leaving.empty()) {
        const int f = leaving.back();
        leaving.pop_back();
        if (!exits[f].merge(regs))
          continue;
        const auto &info = program.functions[f];
        for (int sym : info.returnSyms)
          jump(sym, exits[f].regs);
        leaving.insert(leaving.end(), info.tailCallers.begin(),
                       info.tailCallers.end());
      }
    };

    enter(program.functions[0].firstBlock, {});
    for (int sym : program.externalSyms)
      jump(sym, {});
    if (program.opaque) {
      for (std::size_t f = 0; f < program.functions.size(); ++f)
        leave(static_cast<int>(f), {});
      // Raw code can be entered in the middle even if nothing falls into it.
      for (std::size_t b = 0; b < program.blocks.size(); ++b)
        if (enteredInside(program.blocks[b]))
          enter(static_cast<int>(b), {});
    }

    while (pending) {
      pending = false;
      for (int b : blockOrder) {
        if (!dirty[b])
          continue;
        dirty[b] = false;
        const auto &block = program.blocks[b];
        Regs regs = s.entry[b].regs;
        work += block.end - block.begin + 1;
        for (int i = block.begin; i < block.end; ++i)
          transfer(program.code[i], regs, selector, s.address);
        const auto *ins = program.last(b);
        if (!ins || !endsBlock(ins->op) || s.elided[b]) {
          enter(nextBlock[b], regs);
        } else if (ins->op == Op::Ret) {
          leave(functionOf(b), regs);
        } else if (ins->op == Op::Call) {
          jump(ins->sym, regs);
        } else if (isBranch(ins->op)) {
          Regs taken = regs, fall = regs;
          fall.setAddress(s.address[ins->sym]);
          // The outcome of a test tells something about the register.
          if (ins->op == Op::Jz)
            taken[ins->r1] = 0;
          else if (ins->op == Op::Jnz)
            fall[ins->r1] = 0;
          else if (ins->op == Op::Je && taken[ins->r1] == Unknown)
            taken[ins->r1] = taken[ins->r2];
          else if (ins->op == Op::Je && taken[ins->r2] == Unknown)
            taken[ins->r2] = taken[ins->r1];
          jump(ins->sym, taken);
          if (ins->op != Op::Jmp)
            enter(nextBlock[b], fall);
        }
      }
    }
  }

  bool enteredInside(const Block &block) const {
    for (int i = block.begin; i < block.end; ++i)
      if (program.code[i].forgetsAll)
        return true;
    return false;
  }

  int functionOf(int block) const {
    const auto &fs = program.functions;
    const auto next = std::upper_bound(
        fs.begin(), fs.end(), block,
        [](int b, const FunctionInfo &f) { return b < f.firstBlock; });
    return static_cast<int>(next - fs.begin()) - 1;
  }

  // Recomputes all slot sizes. False when no size changed, that is, when the
  // forms fit the addresses they were chosen for.
  bool measure(Solution &s, bool settle) {
    Selector selector(program, s.address);
    bool changed = false;
    for (std::size_t b = 0; b < program.blocks.size(); ++b) {
      const auto &block = program.blocks[b];
      Regs regs = s.entry[b].regs;
      work += block.end - block.begin;
      for (int i = block.begin; i < block.end - s.elided[b]; ++i) {
        const auto &ins = program.code[i];
        if (ins.slots) {
          const unsigned old = s.slots[i];
          const unsigned slots =
              selector.select(ins, regs, s.limits[i], nullptr);
          changed = changed || Selector::total(slots) != Selector::total(old);
          if (settle)
            s.limits[i].tighten(old, slots);
          s.slots[i] = static_cast<std::uint8_t>(slots);
        }
        transfer(ins, regs, selector, s.address);
      }
    }
    return changed;
  }
};

// ---------------------------------------------------------------------------
// Search

class Search {
public:
  explicit Search(const Program &p) : program(p), layout(p) {}

  Solution run() {
    std::vector<Plan> starts;
    for (const auto &objects : objectOrders())
      for (bool align : {false, true})
        for (const auto &functions : functionOrders())
          starts.push_back({functions, objects, true, align});
    plan = starts[0];
    best = layout.solve(plan, {});
    for (std::size_t i = 1; i < starts.size() && !exhausted(); ++i)
      attempt(starts[i]);
    while (!exhausted() && attempt(plan)) {
      // Starting over from a good solution often settles at a better one.
    }
    improve();
    return std::move(best);
  }

private:
  const Program &program;
  Layout layout;
  Plan plan;
  Solution best;
  std::uint32_t random = 1;

  // Large programs get a few rounds, small ones a thorough search. Counting
  // instructions instead of time keeps the output reproducible.
  bool exhausted() const { return layout.work > 30000000; }

  std::size_t pick(std::size_t bound) {
    random = random * 1664525u + 1013904223u;
    return (random >> 8) % bound;
  }

  // Also moves on to equally good plans, which lets the search cross plateaus.
  // Returns whether there was progress.
  bool attempt(const Plan &candidate) {
    Solution s = layout.solve(candidate, best.slots);
    if (best.betterThan(s))
      return false;
    const bool progress = s.betterThan(best);
    best = std::move(s);
    plan = candidate;
    return progress;
  }

  // Moves one function or object at a time to another position, and now and
  // then flips one of the switches.
  void improve() {
    const std::size_t functions = plan.functions.size() - 1; // not the entry
    const std::size_t objects = plan.objects.size();
    const std::size_t movable =
        (functions > 1 ? functions : 0) + (objects > 1 ? objects : 0);
    if (!movable)
      return;
    const std::size_t patience = std::min<std::size_t>(20 + 4 * movable, 400);
    for (std::size_t idle = 0; idle < patience && !exhausted(); ++idle) {
      Plan next = plan;
      const bool moveObject =
          objects > 1 && (functions <= 1 || pick(movable) >= functions);
      auto &order = moveObject ? next.objects : next.functions;
      const auto first = order.begin() + (moveObject ? 0 : 1);
      const std::size_t count = moveObject ? objects : functions;
      const auto from = static_cast<std::ptrdiff_t>(pick(count));
      const auto to = static_cast<std::ptrdiff_t>(pick(count));
      if (from < to)
        std::rotate(first + from, first + from + 1, first + to + 1);
      else if (to < from)
        std::rotate(first + to, first + from, first + from + 1);
      else if (pick(2))
        next.keepWordsWhole = !plan.keepWordsWhole;
      else
        next.alignSmall = !plan.alignSmall;
      if (attempt(next))
        idle = 0;
    }
  }

  std::vector<std::vector<int>> functionOrders() const {
    std::vector<int> source(program.functions.size());
    std::iota(source.begin(), source.end(), 0);
    // Put tail-called functions behind a caller, which saves the jump.
    std::vector<int> chained;
    std::vector<char> done(source.size(), 0);
    for (int f : source)
      while (f >= 0 && !done[f]) {
        done[f] = 1;
        chained.push_back(f);
        f = program.functions[f].tailCallee;
      }
    if (chained == source)
      return {source};
    return {chained, source};
  }

  std::vector<std::vector<int>> objectOrders() const {
    const auto &objects = program.module.objects;
    std::vector<int> small, pageLocal, large;
    for (int o : affinityOrder())
      (isSmall(objects[o])          ? small
       : objects[o].pageLocal ? pageLocal
                              : large)
          .push_back(o);
    auto bySize = [&](int x, int y) {
      return objects[x].size > objects[y].size;
    };
    std::stable_sort(pageLocal.begin(), pageLocal.end(), bySize);
    std::stable_sort(large.begin(), large.end(), bySize);
    std::vector<std::vector<int>> orders;
    auto add = [&](std::initializer_list<const std::vector<int> *> groups) {
      std::vector<int> order;
      for (const auto *group : groups)
        order.insert(order.end(), group->begin(), group->end());
      if (std::find(orders.begin(), orders.end(), order) == orders.end())
        orders.push_back(std::move(order));
    };
    std::vector<int> source(objects.size());
    std::iota(source.begin(), source.end(), 0);
    add({&small, &pageLocal, &large});
    add({&pageLocal, &small, &large});
    add({&small, &large, &pageLocal});
    add({&pageLocal, &large, &small});
    add({&source});
    return orders;
  }

  // Objects accessed one after the other should be neighbors, so that `inc d`
  // or `dec d` leads from one to the next: chain them along the most frequent
  // pairs, then sort the chains by use.
  std::vector<int> affinityOrder() const {
    const std::size_t n = program.module.objects.size();
    std::vector<long> uses(n, 0);
    std::unordered_map<std::uint64_t, int> pairs;
    for (const auto &block : program.blocks) {
      int previous = -1;
      for (int i = block.begin; i < block.end; ++i) {
        const auto &ins = program.code[i];
        const int object = ins.sym < 0 ? -1 : program.symbols[ins.sym].object;
        if (ins.op == Op::Raw)
          previous = -1;
        if (object < 0)
          continue;
        ++uses[object];
        if (previous >= 0 && previous != object)
          ++pairs[std::uint64_t(std::min(previous, object)) << 32 |
                  std::uint64_t(std::max(previous, object))];
        const bool addressLost =
            ins.op == Op::LdPtr || (ins.op == Op::Ld && ins.r1 >= C);
        previous = addressLost ? -1 : object;
      }
    }
    std::vector<std::pair<std::uint64_t, int>> edges(pairs.begin(),
                                                     pairs.end());
    std::sort(edges.begin(), edges.end(), [](const auto &x, const auto &y) {
      return x.second != y.second ? x.second > y.second : x.first < y.first;
    });
    std::vector<std::vector<int>> neighbors(n);
    std::vector<int> group(n);
    std::iota(group.begin(), group.end(), 0);
    auto root = [&](int x) {
      while (group[x] != x)
        x = group[x] = group[group[x]];
      return x;
    };
    for (const auto &edge : edges) {
      const int x = static_cast<int>(edge.first >> 32);
      const int y = static_cast<int>(edge.first & 0xffffffffu);
      if (neighbors[x].size() > 1 || neighbors[y].size() > 1 ||
          root(x) == root(y))
        continue;
      neighbors[x].push_back(y);
      neighbors[y].push_back(x);
      group[root(x)] = root(y);
    }
    struct Chain {
      std::vector<int> objects;
      long uses = 0;
      long density(const Chain &o) const {
        return uses * static_cast<long>(o.objects.size());
      }
    };
    std::vector<Chain> chains;
    std::vector<char> done(n, 0);
    for (std::size_t start = 0; start < n; ++start) {
      if (done[start] || neighbors[start].size() > 1)
        continue; // chains are walked from one of their ends
      Chain chain;
      for (int at = static_cast<int>(start); at >= 0;) {
        done[at] = 1;
        chain.objects.push_back(at);
        chain.uses += uses[at];
        int next = -1;
        for (int candidate : neighbors[at])
          if (!done[candidate])
            next = candidate;
        at = next;
      }
      chains.push_back(std::move(chain));
    }
    std::stable_sort(chains.begin(), chains.end(),
                     [](const Chain &x, const Chain &y) {
                       return x.density(y) > y.density(x);
                     });
    std::vector<int> order;
    for (const auto &chain : chains)
      order.insert(order.end(), chain.objects.begin(), chain.objects.end());
    return order;
  }
};

// ---------------------------------------------------------------------------
// Output

void printCode(const Program &program, const Solution &s, Listing &out) {
  Selector selector(program, s.address);
  for (int f : s.functions) {
    const auto &info = program.functions[f];
    out.blank();
    int line = 0;
    for (int b = info.firstBlock; b <= info.lastBlock; ++b) {
      const auto &block = program.blocks[b];
      for (int sym : block.labels)
        out.label(program.symbols[sym].name);
      Regs regs = s.entry[b].regs;
      for (int i = block.begin; i < block.end - s.elided[b]; ++i) {
        const auto &ins = program.code[i];
        if (ins.source->line && ins.source->line != line) {
          line = ins.source->line;
          out.comment("line " + std::to_string(line));
        }
        if (selector.select(ins, regs, s.limits[i], &out) != s.slots[i])
          throw std::logic_error("internal error: instruction size changed");
        transfer(ins, regs, selector, s.address);
      }
    }
  }
}

// One byte of the data section as an operand of db.
struct Cell {
  int value = 0;
  const Imm *address = nullptr;
  bool printable() const {
    return !address && value >= 32 && value < 127 && value != '"' &&
           value != '\\';
  }
};

// A stretch of data without labels inside.
void printCells(const std::vector<Cell> &cells, std::size_t begin,
                std::size_t end, Listing &out) {
  constexpr std::size_t PerLine = 8, MaxString = 60;
  std::string line;
  std::size_t onLine = 0;
  auto flush = [&] {
    if (onLine)
      out.line(line);
    line.clear();
    onLine = 0;
  };
  while (begin < end) {
    std::string text;
    for (std::size_t i = begin;
         i < end && cells[i].printable() && text.size() < MaxString; ++i)
      text += static_cast<char>(cells[i].value);
    if (text.size() >= 3) {
      flush();
      out.line("db \"" + text + '"');
      begin += text.size();
      continue;
    }
    const auto &cell = cells[begin++];
    line += onLine ? " db " : "db ";
    if (cell.address)
      line += (cell.address->kind == Imm::Lo ? '<' : '>') +
              spell(cell.address->sym, cell.address->value & 65535);
    else
      line += std::to_string(cell.value);
    if (++onLine == PerLine)
      flush();
  }
  flush();
}

void printData(const Program &program, const Solution &s, Listing &out) {
  const auto &objects = program.module.objects;
  if (objects.empty())
    return;
  auto position = [&](int o) {
    return static_cast<std::size_t>(s.address[program.objectSyms[o]] -
                                    s.codeEnd);
  };
  std::vector<int> order(objects.size());
  std::iota(order.begin(), order.end(), 0);
  std::stable_sort(order.begin(), order.end(),
                   [&](int x, int y) { return position(x) < position(y); });
  std::vector<Cell> cells(static_cast<std::size_t>(s.end - s.codeEnd));
  for (int o : order) {
    const auto &object = objects[o];
    if (!hasContents(object))
      continue; // may share its bytes with others that have none
    for (std::size_t i = 0; i < object.init.size(); ++i)
      cells[position(o) + i].value = object.init[i];
    for (const auto &[at, imm] : object.addressInit) {
      auto &cell = cells[position(o) + static_cast<std::size_t>(at)];
      if (imm.kind == Imm::Const)
        cell.value = imm.value & 255;
      else
        cell.address = &imm;
    }
  }
  out.blank();
  out.comment("data");
  std::size_t done = 0;
  for (int o : order) {
    printCells(cells, done, position(o), out);
    done = position(o);
    out.label(objects[o].name);
  }
  printCells(cells, done, cells.size(), out);
}

void verify(const Program &program, const Solution &s, const Image &image) {
  if (image.loadAddress != program.origin ||
      static_cast<int>(image.bytes.size()) != s.end - program.origin)
    throw std::logic_error("internal error: image size differs from layout");
  for (std::size_t i = 0; i < program.symbols.size(); ++i) {
    const auto &name = program.symbols[i].name;
    const auto found = image.symbols.find(name);
    if (found == image.symbols.end() || found->second != s.address[i])
      throw std::logic_error("internal error: misplaced label " + name);
  }
}

} // namespace

Emitted emit(const Module &module) {
  const Program program(module);
  const Solution solution = Search(program).run();
  const auto codeSize = std::to_string(solution.codeEnd - program.origin);
  const auto dataSize = std::to_string(solution.end - solution.codeEnd);
  if (solution.end > AddressSpace) {
    std::string message = "program does not fit: " + codeSize +
                          " bytes of code + " + dataSize +
                          " bytes of data exceed the 64 KB address space";
    if (program.origin)
      message += " above origin " + std::to_string(program.origin);
    throw std::runtime_error(message);
  }

  Listing listing;
  listing.comment("generated by mupc-cc: " + codeSize + " bytes of code, " +
                  dataSize + " bytes of data");
  if (module.origin != 0) // an org in Raw text is already in the listing
    listing.text += "org " + std::to_string(module.origin) + '\n';
  printCode(program, solution, listing);
  printData(program, solution, listing);

  Emitted result{std::move(listing.text), {}};
  result.image = assemble(result.assembly);
  verify(program, solution, result.image);
  return result;
}

} // namespace mupc::ir
