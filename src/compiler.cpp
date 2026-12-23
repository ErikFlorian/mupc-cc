// Code generator: walks the syntax tree and emits the IR of ir.hpp.
//
// The model is the one an assembly programmer would use. Every variable is a
// fixed RAM cell. An expression is computed in the registers: one operand in a
// or b, a simple second operand in d, and only a value that really has to
// survive something bigger goes to the hardware stack, which is not part of
// the 64 KB of RAM. No expression allocates RAM unless it is a 16-bit or
// aggregate value that no register can hold.
//
// Conventions used below:
//   - 8-bit values are computed into a or b. eval8(e, r, busy) leaves every
//     register in busy unchanged and may clobber everything else.
//   - 16-bit values live in c:d (ready to be used as an address) or in b:a
//     (ready to be stored), high byte first.
//   - "light" expressions need only their target register plus c and d.
#include "mupc/compiler.hpp"
#include "mupc/ir.hpp"
#include <algorithm>
#include <cctype>
#include <functional>
#include <limits>
#include <optional>
#include <set>
namespace mupc {
namespace {
using namespace ir;

bool numeric(const Ty &t) {
  return t->kind == Type::Int || t->kind == Type::UInt;
}
bool isPointer(const Ty &t) { return t->kind == Type::Pointer; }
bool isUnsigned(const Ty &t) { return t->kind == Type::UInt; }
Ty decay(Ty t) { return t->kind == Type::Array ? pointer(t->base) : t; }
int s8(int v) { return static_cast<std::int8_t>(v & 255); }
int low(int v) { return v & 255; }
int high(int v) { return (v >> 8) & 255; }
int log2Exact(int v) {
  for (int i = 0; i < 16; ++i)
    if (v == 1 << i)
      return i;
  return -1;
}
bool oneOf(const std::string &s, std::initializer_list<const char *> set) {
  return std::any_of(set.begin(), set.end(),
                     [&](const char *x) { return s == x; });
}
bool isComparison(const std::string &op) {
  return oneOf(op, {"==", "!=", "<", ">", "<=", ">="});
}
bool isSimpleAlu(const std::string &op) {
  return oneOf(op, {"+", "-", "&", "|", "^"});
}
bool commutes(const std::string &op) {
  return oneOf(op, {"+", "*", "&", "|", "^"});
}
// The comparison that is true exactly when op is false.
std::string negated(const std::string &op) {
  if (op == "==") return "!=";
  if (op == "!=") return "==";
  if (op == "<") return ">=";
  if (op == ">=") return "<";
  if (op == ">") return "<=";
  return ">";
}
// The comparison that holds after the operands are exchanged.
std::string mirrored(const std::string &op) {
  if (op == "<") return ">";
  if (op == ">") return "<";
  if (op == "<=") return ">=";
  if (op == ">=") return "<=";
  return op;
}

struct Var {
  Ty type;
  std::string sym;
};
// A 16-bit value known up to layout: sym+off, or the absolute address off.
struct Addr {
  std::string sym;
  int off = 0;
};
// base + constant + sum of scaled 8-bit terms.
struct AddrForm {
  Ex base; // pointer-valued expression, or null when fixed is the base
  Addr fixed;
  struct Term {
    Ex value;
    int scale;
    bool negative;
  };
  std::vector<Term> terms;
  // The address lies in the object the base points into, or just past its end,
  // so that the high byte of a small object's address needs no carry.
  bool staysInside = false;
};
// What evaluating an expression can read and change, used to decide whether
// two operands may be computed in the opposite order.
struct Effects {
  std::set<std::string> reads, writes;
  // Memory visible to pointers and other functions.
  bool readsMemory = false, writesMemory = false;
  bool ordered = false; // output, shutdown, calls
  void add(const Effects &o) {
    reads.insert(o.reads.begin(), o.reads.end());
    writes.insert(o.writes.begin(), o.writes.end());
    readsMemory |= o.readsMemory;
    writesMemory |= o.writesMemory;
    ordered |= o.ordered;
  }
  bool pure() const { return writes.empty() && !writesMemory && !ordered; }
};
struct Callee {
  const mupc::Function *source = nullptr;
  std::vector<Var> params;
  std::string resultBuffer; // struct results
  std::set<std::string> calls, reaches;
};

class Generator {
  const Unit &unit;
  Module mod;
  ir::Function *fn = nullptr;
  std::string owner; // source function being compiled; empty in the entry
  std::map<std::string, Callee> functions;
  std::set<std::string> symbols; // labels of functions, objects and gotos
  std::map<std::string, size_t> objectIndex;
  std::map<std::string, Var> globals;
  std::vector<std::map<std::string, Var>> scopes;
  std::vector<std::pair<std::string, std::string>> loops;
  std::map<std::string, std::string> strings;
  std::set<std::string> definedLabels, usedLabels;
  std::map<std::string, std::string> userLabels; // of the current function
  std::set<std::string> addressTaken; // names, for the current function
  std::set<std::string> privateCells; // locals no pointer can reach
  std::set<std::string> runtime;      // support routines in use
  bool checkedDivision = false;
  bool runsOnce = false; // the statement being compiled executes at most once
  int seq = 0, pairs = 0;
  Location here;
  std::vector<Ex> synthesized; // keeps memo keys alive
  std::map<const Expr *, Ty> types;
  std::map<const Expr *, std::optional<int>> folds;
  std::map<const Expr *, Effects> effectCache;

  [[noreturn]] void fail(const std::string &s) { throw Error(here, s); }

  // ---------------------------------------------------------------- emission
  Ins &emit(Op op, int r1 = NoReg, int r2 = NoReg) {
    Ins i;
    i.op = op;
    i.r1 = r1;
    i.r2 = r2;
    i.line = here.line;
    fn->code.push_back(std::move(i));
    return fn->code.back();
  }
  Object &object(const std::string &sym) {
    return mod.objects.at(objectIndex.at(sym));
  }
  void ldi(int r, int value) { emit(Op::Ldi, r).imm.value = low(value); }
  Imm byteOf(const Addr &a, bool hi) {
    Imm imm;
    if (a.sym.empty()) {
      imm.value = hi ? high(a.off) : low(a.off);
    } else {
      object(a.sym).escaped = true;
      imm.kind = hi ? Imm::Hi : Imm::Lo;
      imm.sym = a.sym;
      imm.value = a.off & 0xffff;
    }
    return imm;
  }
  void ldi(int r, const Addr &a, bool hi) {
    Imm imm = byteOf(a, hi);
    emit(Op::Ldi, r).imm = imm;
  }
  void adi(int r, int value) {
    if (low(value))
      emit(Op::Adi, r).imm.value = low(value);
  }
  void adi(int r, const Addr &a, bool hi) {
    Imm imm = byteOf(a, hi);
    if (imm.kind != Imm::Const || imm.value)
      emit(Op::Adi, r).imm = imm;
  }
  void mov(int to, int from) {
    if (to != from)
      emit(Op::Mov, to, from);
  }
  void ld(int r, const Addr &a) {
    auto &i = emit(Op::Ld, r);
    i.sym = a.sym;
    i.off = a.off;
  }
  void st(const Addr &a, int r) {
    auto &i = emit(Op::St, r);
    i.sym = a.sym;
    i.off = a.off;
  }
  Addr at(const Addr &a, int delta) { return {a.sym, a.off + delta}; }
  void jump(Op op, const std::string &target, int r1 = NoReg, int r2 = NoReg) {
    emit(op, r1, r2).sym = target;
  }
  void label(const std::string &s) { emit(Op::Label).sym = s; }
  std::string freshLabel() { return "__L" + std::to_string(seq++); }
  int push(int r) {
    emit(Op::Push, r).id = ++pairs;
    return pairs;
  }
  void pop(int r, int id) { emit(Op::Pop, r).id = id; }
  // Verbatim instruction with known register effects.
  void raw(const std::string &text, unsigned uses, unsigned defs,
           bool memory = false) {
    auto &i = emit(Op::Raw);
    i.text = text;
    i.uses = uses;
    i.defs = defs;
    i.touchesMemory = memory;
  }
  static Op aluOp(const std::string &op) {
    if (op == "+") return Op::Add;
    if (op == "-") return Op::Sub;
    if (op == "&") return Op::And;
    if (op == "|") return Op::Or;
    return Op::Xor;
  }

  // ----------------------------------------------------------------- objects
  // Names are joined with underscores, which source names may contain too.
  std::string unique(const std::string &name) {
    auto candidate = name;
    for (int n = 2; !symbols.insert(candidate).second; ++n)
      candidate = name + "_" + std::to_string(n);
    return candidate;
  }
  std::string newObject(std::string name, int size, const std::string &own) {
    name = unique(name);
    Object o;
    o.name = name;
    o.size = size;
    o.owner = own;
    objectIndex[name] = mod.objects.size();
    mod.objects.push_back(std::move(o));
    return name;
  }
  int objectSize(Ty t) {
    int size = t->size();
    if (size < 0 || size > 65535)
      fail("object size exceeds target memory");
    if (size == 0)
      fail("object requires a complete, nonempty type");
    return size;
  }
  std::string localName(const std::string &name) {
    return "__" + (owner.empty() ? std::string("init") : owner) + "_" + name;
  }
  Var newLocal(const std::string &name, Ty t) {
    Var v{t, newObject(localName(name), objectSize(t), owner)};
    if ((numeric(t) || isPointer(t)) && !addressTaken.count(name))
      privateCells.insert(v.sym);
    return v;
  }
  // A hidden variable, usable from synthesized expressions.
  Ex newTemporary(Ty t) {
    const std::string name = "%" + std::to_string(seq++);
    Var v{t, newObject(localName("tmp"), objectSize(t), owner)};
    privateCells.insert(v.sym);
    if (scopes.empty())
      scopes.push_back({});
    scopes.back()[name] = v;
    return node(Expr::Name, name);
  }
  Addr newCell(int size) {
    auto sym = newObject(localName("tmp"), size, owner);
    privateCells.insert(sym);
    return {sym, 0};
  }
  Ex node(Expr::Kind kind, const std::string &text, std::vector<Ex> args = {}) {
    auto e = std::make_shared<Expr>();
    e->kind = kind;
    e->loc = here;
    e->text = text;
    e->args = std::move(args);
    synthesized.push_back(e);
    return e;
  }
  Ex literal(int value) {
    auto e = node(Expr::Literal, std::to_string(value));
    e->value = value;
    e->type = scalar(value > 127 ? Type::UInt : Type::Int);
    return e;
  }

  // ------------------------------------------------------- names and typing
  Var lookup(const std::string &name) {
    for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
      auto v = it->find(name);
      if (v != it->end())
        return v->second;
    }
    auto it = globals.find(name);
    if (it == globals.end())
      fail("unknown variable '" + name + "'");
    return it->second;
  }
  const Field &field(const Ty &t, const std::string &n) {
    if (t->kind != Type::Struct)
      fail("member access requires a struct");
    for (const auto &f : t->fields)
      if (f.name == n)
        return f;
    fail("unknown field '" + n + "'");
  }
  void checkConvertible(const Ty &from, const Ty &to, bool explicitCast) {
    if (sameType(from, to) || to->kind == Type::Void)
      return;
    if (numeric(to) &&
        (numeric(from) || (explicitCast && isPointer(from))))
      return;
    if (isPointer(to) && (numeric(from) || isPointer(from)))
      return;
    fail("incompatible conversion");
  }
  void checkCondition(const Ex &e) {
    auto t = valueType(e);
    if (t->kind == Type::Void)
      fail("void expression used as a value");
    if (!numeric(t) && !isPointer(t))
      fail("aggregate cannot be used as a condition");
  }
  void checkLvalue(const Ex &e) {
    if (e->kind == Expr::Name || e->kind == Expr::Index ||
        (e->kind == Expr::Unary && e->text == "*"))
      return;
    if (e->kind == Expr::Member)
      return checkLvalue(e->args[0]);
    here = e->loc;
    fail("expression is not an assignable lvalue");
  }
  // Literals above 255 are only values where a 16-bit result is expected.
  static bool wideLiteral(const Ex &e) {
    return e->kind == Expr::Literal && e->value > 255;
  }
  void checkStride(const Ty &p) {
    if (p->base->size() == 0)
      fail("arithmetic on a void pointer");
  }
  Ty binaryType(const std::string &op, Ty a, const Ex &rhs) {
    if ((op == "+" || op == "-") && isPointer(a) && wideLiteral(rhs)) {
      checkStride(a);
      return a;
    }
    auto b = valueType(rhs);
    if (isComparison(op)) {
      for (const auto &t : {a, b})
        if (!numeric(t) && !isPointer(t))
          fail("incompatible conversion");
      return scalar(Type::Int);
    }
    if ((op == "+" || op == "-") && (isPointer(a) || isPointer(b))) {
      if (!isPointer(a)) {
        if (op == "-")
          fail("cannot subtract a pointer from an integer");
        std::swap(a, b);
      }
      checkStride(a);
      if (isPointer(b)) {
        if (op != "-" || !sameType(a, b))
          fail("invalid pointer arithmetic");
        return scalar(Type::Int);
      }
      if (!numeric(b))
        fail("pointer offset must be an integer");
      return a;
    }
    if (!numeric(a) || !numeric(b))
      fail("operator '" + op + "' needs integer operands");
    if (op == "<<" || op == ">>")
      return a;
    if (!isSimpleAlu(op) && !oneOf(op, {"*", "/", "%"}))
      fail("unsupported binary operator '" + op + "'");
    return scalar(isUnsigned(a) || isUnsigned(b) ? Type::UInt : Type::Int);
  }
  Ty valueType(const Ex &e) { return decay(typeOf(e)); }
  // Type of an expression. This is also the semantic check: every expression
  // goes through here before any code is generated for it.
  Ty typeOf(const Ex &e) {
    auto known = types.find(e.get());
    if (known != types.end())
      return known->second;
    const auto saved = here;
    here = e->loc;
    auto t = computeType(e);
    here = saved;
    types[e.get()] = t;
    return t;
  }
  Ty computeType(const Ex &e) {
    switch (e->kind) {
    case Expr::InitList:
      fail("initializer list is not an expression");
    case Expr::Literal:
      if (e->value > 255)
        fail("integer literal exceeds 8 bits; use a pointer cast for an "
             "address");
      return e->type;
    case Expr::StringLiteral:
      return array(scalar(Type::Int), int(e->text.size() + 1));
    case Expr::Name:
      return lookup(e->text).type;
    case Expr::Cast:
      if (!(isPointer(e->type) && e->args[0]->kind == Expr::Literal))
        checkConvertible(valueType(e->args[0]), e->type, true);
      return e->type;
    case Expr::Sizeof:
      if ((e->type ? e->type : typeOf(e->args[0]))->size() == 0)
        fail("sizeof requires a complete object type");
      return scalar(Type::UInt);
    case Expr::Index: {
      auto t = valueType(e->args[0]);
      if (!isPointer(t))
        fail("indexing requires an array or pointer");
      checkStride(t);
      if (!wideLiteral(e->args[1]) && !numeric(valueType(e->args[1])))
        fail("pointer offset must be an integer");
      return t->base;
    }
    case Expr::Member:
      if (e->args[0]->kind != Expr::Call &&
          e->args[0]->kind != Expr::Conditional)
        checkLvalue(e->args[0]);
      return field(typeOf(e->args[0]), e->text).type;
    case Expr::Unary: {
      const auto &op = e->text;
      const auto &arg = e->args[0];
      if (op == "&") {
        checkLvalue(arg);
        return pointer(typeOf(arg));
      }
      if (op == "*") {
        auto t = valueType(arg);
        if (!isPointer(t))
          fail("dereference requires a pointer");
        if (t->base->size() == 0)
          fail("cannot dereference a void or incomplete pointer");
        return t->base;
      }
      if (op == "!") {
        checkCondition(arg);
        return scalar(Type::Int);
      }
      if (op == "++" || op == "--")
        return stepType(arg);
      auto t = valueType(arg);
      if (!numeric(t))
        fail("unary arithmetic requires an integer");
      if (op == "-" && arg->kind == Expr::Literal && arg->value <= 128)
        return scalar(Type::Int);
      return t;
    }
    case Expr::Postfix:
      return stepType(e->args[0]);
    case Expr::Assign: {
      checkLvalue(e->args[0]);
      auto t = typeOf(e->args[0]);
      if (t->kind == Type::Array)
        fail("an array cannot be assigned");
      checkConvertible(e->text == "=" ? valueType(e->args[1])
                                      : binaryType(compoundOp(e), t, e->args[1]),
                       t, false);
      return t;
    }
    case Expr::Conditional: {
      checkCondition(e->args[0]);
      auto a = valueType(e->args[1]), b = valueType(e->args[2]);
      Ty t = isPointer(a) ? a
             : isPointer(b) ? b
             : numeric(a) && numeric(b)
                 ? scalar(isUnsigned(a) || isUnsigned(b) ? Type::UInt
                                                         : Type::Int)
                 : a;
      checkConvertible(a, t, false);
      checkConvertible(b, t, false);
      return t;
    }
    case Expr::Call:
      return callType(e);
    case Expr::Binary: {
      const auto &op = e->text;
      if (op == ",") {
        typeOf(e->args[0]);
        return valueType(e->args[1]);
      }
      if (op == "&&" || op == "||") {
        checkCondition(e->args[0]);
        checkCondition(e->args[1]);
        return scalar(Type::Int);
      }
      return binaryType(op, valueType(e->args[0]), e->args[1]);
    }
    }
    fail("cannot determine expression type");
  }
  static std::string compoundOp(const Ex &e) {
    return e->text.substr(0, e->text.size() - 1);
  }
  Ty stepType(const Ex &arg) {
    checkLvalue(arg);
    auto t = typeOf(arg);
    if (t->kind == Type::Array)
      fail("an array cannot be assigned");
    return binaryType("+", t, literal(1));
  }
  Ty callType(const Ex &e) {
    if (e->args[0]->kind != Expr::Name)
      fail("function pointers are not supported");
    const auto &n = e->args[0]->text;
    if (n == "_inst" || n == "_sub_inst")
      return scalar(Type::Void);
    if (n == "_halt") {
      if (e->args.size() != 1)
        fail("_halt expects no arguments");
      return scalar(Type::Void);
    }
    if (n == "_putchar") {
      if (e->args.size() != 2)
        fail("_putchar expects one argument");
      checkConvertible(valueType(e->args[1]), scalar(Type::Int), false);
      return scalar(Type::Int);
    }
    auto f = functions.find(n);
    if (f == functions.end())
      fail("unknown function '" + n + "'");
    const auto &params = f->second.source->params;
    if (e->args.size() - 1 != params.size())
      fail("incorrect number of arguments to '" + n + "'");
    for (size_t i = 0; i < params.size(); ++i)
      checkConvertible(valueType(e->args[i + 1]), decay(params[i].type), false);
    return f->second.source->result;
  }

