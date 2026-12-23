// Broader semantic cases for the code generator, and size budgets that keep
// its output small. Every program runs under both carry conventions.
#define main mupc_original_tests_main
#include "test.cpp"
#undef main

#include <cstdio>
#include <sstream>

namespace {
using Checks = std::vector<std::pair<std::string, uint8_t>>;

// Applies one binary operator to all pairs of interesting bytes, once with
// variables and once with a constant right operand, and compares the printed
// results with a model of docs/language.md.
void operatorTable(const std::string &op) {
  static const std::vector<int> values = {0,   1,   2,   3,   7,   16,
                                          100, 126, 127, 128, 129, 255};
  auto model = [&](int x, int y, bool leftSigned, bool rightSigned) {
    const bool isSigned = leftSigned && rightSigned;
    auto value = [](int v, bool s) { return s ? int(int8_t(v)) : v; };
    const int a = value(x, isSigned), b = value(y, isSigned);
    const int left = value(x, leftSigned), count = y & 7;
    const int r = op == "+"    ? a + b
                  : op == "-"  ? a - b
                  : op == "*"  ? a * b
                  : op == "/"  ? a / b
                  : op == "%"  ? a % b
                  : op == "&"  ? a & b
                  : op == "|"  ? a | b
                  : op == "^"  ? a ^ b
                  : op == "<<" ? left * (1 << count)
                  : op == ">>" ? left >> count
                  : op == "<"  ? a < b
                  : op == ">"  ? a > b
                  : op == "<=" ? a <= b
                  : op == ">=" ? a >= b
                  : op == "==" ? a == b
                  : op == "!=" ? a != b
                  : op == "&&" ? a && b
                               : a || b;
    return char(r);
  };
  const bool divides = op == "/" || op == "%";
  std::ostringstream table;
  for (size_t i = 0; i < values.size(); ++i)
    table << (i ? "," : "") << values[i];
  const std::string n = std::to_string(values.size());
  for (int types = 0; types < 4; ++types) {
    const bool ls = types & 1, rs = types & 2;
    const std::string lt = ls ? "int" : "uint", rt = rs ? "int" : "uint";
    std::ostringstream variables, constants;
    variables << lt << " l[" << n << "]={" << table.str() << "};" << rt
              << " r[" << n << "]={" << table.str() << "};\n"
              << "void main(void){ for(uint i=0;i<" << n
              << ";i++) for(uint j=0;j<" << n << ";j++) "
              << (divides ? "if(r[j]) " : "") << "_putchar(l[i]" << op
              << "r[j]); }";
    constants << lt << " l[" << n << "]={" << table.str() << "};\n"
              << "void main(void){ for(uint i=0;i<" << n << ";i++){ " << lt
              << " x=l[i];\n";
    std::string expectVariables, expectConstants;
    for (int x : values)
      for (int y : values) {
        if (divides && !y)
          continue;
        expectVariables += model(x, y, ls, rs);
        expectConstants += model(x, y, ls, rs);
      }
    for (int y : values)
      if (!divides || y)
        constants << " _putchar(x" << op << "(" << rt << ")" << y << ");\n";
    constants << "} }";
    for (bool constant : {false, true}) {
      Image im = build(constant ? constants.str() : variables.str());
      for (bool emulatorCarry : {false, true}) {
        Machine m;
        m.emulatorCarry = emulatorCarry;
        m.run(im, 20000000);
        check(m.output == (constant ? expectConstants : expectVariables),
              lt + " " + op + " " + rt + (constant ? " constant" : ""));
      }
    }
  }
  std::cout << "[ok] operator " << op << "\n";
}

void arithmeticTests() {
  for (const char *op : {"+", "-", "*", "/", "%", "&", "|", "^", "<<", ">>",
                         "<", ">", "<=", ">=", "==", "!=", "&&", "||"})
    operatorTable(op);
  runCase("signed division extremes", R"(
int a, b, c, d, e, f; int low=-128, m=-1;
int main(){ a=low/m; b=low%m; c=low/low; d=127/low; e=127%low; f=low/16; _halt(); }
)",
          {{"a", 128}, {"b", 0}, {"c", 1}, {"d", 0}, {"e", 127}, {"f", 248}});
  runCase("shift counts use three bits", R"(
uint logical, left, wrapped, constant; int arithmetic;
int main(){ uint u=0x81; int s=-127;
 for(uint n=0;n<10;n++){ logical+=u>>n; arithmetic+=s>>n; left+=u<<n; }
 int k=-1; wrapped=u>>k; constant=u>>15; _halt(); }
)",
          {{"logical", 193},
           {"arithmetic", 67},
           {"left", 2},
           {"wrapped", 1},
           {"constant", 1}});
  runCase("compound assignment operators", R"(
uint u=200; int s=-100; uint a[3]={7,8,9}; uint i, r;
int main(){ u+=100; u*=3; u-=5; u/=2; u%=50; u<<=2; u|=1; u^=0x55; u&=0x7f;
 s/=7; s%=4; s>>=1; s-=3; i=1; a[i++]*=5; r=a[1]+i; _halt(); }
)",
          {{"u", 0x60}, {"s", 252}, {"r", 42}});
  runCase("logic in value and condition contexts", R"(
uint v, w, x; int n=-3; uint zero; int *null;
int main(){ v=(n&&5)+2*(zero||0)+4*!n+8*!zero+16*!!n+32*(null==0)+64*!null;
 w=zero?1:n<0?2:3; if(!(n>0)&&(zero||n)) x=1; else x=2;
 if(zero&&n||!zero&&!n) x+=10; else x+=20; _halt(); }
)",
          {{"v", 121}, {"w", 2}, {"x", 21}});
  runCase("casts choose signedness", R"(
uint a, b, c, d; int s=-1; uint u=255;
int main(){ a=s<1; b=(uint)s<1; c=(int)u<1; d=(s==u)+2*((char)u>>1==s); _halt(); }
)",
          {{"a", 1}, {"b", 0}, {"c", 1}, {"d", 3}});
  const Checks stopped = {{"before", 1}, {"after", 0}};
  runCase("division by zero halts", R"(
uint before, after, zero;
int main(){ before=1; before=before/zero; after=1; _halt(); }
)",
          stopped);
  runCase("remainder by constant zero halts", R"(
uint before, after;
int main(){ before=1; after=before%0; after=1; _halt(); }
)",
          stopped);
  runCase("unused division by zero halts", R"(
uint before, after; int zero;
void f(void){ before=1; 5/zero; after=1; }
int main(){ f(); after=2; _halt(); }
)",
          stopped);
  runCase("skipped division by zero", R"(
uint before=1, after; uint zero;
int main(){ if(zero&&1/zero) after=9; after=zero?5/zero:0; _halt(); }
)",
          stopped);
}

