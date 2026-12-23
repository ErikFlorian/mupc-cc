#include "mupc/ir.hpp"
#include <sstream>
#include <stdexcept>
namespace mupc::ir {
namespace {
const Function *find(const Module &m, const std::string &name) {
  for (const auto &f : m.functions)
    if (f.name == name)
      return &f;
  return nullptr;
}
const char *name(Op op) {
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
  case Op::Ldi: return "ldi";
  case Op::Adi: return "adi";
  case Op::Ld: return "ld";
  case Op::St: return "st";
  case Op::LdPtr: return "ldptr";
  case Op::LdInd: return "ldind";
  case Op::StInd: return "stind";
  case Op::Index: return "index";
  case Op::Push: return "push";
  case Op::Pop: return "pop";
  case Op::Out: return "out";
  case Op::Halt: return "halt";
  case Op::Label: return "label";
  case Op::Jmp: return "jmp";
  case Op::Jz: return "jz";
  case Op::Jnz: return "jnz";
  case Op::Je: return "je";
  case Op::Jg: return "jg";
  case Op::Jl: return "jl";
  case Op::Call: return "call";
  case Op::Ret: return "ret";
  case Op::FrameSave: return "framesave";
  case Op::FrameRestore: return "framerestore";
  case Op::Raw: return "raw";
  }
  return "?";
}
} // namespace

bool isBranch(Op op) {
  return op == Op::Jmp || op == Op::Jz || op == Op::Jnz || op == Op::Je ||
         op == Op::Jg || op == Op::Jl;
}

unsigned uses(const Ins &i, const Function &in, const Module &m) {
  switch (i.op) {
  case Op::Mov:
    return bit(i.r2);
  case Op::Add: case Op::Sub: case Op::And: case Op::Or: case Op::Shr:
    return bit(i.r1) | bit(i.r2);
  case Op::Xor:
    return i.r1 == i.r2 ? 0u : bit(i.r1) | bit(i.r2);
  case Op::Inc: case Op::Dec: case Op::Adi: case Op::Push: case Op::Out:
  case Op::St: case Op::Jz: case Op::Jnz:
    return bit(i.r1);
  case Op::Adc: case Op::Sbc:
    return bit(i.r1) | MaskCarry;
  case Op::LdInd:
    return MaskCD;
  case Op::StInd:
    return MaskCD | bit(i.r1);
  case Op::Index:
    return MaskCD | MaskA | (i.imm.value & IndexWord ? unsigned(MaskB) : 0u);
  case Op::Je: case Op::Jg: case Op::Jl:
    return bit(i.r1) | bit(i.r2);
  case Op::Call: {
    const auto *f = find(m, i.sym);
    return f ? f->argRegs : unsigned(MaskRegs);
  }
  case Op::Ret:
    return in.retRegs;
  case Op::Raw:
    return i.uses;
  case Op::Ldi: case Op::Ld: case Op::LdPtr: case Op::Pop: case Op::Halt:
  case Op::Label: case Op::Jmp: case Op::FrameSave: case Op::FrameRestore:
    return 0;
  }
  return MaskAll;
}

unsigned defs(const Ins &i, const Function &, const Module &) {
  switch (i.op) {
  case Op::Mov: case Op::Ldi: case Op::Adi: case Op::LdInd: case Op::Pop:
    return bit(i.r1);
  case Op::Add: case Op::Sub: case Op::And: case Op::Or: case Op::Xor:
  case Op::Shr: case Op::Inc: case Op::Dec: case Op::Adc: case Op::Sbc:
    return bit(i.r1) | MaskCarry;
  case Op::Ld: case Op::LdPtr:
    return bit(i.r1) | MaskCD;
  case Op::St:
  case Op::Jmp: case Op::Jz: case Op::Jnz: case Op::Je: case Op::Jg:
  case Op::Jl:
    return MaskCD;
  case Op::Call: case Op::Index:
    return MaskAll;
  case Op::Raw:
    return i.defs;
  case Op::StInd: case Op::Push: case Op::Out: case Op::Halt: case Op::Label:
  case Op::Ret: case Op::FrameSave: case Op::FrameRestore:
    return 0;
  }
  return 0;
}

int nominalSize(const Ins &i) {
  switch (i.op) {
  case Op::Label: case Op::FrameSave: case Op::FrameRestore:
    return 0;
  case Op::Ldi: case Op::Adi: case Op::Out:
    return 2;
  case Op::Ld: case Op::St: case Op::Jmp: case Op::Jz: case Op::Jnz:
  case Op::Je: case Op::Jg: case Op::Jl:
    return 5;
  case Op::LdPtr:
    return i.r1 == NoReg ? 12 : 11;
  case Op::Call:
    return 11;
  case Op::Index: // as the optimizer expands it
    return 12 + (i.imm.value & IndexSigned ? 5 : i.imm.value & IndexWord ? 3 : 0) +
           (i.imm.value & IndexDown ? 6 : 0);
  case Op::Ret:
    return 3;
  case Op::Raw:
    return assembledSize(i.text);
  default:
    return 1;
  }
}

std::string dump(const Ins &i) {
  std::ostringstream o;
  auto reg = [](int r) { return r < 0 ? std::string("-") : std::string(1, "abcd"[r]); };
  if (i.op == Op::Label)
    return "." + i.sym;
  o << "    " << name(i.op);
  if (i.r1 != NoReg)
    o << ' ' << reg(i.r1);
  if (i.r2 != NoReg)
    o << ", " << reg(i.r2);
  if (i.op == Op::Index)
    o << (i.imm.value & IndexDown ? " -" : " +")
      << (i.imm.value & IndexWord ? "b:a" : i.imm.value & IndexSigned ? "signed a" : "a");
  if ((i.op == Op::Index || i.op == Op::Adc || i.op == Op::Sbc) &&
      (i.imm.value & StaysInside))
    o << " inside";
  if (i.op == Op::Ldi || i.op == Op::Adi) {
    if (i.imm.kind == Imm::Const)
      o << ", " << i.imm.value;
    else
      o << (i.imm.kind == Imm::Lo ? ", <" : ", >") << i.imm.sym << '+' << i.imm.value;
  }
  if (i.op == Op::Ld || i.op == Op::St || i.op == Op::LdPtr)
    o << " [" << i.sym << '+' << i.off << ']';
  else if (!i.sym.empty())
    o << ' ' << i.sym;
  if (i.id)
    o << " #" << i.id;
  if (i.op == Op::Raw)
    o << " {" << i.text << "} uses=" << i.uses << " defs=" << i.defs;
  return o.str();
}

std::string dump(const Module &m) {
  std::ostringstream o;
  for (const auto &f : m.functions) {
    o << "function " << f.name << " args=" << f.argRegs << " ret=" << f.retRegs
      << (f.noInline ? " noinline" : "") << '\n';
    for (const auto &i : f.code)
      o << dump(i) << '\n';
  }
  for (const auto &x : m.objects)
    o << "object " << x.name << " size=" << x.size << " owner=" << x.owner
      << (x.global ? " global" : "") << (x.escaped ? " escaped" : "")
      << (x.pageLocal ? " pagelocal" : "") << '\n';
  return o.str();
}
} // namespace mupc::ir