  // ---------------------------------------------------- constant expressions
  // Value (0..255) of a constant integer expression.
  std::optional<int> foldInt(const Ex &e) {
    if (wideLiteral(e))
      return std::nullopt;
    auto known = folds.find(e.get());
    if (known != folds.end())
      return known->second;
    std::optional<int> v;
    if (numeric(valueType(e)))
      v = computeFold(e);
    if (v)
      *v &= 255;
    folds[e.get()] = v;
    return v;
  }
  std::optional<int> computeFold(const Ex &e) {
    switch (e->kind) {
    case Expr::Literal:
      return e->value;
    case Expr::Sizeof:
      return (e->type ? e->type : typeOf(e->args[0]))->size();
    case Expr::Cast:
      if (isPointer(valueType(e->args[0]))) {
        auto a = foldAddr(e->args[0]);
        return a && a->sym.empty() ? std::optional<int>(a->off) : std::nullopt;
      }
      return foldInt(e->args[0]);
    case Expr::Index:
      if (e->args[0]->kind == Expr::StringLiteral)
        if (auto i = foldInt(e->args[1]))
          if (*i <= int(e->args[0]->text.size()))
            return *i == int(e->args[0]->text.size())
                       ? 0
                       : static_cast<unsigned char>(e->args[0]->text[*i]);
      return std::nullopt;
    case Expr::Unary: {
      if (!oneOf(e->text, {"+", "-", "~", "!"}))
        return std::nullopt;
      auto v = foldInt(e->args[0]);
      if (!v)
        return std::nullopt;
      return e->text == "+" ? *v : e->text == "-" ? -*v
             : e->text == "~" ? ~*v : !*v;
    }
    case Expr::Conditional: {
      auto c = foldInt(e->args[0]);
      return c ? foldInt(e->args[*c ? 1 : 2]) : std::nullopt;
    }
    case Expr::Binary: {
      const auto &op = e->text;
      if (op == ",")
        return std::nullopt;
      auto a = foldInt(e->args[0]);
      if (!a)
        return std::nullopt;
      if (op == "&&" || op == "||") {
        if ((*a != 0) == (op == "||"))
          return op == "||";
        auto b = foldInt(e->args[1]);
        return b ? std::optional<int>(*b != 0) : std::nullopt;
      }
      auto b = foldInt(e->args[1]);
      if (!b)
        return std::nullopt;
      return foldBinary(op, *a, *b, isUnsigned(valueType(e->args[0])),
                        isUnsigned(valueType(e->args[1])));
    }
    default:
      return std::nullopt;
    }
  }
  static std::optional<int> foldBinary(const std::string &op, int a, int b,
                                       bool unsignedA, bool unsignedB) {
    if (op == "<<")
      return a << (b & 7);
    if (op == ">>")
      return (unsignedA ? a : s8(a)) >> (b & 7);
    if (!unsignedA && !unsignedB) {
      a = s8(a);
      b = s8(b);
    }
    if (op == "+") return a + b;
    if (op == "-") return a - b;
    if (op == "*") return a * b;
    if (op == "&") return a & b;
    if (op == "|") return a | b;
    if (op == "^") return a ^ b;
    if (op == "==") return a == b;
    if (op == "!=") return a != b;
    if (op == "<") return a < b;
    if (op == ">") return a > b;
    if (op == "<=") return a <= b;
    if (op == ">=") return a >= b;
    if (b == 0)
      return std::nullopt;
    if (op == "/") return a / b;
    if (op == "%") return a % b;
    return std::nullopt;
  }
  // Constant element index or pointer offset, with its sign.
  std::optional<int> foldIndex(const Ex &e) {
    if (wideLiteral(e))
      return e->value;
    auto v = foldInt(e);
    if (v && !isUnsigned(valueType(e)))
      v = s8(*v);
    return v;
  }
  std::string stringObject(const std::string &text) {
    auto it = strings.find(text);
    if (it != strings.end())
      return it->second;
    auto sym = newObject("__string_" + std::to_string(strings.size()),
                         int(text.size() + 1), "");
    auto &o = object(sym);
    o.init.assign(text.begin(), text.end());
    o.init.push_back(0);
    return strings[text] = sym;
  }
  // Address an lvalue designates, if it does not depend on run-time values.
  std::optional<Addr> foldPlace(const Ex &e) {
    std::optional<Addr> a;
    if (e->kind == Expr::Name)
      return Addr{lookup(e->text).sym, 0};
    if (e->kind == Expr::StringLiteral)
      return Addr{stringObject(e->text), 0};
    if (e->kind == Expr::Unary && e->text == "*")
      return foldAddr(e->args[0]);
    if (e->kind == Expr::Index) {
      auto i = foldIndex(e->args[1]);
      if (i && (a = foldAddr(e->args[0])))
        a->off += *i * typeOf(e)->size();
      return i ? a : std::nullopt;
    }
    if (e->kind == Expr::Member && (a = foldPlace(e->args[0])))
      a->off += field(typeOf(e->args[0]), e->text).offset;
    return a;
  }
  // Value of a pointer (or integer converted to one) known up to layout.
  std::optional<Addr> foldAddr(const Ex &e) {
    if (wideLiteral(e))
      return Addr{"", e->value};
    auto t = typeOf(e);
    if (t->kind == Type::Array)
      return foldPlace(e);
    if (numeric(t)) {
      auto v = foldIndex(e);
      return v ? std::optional<Addr>(Addr{"", *v & 0xffff}) : std::nullopt;
    }
    if (!isPointer(t))
      return std::nullopt;
    if (e->kind == Expr::Cast)
      return foldAddr(e->args[0]);
    if (e->kind == Expr::Unary && e->text == "&")
      return foldPlace(e->args[0]);
    if (e->kind == Expr::Binary && (e->text == "+" || e->text == "-")) {
      const bool swapped =
          !wideLiteral(e->args[1]) && isPointer(valueType(e->args[1]));
      auto i = foldIndex(e->args[swapped ? 0 : 1]);
      if (!i)
        return std::nullopt;
      auto a = foldAddr(e->args[swapped ? 1 : 0]);
      if (a)
        a->off += (e->text == "-" ? -*i : *i) * t->base->size();
      return a;
    }
    return std::nullopt;
  }
  // The variable an lvalue names directly, addressable by Ld/St.
  std::optional<Addr> cellOf(const Ex &e) {
    if (e->kind != Expr::Name && e->kind != Expr::Index &&
        e->kind != Expr::Member && !(e->kind == Expr::Unary && e->text == "*"))
      return std::nullopt;
    auto a = foldPlace(e);
    if (!a || a->sym.empty() || a->off < 0 ||
        a->off + typeOf(e)->size() > object(a->sym).size)
      return std::nullopt;
    return a;
  }
  std::optional<Addr> leaf8(const Ex &e) {
    if (e->kind == Expr::Cast && numeric(e->type) && !wideLiteral(e->args[0]))
      return isPointer(valueType(e->args[0])) ? leaf16(e->args[0])
                                              : leaf8(e->args[0]);
    if (!numeric(typeOf(e)))
      return std::nullopt;
    return cellOf(e);
  }
  std::optional<Addr> leaf16(const Ex &e) {
    if (wideLiteral(e) || !isPointer(typeOf(e)))
      return std::nullopt;
    if (e->kind == Expr::Cast)
      return leaf16(e->args[0]);
    return cellOf(e);
  }

  // ---------------------------------------------------------------- effects
  const Effects &effects(const Ex &e) {
    auto it = effectCache.find(e.get());
    if (it != effectCache.end())
      return it->second;
    Effects x;
    if (!wideLiteral(e) && e->kind != Expr::Sizeof) {
      for (const auto &a : e->args)
        if (e->kind != Expr::Call || a != e->args[0])
          x.add(effects(a));
      const bool target = e->kind == Expr::Assign || e->kind == Expr::Postfix ||
                          (e->kind == Expr::Unary &&
                           (e->text == "++" || e->text == "--"));
      if (target)
        access(e->args[0], x, true);
      if (e->kind == Expr::Name || e->kind == Expr::Index ||
          e->kind == Expr::Member || (e->kind == Expr::Unary && e->text == "*"))
        access(e, x, false);
      if (e->kind == Expr::Call) {
        x.ordered = true;
        x.readsMemory = x.writesMemory = true;
      }
      if (e->kind == Expr::Binary && (e->text == "/" || e->text == "%") &&
          !foldInt(e->args[1]).value_or(0))
        x.ordered = true; // may shut the CPU down
      if (e->kind == Expr::Assign && (e->text == "/=" || e->text == "%=") &&
          !foldInt(e->args[1]).value_or(0))
        x.ordered = true;
    }
    return effectCache[e.get()] = x;
  }
  void access(const Ex &lvalue, Effects &x, bool write) {
    if (lvalue->kind == Expr::Name) {
      const auto sym = lookup(lvalue->text).sym;
      if (privateCells.count(sym)) {
        (write ? x.writes : x.reads).insert(sym);
        return;
      }
    }
    (write ? x.writesMemory : x.readsMemory) = true;
  }
  bool independent(const Ex &a, const Ex &b) {
    const auto &x = effects(a), &y = effects(b);
    auto meets = [](const std::set<std::string> &p,
                    const std::set<std::string> &q) {
      return std::any_of(p.begin(), p.end(),
                         [&](const std::string &s) { return q.count(s); });
    };
    return !(x.ordered && y.ordered) &&
           !(x.writesMemory && (y.readsMemory || y.writesMemory)) &&
           !(y.writesMemory && x.readsMemory) && !meets(x.writes, y.reads) &&
           !meets(x.writes, y.writes) && !meets(x.reads, y.writes);
  }

  // -------------------------------------------------------- register pressure
  bool light(const Ex &e) {
    if (foldInt(e) || leaf8(e))
      return true;
    switch (e->kind) {
    case Expr::Cast:
      if (isPointer(valueType(e->args[0])))
        return foldAddr(e->args[0]).has_value();
      return light(e->args[0]);
    case Expr::Unary:
      if (e->text == "!")
        return plainValue(e->args[0]) && light(e->args[0]);
      if (e->text == "*")
        return lightForm(accessForm(e));
      if (e->text == "++" || e->text == "--")
        return lightForm(accessForm(e->args[0]));
      return light(e->args[0]);
    case Expr::Postfix:
      return lightForm(accessForm(e->args[0]));
    case Expr::Index:
      return lightForm(accessForm(e));
    case Expr::Member:
      return !rvalueBase(e) && lightForm(accessForm(e));
    case Expr::Assign:
      if (!cellOf(e->args[0]))
        return false;
      return e->text == "=" ? light(e->args[1])
                            : lightBinary(compoundOp(e), e->args[0], e->args[1]);
    case Expr::Call:
      return e->args[0]->text == "_putchar" && light(e->args[1]);
    case Expr::Binary:
      if (e->text == "==" || e->text == "!=")
        return lightBinary("-", e->args[0], e->args[1]);
      return lightBinary(e->text, e->args[0], e->args[1]);
    default:
      return false;
    }
  }
  bool lightBinary(const std::string &op, const Ex &l, const Ex &r) {
    if (!numeric(valueType(l)) || !numeric(valueType(r)))
      return false;
    if (auto k = foldInt(r)) {
      if (op == "/" || op == "%")
        return isUnsigned(binaryType(op, valueType(l), r)) &&
               log2Exact(*k) >= 0 && light(l);
      return (isSimpleAlu(op) || oneOf(op, {"*", "<<", ">>"})) && light(l);
    }
    if (foldInt(l) && commutes(op))
      return light(r);
    if (!isSimpleAlu(op))
      return false;
    if (leaf8(r))
      return light(l);
    return (foldInt(l) || leaf8(l)) && independent(l, r) && light(r);
  }
  // A value whose truth is tested with a single jz/jnz.
  bool plainValue(const Ex &e) {
    if (!numeric(valueType(e)))
      return false;
    if (e->kind == Expr::Binary)
      return !isComparison(e->text) &&
             !oneOf(e->text, {"&&", "||", ","});
    return !(e->kind == Expr::Unary && e->text == "!");
  }
  // 16-bit value into c:d with a single scratch register.
  bool light16(const Ex &e) {
    if (foldAddr(e) || leaf16(e))
      return true;
    auto t = typeOf(e);
    if (numeric(t))
      return light(e);
    if (t->kind == Type::Array)
      return !rvalueBase(e) && lightForm(pointerForm(e));
    switch (e->kind) {
    case Expr::Cast:
      return light16(e->args[0]);
    case Expr::Postfix:
      return leaf16(e->args[0]) && t->base->size() == 1;
    case Expr::Index:
      return lightForm(accessForm(e));
    case Expr::Member:
      return !rvalueBase(e) && lightForm(accessForm(e));
    case Expr::Unary:
      if (e->text == "*")
        return lightForm(accessForm(e));
      return e->text == "&" && lightForm(pointerForm(e));
    case Expr::Binary:
      return (e->text == "+" || e->text == "-") && lightForm(pointerForm(e));
    default:
      return false;
    }
  }
  static bool smallStep(int k) {
    k &= 0xffff;
    return k <= 7 || k >= 0xfffd || low(k) == 0;
  }
  bool lightForm(const AddrForm &f) {
    if (f.terms.empty())
      return !f.base || (light16(f.base) && smallStep(f.fixed.off));
    return f.terms.size() == 1 && inPage(f) && light(f.terms[0].value);
  }
  // True if adding the terms to the low address byte cannot carry: the object
  // is small enough to be placed inside one page.
  bool inPage(const AddrForm &f) {
    if (f.base)
      return false;
    if (!f.fixed.sym.empty())
      return f.staysInside && object(f.fixed.sym).size <= 255;
    return low(f.fixed.off) == 0 && f.terms.size() == 1 &&
           f.terms[0].scale == 1 && !f.terms[0].negative &&
           isUnsigned(valueType(f.terms[0].value));
  }

