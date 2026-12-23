#pragma once
// Intermediate representation shared by the code generator (compiler.cpp), the
// optimizer (optimizer.cpp) and the layout/emission stage (backend.cpp).
//
// One Ins is close to one MuPC instruction. The only abstraction is that an
// instruction which needs an address in c:d names that address symbolically,
// so "c:d := address" is part of the instruction. The backend materializes the
// address and drops the parts of it that c:d already holds.
#include "assembler.hpp"
#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>
namespace mupc::ir {

enum Reg : int { A = 0, B = 1, C = 2, D = 3, NoReg = -1 };

// Register sets. Carry is tracked like a register because consecutive _inst
// intrinsics may pass a carry between them (add/adc).
enum : unsigned {
  MaskA = 1,
  MaskB = 2,
  MaskC = 4,
  MaskD = 8,
  MaskCarry = 16,
  MaskCD = MaskC | MaskD,
  MaskRegs = 15,
  MaskAll = 31
};
inline unsigned bit(int reg) { return reg < 0 ? 0u : 1u << reg; }

enum class Op {
  // Register instructions. Alu ops compute r1 = r1 op r2. Shr is arithmetic.
  // Everything from Add to Sbc defines carry. Inc sets carry exactly when the
  // result is zero, which holds on every MuPC implementation, and Adc/Sbc
  // consume it. The carry left by any other instruction is unspecified as far
  // as the code generator is concerned.
  Mov, Add, Sub, And, Or, Xor, Shr,
  Inc, Dec, Adc, Sbc, // operate on r1
  Ldi, Adi,           // r1, imm. Neither touches carry.
  // Memory at a symbolic address sym+off. These clobber c and d.
  Ld,    // r1 = [sym+off]; r1 may be any register, including c or d
  St,    // [sym+off] = r1; r1 is a or b
  LdPtr, // d = [sym+off], c = [sym+off+1]. r1 is a scratch register (a or b)
         // that is clobbered, or NoReg when none is free.
  // Memory at the address held in c:d. These leave c and d alone.
  LdInd, // r1 = [c:d]; r1 may be c or d
  StInd, // [c:d] = r1
  // c:d += index or c:d -= index, as imm.value (an IndexKind) says. Clobbers
  // a, b and carry. Adding to the low byte is enough inside a small object;
  // anywhere else the carry into c has to be worked out. Which of the two it
  // is may only turn out after inlining, so the optimizer decides and expands.
  Index,
  Push, Pop, // r1. See the pairing rule below.
  Out,       // r1, channel byte 0
  Halt,      // sdw; no successor
  // Control flow. sym is a label of the same function. All of them clobber c
  // and d on both edges. r1/r2 are a or b, and no branch touches carry.
  Label, Jmp, Jz, Jnz, Je, Jg, Jl, // Jg/Jl compare signed bytes
  Call, // sym is a function name. Uses the callee's argRegs, clobbers a..d and
        // carry, and leaves the result in the callee's retRegs.
  Ret,  // uses the function's own retRegs; no successor
  // Recursive calls. FrameSave/FrameRestore with equal id bracket one Call to
  // a function in the same recursion cycle, plus the stores of its stack-less
  // arguments. FrameSave saves the bytes of this activation's locals that are
  // live after FrameRestore; FrameRestore puts them back. Neither may change a
  // register that is live across it. The optimizer expands both.
  FrameSave, FrameRestore,
  // User-written assembly: text is emitted verbatim and never changed, moved
  // or deleted. uses/defs are register masks. Raw may jump to any label that
  // some Raw text defines, and falls through as well.
  Raw,
};

// What Index adds to c:d. One of the first three, plus IndexDown to subtract.
enum IndexKind : int {
  IndexByte = 0,   // a, zero-extended
  IndexSigned = 1, // a, sign-extended
  IndexWord = 2,   // b:a
  IndexDown = 4,
};
// In imm.value of Index, Adc and Sbc: the 16-bit addition this belongs to stays
// inside of the object the address points into, or leads to just past its end.
// The high byte does not change then if the object lies in one page. In a row
// of marked additions, that only has to hold for the last result. Without the
// mark, an address may lead anywhere, for example `p += 5` at the end of a loop.
constexpr int StaysInside = 8;

struct Imm {
  enum Kind { Const, Lo, Hi } kind = Const;
  int value = 0;   // the constant (0..255), or the offset added to sym; the
                   // sum wraps at 16 bits, so 65535 means sym-1
  std::string sym; // Lo/Hi: low/high byte of the address sym+value
  bool operator==(const Imm &o) const {
    return kind == o.kind && value == o.value && sym == o.sym;
  }
};

struct Ins {
  Op op;
  int r1 = NoReg, r2 = NoReg;
  Imm imm;
  std::string sym;
  int off = 0;
  // Push/Pop: every Push has exactly one Pop with the same nonzero id. All
  // code that can execute between them lies between them in program order and
  // is itself balanced, so a pair can be removed or turned into a Mov.
  // FrameSave/FrameRestore: pair id. Ids are unique within a module.
  int id = 0;
  // Raw only.
  std::string text;
  unsigned uses = 0, defs = 0;
  bool touchesMemory = false; // Raw may read and write any global or escaped
                              // object (never a non-escaped local)
  int line = 0;               // source line, for comments in the listing
};

// A named block of RAM, one symbol for its first byte.
struct Object {
  std::string name;
  int size = 0;
  std::vector<std::uint8_t> init; // initial contents; empty means zero
  // Bytes of the initial contents that are address bytes (kind Lo or Hi), by
  // offset. They override init at that offset and count as a reference to
  // imm.sym, which is then escaped.
  std::vector<std::pair<int, Imm>> addressInit;
  std::string owner;  // function whose activation owns it; empty for globals,
                      // string literals and other static data
  bool global = false;   // user-visible global: always emitted
  bool escaped = false;  // may be accessed through a pointer or by Raw code.
                         // Non-escaped objects are only accessed by Ld, St and
                         // LdPtr that name them.
  bool pageLocal = false; // addresses name..name+size must share a high byte
                          // (so size <= 255); code relies on it
};

struct Function {
  std::string name; // label is "__fn_" + name
  std::vector<Ins> code;
  unsigned argRegs = 0; // registers carrying arguments at entry
  unsigned retRegs = 0; // registers carrying the result at Ret
  bool noInline = false; // must keep its own label and call sequence
};

struct Module {
  int origin = 0;
  // functions[0] is the entry, never called. Identify it by index, not name:
  // its name is "<entry>" and its label is "__entry".
  std::vector<Function> functions;
  std::vector<Object> objects;
  // Filled by the optimizer: conflicts[i] holds the indexes of the objects
  // that must not share RAM with objects[i]. Symmetric. When empty, no object
  // shares RAM.
  std::vector<std::set<int>> conflicts;
};

// Registers (and carry) read and written by one instruction, including the
// implied c:d clobber. For Call and Ret the module supplies the ABI masks.
unsigned uses(const Ins &, const Function &in, const Module &);
unsigned defs(const Ins &, const Function &in, const Module &);
bool isBranch(Op); // Jmp..Jl
// Bytes the instruction occupies before the backend shortens anything.
// Raw is measured with the assembler.
int nominalSize(const Ins &);
// Text form for debugging and tests.
std::string dump(const Ins &);
std::string dump(const Module &);

// optimizer.cpp: shrinks the module in place, preserving behavior.
void optimize(Module &);

struct Emitted {
  std::string assembly;
  Image image;
};
// backend.cpp: assigns addresses, shortens address loads and assembles.
Emitted emit(const Module &);

} // namespace mupc::ir