void pointerTests() {
  runCase("signed and unsigned offsets across pages", R"(
uint data[600]; uint a,b,c,d,e,f,g,h;
int main(){ uint *p=&data[300]; int n=-100; uint u=200;
 data[200]=11; data[500]=22; data[255]=33; data[256]=44; data[172]=55;
 data[100]=66; data[400]=77;
 a=p[n]; b=p[u]; c=*(p-45); d=*(p-44); e=*(p-u); f=*(p-n);
 n=-128; g=*(n+p); p+=u; p-=u; p+=n; p-=n; h=p==&data[300]; _halt(); }
)",
          {{"a", 11}, {"b", 22}, {"c", 33}, {"d", 44}, {"e", 66}, {"f", 77},
           {"g", 55}, {"h", 1}});
  runCase("strided offsets across pages", R"(
struct T { uint a; int b; uint c; }; struct T t[120]; uint r1,r2,r3,r4;
int main(){ struct T *q=&t[90]; int k=-85; uint u=29;
 t[5].b=5; t[119].c=6; t[30].a=7; t[85].b=8;
 r1=q[k].b; r2=(q+u)->c; q+=-60; r3=q->a; q[55].b++; r4=t[85].b; _halt(); }
)",
          {{"r1", 5}, {"r2", 6}, {"r3", 7}, {"r4", 9}});
  runCase("walking a pointer through 300 bytes", R"(
uint data[300]; uint a,b,c,total;
int main(){ uint *p=data; uint *end=&data[300]; uint v=0;
 while(p!=end) *p++=v++;
 a=data[255]; b=data[256]; c=data[299];
 while(p>data) total+=*--p; _halt(); }
)",
          {{"a", 255}, {"b", 0}, {"c", 43}, {"total", 50}});
  runCase("increment and dereference combinations", R"(
uint a[5]={10,20,30,40,50}; uint r1,r2,r3,r4,r5,r6,at;
int main(){ uint *p=a; r1=*p++; r2=++*p; r3=(*p)++; r4=*++p; r5=*p--; r6=*p;
 --*p; at=p-a; _halt(); }
)",
          {{"r1", 10}, {"r2", 21}, {"r3", 21}, {"r4", 30}, {"r5", 30},
           {"r6", 22}, {"at", 1}});
  runCase("pointers to pointers", R"(
uint x=1, y=2, r; uint *t[3]; uint *g=&x;
void aim(uint **pp, uint *to){ *pp=to; }
int main(){ uint *p=&x; uint **pp=&p; **pp+=4; aim(&p,&y); *p*=9; pp=t;
 *pp++=&x; *pp=&y; pp[1]=g; r=*t[0]+*t[1]+*t[2]; aim(&g,&r); *g+=1; _halt(); }
)",
          {{"x", 5}, {"y", 18}, {"r", 29}});
  runCase("pointer differences", R"(
struct S { uint v[6]; }; struct S s[40]; uint b[400]; int a,c,d,e;
int main(){ struct S *p=&s[39]; struct S *q=&s[2]; a=p-q; c=q-p;
 uint *m=&b[130]; uint *n=&b[257]; d=n-m; e=m-n; _halt(); }
)",
          {{"a", 37}, {"c", 219}, {"d", 127}, {"e", 129}});
  runCase("unsigned pointer comparisons and conversions", R"(
uint r1,r2,r3,r4,r5;
int main(){ uint *p=(uint*)0x7fff; uint *q=(uint*)0x8000; int n=-1; uint u=255;
 r1=(p<q)+2*(q>p)+4*(p>=q)+8*(p!=q)+16*(p+1==q);
 p=n; r2=p==(uint*)0xffff; p=u; r3=p==(uint*)0x00ff;
 r4=(uint)(q+37); p=(uint*)0x80ff; p++; r5=p==(uint*)0x8100; _halt(); }
)",
          {{"r1", 27}, {"r2", 1}, {"r3", 1}, {"r4", 37}, {"r5", 1}});
  runCase("fields and rows through pointers", R"(
struct In { uint a; uint b[3]; }; struct Out { uint h; struct In in[2]; uint *p; };
struct Out o={1,{{2,{3,4,5}},{6,{7,8,9}}}}; uint m[3][4]; uint r1,r2,r3,r4;
void put(uint *row, uint n){ for(uint i=0;i<4;i++) row[i]=n+i; }
int main(){ struct Out *q=&o; uint k=1; struct In *n=&q->in[k];
 r1=n->b[k+1]; q->p=&q->in[0].b[k]; *q->p+=60; r2=o.in[0].b[1];
 for(uint i=0;i<3;i++) put(m[i],i*10);
 r3=m[2][3]; r4=*(m[k]+k)+m[0][k]; _halt(); }
)",
          {{"r1", 9}, {"r2", 64}, {"r3", 23}, {"r4", 12}});
}