  // --------------------------------------------------------------- addresses
  bool rvalueBase(const Ex &e) {
    return e->kind == Expr::Member && (e->args[0]->kind == Expr::Call ||
                                       e->args[0]->kind == Expr::Conditional);
  }
  void addIndex(AddrForm &f, const Ex &index, int stride, bool negative) {
    if (auto i = foldIndex(index))
      f.fixed.off += (negative ? -*i : *i) * stride;
    else
      f.terms.push_back({index, stride, negative});
  }
  AddrForm flattenPlace(const Ex &e) {
    if (auto a = foldPlace(e))
      return {nullptr, *a, {}};
    if (e->kind == Expr::Unary && e->text == "*")
      return flattenPtr(e->args[0]);
    if (e->kind == Expr::Index) {
      auto f = flattenPtr(e->args[0]);
      addIndex(f, e->args[1], typeOf(e)->size(), false);
      return f;
    }
    if (e->kind == Expr::Member) {
      if (rvalueBase(e))
        fail("expression is not an assignable lvalue");
      auto f = flattenPlace(e->args[0]);
      f.fixed.off += field(typeOf(e->args[0]), e->text).offset;
      return f;
    }
    fail("expression is not an assignable lvalue");
  }
  AddrForm flattenPtr(const Ex &e) {
    if (auto a = foldAddr(e))
      return {nullptr, *a, {}};
    auto t = typeOf(e);
    if (t->kind == Type::Array && !rvalueBase(e))
      return flattenPlace(e);
    if (e->kind == Expr::Cast && !numeric(valueType(e->args[0])))
      return flattenPtr(e->args[0]);
    if (e->kind == Expr::Unary && e->text == "&")
      return flattenPlace(e->args[0]);
    if (e->kind == Expr::Binary && (e->text == "+" || e->text == "-")) {
      const bool swapped =
          !wideLiteral(e->args[1]) && isPointer(valueType(e->args[1]));
      const auto &p = e->args[swapped ? 1 : 0], &i = e->args[swapped ? 0 : 1];
      if (independent(p, i) || foldAddr(p)) {
        auto f = flattenPtr(p);
        addIndex(f, i, t->base->size(), e->text == "-");
        return f;
      }
      AddrForm f{p, {}, {}};
      addIndex(f, i, t->base->size(), e->text == "-");
      return f;
    }
    return {e, {}, {}};
  }
  // The address of an lvalue that is read or written there.
  AddrForm accessForm(const Ex &e) {
    auto f = flattenPlace(e);
    const int off = std::int16_t(f.fixed.off);
    f.staysInside = !f.base || (off > -256 && off < 256);
    return f;
  }
  // The value of a pointer or array, which may lead anywhere.
  AddrForm pointerForm(const Ex &e) {
    auto f = flattenPtr(e);
    const int off = std::int16_t(f.fixed.off);
    f.staysInside =
        isElement(e) && (!f.base || (off > -256 && off < 256));
    return f;
  }
  // `&a[i]` denotes an element or the end of a, while `a + i` and `&a[i] + 7`
  // may be compared with the end after going too far.
  bool isElement(const Ex &e) {
    switch (e->kind) {
    case Expr::Binary:
      return false;
    case Expr::Index:
      // `&a[n - 1]` is before the start if n is 0.
      if (e->args[1]->kind == Expr::Binary && e->args[1]->text == "-" &&
          !isUnsigned(valueType(e->args[1])))
        return false;
      return isElement(e->args[0]);
    case Expr::Cast: case Expr::Member: case Expr::Unary:
      return isElement(e->args[0]);
    default:
      return true;
    }
  }
  // y += x with the carry added to hi. x and t are clobbered. No flags: the
  // carry the CPU leaves after add is not reliable, so it is rebuilt from the
  // operands: carry = (x & y) | ((x | y) & ~sum), and x + y = (x|y) + (x&y).
  void add16(int x, int y, int t, int hi, bool borrow = false) {
    emit(Op::Mov, t, x);
    emit(Op::And, t, y);
    emit(Op::Or, x, y);
    emit(Op::Mov, y, x);
    emit(Op::Add, y, t);
    emit(Op::Or, x, y);
    emit(Op::Xor, x, y);
    emit(Op::Or, x, t);
    ldi(t, 7);
    emit(Op::Shr, x, t); // 0 or -1
    emit(borrow ? Op::Add : Op::Sub, hi, x);
  }
  void decrement16(int lo, int hi, bool staysInside = false) {
    // inc reports a zero result in carry on every implementation, which here
    // means that lo was zero before the decrement and hi has to borrow.
    emit(Op::Dec, lo);
    emit(Op::Inc, lo);
    emit(Op::Sbc, hi).imm.value = staysInside ? StaysInside : 0;
    emit(Op::Dec, lo);
  }
  // Adds a constant to c:d, or to b:a. Unless smallStep(k), all other
  // registers are clobbered.
  void addConstant16(bool cd, int k, bool staysInside) {
    k &= 0xffff;
    const int lo = cd ? D : A, hi = cd ? C : B;
    if (low(k) == 0) {
      adi(hi, high(k));
    } else if (k <= 7) {
      for (int i = 0; i < k; ++i) {
        emit(Op::Inc, lo);
        emit(Op::Adc, hi).imm.value = staysInside ? StaysInside : 0;
      }
    } else if (k >= 0xfffd) {
      for (int i = k; i < 0x10000; ++i)
        decrement16(lo, hi, staysInside);
    } else if (cd) {
      ldi(A, low(k));
      ldi(B, high(k));
      emit(Op::Index).imm.value = IndexWord | (staysInside ? StaysInside : 0);
    } else {
      ldi(D, low(k));
      add16(D, A, C, B);
      adi(B, high(k));
    }
  }
  int scratchFor(unsigned busy) {
    return !(busy & MaskA) ? A : !(busy & MaskB) ? B : NoReg;
  }
  // Runs body with the busy registers saved on the hardware stack.
  template <class Body> void preserving(unsigned busy, Body body) {
    int a = busy & MaskA ? push(A) : 0, b = busy & MaskB ? push(B) : 0;
    body();
    if (b)
      pop(B, b);
    if (a)
      pop(A, a);
  }
  void term8(const AddrForm::Term &t, int r, unsigned busy) {
    eval8(t.value, r, busy);
    multiplyConstant(r, t.scale, D);
    if (t.negative)
      negate(r);
  }
  // Address into c:d (cd) or b:a. busy is honored for c:d only.
  void evalForm(const AddrForm &f, bool cd, unsigned busy) {
    if (busy && (!lightForm(f) ||
                 (scratchFor(busy) == NoReg && (f.base || !f.terms.empty())))) {
      if (lightForm(f)) {
        if (f.base && f.fixed.off == 0 && leaf16(f.base))
          return eval16(f.base, cd, busy);
        if (!f.base && f.terms[0].scale == 1 && !f.terms[0].negative &&
            leaf8(f.terms[0].value))
          return evalInPage(f, cd, busy);
        int id = push(B);
        evalForm(f, cd, busy & ~unsigned(MaskB));
        return pop(B, id);
      }
      return preserving(busy, [&] { evalForm(f, cd, 0); });
    }
    if (f.terms.empty()) {
      if (f.base) {
        eval16(f.base, cd, busy);
        addConstant16(cd, f.fixed.off, f.staysInside);
      } else {
        ldi(cd ? C : B, f.fixed, true);
        ldi(cd ? D : A, f.fixed, false);
      }
      return;
    }
    if (inPage(f))
      return evalInPage(f, cd, busy);
    for (size_t i = 0; i < f.terms.size(); ++i) {
      const auto &t = f.terms[i];
      auto loadBase = [&](unsigned live) {
        if (f.base) {
          eval16(f.base, true, live);
        } else {
          ldi(C, f.fixed, true);
          ldi(D, f.fixed, false);
        }
      };
      enum { None, Sign, InB } hi;
      auto loadTerm = [&] {
        eval8(t.value, A, 0);
        const bool isSigned = !isUnsigned(valueType(t.value));
        hi = t.scale != 1 ? InB : isSigned ? Sign : None;
        if (t.scale != 1)
          scale16(isSigned, t.scale);
      };
      if (i == 0 && (!f.base || independent(f.base, t.value))) {
        loadTerm();
        loadBase(hi == InB ? MaskA | MaskB : MaskA);
      } else {
        if (i == 0 && f.base && rvalueBase(f.base)) {
          // The index may call the function whose result this is.
          const Addr kept = newCell(typeOf(f.base)->size());
          copyBytes({kept, nullptr}, {rvalueMember(f.base), nullptr},
                    typeOf(f.base)->size());
          ldi(C, kept, true);
          ldi(D, kept, false);
        } else if (i == 0) {
          loadBase(0);
        }
        int c = push(C), d = push(D);
        loadTerm();
        pop(D, d);
        pop(C, c);
      }
      emit(Op::Index).imm.value = (hi == InB    ? IndexWord
                                   : hi == Sign ? IndexSigned
                                                : IndexByte) |
                                  (t.negative ? IndexDown : 0) |
                                  (f.staysInside ? StaysInside : 0);
    }
    if (f.base)
      addConstant16(true, f.fixed.off, f.staysInside);
    if (!cd) {
      emit(Op::Mov, A, D);
      emit(Op::Mov, B, C);
    }
  }
  void evalInPage(const AddrForm &f, bool cd, unsigned busy) {
    if (!f.fixed.sym.empty())
      object(f.fixed.sym).pageLocal = true;
    const Addr page{f.fixed.sym, f.fixed.sym.empty() ? f.fixed.off : 0};
    int r = D;
    const auto &first = f.terms[0];
    auto cell = leaf8(first.value);
    if (cd && cell && f.terms.size() == 1 && first.scale == 1 &&
        !first.negative) {
      ld(D, *cell);
    } else {
      r = cd ? scratchFor(busy) : A;
      const int other = r ^ 1;
      term8(first, r, busy);
      for (size_t i = 1; i < f.terms.size(); ++i) {
        term8(f.terms[i], other, bit(r));
        emit(Op::Add, r, other);
      }
    }
    if (cd) {
      mov(D, r);
      adi(D, f.fixed, false);
      ldi(C, page, true);
    } else {
      adi(A, f.fixed, false);
      ldi(B, page, true);
    }
  }
  // b:a = a * s, with a zero- or sign-extended.
  void scale16(bool isSigned, int s) {
    if (int k = log2Exact(s); k >= 8) {
      emit(Op::Mov, B, A);
      multiplyConstant(B, 1 << (k - 8), D);
      ldi(A, 0);
      return;
    } else if (k >= 0) {
      emit(Op::Mov, B, A);
      ldi(D, 8 - k);
      emit(Op::Shr, B, D);
      if (!isSigned) {
        ldi(D, (1 << k) - 1);
        emit(Op::And, B, D);
      }
      multiplyConstant(A, 1 << k, D);
      return;
    }
    const Addr x = newCell(1);
    st(x, A);
    ldi(B, 0);
    int top = 15;
    while (!(s >> top & 1))
      --top;
    for (int i = top - 1; i >= 0; --i) {
      emit(Op::Mov, C, A);
      ldi(D, 7);
      emit(Op::Shr, C, D);
      emit(Op::Add, B, B);
      emit(Op::Sub, B, C);
      emit(Op::Add, A, A);
      if (s >> i & 1) {
        ld(D, x);
        add16(A, D, C, B);
        emit(Op::Mov, A, D);
      }
    }
    if (isSigned) {
      // The zero-extended value is 256 too large when the sign bit is set.
      ld(D, x);
      ldi(C, 7);
      emit(Op::Shr, D, C);
      ldi(C, low(s));
      emit(Op::And, D, C);
      emit(Op::Sub, B, D);
    }
  }

  // ----------------------------------------------------- 8-bit operations
  void negate(int r) {
    emit(Op::Mov, D, r);
    ldi(r, 0);
    emit(Op::Sub, r, D);
  }
  // r *= k by shifts, additions and subtractions; copy holds the factor.
  void multiplyConstant(int r, int k, int copy) {
    k = low(k);
    if (k == 0)
      return ldi(r, 0);
    // Signed-digit form: digits[i] in {-1, 0, 1}, no two adjacent nonzero.
    auto digitsOf = [](int v) {
      std::vector<int> d;
      while (v) {
        int digit = v & 1 ? 2 - (v & 3) : 0;
        d.push_back(digit);
        v = (v - digit) / 2;
      }
      return d;
    };
    auto binaryOf = [](int v) {
      std::vector<int> d;
      for (; v; v >>= 1)
        d.push_back(v & 1);
      return d;
    };
    auto cost = [](const std::vector<int> &d) {
      return d.size() + size_t(std::count_if(d.begin(), d.end(),
                                             [](int x) { return x != 0; }));
    };
    auto plan = binaryOf(k);
    bool minus = false;
    if (auto d = digitsOf(k); cost(d) < cost(plan))
      plan = d;
    for (const auto &d : {binaryOf(256 - k), digitsOf(256 - k)})
      if (k > 1 && cost(d) + 3 < cost(plan)) {
        plan = d;
        minus = true;
      }
    if (std::count_if(plan.begin(), plan.end(), [](int x) { return x; }) > 1)
      emit(Op::Mov, copy, r);
    for (int i = int(plan.size()) - 2; i >= 0; --i) {
      emit(Op::Add, r, r);
      if (plan[i])
        emit(plan[i] > 0 ? Op::Add : Op::Sub, r, copy);
    }
    if (minus) {
      emit(Op::Mov, copy, r);
      ldi(r, 0);
      emit(Op::Sub, r, copy);
    }
  }
  void maskWith(int r, int k, int scratch) {
    if (k == 255)
      return;
    if (k == 0)
      return ldi(r, 0);
    ldi(scratch, k);
    emit(Op::And, r, scratch);
  }
  // r = r op k where that needs no more than a scratch register. Returns false
  // for divisions that need the general routine.
  bool operateConstant(const std::string &op, int r, int k, bool isUnsignedOp,
                       int scratch) {
    if (op == "+") {
      adi(r, k);
    } else if (op == "-") {
      adi(r, -k);
    } else if (op == "&") {
      maskWith(r, k, scratch);
    } else if (op == "|" || op == "^") {
      if (k) {
        ldi(scratch, k);
        emit(aluOp(op), r, scratch);
      }
    } else if (op == "*") {
      multiplyConstant(r, k, scratch);
    } else if (op == "<<") {
      multiplyConstant(r, 1 << (k & 7), scratch);
    } else if (op == ">>") {
      k &= 7;
      if (k) {
        ldi(scratch, k);
        emit(Op::Shr, r, scratch);
        if (isUnsignedOp)
          maskWith(r, 255 >> k, scratch);
      }
    } else if (k == 0) {
      emit(Op::Halt);
    } else if (isUnsignedOp && log2Exact(k) >= 0) {
      if (op == "/")
        return operateConstant(">>", r, log2Exact(k), true, scratch);
      maskWith(r, k - 1, scratch);
    } else {
      return false;
    }
    return true;
  }
  // a = a op b for the operations that need both registers.
  void operateRegisters(const std::string &op, bool isUnsignedOp,
                        std::optional<int> divisor) {
    if (op == "*") {
      callRuntime("0mul");
    } else if (op == "<<" || op == ">>") {
      maskWith(B, 7, D);
      if (op == "<<") {
        auto loop = freshLabel(), done = freshLabel();
        jump(Op::Jz, done, B);
        label(loop);
        emit(Op::Add, A, A);
        emit(Op::Dec, B);
        jump(Op::Jnz, loop, B);
        label(done);
      } else if (isUnsignedOp) {
        // Biased arithmetic shift: (x - 128) >> n == (x >> n) - (128 >> n).
        adi(A, 128);
        emit(Op::Shr, A, B);
        ldi(D, 128);
        emit(Op::Shr, D, B);
        emit(Op::Sub, A, D);
      } else {
        emit(Op::Shr, A, B);
      }
    } else {
      if (!divisor)
        checkedDivision = true;
      if (isUnsignedOp) {
        callRuntime("0udiv");
        if (op == "/")
          emit(Op::Mov, A, B);
      } else {
        callRuntime(op == "/" ? "0sdiv" : "0smod");
      }
    }
  }
  // Signed division by 2^k, rounding toward zero. Uses a and b.
  void dividePowerOfTwo(const std::string &op, int k) {
    if (k == 0) {
      if (op == "%")
        ldi(A, 0);
      return;
    }
    // b = the bias added to negative dividends
    emit(Op::Mov, B, A);
    ldi(D, 7);
    emit(Op::Shr, B, D);
    ldi(D, (1 << k) - 1);
    emit(Op::And, B, D);
    emit(Op::Add, A, B);
    if (op == "/") {
      ldi(D, k);
      emit(Op::Shr, A, D);
    } else {
      emit(Op::And, A, D);
      emit(Op::Sub, A, B);
    }
  }
  // L into rl and R into rr. Neither register may be busy.
  void evalTwo(const Ex &l, int rl, const Ex &r, int rr) {
    if (!light(r) && independent(l, r)) {
      eval8(r, rr, 0);
      eval8(l, rl, bit(rr));
    } else {
      eval8(l, rl, 0);
      eval8(r, rr, bit(rl));
    }
  }
  void loadSimple(int r, const Ex &e) {
    if (auto k = foldInt(e))
      ldi(r, *k);
    else
      ld(r, *leaf8(e));
  }
  void evalBinary(const std::string &op, const Ex &l, const Ex &r, int to,
                  unsigned busy) {
    auto tl = valueType(l), tr = valueType(r);
    if (isPointer(tl))
      return pointerDifference(l, r, to);
    const bool uns = isUnsigned(binaryType(op, tl, r));
    if (auto k = foldInt(r)) {
      const bool power = !uns && (op == "/" || op == "%") && s8(*k) > 0 &&
                         log2Exact(*k) >= 0;
      if (power || ((op == "/" || op == "%") && *k && log2Exact(*k) < 0) ||
          ((op == "/" || op == "%") && !uns && *k)) {
        eval8(l, A, 0);
        if (power) {
          dividePowerOfTwo(op, log2Exact(*k));
        } else {
          ldi(B, *k);
          operateRegisters(op, uns, k);
        }
        return mov(to, A);
      }
      eval8(l, to, busy);
      operateConstant(op, to, *k, uns, D);
      return;
    }
    // Constants belong on the right. Something big is computed first, so that
    // its result need not make way for the other operand.
    if (commutes(op) &&
        (foldInt(l) || (light(l) && !light(r) && independent(l, r))))
      return evalBinary(op, r, l, to, busy);
    if (isSimpleAlu(op)) {
      if (leaf8(r)) {
        eval8(l, to, busy);
        loadSimple(D, r);
        emit(aluOp(op), to, D);
      } else if ((foldInt(l) || leaf8(l)) && independent(l, r)) {
        eval8(r, to, busy);
        loadSimple(D, l);
        if (op == "-") {
          emit(Op::Sub, D, to);
          emit(Op::Mov, to, D);
        } else {
          emit(aluOp(op), to, D);
        }
      } else {
        evalTwo(l, to, r, to ^ 1);
        emit(aluOp(op), to, to ^ 1);
      }
      return;
    }
    evalTwo(l, A, r, B);
    operateRegisters(op, uns, std::nullopt);
    mov(to, A);
  }
  // (l - r) / stride for pointers into the same array, so the division is
  // exact and only the low byte of the quotient is kept.
  void pointerDifference(const Ex &l, const Ex &r, int to) {
    const int stride = valueType(l)->base->size();
    int k = 0;
    while (!(stride >> k & 1))
      ++k;
    int inverse = 1; // of the odd part, modulo 256
    while (low(inverse * (stride >> k)) != 1)
      inverse += 2;
    if (k >= 8) {
      // Only the high bytes contribute; the low bytes are equal.
      evalPointers(l, r);
      emit(Op::Mov, A, C);
      emit(Op::Sub, A, B);
      if (k > 8) {
        ldi(D, k - 8);
        emit(Op::Shr, A, D);
      }
    } else {
      evalPointers(l, r); // c:d = l, b:a = r
      if (k) {
        int hi = push(B);
        emit(Op::Mov, B, D);
        ldi(D, 255);
        emit(Op::Xor, B, D);
        add16(A, B, D, C, true);
        ldi(D, 255);
        emit(Op::Xor, B, D);
        pop(A, hi);
        emit(Op::Sub, C, A); // c:b = l - r
        emit(Op::Mov, A, C);
        for (int i = k; i < 8; ++i)
          emit(Op::Add, A, A);
        ldi(D, k);
        emit(Op::Shr, B, D);
        maskWith(B, 255 >> k, D);
        emit(Op::Or, A, B);
      } else {
        emit(Op::Sub, D, A);
        emit(Op::Mov, A, D);
      }
    }
    multiplyConstant(A, inverse, D);
    mov(to, A);
  }
  // l into c:d and r into b:a.
  void evalPointers(const Ex &l, const Ex &r) {
    if (independent(l, r)) {
      eval16(r, false, 0);
      eval16(l, true, MaskA | MaskB);
    } else {
      eval16(l, true, 0);
      int c = push(C), d = push(D);
      eval16(r, false, 0);
      pop(D, d);
      pop(C, c);
    }
  }
  void evalBool(const Ex &e, int r, unsigned busy) {
    // Inverts "r is zero" into 0/1 without a second jump.
    auto isZero = [&] {
      auto end = freshLabel();
      jump(Op::Jz, end, r);
      ldi(r, 255);
      label(end);
      emit(Op::Inc, r);
    };
    if (e->kind == Expr::Unary && plainValue(e->args[0])) {
      eval8(e->args[0], r, busy);
      return isZero();
    }
    if (e->kind == Expr::Binary && isComparison(e->text) &&
        numeric(valueType(e->args[0])) && numeric(valueType(e->args[1]))) {
      const auto &op = e->text;
      const auto &x = e->args[0];
      if (op == "==" || op == "!=") {
        const bool swap = foldInt(x).has_value();
        evalBinary("-", e->args[swap], e->args[!swap], r, busy);
        if (op == "==")
          return isZero();
        auto end = freshLabel();
        jump(Op::Jz, end, r);
        ldi(r, 1);
        return label(end);
      }
      auto k = foldInt(e->args[1]);
      const bool uns =
          isUnsigned(valueType(x)) || isUnsigned(valueType(e->args[1]));
      if (k && ((!uns && op == "<" && *k == 0) ||
                (uns && op == ">=" && *k == 128))) {
        eval8(x, r, busy); // the sign bit
        return void(operateConstant(">>", r, 7, true, D));
      }
    }
    auto yes = freshLabel(), end = freshLabel();
    branch(e, yes, true);
    ldi(r, 0);
    jump(Op::Jmp, end);
    label(yes);
    ldi(r, 1);
    label(end);
  }
  // Value of a one-byte expression into r (a or b).
  void eval8(const Ex &e, int r, unsigned busy) {
    if (auto k = foldInt(e))
      return ldi(r, *k);
    const int other = r ^ 1;
    if ((busy & bit(other)) && !light(e)) {
      int id = push(other);
      eval8(e, r, 0);
      return pop(other, id);
    }
    if (auto cell = leaf8(e))
      return ld(r, *cell);
    switch (e->kind) {
    case Expr::Cast:
      if (!isPointer(valueType(e->args[0])))
        return eval8(e->args[0], r, busy);
      if (auto a = foldAddr(e->args[0]))
        return ldi(r, *a, false);
      eval16(e->args[0], false, 0);
      return mov(r, A);
    case Expr::Index:
    case Expr::Member:
      return readByte(e, r, busy);
    case Expr::Unary: {
      const auto &op = e->text;
      if (op == "*")
        return readByte(e, r, busy);
      if (op == "!")
        return evalBool(e, r, busy);
      if (op == "++" || op == "--")
        return step8(e, r, busy, false);
      eval8(e->args[0], r, busy);
      if (op == "-") {
        negate(r);
      } else if (op == "~") {
        ldi(D, 255);
        emit(Op::Xor, r, D);
      }
      return;
    }
    case Expr::Postfix:
      return step8(e, r, busy, true);
    case Expr::Assign:
      return assign8(e, r, busy);
    case Expr::Conditional: {
      auto no = freshLabel(), done = freshLabel();
      branch(e->args[0], no, false);
      eval8(e->args[1], r, 0);
      jump(Op::Jmp, done);
      label(no);
      eval8(e->args[2], r, 0);
      return label(done);
    }
    case Expr::Call:
      if (e->args[0]->text == "_putchar") {
        eval8(e->args[1], r, busy);
        emit(Op::Out, r);
        return;
      }
      call(e);
      return mov(r, A);
    case Expr::Binary: {
      const auto &op = e->text;
      if (op == ",") {
        effect(e->args[0]);
        return eval8(e->args[1], r, 0);
      }
      if (op == "&&" || op == "||" || isComparison(op))
        return evalBool(e, r, busy);
      return evalBinary(op, e->args[0], e->args[1], r, busy);
    }
    default:
      fail("unsupported expression");
    }
  }
  void readByte(const Ex &e, int r, unsigned busy) {
    if (rvalueBase(e))
      return ld(r, rvalueMember(e));
    evalForm(accessForm(e), true, busy);
    emit(Op::LdInd, r);
  }

  // ---------------------------------------------------------------- 16 bits
  void moveResult16(bool cd) {
    if (cd) {
      emit(Op::Mov, D, A);
      emit(Op::Mov, C, B);
    }
  }
  // Pointer value into c:d, or into b:a (then nothing may be busy).
  void eval16(const Ex &e, bool cd, unsigned busy) {
    const int scratch = scratchFor(busy);
    if (auto a = foldAddr(e)) {
      ldi(cd ? C : B, *a, true);
      return ldi(cd ? D : A, *a, false);
    }
    if (auto cell = leaf16(e))
      return load16(*cell, cd, scratch);
    if (busy && !light16(e))
      return preserving(busy, [&] { eval16(e, cd, 0); });
    if (scratch == NoReg) {
      int id = push(B);
      eval16(e, cd, busy & ~unsigned(MaskB));
      return pop(B, id);
    }
    auto t = typeOf(e);
    if (numeric(t))
      return extend(e, cd, busy);
    if (t->kind == Type::Array && !rvalueBase(e))
      return evalForm(pointerForm(e), cd, busy);
    switch (e->kind) {
    case Expr::Cast:
      return eval16(e->args[0], cd, busy);
    case Expr::Binary:
      if (e->text == ",") {
        effect(e->args[0]);
        return eval16(e->args[1], cd, busy);
      }
      return evalForm(pointerForm(e), cd, busy);
    case Expr::Unary:
      if (e->text == "&")
        return evalForm(pointerForm(e), cd, busy);
      if (e->text == "*")
        return read16(e, cd, busy);
      return step16(e, false, cd, busy);
    case Expr::Postfix:
      return step16(e, true, cd, busy);
    case Expr::Index:
      return read16(e, cd, busy);
    case Expr::Member:
      if (rvalueBase(e)) {
        auto cell = rvalueMember(e);
        if (t->kind == Type::Array) {
          ldi(cd ? C : B, cell, true);
          return ldi(cd ? D : A, cell, false);
        }
        return load16(cell, cd, scratch);
      }
      return read16(e, cd, busy);
    case Expr::Assign:
      assign16(e);
      return moveResult16(cd);
    case Expr::Conditional: {
      auto no = freshLabel(), done = freshLabel();
      branch(e->args[0], no, false);
      eval16(e->args[1], cd, 0);
      jump(Op::Jmp, done);
      label(no);
      eval16(e->args[2], cd, 0);
      return label(done);
    }
    case Expr::Call:
      call(e);
      return moveResult16(cd);
    default:
      fail("unsupported expression");
    }
  }
  void load16(const Addr &cell, bool cd, int scratch) {
    if (cd) {
      auto &i = emit(Op::LdPtr, scratch);
      i.sym = cell.sym;
      i.off = cell.off;
    } else {
      ld(A, cell);
      ld(B, at(cell, 1));
    }
  }
  void extend(const Ex &e, bool cd, unsigned busy) {
    const bool uns = isUnsigned(typeOf(e));
    const int r = cd ? scratchFor(busy) : A, hi = cd ? C : B;
    eval8(e, r, busy);
    if (uns) {
      ldi(hi, 0);
    } else {
      emit(Op::Mov, hi, r);
      ldi(D, 7);
      emit(Op::Shr, hi, D);
    }
    if (cd)
      emit(Op::Mov, D, r);
  }
  void read16(const Ex &e, bool cd, unsigned busy) {
    evalForm(accessForm(e), true, busy);
    const int r = cd ? scratchFor(busy) : A;
    emit(Op::LdInd, r);
    addConstant16(true, 1, true);
    emit(Op::LdInd, cd ? C : B);
    if (cd)
      emit(Op::Mov, D, r);
  }
  // b:a to the address in c:d.
  void write16() {
    emit(Op::StInd, A);
    addConstant16(true, 1, true);
    emit(Op::StInd, B);
  }

  // ------------------------------------------------------------- assignment
  // An lvalue equivalent to e whose address is evaluated here, once.
  Ex pinned(const Ex &e) {
    auto t = newTemporary(pointer(typeOf(e)));
    evalForm(accessForm(e), false, 0);
    auto cell = *cellOf(t);
    st(cell, A);
    st(at(cell, 1), B);
    return node(Expr::Unary, "*", {t});
  }
  void assign8(const Ex &e, int r, unsigned busy) {
    const auto &lhs = e->args[0], &rhs = e->args[1];
    const bool compound = e->text != "=";
    const auto op = compound ? compoundOp(e) : std::string();
    if (auto cell = cellOf(lhs)) {
      if (compound)
        evalBinary(op, lhs, rhs, r, busy);
      else
        eval8(rhs, r, busy);
      return st(*cell, r);
    }
    // From here on nothing is busy: such assignments are never light.
    const int other = r ^ 1;
    if (!compound) {
      if (independent(lhs, rhs)) {
        eval8(rhs, r, 0);
        evalForm(accessForm(lhs), true, bit(r));
      } else {
        evalForm(accessForm(lhs), true, 0);
        int c = push(C), d = push(D);
        eval8(rhs, r, 0);
        pop(D, d);
        pop(C, c);
      }
      emit(Op::StInd, r);
      return;
    }
    const bool uns = isUnsigned(binaryType(op, typeOf(lhs), rhs));
    auto k = foldInt(rhs);
    const bool division = op == "/" || op == "%";
    if (k && (!division || (uns && log2Exact(*k) >= 0))) {
      evalForm(accessForm(lhs), true, 0);
      emit(Op::LdInd, r);
      operateConstant(op, r, *k, uns, other);
      emit(Op::StInd, r);
    } else if (isSimpleAlu(op) && independent(lhs, rhs)) {
      eval8(rhs, other, 0);
      evalForm(accessForm(lhs), true, bit(other));
      emit(Op::LdInd, r);
      emit(aluOp(op), r, other);
      emit(Op::StInd, r);
    } else {
      auto target = effects(lhs).pure() && lightForm(accessForm(lhs))
                        ? lhs
                        : pinned(lhs);
      assign8(node(Expr::Assign, "=",
                   {target, node(Expr::Binary, op, {target, rhs})}),
              r, 0);
    }
  }
  // ++ and -- on a one-byte variable.
  void step8(const Ex &e, int r, unsigned busy, bool post) {
    const auto &lhs = e->args[0];
    const bool up = e->text == "++";
    auto cell = cellOf(lhs);
    if (cell)
      ld(r, *cell);
    else {
      evalForm(accessForm(lhs), true, busy);
      emit(Op::LdInd, r);
    }
    emit(up ? Op::Inc : Op::Dec, r);
    if (cell)
      st(*cell, r);
    else
      emit(Op::StInd, r);
    if (post)
      emit(up ? Op::Dec : Op::Inc, r);
  }
  // Stores the new value and leaves it in b:a.
  void assign16(const Ex &e) {
    const auto &lhs = e->args[0];
    auto rhs = e->args[1];
    auto cell = cellOf(lhs);
    auto target = lhs;
    if (e->text != "=") {
      if (!cell && !effects(lhs).pure())
        target = pinned(lhs);
      rhs = node(Expr::Binary, compoundOp(e), {target, rhs});
    }
    if (cell) {
      eval16(rhs, false, 0);
      st(*cell, A);
      return st(at(*cell, 1), B);
    }
    if (independent(target, rhs)) {
      eval16(rhs, false, 0);
      evalForm(accessForm(target), true, MaskA | MaskB);
    } else {
      evalForm(accessForm(target), true, 0);
      int c = push(C), d = push(D);
      eval16(rhs, false, 0);
      pop(D, d);
      pop(C, c);
    }
    write16();
  }
  // ++ and -- on a pointer. The value goes to c:d or b:a.
  void step16(const Ex &e, bool post, bool cd, unsigned busy) {
    const auto &lhs = e->args[0];
    const int stride = typeOf(lhs)->base->size();
    const int delta = e->text == "++" ? stride : -stride;
    auto cell = cellOf(lhs);
    if (cell && post && stride == 1) {
      const int r = cd ? scratchFor(busy) : A;
      ld(r, *cell);
      int lo = push(r);
      stepLow(*cell, r, delta);
      ld(r, at(*cell, 1));
      int hi = push(r);
      emit(delta > 0 ? Op::Adc : Op::Sbc, r).imm.value =
          delta > 0 ? StaysInside : 0;
      st(at(*cell, 1), r);
      pop(cd ? C : B, hi);
      return pop(cd ? D : A, lo);
    }
    if (!cell) {
      if (!smallStep(delta)) {
        auto fixed = pinned(lhs);
        return stepThroughCopy(fixed, delta, post, cd);
      }
      evalForm(accessForm(lhs), true, 0);
      emit(Op::LdInd, A);
      addConstant16(true, 1, true);
      emit(Op::LdInd, B);
      int lo = post ? push(A) : 0, hi = post ? push(B) : 0;
      addConstant16(false, delta, delta > 0);
      emit(Op::StInd, B);
      decrement16(D, C, true);
      emit(Op::StInd, A);
      if (post) {
        pop(B, hi);
        pop(A, lo);
      }
      return moveResult16(cd);
    }
    ld(A, *cell);
    ld(B, at(*cell, 1));
    int lo = post ? push(A) : 0, hi = post ? push(B) : 0;
    addConstant16(false, delta, delta > 0);
    st(*cell, A);
    st(at(*cell, 1), B);
    if (post) {
      pop(cd ? C : B, hi);
      return pop(cd ? D : A, lo);
    }
    moveResult16(cd);
  }
  void stepThroughCopy(const Ex &place, int delta, bool post, bool cd) {
    read16(place, false, 0);
    int lo = post ? push(A) : 0, hi = post ? push(B) : 0;
    addConstant16(false, delta, delta > 0);
    evalForm(accessForm(place), true, MaskA | MaskB);
    write16();
    if (post) {
      pop(B, hi);
      pop(A, lo);
    }
    moveResult16(cd);
  }
  // Steps the low byte in r and in memory, leaving carry for adc/sbc.
  void stepLow(const Addr &cell, int r, int delta) {
    if (delta > 0) {
      emit(Op::Inc, r);
      st(cell, r);
    } else {
      emit(Op::Dec, r);
      st(cell, r);
      emit(Op::Inc, r);
    }
  }
  // Evaluates an expression whose value is not used.
  void effect(const Ex &e) {
    here = e->loc;
    auto t = typeOf(e);
    if (effects(e).pure())
      return;
    switch (e->kind) {
    case Expr::Assign:
      if (t->kind == Type::Struct)
        return assignStruct(e);
      if (isPointer(t)) {
        auto k = e->text == "=" ? std::nullopt : foldIndex(e->args[1]);
        const int delta =
            k ? (e->text == "-=" ? -*k : *k) * t->base->size() : 0;
        if (cellOf(e->args[0]) && (delta == 1 || delta == -1))
          return bumpPointer(*cellOf(e->args[0]), delta);
        return assign16(e);
      }
      return assign8(e, A, 0);
    case Expr::Postfix:
    case Expr::Unary:
      if (e->text == "++" || e->text == "--") {
        if (!isPointer(t))
          return step8(e, A, 0, false);
        auto cell = cellOf(e->args[0]);
        if (cell && t->base->size() == 1)
          return bumpPointer(*cell, e->text == "++" ? 1 : -1);
        return step16(e, false, false, 0);
      }
      if (e->text == "*" || e->text == "&")
        break;
      return effect(e->args[0]);
    case Expr::Call: {
      const auto &n = e->args[0]->text;
      if (n == "_inst")
        return instruction(e);
      if (n == "_sub_inst")
        return subInstruction(e);
      if (n == "_halt") {
        emit(Op::Halt);
        return;
      }
      if (n == "_putchar")
        return eval8(e, A, 0);
      return call(e);
    }
    case Expr::Conditional: {
      auto no = freshLabel(), done = freshLabel();
      branch(e->args[0], no, false);
      effect(e->args[1]);
      jump(Op::Jmp, done);
      label(no);
      effect(e->args[2]);
      return label(done);
    }
    case Expr::Binary:
      if (e->text == ",") {
        effect(e->args[0]);
        return effect(e->args[1]);
      }
      if (e->text == "&&" || e->text == "||") {
        auto done = freshLabel();
        branch(e->args[0], done, e->text == "||");
        effect(e->args[1]);
        return label(done);
      }
      break;
    case Expr::Cast:
      return effect(e->args[0]);
    default:
      break;
    }
    if (numeric(t))
      eval8(e, A, 0);
    else if (isPointer(t) || t->kind == Type::Array)
      eval16(e, false, 0);
    else if (t->kind == Type::Struct)
      copyStruct(e, {newCell(t->size()), nullptr});
  }
  void bumpPointer(const Addr &cell, int delta) {
    ld(A, cell);
    stepLow(cell, A, delta);
    ld(A, at(cell, 1));
    emit(delta > 0 ? Op::Adc : Op::Sbc, A).imm.value =
        delta > 0 ? StaysInside : 0;
    st(at(cell, 1), A);
  }