// The high byte of a pointer is left alone while it stays in a small object.
// That must hold wherever the object lies, and stepping to just before an
// object, which many loops do, must work as well.
void pageTests() {
  for (int origin = 0; origin < 256; origin += 5)
    runCase("small objects at origin " + std::to_string(origin),
            "_origin " + std::to_string(origin) + ";" + R"(
uint a[7]={1,2,3,4,5,6,7}; struct T { uint x; uint y; uint z; uint w[2]; };
struct T t[3]={{1,2,3},{4,5,6},{7,8,9}};
uint up, down, before, strided, indexed, back, ends;
uint sum(uint *p, uint n){ uint s=0; for(uint i=0;i<n;i++) s+=p[i]; return s; }
int main(){ int one=1; uint two=2;
 for(uint *p=a;p!=a+7;p++) up+=*p;
 for(uint *p=a+6;p>=a;p--) down+=*p;
 { uint *p=a-1; uint n=7; while(n--) before+=*++p; }
 for(struct T *p=&t[2];p>=t;p--) strided+=p->y;
 indexed=sum(a,7)+sum(&a[2],3)+sum(&t[1].x,3);
 { uint *p=&a[4]; back=p[-one]*16+*(p-two); }
 { uint *p=a; while(p<a+7) p+=two; ends=p-a; }
 _halt(); }
)",
            {{"up", 28}, {"down", 28}, {"before", 28}, {"strided", 15},
             {"indexed", 55}, {"back", 67}, {"ends", 8}});
  // Pointers that are only compared may go past the end or before the start.
  for (int origin = 0; origin < 256; origin += 3)
    runCase("pointers leaving their object at origin " + std::to_string(origin),
            "_origin " + std::to_string(origin) + ";" + R"(
uint a[21]; uint fives, fours, twos, down, call, far, less, neg, zero, plus;
uint n(uint x){ return x; }
int main(){ uint *p; uint i=5, k=3; int m=-1; int none=0; uint *e=a+21;
 for(p=a;p<a+21;p+=5) fives++;
 for(p=a;p<a+21;p=p+4) { *p=3; fours+=a[p-a]; }
 for(p=a;p<e;p+=2) twos++;
 for(p=&a[i];p>=a;p-=k) down++;
 for(p=a+20;p>=a;p-=n(2)) call++;
 i=20; p=a+i; if(p+3>=a+21) far=1; if(p-i-1<a) less=1; if(&a[i]+7>a) plus=1;
 p=a+m; if(p<a) neg=1;
 for(p=&a[none-1];p>=a;p--) zero++;
 _halt(); }
)",
            {{"fives", 5}, {"fours", 18}, {"twos", 11}, {"down", 2},
             {"call", 11}, {"far", 1}, {"less", 1}, {"plus", 1}, {"neg", 1},
             {"zero", 0}});
}