  // --------------------------------------------------------------- branches
  // Jumps to target when the truth of e equals sense, else falls through.
  void branch(const Ex &e, const std::string &target, bool sense) {
    if (auto k = foldInt(e)) {
      if ((*k != 0) == sense)
        jump(Op::Jmp, target);
      return;
    }
    if (e->kind == Expr::Unary && e->text == "!")
      return branch(e->args[0], target, !sense);
    if (e->kind == Expr::Binary) {
      const auto &op = e->text;
      if (op == ",") {
        effect(e->args[0]);
        return branch(e->args[1], target, sense);
      }
      if (op == "&&" || op == "||") {
        // One operand decides the result on its own when it is false for &&
        // and true for ||.
        const bool decisive = op == "||";
        if (sense == decisive) {
          branch(e->args[0], target, sense);
          return branch(e->args[1], target, sense);
        }
        auto skip = freshLabel();
        branch(e->args[0], skip, decisive);
        branch(e->args[1], target, sense);
        return label(skip);
      }
      if (isComparison(op)) {
        const auto o = sense ? op : negated(op);
        if (isPointer(valueType(e->args[0])) ||
            isPointer(valueType(e->args[1])))
          return branch16(o, e->args[0], e->args[1], target);
        return branch8(o, e->args[0], e->args[1], target);
      }
    }
    if (numeric(valueType(e))) {
      eval8(e, A, 0);
    } else {
      eval16(e, false, 0);
      emit(Op::Or, A, B);
    }
    jump(sense ? Op::Jnz : Op::Jz, target, A);
  }
  void branch8(std::string op, Ex l, Ex r, const std::string &target) {
    if (foldInt(l) && !foldInt(r)) {
      std::swap(l, r);
      op = mirrored(op);
    }
    const bool uns = isUnsigned(valueType(l)) || isUnsigned(valueType(r));
    auto k = foldInt(r);
    if (op == "!=" || (op == "==" && k)) {
      evalBinary("-", l, r, A, 0);
      return jump(op == "!=" ? Op::Jnz : Op::Jz, target, A);
    }
    if (!k) {
      evalTwo(l, A, r, B);
      if (op == "==")
        return jump(Op::Je, target, A, B);
      if (uns) {
        // Flipping the top bits maps unsigned order onto signed order.
        adi(A, 128);
        adi(B, 128);
      }
      jump(op[0] == '<' ? Op::Jl : Op::Jg, target, A, B);
      if (op.size() == 2)
        jump(Op::Je, target, A, B);
      return;
    }
    // Turn <= and >= into strict comparisons with the neighboring constant.
    int bound = s8(uns ? *k ^ 128 : *k);
    bool less = op[0] == '<', always = false, never = false;
    if (op == "<") {
      never = bound == -128;
    } else if (op == ">") {
      never = bound == 127;
    } else if (op == ">=") {
      always = bound == -128;
      less = false;
      --bound;
    } else {
      always = bound == 127;
      less = true;
      ++bound;
    }
    if (always || never) {
      effect(l);
      if (always)
        jump(Op::Jmp, target);
      return;
    }
    eval8(l, A, 0);
    if (uns && less && bound == -127)
      return jump(Op::Jz, target, A); // x < 1
    if (uns && !less && bound == -128)
      return jump(Op::Jnz, target, A); // x > 0
    if (uns && (bound == 0 || bound == -1) && less == (bound == 0)) {
      // x < 128 and x > 127 only look at the sign bit.
      less = !less;
      bound = less ? 0 : -1;
    } else if (uns) {
      adi(A, 128);
    }
    ldi(B, bound);
    jump(less ? Op::Jl : Op::Jg, target, A, B);
  }
  struct Word {
    std::optional<Addr> constant;
    Addr cell;
  };
  void loadByteOf(int r, const Word &w, bool hi) {
    if (w.constant)
      ldi(r, *w.constant, hi);
    else
      ld(r, at(w.cell, hi));
  }
  // Makes both bytes of a pointer value loadable on their own.
  Word wordOf(const Ex &e, bool copy) {
    if (auto a = foldAddr(e))
      return {a, {}};
    if (!copy)
      if (auto cell = leaf16(e))
        return {std::nullopt, *cell};
    eval16(e, false, 0);
    auto cell = newCell(2);
    st(cell, A);
    st(at(cell, 1), B);
    return {std::nullopt, cell};
  }
  void branch16(std::string op, Ex l, Ex r, const std::string &target) {
    auto simple = [&](const Ex &e) { return foldAddr(e) || leaf16(e); };
    if (op == "==" || op == "!=") {
      if (simple(l) && !simple(r) && independent(l, r))
        std::swap(l, r);
      if (auto zero = foldAddr(l);
          zero && zero->sym.empty() && !low(zero->off) && !high(zero->off))
        std::swap(l, r);
      if (simple(r) && independent(l, r)) {
        eval16(l, false, 0);
        const Word w = wordOf(r, false);
        auto mix = [&](int reg, bool hi) {
          if (w.constant && w.constant->sym.empty() &&
              !(hi ? high(w.constant->off) : low(w.constant->off)))
            return;
          loadByteOf(D, w, hi);
          emit(Op::Xor, reg, D);
        };
        mix(A, false);
        mix(B, true);
      } else {
        evalPointers(l, r);
        emit(Op::Xor, A, D);
        emit(Op::Xor, B, C);
      }
      emit(Op::Or, A, B);
      return jump(op == "==" ? Op::Jz : Op::Jnz, target, A);
    }
    Word x = wordOf(l, !independent(l, r)), y = wordOf(r, false);
    if (op[0] == '>') {
      std::swap(x, y);
      op = mirrored(op);
    }
    auto no = freshLabel();
    auto compare = [&](bool hi) {
      loadByteOf(A, x, hi);
      loadByteOf(B, y, hi);
      adi(A, 128);
      adi(B, 128);
      jump(Op::Jl, target, A, B);
    };
    compare(true);
    jump(Op::Jg, no, A, B);
    compare(false);
    if (op == "<=")
      jump(Op::Je, target, A, B);
    label(no);
  }

  // ------------------------------------------------------------- aggregates
  // Destination of a copy: a fixed cell, or an lvalue evaluated on demand.
  struct Destination {
    std::optional<Addr> cell;
    Ex place;
  };
  void assignStruct(const Ex &e) {
    auto lhs = e->args[0];
    auto cell = cellOf(lhs);
    // A call in the destination could overwrite the result of another one.
    if (!cell && effects(lhs).ordered)
      lhs = pinned(lhs);
    copyStruct(e->args[1], {cell, cell ? nullptr : lhs});
  }
  void copyStruct(const Ex &e, const Destination &to) {
    const int size = typeOf(e)->size();
    switch (e->kind) {
    case Expr::Call:
      call(e);
      return copyBytes(to, {Addr{functions.at(e->args[0]->text).resultBuffer, 0},
                            nullptr},
                       size);
    case Expr::Conditional: {
      auto target = to;
      if (!to.cell)
        target = {newCell(size), nullptr};
      auto no = freshLabel(), done = freshLabel();
      branch(e->args[0], no, false);
      copyStruct(e->args[1], target);
      jump(Op::Jmp, done);
      label(no);
      copyStruct(e->args[2], target);
      label(done);
      if (!to.cell)
        copyBytes(to, target, size);
      return;
    }
    case Expr::Assign: {
      auto lhs = effects(e->args[0]).pure() ? e->args[0] : pinned(e->args[0]);
      auto cell = cellOf(lhs);
      copyStruct(e->args[1], {cell, cell ? nullptr : lhs});
      return copyBytes(to, {cell, cell ? nullptr : lhs}, size);
    }
    case Expr::Binary:
      effect(e->args[0]);
      return copyStruct(e->args[1], to);
    case Expr::Cast:
      return copyStruct(e->args[0], to);
    case Expr::Member:
      if (rvalueBase(e))
        return copyBytes(to, {rvalueMember(e), nullptr}, size);
      break;
    default:
      break;
    }
    auto cell = cellOf(e);
    copyBytes(to, {cell, cell ? nullptr : e}, size);
  }
  // The cell of f().member or (c ? x : y).member, after evaluating the base.
  Addr rvalueMember(const Ex &e) {
    const auto &base = e->args[0];
    const auto t = typeOf(base);
    Addr cell;
    if (base->kind == Expr::Call) {
      call(base);
      cell = {functions.at(base->args[0]->text).resultBuffer, 0};
    } else {
      cell = newCell(t->size());
      copyStruct(base, {cell, nullptr});
    }
    return at(cell, field(t, e->text).offset);
  }
  bool indexable(const Addr &a) { return object(a.sym).size <= 255; }
  // Address of cell+b-1 into c:d.
  void indexByB(const Addr &cell) {
    object(cell.sym).pageLocal = true;
    emit(Op::Mov, D, B);
    adi(D, at(cell, -1), false);
    ldi(C, Addr{cell.sym, 0}, true);
  }
  void copyBytes(const Destination &to, const Destination &from, int n) {
    if (to.cell && from.cell) {
      if (n >= 5 && n <= 255 && indexable(*to.cell) && indexable(*from.cell)) {
        auto loop = freshLabel();
        ldi(B, n);
        label(loop);
        indexByB(*from.cell);
        emit(Op::LdInd, A);
        indexByB(*to.cell);
        emit(Op::StInd, A);
        emit(Op::Dec, B);
        return jump(Op::Jnz, loop, B);
      }
      if (n <= 8) {
        for (int i = 0; i < n; ++i) {
          ld(A, at(*from.cell, i));
          st(at(*to.cell, i), A);
        }
        return;
      }
    }
    auto address = [&](const Destination &x, bool cd, unsigned busy) {
      if (x.cell) {
        ldi(cd ? C : B, *x.cell, true);
        ldi(cd ? D : A, *x.cell, false);
      } else {
        evalForm(accessForm(x.place), cd, busy);
      }
    };
    if (n <= 2) {
      // Order of evaluation is only visible if the two addresses interact.
      address(from, true, 0);
      emit(Op::LdInd, A);
      if (n == 2) {
        addConstant16(true, 1, true);
        emit(Op::LdInd, B);
      }
      address(to, true, n == 2 ? MaskA | MaskB : MaskA);
      if (n == 2)
        write16();
      else
        emit(Op::StInd, A);
      return;
    }
    if (n <= 6 && (to.cell || from.cell)) {
      std::vector<int> ids;
      if (from.cell) {
        for (int i = n - 1; i >= 0; --i) {
          ld(A, at(*from.cell, i));
          ids.push_back(push(A));
        }
        address(to, true, 0);
        for (int i = 0; i < n; ++i) {
          pop(A, ids[n - 1 - i]);
          emit(Op::StInd, A);
          if (i + 1 < n)
            addConstant16(true, 1, true);
        }
      } else {
        address(from, true, 0);
        for (int i = 0; i < n; ++i) {
          emit(Op::LdInd, A);
          ids.push_back(push(A));
          if (i + 1 < n)
            addConstant16(true, 1, true);
        }
        for (int i = n - 1; i >= 0; --i) {
          pop(A, ids[i]);
          st(at(*to.cell, i), A);
        }
      }
      return;
    }
    const Addr source = newCell(2), target = newCell(2);
    auto spill = [&](const Destination &x, const Addr &cell) {
      address(x, false, 0);
      st(cell, A);
      st(at(cell, 1), B);
    };
    spill(to, target);
    spill(from, source);
    repeat(n, [&] {
      load16(source, true, A);
      emit(Op::LdInd, A);
      int id = push(A);
      bumpPointer(source, 1);
      load16(target, true, A);
      pop(A, id);
      emit(Op::StInd, A);
      bumpPointer(target, 1);
    });
  }
  // Runs body n times. The body must leave b alone.
  template <class Body> void repeat(int n, Body body) {
    auto loop = freshLabel();
    if (n <= 256) {
      ldi(B, n);
      label(loop);
      body();
      emit(Op::Dec, B);
      return jump(Op::Jnz, loop, B);
    }
    // The first pass of the inner loop takes the remainder, the others 256.
    const Addr pages = newCell(1);
    ldi(A, (n + 255) / 256);
    st(pages, A);
    ldi(B, n);
    label(loop);
    body();
    emit(Op::Dec, B);
    jump(Op::Jnz, loop, B);
    ld(A, pages);
    emit(Op::Dec, A);
    st(pages, A);
    jump(Op::Jnz, loop, A);
  }

  // ------------------------------------------------------------ initializers
  struct Contents {
    std::vector<std::optional<Imm>> bytes; // nullopt: set at run time or never
    struct Late {
      int offset;
      Ty type;
      Ex value;
    };
    std::vector<Late> late;
  };
  void placeValue(Contents &c, int offset, const Ty &t, const Ex &e) {
    here = e->loc;
    if (!wideLiteral(e) || !isPointer(t))
      checkConvertible(valueType(e), t, false);
    if (numeric(t)) {
      if (auto k = foldInt(e)) {
        c.bytes.at(offset) = Imm{Imm::Const, *k, ""};
        return;
      }
    } else if (isPointer(t)) {
      if (auto a = foldAddr(e)) {
        c.bytes.at(offset) = byteOf(*a, false);
        c.bytes.at(offset + 1) = byteOf(*a, true);
        return;
      }
    }
    c.late.push_back({offset, t, e});
  }
  void placeString(Contents &c, int offset, const std::string &s) {
    for (size_t i = 0; i < s.size(); ++i)
      c.bytes.at(offset + int(i)) =
          Imm{Imm::Const, static_cast<unsigned char>(s[i]), ""};
  }
  Contents contentsOf(const Decl &d) {
    Contents c;
    c.bytes.resize(d.type->size());
    const Imm zero{Imm::Const, 0, ""};
    if (d.init && d.type->kind == Type::Array) {
      if (d.init->kind != Expr::StringLiteral)
        fail("incompatible object size");
      if (d.type->base->size() != 1 ||
          d.init->text.size() + 1 > c.bytes.size())
        fail("string initializer does not fit byte array");
      std::fill(c.bytes.begin(), c.bytes.end(), zero);
      placeString(c, 0, d.init->text);
      return c;
    }
    if (d.init) {
      placeValue(c, 0, d.type, d.init);
      return c;
    }
    std::fill(c.bytes.begin(), c.bytes.end(), zero);
    std::function<void(const Ty &, int, const std::vector<Ex> &, size_t &,
                       bool)>
        fill;
    fill = [&](const Ty &t, int offset, const std::vector<Ex> &items,
               size_t &cursor, bool allowBraces) {
      if (cursor == items.size())
        return;
      if ((allowBraces || (t->kind != Type::Array && t->kind != Type::Struct)) &&
          items[cursor]->kind == Expr::InitList) {
        auto nested = items[cursor++];
        size_t childCursor = 0;
        fill(t, offset, nested->args, childCursor, false);
        if (childCursor != nested->args.size())
          fail("too many nested initializer elements");
        return;
      }
      if (t->kind == Type::Array && t->base->size() == 1 &&
          items[cursor]->kind == Expr::StringLiteral) {
        auto e = items[cursor++];
        if (e->text.size() + 1 > static_cast<size_t>(t->count))
          fail("string initializer does not fit byte array");
        placeString(c, offset, e->text);
        return;
      }
      if (t->kind == Type::Array) {
        for (int i = 0; i < t->count && cursor < items.size(); ++i)
          fill(t->base, offset + i * t->base->size(), items, cursor, true);
      } else if (t->kind == Type::Struct) {
        for (const auto &f : t->fields)
          fill(f.type, offset + f.offset, items, cursor, true);
      } else {
        for (int i = 0; i < t->size(); ++i)
          c.bytes.at(offset + i) = std::nullopt;
        placeValue(c, offset, t, items[cursor++]);
      }
    };
    // The declaration's braces delimit the whole object. Inner braces are
    // consumed at the corresponding child object, preserving zero padding.
    size_t cursor = 0;
    fill(d.type, 0, d.initList, cursor, false);
    if (cursor != d.initList.size())
      fail("too many initializer elements");
    return c;
  }
  // isStatic: the contents may simply be part of the program image.
  // Returns the expressions that are evaluated at run time.
  std::vector<Ex> initializer(const Var &v, const Decl &d, bool isStatic) {
    if (!d.init && !d.hasInitList)
      return {};
    if (d.init && v.type->kind == Type::Struct) {
      checkConvertible(valueType(d.init), v.type, false);
      copyStruct(d.init, {Addr{v.sym, 0}, nullptr});
      return {d.init};
    }
    std::vector<Ex> evaluated;
    auto c = contentsOf(d);
    if (isStatic)
      setImage(object(v.sym), c.bytes);
    else
      fillBytes({v.sym, 0}, c.bytes);
    for (const auto &x : c.late) {
      evaluated.push_back(x.value);
      const Addr cell{v.sym, x.offset};
      here = x.value->loc;
      if (numeric(x.type)) {
        eval8(x.value, A, 0);
        st(cell, A);
      } else {
        eval16(x.value, false, 0);
        st(cell, A);
        st(at(cell, 1), B);
      }
    }
    return evaluated;
  }
  static void setImage(Object &o, const std::vector<std::optional<Imm>> &bytes) {
    std::vector<std::uint8_t> init(bytes.size(), 0);
    for (size_t i = 0; i < bytes.size(); ++i) {
      if (!bytes[i])
        continue;
      if (bytes[i]->kind == Imm::Const)
        init[i] = static_cast<std::uint8_t>(bytes[i]->value);
      else
        o.addressInit.push_back({int(i), *bytes[i]});
    }
    if (std::any_of(init.begin(), init.end(), [](int b) { return b; }))
      o.init = std::move(init);
  }
  // Writes constant contents at run time: byte by byte, with a fill loop for
  // runs of one value, or from a copy in the image, whichever is smallest.
  void fillBytes(const Addr &to, const std::vector<std::optional<Imm>> &bytes) {
    const int n = int(bytes.size());
    const bool paged = indexable(to);
    const int fillCost = paged ? 14 : 45, copyCost = 18;
    auto runAt = [&](int i) {
      int end = i;
      while (end < n && bytes[end] && *bytes[end] == *bytes[i])
        ++end;
      return end - i;
    };
    auto runCost = [&](int length) {
      return std::min(2 + 2 * length, fillCost);
    };
    int cost = 0;
    for (int i = 0; i < n;) {
      const int run = bytes[i] ? runAt(i) : 1;
      cost += bytes[i] ? runCost(run) : 0;
      i += run;
    }
    if (paged && n + copyCost < cost) {
      auto sym = newObject("__data_" + std::to_string(seq++), n, "");
      setImage(object(sym), bytes);
      return copyBytes({to, nullptr}, {Addr{sym, 0}, nullptr}, n);
    }
    for (int i = 0; i < n;) {
      if (!bytes[i]) {
        ++i;
        continue;
      }
      const int run = runAt(i);
      const Imm value = *bytes[i];
      if (2 + 2 * run <= fillCost) {
        for (int k = 0; k < run; ++k) {
          emit(Op::Ldi, A).imm = value;
          st(at(to, i + k), A);
        }
      } else if (paged) {
        auto loop = freshLabel();
        emit(Op::Ldi, A).imm = value;
        ldi(B, run);
        label(loop);
        indexByB(at(to, i));
        emit(Op::StInd, A);
        emit(Op::Dec, B);
        jump(Op::Jnz, loop, B);
      } else {
        const Addr p = newCell(2);
        ldi(A, at(to, i), false);
        st(p, A);
        ldi(A, at(to, i), true);
        st(at(p, 1), A);
        repeat(run, [&] {
          load16(p, true, A);
          emit(Op::Ldi, A).imm = value;
          emit(Op::StInd, A);
          bumpPointer(p, 1);
        });
      }
      i += run;
    }
  }

  // ------------------------------------------------------------------ calls
  bool mayCall(const Ex &e, const std::string &f) {
    if (e->kind == Expr::Call && e->args[0]->kind == Expr::Name) {
      const auto &n = e->args[0]->text;
      if (n == f || (functions.count(n) && functions.at(n).reaches.count(f)))
        return true;
    }
    return std::any_of(e->args.begin(), e->args.end(),
                       [&](const Ex &a) { return mayCall(a, f); });
  }
  bool inCycleWith(const std::string &f) {
    return !owner.empty() && functions.at(f).reaches.count(owner);
  }
  // Calls a source function. The last parameter travels in a (or b:a) unless
  // it is a struct; the others are stored in the callee's variables. The
  // result comes back in a, b:a or the callee's result buffer.
  void call(const Ex &e) {
    const auto name = e->args[0]->text;
    auto &f = functions.at(name);
    const std::vector<Ex> args(e->args.begin() + 1, e->args.end());
    const int n = int(args.size());
    const int inRegisters =
        n && f.params.back().type->kind != Type::Struct ? n - 1 : -1;
    const bool recursive = inCycleWith(name);
    auto slot = [&](int i) { return Addr{f.params[i].sym, 0}; };
    auto wide = [&](int i) { return isPointer(f.params[i].type); };
    auto evalArg = [&](int i) {
      if (wide(i))
        eval16(args[i], false, 0);
      else
        eval8(args[i], A, 0);
    };
    auto storeArg = [&](int i, const Addr &cell) {
      if (f.params[i].type->kind == Type::Struct)
        return copyStruct(args[i], {cell, nullptr});
      evalArg(i);
      st(cell, A);
      if (wide(i))
        st(at(cell, 1), B);
    };
    auto moveArg = [&](int i, const Addr &cell) {
      copyBytes({slot(i), nullptr}, {cell, nullptr}, f.params[i].type->size());
    };
    // Stored directly, an argument must not be disturbed by the evaluation of
    // the ones after it, nor disturb them.
    std::vector<bool> deferred(n, false);
    bool any = false, changesLocals = false;
    for (int i = 0; i < n; ++i) {
      changesLocals |= !effects(args[i]).writes.empty() ||
                       effects(args[i]).writesMemory;
      if (i == inRegisters)
        continue;
      bool clash = recursive;
      for (int j = i + 1; j < n; ++j)
        clash |= mayCall(args[j], name);
      deferred[i] = clash;
      any |= clash;
    }
    int frame = 0;
    if (recursive && !changesLocals) {
      frame = ++pairs;
      emit(Op::FrameSave).id = frame;
    }
    if (!any) {
      for (int i = 0; i < n; ++i)
        if (i != inRegisters)
          storeArg(i, slot(i));
      if (recursive && changesLocals) {
        // At most one argument, in registers; keep it across the save.
        Addr cell;
        if (n) {
          cell = newCell(f.params[0].type->size());
          storeArg(0, cell);
        }
        frame = ++pairs;
        emit(Op::FrameSave).id = frame;
        if (n)
          reload(cell, wide(0));
      } else if (inRegisters >= 0) {
        evalArg(inRegisters);
      }
    } else {
      bool onStack = !changesLocals || !recursive;
      for (int i = 0; i < n; ++i)
        onStack &= f.params[i].type->kind != Type::Struct;
      onStack &= inRegisters < 0 || !wide(inRegisters);
      if (onStack) {
        std::vector<std::pair<int, int>> ids(n);
        for (int i = 0; i < n; ++i) {
          if (i == inRegisters) {
            evalArg(i);
          } else if (!deferred[i]) {
            storeArg(i, slot(i));
          } else {
            evalArg(i);
            ids[i].first = push(A);
            if (wide(i))
              ids[i].second = push(B);
          }
        }
        for (int i = n - 1; i >= 0; --i) {
          if (!deferred[i])
            continue;
          if (wide(i)) {
            pop(B, ids[i].second);
            st(at(slot(i), 1), B);
          }
          pop(B, ids[i].first);
          st(slot(i), B);
        }
      } else {
        std::vector<Addr> cells(n);
        for (int i = 0; i < n; ++i) {
          if (deferred[i] || i == inRegisters) {
            cells[i] = newCell(f.params[i].type->size());
            storeArg(i, cells[i]);
          } else {
            storeArg(i, slot(i));
          }
        }
        if (recursive && !frame) {
          frame = ++pairs;
          emit(Op::FrameSave).id = frame;
        }
        for (int i = 0; i < n; ++i)
          if (deferred[i])
            moveArg(i, cells[i]);
        if (inRegisters >= 0)
          reload(cells[inRegisters], wide(inRegisters));
      }
    }
    emit(Op::Call).sym = name;
    if (frame)
      emit(Op::FrameRestore).id = frame;
  }
  void reload(const Addr &cell, bool wide) {
    ld(A, cell);
    if (wide)
      ld(B, at(cell, 1));
  }

  // --------------------------------------------------------- support routines
  // Multiplication and division have no instruction. Their loops are ordinary
  // functions, so the optimizer places a routine inline when it is used once
  // and shares it when it is not. The names cannot clash with source names.
  void callRuntime(const std::string &name) {
    runtime.insert(name);
    emit(Op::Call).sym = name;
  }
  void beginRuntime(const std::string &name, unsigned args, unsigned results) {
    ir::Function f;
    f.name = name;
    f.argRegs = args;
    f.retRegs = results;
    mod.functions.push_back(std::move(f));
    fn = &mod.functions.back();
  }
  // Three values live around the loops below, but a jump needs c and d. The
  // third one is parked on the hardware stack across it.
  void park(int r) { raw(std::string("    push ") + "abcd"[r], bit(r), 0); }
  void unpark(int r) { raw(std::string("    pop ") + "abcd"[r], 0, bit(r)); }
  void emitRuntime() {
    here = {"<runtime>", 0, 0};
    auto absolute = [&](int r) { // c holds 7
      emit(Op::Mov, D, r);
      emit(Op::Shr, D, C);
      emit(Op::Xor, r, D);
      emit(Op::Sub, r, D);
    };
    // The callers are declared first so that they can request 0udiv.
    for (const std::string name : {"0sdiv", "0smod"}) {
      if (!runtime.count(name))
        continue;
      const bool quotient = name == "0sdiv";
      beginRuntime(name, MaskA | MaskB, MaskA);
      // The sign of the result: of a/b, or of the dividend for a%b.
      emit(Op::Mov, C, A);
      if (quotient)
        emit(Op::Xor, C, B);
      int sign = push(C);
      ldi(C, 7);
      absolute(A);
      absolute(B);
      callRuntime("0udiv");
      if (quotient)
        emit(Op::Mov, A, B);
      pop(C, sign);
      ldi(D, 7);
      emit(Op::Shr, C, D);
      emit(Op::Xor, A, C);
      emit(Op::Sub, A, C);
      emit(Op::Ret);
    }
    if (runtime.count("0mul")) {
      // a * b: adds a shifted copy of a for every set bit of b.
      beginRuntime("0mul", MaskA | MaskB, MaskA);
      auto loop = freshLabel();
      ldi(C, 0);
      park(C);
      label(loop);
      ldi(D, 1);
      emit(Op::And, D, B);
      ldi(C, 0);
      emit(Op::Sub, C, D);
      emit(Op::And, C, A);
      unpark(D);
      emit(Op::Add, D, C);
      park(D);
      emit(Op::Add, A, A);
      operateConstant(">>", B, 1, true, D);
      jump(Op::Jnz, loop, B);
      unpark(A);
      emit(Op::Ret);
    }
    if (runtime.count("0udiv")) {
      // Remainder in a, quotient in b, by repeated subtraction. a is kept with
      // its top bit flipped at the comparison, b throughout.
      beginRuntime("0udiv", MaskA | MaskB, MaskA | MaskB);
      if (checkedDivision) {
        auto nonzero = freshLabel();
        jump(Op::Jnz, nonzero, B);
        emit(Op::Halt);
        label(nonzero);
      }
      auto loop = freshLabel();
      ldi(D, 255);
      park(D);
      adi(B, 128);
      emit(Op::Add, A, B); // undone by the first subtraction
      label(loop);
      emit(Op::Sub, A, B);
      adi(A, 128);
      unpark(D);
      emit(Op::Inc, D);
      park(D);
      jump(Op::Jg, loop, A, B);
      jump(Op::Je, loop, A, B);
      adi(A, 128);
      unpark(B);
      emit(Op::Ret);
    }
  }