// The result of a function lies in one buffer, which the next call reuses.
void resultTests() {
  runCase("struct results next to other calls", R"(
struct S{uint a;uint b[8];}; struct S arr[4]; struct S one;
uint calls, to, last, through, member, indexed, sum, chosen, passed;
struct S mk(uint n){ struct S s; s.a=n; for(uint i=0;i<8;i++) s.b[i]=n*10+i; calls++; return s; }
struct S *sel(struct S s){ return &arr[s.a]; }
int main(){ uint k=3;
 arr[mk(1).a]=mk(2); to=arr[1].a; last=arr[1].b[7];
 *sel(mk(3))=mk(2); through=arr[3].b[7];
 member=mk(1).b[k];
 indexed=mk(1).b[mk(2).a];
 sum=mk(3).a+mk(4).b[1];
 one=mk(5); chosen=(k?one:arr[1]).b[2]+k; passed=calls;
 _halt(); }
)",
          {{"to", 2}, {"last", 27}, {"through", 27}, {"member", 13},
           {"indexed", 12}, {"sum", 44}, {"chosen", 55}, {"passed", 10}});
  runCase("globals initialized in order", R"(
uint b=(c=9); uint c=5; uint z=c++; uint before=later+1; uint later=5;
uint *p=&last; uint last=7; uint seen=*q; uint *q=&last;
int main(){ _halt(); }
)",
          {{"b", 9}, {"c", 6}, {"z", 5}, {"before", 1}, {"later", 5},
           {"last", 7}});
}

void callTests() {
  runCase("locals live across recursion", R"(
uint r, f10, s; uint data[5]={1,2,3,4,5};
uint deep(uint n){ uint local=n*3; uint a[2]={n,n+1}; if(n==0) return 1;
 uint x=deep(n-1); return x+local+a[0]+a[1]; }
uint fib(uint n){ return n<2?n:fib(n-1)+fib(n-2); }
uint sum(uint *p, uint n){ if(!n) return 0; return *p+sum(p+1,n-1); }
int main(){ r=deep(4); f10=fib(10); s=sum(data,5); _halt(); }
)",
          {{"r", 55}, {"f10", 55}, {"s", 15}});
  runCase("mutual recursion", R"(
uint trace, e5, e6; uint odd(uint n);
uint even(uint n){ uint keep=n; if(!n) return 1; uint r=odd(n-1);
 trace=trace*2+(keep&1); return r; }
uint odd(uint n){ uint keep=n; if(!n) return 0; uint r=even(n-1);
 trace=trace*2+(keep&1); return r; }
int main(){ e5=even(5); uint t=trace; e6=even(6); trace=t; _halt(); }
)",
          {{"trace", 21}, {"e5", 0}, {"e6", 1}});
  runCase("recursive calls as arguments", R"(
uint r, moves;
uint ack(uint m, uint n){ if(!m) return n+1; if(!n) return ack(m-1,1);
 return ack(m-1,ack(m,n-1)); }
void hanoi(uint n, uint a, uint b, uint c){ if(!n) return;
 hanoi(n-1,a,c,b); moves+=1; hanoi(n-1,c,b,a); }
int main(){ r=ack(2,3); hanoi(5,1,2,3); _halt(); }
)",
          {{"r", 9}, {"moves", 31}});
  runCase("operands are evaluated left to right", R"(
uint trace, a, b, c, d, g, v[4]={1,2,3,4};
uint t(uint n){ trace=trace*4+n; return n; }
uint set(void){ g=9; return 1; }
uint sub(uint x, uint y){ return x-y; }
int main(){ a=t(3)-t(1)*t(2); a+=trace; trace=0; b=sub(t(2),t(1))+trace;
 g=5; c=g+set(); g=5; c=c*16+(set()+g); g=5; d=sub(g,set());
 uint i=0, j=1; d=d*16+v[i++]*2+v[j++]; _halt(); }
)",
          {{"a", 55}, {"b", 10}, {"c", 106}, {"d", 68}});
  runCase("compound assignment reads its target first", R"(
uint g=5; uint set(void){ g=9; return 1; }
int main(){ g+=set(); _halt(); }
)",
          {{"g", 6}});
  runCase("globals initialized by calls", R"(
uint calls; uint f(uint n){ return n*n; }
uint a=f(5), b=a+f(3); uint c[3]={f(2),b}; uint *p=&c[1]; int d=-a;
uint g(uint *q){ return q[0]+q[1]; } uint e=g(c);
int main(){ calls=*p; _halt(); }
)",
          {{"a", 25}, {"b", 34}, {"d", 231}, {"e", 38}, {"calls", 34}});
  runCase("struct values", R"(
struct In { uint a; int b; }; struct P { struct In in; uint v[2]; };
struct P one={{1,-2},{3,4}}, two; uint r1,r2,r3,r4,r5;
struct P make(uint n){ struct P p={{n}}; p.v[1]=n+1; return p; }
uint eat(struct P p, uint k){ p.in.a+=k; p.v[0]=0; return p.in.a+p.v[1]; }
struct In pick(uint c){ struct In x={7,8}; return c?one.in:x; }
int main(){ struct P a, b; a=b=one; b.v[1]=9; two=make(20); r1=a.v[1]+b.v[1];
 r2=eat(one,5)+one.in.a; r3=pick(0).b*2+pick(1).b;
 r4=two.v[1]+two.v[0]+two.in.b; two=r1?b:a; r5=two.v[1]; _halt(); }
)",
          {{"r1", 13}, {"r2", 11}, {"r3", 14}, {"r4", 21}, {"r5", 9}});
  runCase("fall off the end returns zero", R"(
uint a=7, b=7; uint f(uint n){ if(n) return n; } void v(uint n){ if(n) return; b=1; }
int main(){ a=f(3)*16+f(0); v(1); a+=b; v(0); }
)",
          {{"a", 55}, {"b", 1}});
}