  // ------------------------------------------------------ inline instructions
  bool immediateInteger(const Ex &e, long long &value) {
    if (e->kind == Expr::Literal) {
      value = e->value;
      return true;
    }
    if (e->kind == Expr::Cast && e->args.size() == 1)
      return immediateInteger(e->args[0], value);
    if (e->kind == Expr::Unary && e->args.size() == 1) {
      long long operand;
      if (!immediateInteger(e->args[0], operand))
        return false;
      if (e->text == "+")
        value = operand;
      else if (e->text == "-")
        value = -operand;
      else if (e->text == "~")
        value = ~operand;
      else
        return false;
      return true;
    }
    return false;
  }
  // Emits one encoded instruction with its exact register effects.
  void encoded(int byte, int payload) {
    static const char *const two[] = {"mov", "add", "sub", "and", "or",
                                      "xor", "shr", "",    "",    "je",
                                      "jg",  "jl"};
    static const char *const grouped[][4] = {
        {"inc", "dec", "adc", "sbc"}, {"jmp", "jz", "jnz", "jc"},
        {"rdm", "wrm", "pop", "push"}, {"in", "out", nullptr, nullptr},
        {"ldo", "rnd", "sdw", "rbt"}, {"ldi", "adi", nullptr, nullptr}};
    const int op = byte >> 4, x = byte >> 2 & 3, y = byte & 3;
    std::string text;
    unsigned uses = 0, defs = 0;
    bool memory = false;
    if (op < 7 || (op >= 9 && op <= 11)) {
      text = std::string(two[op]) + " " + "abcd"[x] + ", " + "abcd"[y];
      uses = bit(y) | (op ? bit(x) : 0u);
      if (op >= 9)
        uses |= MaskCD;
      else
        defs = bit(x) | (op ? unsigned(MaskCarry) : 0u);
    } else {
      const int group = op <= 8 ? op - 7 : op - 10;
      const char *name = grouped[group][x];
      if (!name || (op == 8 && (x == 0 || x == 3) && y) ||
          (op == 14 && x >= 2 && y))
        text = "db " + std::to_string(byte);
      else if ((op == 8 && (x == 0 || x == 3)) || (op == 14 && x >= 2))
        text = name;
      else
        text = std::string(name) + " " + "abcd"[y];
      switch (op) {
      case 7:
        uses = bit(y) | (x >= 2 ? unsigned(MaskCarry) : 0u);
        defs = bit(y) | MaskCarry;
        break;
      case 8:
        uses = MaskCD | (x == 1 || x == 2 ? bit(y) : 0u) |
               (x == 3 ? unsigned(MaskCarry) : 0u);
        break;
      case 12:
        uses = (x < 2 ? unsigned(MaskCD) : 0u) | (x & 1 ? bit(y) : 0u);
        defs = x & 1 ? 0u : bit(y);
        memory = x < 2;
        break;
      case 13:
        // Older emulators read input as a string into the register file.
        uses = x == 1 ? bit(y) : 0u;
        defs = x == 0 ? unsigned(MaskRegs) : 0u;
        break;
      case 14:
        defs = x < 2 ? bit(y) : 0u;
        break;
      case 15:
        uses = x == 1 ? bit(y) : 0u;
        defs = x < 2 ? bit(y) : 0u;
        break;
      }
    }
    if (payload >= 0)
      text += "\ndb " + std::to_string(payload);
    raw(text, uses, defs, memory);
  }
  // A pointer operand of _inst/_sub_inst: a fixed variable, or a cell that
  // holds the address.
  struct Pointee {
    std::optional<Addr> cell;
    Addr pointer;
  };
  // Runs body between saves of the given registers. A save that turns out to
  // protect nothing is removed by the optimizer.
  template <class Body> void keeping(std::initializer_list<int> regs, Body body) {
    std::vector<std::pair<int, int>> saved;
    for (int r : regs)
      saved.push_back({r, push(r)});
    body();
    for (auto it = saved.rbegin(); it != saved.rend(); ++it)
      pop(it->first, it->second);
  }
  Pointee pointee(const Ex &e) {
    typeOf(e);
    if (auto a = foldAddr(e);
        a && !a->sym.empty() && a->off >= 0 && a->off < object(a->sym).size)
      return {a, {}};
    const Addr p = newCell(2);
    keeping({A, B, C, D}, [&] {
      eval16(e, false, 0);
      st(p, A);
      st(at(p, 1), B);
    });
    return {std::nullopt, p};
  }
  void loadOperand(const Pointee &p, int r) {
    keeping({C, D}, [&] {
      if (p.cell)
        return ld(r, *p.cell);
      load16(p.pointer, true, r);
      emit(Op::LdInd, r);
    });
  }
  void storeOperand(const Pointee &p) {
    if (p.cell)
      return keeping({C, D}, [&] { st(*p.cell, A); });
    keeping({B, C, D}, [&] {
      load16(p.pointer, true, B);
      emit(Op::StInd, A);
    });
  }
  static std::string lowered(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    return s;
  }
  void instruction(const Ex &e) {
    if (e->args.size() != 4)
      fail("_inst expects an opcode and two operands");
    struct Operand {
      bool isPointer = false;
      int immediate = 0;
    };
    auto parseOperand = [&](const Ex &expression) {
      Operand operand;
      Ty type = valueType(expression);
      if (type->kind == Type::Pointer) {
        if (type->base->size() != 1 || !numeric(type->base))
          fail("_inst pointers must point to one-byte integers");
        operand.isPointer = true;
        return operand;
      }
      long long value;
      if (!immediateInteger(expression, value))
        fail("_inst operands must be numeric literals or pointers");
      if (value < 0 || value > 255)
        fail("_inst numeric operands must be in the range 0..255");
      operand.immediate = static_cast<int>(value);
      return operand;
    };

    const Ex &opcodeExpression = e->args[1];
    const bool named = opcodeExpression->kind == Expr::StringLiteral;
    std::string mnemonic;
    int opcode = -1;
    if (named) {
      mnemonic = lowered(opcodeExpression->text);
    } else {
      long long value;
      if (!immediateInteger(opcodeExpression, value) || value < 0 || value > 15)
        fail("_inst opcode must be a mnemonic string or a number in 0..15");
      opcode = static_cast<int>(value);
    }

    const Operand a = parseOperand(e->args[2]), b = parseOperand(e->args[3]);
    // Value of an operand in a two-bit field: a pointer is bound to a register.
    auto selector = [&](const Operand &o, unsigned bound, const char *what) {
      if (o.isPointer)
        return bound;
      if (o.immediate > 3)
        fail(std::string("_inst ") + what + " must be in the range 0..3");
      return static_cast<unsigned>(o.immediate);
    };
    unsigned first = 0, second = 0;
    int payload = -1;
    static const std::set<std::string> oneRegister = {
        "inc", "dec", "adc",  "sbc", "jz",  "jnz", "jc",  "rdm", "wrm",
        "pop", "push", "in", "out", "ldo", "rnd", "ldi", "adi"};
    if (named && oneOf(mnemonic, {"jmp", "sdw", "rbt"})) {
      if (a.isPointer || b.isPointer || a.immediate != 0 || b.immediate != 0)
        fail("_inst 'jmp', 'sdw', and 'rbt' require zero operands");
    } else if (named && oneRegister.count(mnemonic)) {
      if (b.isPointer)
        fail("_inst single-register mnemonics do not accept a pointer in b");
      second = selector(a, 0, "register selectors");
      if (oneOf(mnemonic, {"in", "out", "ldi", "adi"}))
        payload = b.immediate;
      else if (b.immediate != 0)
        fail("_inst second operand is only used for immediate instructions");
    } else if (named && (mnemonic == "io" || mnemonic == "imm")) {
      fail("_inst 'io' and 'imm' need a following data byte; use a concrete "
           "mnemonic such as 'out' or 'ldi'");
    } else {
      const bool grouped =
          named ? oneOf(mnemonic, {"idc", "sjm", "mst", "msc"})
                : opcode == 7 || opcode == 8 || opcode >= 12;
      if (opcode == 13 || opcode == 15)
        fail("_inst numeric opcode form cannot supply the required data byte; "
             "use its mnemonic string");
      if (a.isPointer && grouped)
        fail("_inst a pointer cannot occupy a grouped opcode selector field");
      const char *what = named && !grouped ? "register selectors"
                                           : "instruction fields";
      first = selector(a, 0, what);
      second = selector(b, 1, what);
    }
    int byte = 0;
    try {
      byte = named ? encodeInstruction(mnemonic, first, second)
                   : int((unsigned(opcode) << 4) | (first << 2) | second);
    } catch (const std::exception &error) {
      fail(error.what());
    }

    std::optional<Pointee> pa, pb;
    if (a.isPointer)
      pa = pointee(e->args[2]);
    if (b.isPointer)
      pb = pointee(e->args[3]);
    if (pa)
      loadOperand(*pa, A);
    if (pb)
      loadOperand(*pb, B);
    encoded(byte, payload);
    if (pa)
      storeOperand(*pa);
  }
  void subInstruction(const Ex &e) {
    if (e->args.size() != 3)
      fail("_sub_inst expects an opcode and a pointer operand");
    const Ex &target = e->args[2];
    Ty type = valueType(target);
    if (!isPointer(type) || type->base->size() != 1 || !numeric(type->base))
      fail("_sub_inst operand must point to a one-byte integer");

    const auto hasRegisterOperand = [](unsigned opcode, unsigned subop) {
      return opcode == 0x7 || opcode == 0xc || (opcode == 0x8 && subop >= 1) ||
             (opcode == 0xd && subop <= 1) || (opcode == 0xe && subop <= 1) ||
             (opcode == 0xf && subop <= 1);
    };
    unsigned byte = 0;
    const Ex &opcodeExpression = e->args[1];
    if (opcodeExpression->kind == Expr::StringLiteral) {
      try {
        byte = encodeSubInstruction(lowered(opcodeExpression->text), 0);
      } catch (const std::exception &error) {
        fail(error.what());
      }
    } else {
      long long value;
      if (!immediateInteger(opcodeExpression, value) || value < 0 ||
          value > 255)
        fail("_sub_inst opcode must be a mnemonic string or a number in 0..255");
      unsigned opcode = 0, subop = 0;
      if (value <= 15) {
        // Match _inst's numeric primary-opcode form. Grouped primary opcodes
        // select sub-operation zero when no packed selector is supplied.
        opcode = static_cast<unsigned>(value);
      } else if (value <= 63) {
        // Pack the primary opcode and sub-operation into the six opcode bits.
        opcode = static_cast<unsigned>(value) >> 2;
        subop = static_cast<unsigned>(value) & 3;
      } else {
        // Also accept an instruction-byte prefix with register bits set to 0.
        if ((value & 3) != 0)
          fail("_sub_inst numeric instruction bytes must have register bits 0");
        opcode = static_cast<unsigned>(value) >> 4;
        subop = (static_cast<unsigned>(value) >> 2) & 3;
      }
      if (!hasRegisterOperand(opcode, subop))
        fail("_sub_inst numeric opcode does not select a register "
             "sub-operation");
      byte = (opcode << 4) | (subop << 2);
    }
    const unsigned opcode = byte >> 4;
    if (!hasRegisterOperand(opcode, byte >> 2 & 3))
      fail("_sub_inst requires a sub-operation with a register operand");
    auto p = pointee(target);
    loadOperand(p, A);
    // IN/OUT and LDI/ADI fetch one payload byte; this form uses zero.
    encoded(int(byte), opcode == 0xd || opcode == 0xf ? 0 : -1);
    storeOperand(p);
  }
  void inlineAssembly(const St &s) {
    struct Operand {
      int reg = NoReg;
      bool readWrite = false;
      std::string replacement;
      Ex place;
    };
    std::vector<Operand> operands;
    unsigned used = 0;
    auto bind = [&](const AsmOperand &source, bool output) {
      std::string constraint = source.constraint;
      Operand bound;
      if (output) {
        if (constraint.empty() ||
            (constraint[0] != '=' && constraint[0] != '+'))
          fail("inline assembly output constraint must start with '=' or '+'");
        bound.readWrite = constraint[0] == '+';
        constraint.erase(constraint.begin());
      }
      if (!output && constraint == "i") {
        if (!source.expression || source.expression->kind != Expr::Literal ||
            source.expression->value < 0 || source.expression->value > 255)
          fail("inline assembly 'i' constraint requires a byte literal");
        bound.replacement = std::to_string(source.expression->value);
        return bound;
      }
      if (constraint == "a") {
        bound.reg = A;
      } else if (constraint == "b") {
        bound.reg = B;
      } else if (constraint == "r") {
        bound.reg = scratchFor(used);
        if (bound.reg == NoReg)
          fail("inline assembly needs more than two register operands");
      } else {
        fail("unsupported inline assembly constraint '" + source.constraint +
             "'");
      }
      bound.replacement = std::string(1, "abcd"[bound.reg]);
      if (used & bit(bound.reg))
        fail("inline assembly operands cannot share register '" +
             bound.replacement + "'");
      used |= bit(bound.reg);
      return bound;
    };
    for (const auto &o : s->asmOutputs)
      operands.push_back(bind(o, true));
    for (const auto &o : s->asmInputs)
      operands.push_back(bind(o, false));

    const size_t outputs = s->asmOutputs.size();
    for (size_t i = 0; i < outputs; ++i) {
      const auto &e = s->asmOutputs[i].expression;
      checkLvalue(e);
      auto t = typeOf(e);
      if (t->size() != 1 || !numeric(t))
        fail("inline assembly outputs must be one-byte integer lvalues");
      operands[i].place = cellOf(e) ? e : pinned(e);
    }
    unsigned busy = 0;
    for (size_t i = 0; i < operands.size(); ++i) {
      auto &o = operands[i];
      if (i >= outputs && o.reg != NoReg &&
          !numeric(valueType(s->asmInputs[i - outputs].expression)))
        fail("inline assembly register inputs must be one-byte integers");
      if (o.reg == NoReg || (i < outputs && !o.readWrite))
        continue;
      eval8(i < outputs ? o.place : s->asmInputs[i - outputs].expression, o.reg,
            busy);
      busy |= bit(o.reg);
    }
    for (const auto &clobber : s->asmClobbers)
      if (!oneOf(clobber, {"a", "b", "c", "d", "cc", "memory"}))
        fail("unsupported inline assembly clobber '" + clobber + "'");

    std::string expanded;
    const std::string serial = std::to_string(seq++);
    for (size_t i = 0; i < s->text.size();) {
      if (s->text[i] != '%' || i + 1 == s->text.size()) {
        expanded.push_back(s->text[i++]);
        continue;
      }
      if (s->text[i + 1] == '%') {
        expanded.push_back('%');
        i += 2;
      } else if (s->text[i + 1] == '=') {
        expanded += serial;
        i += 2;
      } else if (std::isdigit(static_cast<unsigned char>(s->text[i + 1]))) {
        size_t end = i + 1;
        size_t index = 0;
        while (end < s->text.size() &&
               std::isdigit(static_cast<unsigned char>(s->text[end]))) {
          const size_t digit = static_cast<unsigned>(s->text[end] - '0');
          if (index > (std::numeric_limits<size_t>::max() - digit) / 10)
            fail("inline assembly placeholder is out of range");
          index = index * 10 + digit;
          ++end;
        }
        if (index >= operands.size())
          fail("inline assembly placeholder is out of range");
        expanded += operands[index].replacement;
        i = end;
      } else {
        expanded.push_back(s->text[i++]);
      }
    }
    try {
      (void)assembledSize(expanded);
    } catch (const std::exception &error) {
      fail(std::string("inline assembly: ") + error.what());
    }
    raw(expanded, MaskAll, MaskAll, true);

    unsigned pending = 0;
    for (size_t i = 0; i < outputs; ++i)
      pending |= bit(operands[i].reg);
    for (size_t i = 0; i < outputs; ++i) {
      const auto &o = operands[i];
      if (auto cell = cellOf(o.place)) {
        st(*cell, o.reg);
      } else {
        evalForm(accessForm(o.place), true, pending);
        emit(Op::StInd, o.reg);
      }
      pending &= ~bit(o.reg);
    }
  }