// Runs for loops with every kind of bound and step, also those that miss the
// bound or wrap around, and compares the number of iterations (at most 20) and
// the final value of the counter with a model.
void countedLoopTests() {
  const std::vector<int> starts = {0, 1, 127, 128, 250},
                         bounds = {0, 1, 6, 127, 128, 255};
  const std::vector<std::pair<std::string, int>> steps = {
      {"i++", 1}, {"--i", -1}, {"i+=2", 2}, {"i-=2", -2}, {"i+=5", 5}};
  for (const std::string op : {"<", "<=", ">", ">="})
    for (int types = 0; types < 4; ++types) {
      const bool counterSigned = types & 1, boundSigned = types & 2;
      const std::string bt = boundSigned ? "(int)" : "(uint)";
      std::ostringstream source;
      std::string expected;
      source << "uint n;\nvoid main(void){ " << (counterSigned ? "int" : "uint")
             << " i;\n";
      for (int start : starts)
        for (int bound : bounds)
          for (const auto &[step, delta] : steps) {
            source << " n=0; for(i=" << start << ";i" << op << bt << bound
                   << ";" << step << ") if(++n==20) break;"
                   << " _putchar(n); _putchar(i);\n";
            uint8_t i = uint8_t(start);
            int n = 0;
            const bool isSigned = counterSigned && boundSigned;
            auto holds = [&] {
              const int a = isSigned ? int8_t(i) : i,
                        b = isSigned ? int8_t(bound) : bound;
              return op == "<"    ? a < b
                     : op == "<=" ? a <= b
                     : op == ">"  ? a > b
                                  : a >= b;
            };
            for (; holds(); i = uint8_t(i + delta))
              if (++n == 20)
                break;
            expected += {char(n), char(i)};
          }
      source << "}";
      runCase("counted loops with " + op + " " + std::to_string(types),
              source.str(), {}, expected);
    }
  runCase("loop bounds in variables", R"(
uint total, touched;
uint count(uint n){ uint k=0; for(uint i=0;i<n;i++) k++; return k; }
uint growing(uint n){ uint k=0; for(uint i=0;i<n;i++) if(k++<3) n+=2; return k; }
uint shrinking(uint n){ uint k=0; for(uint i=0;i<n;i++) if(++k==3) n=1; return k; }
uint late(uint n){ uint k=0; for(uint i=5;i<n;i++) k++; return k; }
uint skipping(uint n){ uint k=0; for(uint i=0;i<n;i++){ k++; if(k==2) i=n; } return k; }
uint through(uint n){ uint k=0; uint *p=&n; for(uint i=0;i<n;i++){ k++; *p=4; } return k; }
int within(int n){ int k=0; for(int i=0;i<n;i++) k++; return k; }
uint from(uint s, uint n){ uint k=0; for(uint i=s;i<n;i++) k++; return k; }
uint entered(uint n){ uint k=0; uint i=9; goto middle;
 for(i=0;i<n;i++){ middle: k++; } return k; }
int main(){ total=count(0)+count(1)+count(100); total+=from(9,3)+from(3,9);
 total+=shrinking(9)*8+late(3)+late(9);
 touched=growing(1)*32+skipping(9)*8+through(2); touched+=within(-5)+entered(4);
 _putchar(count(255)); _halt(); }
)",
          {{"total", 135}, {"touched", 245}}, "\xff");
}

void controlTests() {
  runCase("loops through wraparound", R"(
uint full, high, a, b, c, d, e, f;
int main(){ uint i=0; do { if(!++full) high++; } while(++i);
 for(i=0;i<255;i++) a++;
 for(uint k=250;k>=250;k++) b++;
 for(int k=120;k>0;k++) c++;
 for(uint k=3;k<4;k--) d++;
 for(int k=-128;k<127;k++) e++;
 for(int k=127;k>-128;--k) f++; _halt(); }
)",
          {{"full", 0}, {"high", 1}, {"a", 255}, {"b", 6}, {"c", 8}, {"d", 4},
           {"e", 255}, {"f", 255}});
  runCase("nested loops with goto, break and continue", R"(
uint n, i, j;
int main(){ for(i=0;i<9;i++){ for(j=0;j<9;j++){ if(j==i) continue; if(j>5) break;
 n++; if(i*j==20) goto out; } } n=200; out: n+=15;
 for(;;){ if(n&1) break; n/=2; } i=3; again: n+=i; if(--i) goto again; _halt(); }
)",
          {{"n", 11}, {"i", 0}, {"j", 5}});
  runCase("shadowed names", R"(
uint x=1, r;
uint f(uint x){ { uint x=5; r+=x; } for(uint x=0;x<3;x++) r+=x; return x; }
int main(){ r=f(40); r+=x; uint x=2; { int x=-1; r+=x; } r+=x; _halt(); }
)",
          {{"x", 1}, {"r", 42}});
  runCase("names that look alike after joining", R"(
uint r;
uint add(uint n){ return n+1; }
uint fn(uint add, uint main){ add*=3; return add+main; }
uint user(uint main_out){ main_out+=2; return main_out; }
void a(uint n){ b_c: if(n--){ r+=1; goto b_c; } }
void a_b(uint n){ c: if(n--){ r+=10; goto c; } }
int main(){ uint k=0; a(3); a_b(4); out: r+=add(k)+fn(k,1)+user(k);
 if(k++<2) goto out; _halt(); }
)",
          {{"r", 70}});
  runCase("strings and character arrays", R"(
char text[]="hi" "\x21"; char room[6]="ab"; uint n, last, big; uint wide[300];
uint length(char *s){ uint n=0; while(*s++) n++; return n; }
int main(){ text[0]-=32; for(char *p=text;*p;p++) _putchar(*p);
 n=length("hello, world"); last=room[1]+room[2]+room[5]; big=sizeof wide;
 _putchar("0123"[n&3]); _halt(); }
)",
          {{"n", 12}, {"last", 98}, {"big", 44}}, "Hi!0");
}

void assemblyTests() {
  // Only operand pairs for which both carry conventions agree.
  runCase("carry passes between _inst operations", R"(
uint lo=200, hi=1, lo2=20, hi2=1, w=255, wh=7, k=100, m=30;
int main(){ _inst("add",&lo,&k); _inst("adc",&hi,0);
 _inst("add",&lo2,&m); _inst("adc",&hi2,0);
 _inst("inc",&w,0); _inst("adc",&wh,0); _halt(); }
)",
          {{"lo", 44}, {"hi", 2}, {"lo2", 50}, {"hi2", 1}, {"w", 0},
           {"wh", 8}});
  runCase("values survive inline assembly", R"(
uint r, q; uint a[3]={5,6,7};
int main(){ uint keep=33; uint *p=&a[1];
 for(uint i=0;i<3;i++){ _asm("ldi a\ndb 9\nldi b\ndb 8\nldi c\ndb 7\nldi d\ndb 6"
   : : : "a","b","c","d"); r+=keep+i; }
 _asm("add %0, %1" : "+a"(*p) : "b"(keep) : "cc"); q=*p; _halt(); }
)",
          {{"r", 102}, {"q", 39}});
}