  // ------------------------------------------------------------- statements
  void declare(const Decl &d) {
    here = d.loc;
    if (scopes.back().count(d.name))
      fail("duplicate local '" + d.name + "'");
    auto v = newLocal(d.name, d.type);
    scopes.back()[d.name] = v;
    // Aggregates of code that runs once can start out initialized. Scalars are
    // left to the optimizer, which knows whether they need RAM at all.
    initializer(v, d,
                runsOnce && (v.type->kind == Type::Array ||
                             v.type->kind == Type::Struct));
  }
  std::string userLabel(const std::string &n) {
    auto &label = userLabels[n];
    if (label.empty())
      label = unique("__user_" + owner + "_" + n);
    return label;
  }
  static bool names(const Ex &e, const std::string &name) {
    return e && e->kind == Expr::Name && e->text == name;
  }
  // The variable a for loop sets first and the value it gets.
  static std::pair<std::string, Ex> loopStart(const St &s) {
    if (s->decls.size() == 1)
      return {s->decls[0].name, s->decls[0].init};
    const auto &e = s->exprs[0];
    if (e && e->kind == Expr::Assign && e->text == "=" &&
        e->args[0]->kind == Expr::Name)
      return {e->args[0]->text, e->args[1]};
    return {};
  }
  // True if a for loop's condition obviously holds before the first iteration.
  bool holdsInitially(const St &s) {
    const auto &c = s->exprs[1];
    if (!c)
      return true;
    const auto [name, value] = loopStart(s);
    if (!value || c->kind != Expr::Binary || !isComparison(c->text) ||
        !names(c->args[0], name))
      return false;
    auto t = valueType(c->args[0]);
    if (!numeric(t) || !numeric(valueType(c->args[1])))
      return false;
    auto start = foldInt(value), bound = foldInt(c->args[1]);
    return start && bound &&
           *foldBinary(c->text, *start, *bound, isUnsigned(t),
                       isUnsigned(valueType(c->args[1])));
  }
  // Whether running the body can only change the variable by an assignment
  // that is visible in it, and does not contain one.
  bool keepsVariable(const St &body, const std::string &name) {
    if (!privateCells.count(lookup(name).sym))
      return false;
    bool changed = anyStatement(body, [&](const St &s) {
      return s->kind == Stmt::Asm &&
             std::any_of(s->asmOutputs.begin(), s->asmOutputs.end(),
                         [&](const AsmOperand &o) {
                           return names(o.expression, name);
                         });
    });
    visitExpressions(body, [&](const Ex &e) {
      changed |= (e->kind == Expr::Assign || e->kind == Expr::Postfix ||
                  (e->kind == Expr::Unary &&
                   (e->text == "++" || e->text == "--"))) &&
                 names(e->args[0], name);
    });
    return !changed;
  }
  // The condition of a for loop. When the counter cannot miss the bound, as in
  // `for (uint i = 0; i < n; i++)`, `i != n` ends the loop at the same time as
  // `i < n` and is the cheaper test.
  Ex loopCondition(const St &s) {
    const Ex c = s->exprs[1], step = s->exprs[2];
    const auto [name, value] = loopStart(s);
    if (!c || !step || !value || c->kind != Expr::Binary ||
        !oneOf(c->text, {"<", "<=", ">", ">="}) ||
        !(names(c->args[0], name) || names(c->args[1], name)))
      return c;
    const bool swapped = !names(c->args[0], name);
    const Ex &i = c->args[swapped], &n = c->args[!swapped];
    auto op = swapped ? mirrored(c->text) : c->text;
    if (!numeric(valueType(i)) || !numeric(valueType(n)) ||
        !numeric(valueType(value)))
      return c;
    const bool uns = isUnsigned(valueType(i)) || isUnsigned(valueType(n));
    auto number = [&](int v) { return uns ? low(v) : s8(v); };

    int delta = 0;
    if ((step->kind == Expr::Postfix || step->kind == Expr::Unary) &&
        names(step->args[0], name))
      delta = step->text == "++" ? 1 : step->text == "--" ? -1 : 0;
    else if (step->kind == Expr::Assign && names(step->args[0], name) &&
             (step->text == "+=" || step->text == "-="))
      if (auto k = foldInt(step->args[1]); k && *k < 128)
        delta = step->text == "+=" ? *k : -*k;
    const auto start = foldInt(value);
    if (!delta || !start)
      return c;

    const auto &body = s->children[0];
    if (!keepsVariable(body, name) || anyStatement(body, [](const St &x) {
          return x->kind == Stmt::Label || // a way in that skips the start
                 (x->kind == Stmt::Asm &&
                  x->text.find('.') != std::string::npos);
        }))
      return c;
    if (auto k = foldInt(n)) {
      int bound = number(*k);
      if (op.size() == 2) {
        if (bound == number(op[0] == '<' ? (uns ? 255 : 127) : (uns ? 0 : 128)))
          return c; // always true
        bound += op[0] == '<' ? 1 : -1;
      }
      const int distance = bound - number(*start);
      if ((op[0] == '<') != (delta > 0) || distance * delta < 0 ||
          distance % delta)
        return c;
      return node(Expr::Binary, "!=", {i, literal(low(bound))});
    }
    if (op == "<" && uns && delta == 1 && *start == 0 &&
        n->kind == Expr::Name && keepsVariable(body, n->text))
      return node(Expr::Binary, "!=", {i, n});
    return c;
  }
  void statement(const St &s) {
    if (!s)
      return;
    here = s->loc;
    switch (s->kind) {
    case Stmt::Block:
      scopes.push_back({});
      for (const auto &child : s->children)
        statement(child);
      scopes.pop_back();
      break;
    case Stmt::Declaration:
      for (const auto &d : s->decls)
        declare(d);
      break;
    case Stmt::Expression:
      if (!s->exprs.empty())
        effect(s->exprs[0]);
      break;
    case Stmt::Empty:
      break;
    case Stmt::Asm:
      inlineAssembly(s);
      break;
    case Stmt::If: {
      checkCondition(s->exprs[0]);
      auto no = freshLabel();
      branch(s->exprs[0], no, false);
      statement(s->children[0]);
      if (s->children.size() > 1) {
        auto done = freshLabel();
        jump(Op::Jmp, done);
        label(no);
        statement(s->children[1]);
        label(done);
      } else {
        label(no);
      }
      break;
    }
    case Stmt::While:
    case Stmt::DoWhile:
    case Stmt::For:
      loop(s);
      break;
    case Stmt::Break:
    case Stmt::Continue:
      if (loops.empty())
        fail("loop control outside a loop");
      jump(Op::Jmp,
           s->kind == Stmt::Break ? loops.back().first : loops.back().second);
      break;
    case Stmt::Return:
      returnStatement(s);
      break;
    case Stmt::Label:
      if (!definedLabels.insert(s->text).second)
        fail("duplicate label '" + s->text + "'");
      runsOnce = false;
      label(userLabel(s->text));
      if (!s->children.empty())
        statement(s->children[0]);
      break;
    case Stmt::Goto:
      usedLabels.insert(s->text);
      jump(Op::Jmp, userLabel(s->text));
      break;
    }
  }
  // Loops test at the bottom, which takes one jump per iteration.
  void loop(const St &s) {
    auto body = freshLabel(), step = freshLabel(), test = freshLabel(),
         done = freshLabel();
    const bool once = runsOnce;
    scopes.push_back({});
    if (s->kind == Stmt::For) {
      for (const auto &d : s->decls)
        declare(d);
      if (s->exprs[0])
        effect(s->exprs[0]);
    }
    Ex condition = s->kind == Stmt::For ? s->exprs[1] : s->exprs[0];
    if (condition)
      checkCondition(condition);
    if (s->kind == Stmt::For)
      condition = loopCondition(s);
    const auto conditionLocation = here;
    runsOnce = false;
    if (s->kind == Stmt::While ? foldInt(condition).value_or(0) == 0
                               : s->kind == Stmt::For && !holdsInitially(s))
      jump(Op::Jmp, test);
    label(body);
    loops.push_back({done, s->kind == Stmt::For ? step : test});
    statement(s->children[0]);
    loops.pop_back();
    label(step);
    if (s->kind == Stmt::For && s->exprs[2])
      effect(s->exprs[2]);
    here = conditionLocation;
    label(test);
    if (condition)
      branch(condition, body, true);
    else
      jump(Op::Jmp, body);
    label(done);
    scopes.pop_back();
    // Only a label can bring control back, and that clears it for good.
    runsOnce = once && definedLabels.empty();
  }
  void returnStatement(const St &s) {
    const auto &f = functions.at(owner);
    Ty t = f.source->result;
    if (s->exprs.empty()) {
      if (t->kind != Type::Void)
        fail("non-void function requires a return value");
    } else {
      const auto &e = s->exprs[0];
      if (t->kind == Type::Void)
        fail("void function cannot return a value");
      if (!wideLiteral(e) || !isPointer(t))
        checkConvertible(valueType(e), t, false);
      if (t->kind == Type::Struct)
        copyStruct(e, {Addr{f.resultBuffer, 0}, nullptr});
      else if (!fn->retRegs)
        effect(e);
      else if (isPointer(t))
        eval16(e, false, 0);
      else
        eval8(e, A, 0);
    }
    emit(Op::Ret);
  }

  // --------------------------------------------------------- whole functions
  template <class Visit> static void visitExpressions(const Ex &e, Visit visit) {
    if (!e)
      return;
    visit(e);
    for (const auto &a : e->args)
      visitExpressions(a, visit);
  }
  template <class Visit> static void visitDecl(const Decl &d, Visit visit) {
    visitExpressions(d.init, visit);
    for (const auto &e : d.initList)
      visitExpressions(e, visit);
  }
  template <class Visit> static void visitExpressions(const St &s, Visit visit) {
    if (!s)
      return;
    for (const auto &e : s->exprs)
      visitExpressions(e, visit);
    for (const auto &d : s->decls)
      visitDecl(d, visit);
    for (const auto &o : s->asmOutputs)
      visitExpressions(o.expression, visit);
    for (const auto &o : s->asmInputs)
      visitExpressions(o.expression, visit);
    for (const auto &c : s->children)
      visitExpressions(c, visit);
  }
  template <class Test> static bool anyStatement(const St &s, Test test) {
    return s && (test(s) || std::any_of(s->children.begin(), s->children.end(),
                                        [&](const St &c) {
                                          return anyStatement(c, test);
                                        }));
  }
  static bool containsAssembly(const St &s, const std::string &text) {
    return anyStatement(s, [&](const St &x) {
      return x->kind == Stmt::Asm &&
             lowered(x->text).find(text) != std::string::npos;
    });
  }
  void collectFunctions() {
    for (const auto &f : unit.functions) {
      here = f.loc;
      if (functions.count(f.name) ||
          oneOf(f.name, {"_putchar", "_halt", "_inst", "_sub_inst"}))
        fail("duplicate or reserved function '" + f.name + "'");
      auto &c = functions[f.name];
      c.source = &f;
      symbols.insert("__fn_" + f.name);
      visitExpressions(f.body, [&](const Ex &e) {
        if (e->kind == Expr::Call && e->args[0]->kind == Expr::Name)
          c.calls.insert(e->args[0]->text);
      });
    }
    for (auto &[name, f] : functions) {
      std::vector<std::string> work(f.calls.begin(), f.calls.end());
      while (!work.empty()) {
        auto n = work.back();
        work.pop_back();
        if (!functions.count(n) || !f.reaches.insert(n).second)
          continue;
        const auto &next = functions.at(n).calls;
        work.insert(work.end(), next.begin(), next.end());
      }
    }
  }
  void declareParameters(const std::string &name, Callee &f) {
    owner = name;
    collectAddressTaken(*f.source);
    std::set<std::string> names;
    for (const auto &p : f.source->params) {
      here = p.loc;
      if (!names.insert(p.name).second)
        fail("duplicate parameter");
      f.params.push_back(newLocal(p.name, decay(p.type)));
    }
    if (f.source->result->kind == Type::Struct)
      f.resultBuffer =
          newObject("__" + name + "_result", objectSize(f.source->result), "");
    owner.clear();
    addressTaken.clear();
  }
  void collectAddressTaken(const mupc::Function &f) {
    addressTaken.clear();
    visitExpressions(f.body, [&](const Ex &e) {
      if (e->kind == Expr::Unary && e->text == "&") {
        auto target = e->args[0];
        while (target->kind == Expr::Member || target->kind == Expr::Index)
          target = target->args[0];
        if (target->kind == Expr::Name)
          addressTaken.insert(target->text);
      }
    });
  }
  static unsigned resultRegisters(const Ty &t) {
    return numeric(t) ? MaskA : isPointer(t) ? MaskA | MaskB : 0u;
  }
  void function(const mupc::Function &source) {
    auto &f = functions.at(source.name);
    here = source.loc;
    owner = source.name;
    collectAddressTaken(source);
    definedLabels.clear();
    usedLabels.clear();
    userLabels.clear();
    scopes.assign(1, {});
    for (size_t i = 0; i < source.params.size(); ++i)
      scopes.back()[source.params[i].name] = f.params[i];
    const bool isMain = source.name == "main";
    const bool mainOnce =
        isMain && std::none_of(functions.begin(), functions.end(),
                               [](const auto &x) {
                                 return x.second.calls.count("main");
                               });
    ir::Function out;
    out.name = source.name;
    out.retRegs = mainOnce ? 0u : resultRegisters(source.result);
    // Popping by hand may reach for the return address.
    bool pops = containsAssembly(source.body, "pop");
    visitExpressions(source.body, [&](const Ex &e) {
      if (e->kind == Expr::Call && e->args[0]->kind == Expr::Name &&
          (e->args[0]->text == "_inst" || e->args[0]->text == "_sub_inst"))
        pops |= e->args.size() > 1 &&
                (e->args[1]->kind != Expr::StringLiteral ||
                 lowered(e->args[1]->text) == "pop" ||
                 lowered(e->args[1]->text) == "mst");
    });
    out.noInline = pops && !mainOnce;
    if (!f.params.empty() && f.params.back().type->kind != Type::Struct)
      out.argRegs = resultRegisters(f.params.back().type);
    mod.functions.push_back(std::move(out));
    fn = &mod.functions.back();
    runsOnce = mainOnce && !containsAssembly(source.body, ".");
    if (fn->argRegs) {
      const Addr cell{f.params.back().sym, 0};
      st(cell, A);
      if (fn->argRegs & MaskB)
        st(at(cell, 1), B);
    }
    for (const auto &child : source.body->children)
      statement(child);
    here.line = 0;
    // Deterministic zero return on fallthrough, including C-style main.
    if (source.result->kind == Type::Struct)
      fillBytes({f.resultBuffer, 0},
                std::vector<std::optional<Imm>>(source.result->size(), Imm{}));
    if (fn->retRegs & MaskA)
      ldi(A, 0);
    if (fn->retRegs & MaskB)
      ldi(B, 0);
    emit(Op::Ret);
    here = source.loc;
    for (const auto &n : usedLabels)
      if (!definedLabels.count(n))
        fail("undefined label '" + n + "'");
    owner.clear();
    addressTaken.clear();
    scopes.clear();
  }
  void entry() {
    mod.functions.emplace_back();
    fn = &mod.functions.back();
    fn->name = "<entry>";
    // Constant initializers are part of the image. That is only equivalent to
    // running them in order until an initializer can see or change a global that
    // is initialized later: by a call, through a pointer, or by its name.
    bool constant = true;
    std::set<std::string> done;
    for (const auto &d : unit.globals) {
      here = d.loc;
      scopes.assign(1, {});
      const auto evaluated = initializer(globals.at(d.name), d, constant);
      done.insert(d.name);
      for (const auto &value : evaluated)
        visitExpressions(value, [&](const Ex &e) {
          if (e->kind == Expr::Call || e->kind == Expr::Index ||
              (e->kind == Expr::Unary && e->text == "*") ||
              (e->kind == Expr::Name && !done.count(e->text)))
            constant = false;
        });
    }
    scopes.clear();
    here.line = 0;
    emit(Op::Call).sym = "main";
    emit(Op::Halt);
  }

public:
  explicit Generator(const Unit &u) : unit(u) {}
  CompileResult run() {
    here = {"<compiler>", 1, 1};
    if (unit.origin < 0 || unit.origin > 65535)
      fail("origin outside 16-bit address space");
    mod.origin = unit.origin;
    collectFunctions();
    if (!functions.count("main"))
      fail("program requires a main function");
    if (!functions.at("main").source->params.empty())
      fail("main must take no parameters");
    for (const auto &d : unit.globals) {
      here = d.loc;
      if (globals.count(d.name) || functions.count(d.name))
        fail("duplicate global '" + d.name + "'");
      auto sym = newObject("__global_" + d.name, objectSize(d.type), "");
      object(sym).global = true;
      globals[d.name] = {d.type, sym};
    }
    for (auto &[name, f] : functions)
      declareParameters(name, f);
    entry();
    for (const auto &f : unit.functions)
      function(f);
    emitRuntime();
    optimize(mod);
    auto emitted = ir::emit(mod);
    CompileResult result{std::move(emitted.assembly), std::move(emitted.image)};
    auto &symbols = result.image.symbols;
    for (const auto &[name, v] : globals) {
      const int address = symbols.at(v.sym);
      for (int i = 1; i < v.type->size(); ++i)
        symbols.emplace(v.sym + "_b" + std::to_string(i), address + i);
      if (isPointer(v.type))
        symbols.emplace(v.sym + "_hi", address + 1);
    }
    return result;
  }
};
} // namespace
CompileResult compile(const Unit &u) { return Generator(u).run(); }
} // namespace mupc