struct Budget {
  const char *name;
  const char *source; // null: examples/NAME.mc
  const char *output;
  size_t bytes;
};
const Budget budgets[] = {
    {"hello", nullptr, "Hi\n", 13},
    {"factorial", nullptr, "6\n", 70},
    {"arrays_structs", nullptr, "AB6\n", 66},
    {"macros", nullptr, "@\n", 9},
    {"origin_asm", nullptr, "OK\n", 13},
    {"print string", R"(
void print(char *s){ while(*s) _putchar(*s++); }
void main(void){ print("Hello, world!\n"); }
)",
     "Hello, world!\n", 40},
    {"print decimal", R"(
void print(uint n){ if(n>=10) print(n/10); _putchar(n%10+'0'); }
void main(void){ print(207); _putchar(' '); print(9); }
)",
     "207 9", 96},
    {"bubble sort", R"(
uint a[8]={5,200,3,9,1,77,42,8};
void main(void){
 for(uint i=0;i<7;i++) for(uint j=0;j<7-i;j++)
  if(a[j]>a[j+1]){ uint t=a[j]; a[j]=a[j+1]; a[j+1]=t; }
 for(uint i=0;i<8;i++) _putchar(a[i]);
}
)",
     "\x01\x03\x05\x08\x09*M\xc8", 95},
    {"recursive fib", R"(
uint fib(uint n){ if(n<2) return n; return fib(n-1)+fib(n-2); }
void main(void){ _putchar(fib(10)); }
)",
     "7", 62},
    {"strlen and memcpy", R"(
char from[]="copy me"; char to[16];
uint strlen(char *s){ uint n=0; while(s[n]) n++; return n; }
void memcpy(char *d, char *s, uint n){ while(n--) *d++=*s++; }
void main(void){ memcpy(to,from,strlen(from)+1); _putchar(strlen(to)+'0');
 _putchar(to[6]); }
)",
     "7e", 110},
    {"multiply globals", R"(
uint a=6, b=7, c;
void main(void){ c=a*b; _putchar(c); }
)",
     "*", 36},
    {"struct array sum", R"(
struct Item { uint price; uint count; };
struct Item items[4]={{1,2},{3,4},{5,6},{7,1}};
void main(void){ uint sum=0;
 for(uint i=0;i<4;i++) sum+=items[i].price*items[i].count; _putchar(sum); }
)",
     "3", 63},
    {"nested loops", R"(
void main(void){ for(uint y=0;y<3;y++){ for(uint x=0;x<=y;x++) _putchar('*');
 _putchar('\n'); } }
)",
     "*\n**\n***\n", 44},
};

std::filesystem::path examplesDirectory() {
  // Works from the repository root and from anywhere the source path is valid.
  std::filesystem::path beside =
      std::filesystem::path(__FILE__).parent_path().parent_path() / "examples";
  return std::filesystem::exists(beside) ? beside : "examples";
}

void budgetTests() {
  bool fits = true;
  std::printf("%-20s %6s %7s %8s\n", "program", "bytes", "budget", "steps");
  for (const auto &b : budgets) {
    std::string source;
    if (b.source) {
      source = b.source;
    } else {
      std::ifstream in(examplesDirectory() / (std::string(b.name) + ".mc"));
      check(bool(in), std::string("cannot open example ") + b.name);
      std::ostringstream text;
      text << in.rdbuf();
      source = text.str();
    }
    Image im = build(source);
    uint32_t steps = 0;
    for (bool emulatorCarry : {false, true}) {
      Machine m;
      m.emulatorCarry = emulatorCarry;
      m.run(im);
      check(m.output == b.output,
            std::string(b.name) + ": output <" + m.output + ">");
      steps = m.steps;
    }
    const bool ok = im.bytes.size() <= b.bytes;
    fits &= ok;
    std::printf("%-20s %6zu %7zu %8u%s\n", b.name, im.bytes.size(), b.bytes,
                unsigned(steps), ok ? "" : "  OVER BUDGET");
  }
  std::fflush(stdout);
  check(fits, "a program exceeds its size budget");
}
} // namespace

int main() {
  try {
    arithmeticTests();
    pointerTests();
    pageTests();
    resultTests();
    callTests();
    countedLoopTests();
    controlTests();
    assemblyTests();
    budgetTests();
    std::cout << "code generator cases passed\n";
  } catch (const std::exception &e) {
    std::cerr << "code generator test failure: " << e.what() << "\n";
    return 1;
  }
  return 0;
}
