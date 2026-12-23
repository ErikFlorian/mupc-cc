# MuPC CPU and compiler architecture

## Instruction byte

Every ordinary instruction is one byte:

```
  7 6 5 4  3 2  1 0
 +-------+----+----+
 | opcode| op1| op2|
 +-------+----+----+
```

The high nibble selects one of sixteen primary operations. Each operand is a 2-bit register number: `a=0`, `b=1`, `c=2`, `d=3`. For grouped operations, `op1` selects the sub-operation and `op2` selects the register. Thus a grouped instruction is encoded as `(opcode << 4) | (subop << 2) | register`. The assembler accepts both operands where applicable; registers unused by an instruction should be omitted.

`ldi` and `adi` read the next byte in program memory as an immediate value and advance the program counter over it. Write that payload as a separate `db` directive, for example `ldi a` followed by `db 65`. Labels are zero-size symbols. An assembly `:label` reference expands to the four bytes for `ldi c`, its high-byte payload, `ldi d`, and its low-byte payload.

## Instruction set

| Opcode | Mnemonic(s) | Operation |
|---:|---|---|
| `0x0` | `mov r1,r2` | Copy `r2` to `r1` |
| `0x1` | `add r1,r2` | `r1 = r1 + r2`; updates carry (upstream behavior is unreliable for compiler use) |
| `0x2` | `sub r1,r2` | `r1 = r1 - r2`; updates carry (unreliable for compiler use) |
| `0x3` | `and r1,r2` | Bitwise AND |
| `0x4` | `or r1,r2` | Bitwise OR |
| `0x5` | `xor r1,r2` | Bitwise XOR |
| `0x6` | `shr r1,r2` | Shift `r1` right by the count in `r2`; with the upstream signed `int8_t` registers, negative values shift arithmetically on common C compilers |
| `0x7` | `inc r`, `dec r`, `adc r`, `sbc r` | Increment, decrement, add carry, subtract carry; subops `0..3` |
| `0x8` | `jmp`, `jz r`, `jnz r`, `jc r` | Jump to address in `c:d`; unconditional, if register zero/nonzero, or if carry; subops `0..3` |
| `0x9` | `je r1,r2` | Jump to `c:d` when registers equal |
| `0xa` | `jg r1,r2` | Jump to `c:d` when register 1 is greater (the upstream emulator compares its signed 8-bit registers) |
| `0xb` | `jl r1,r2` | Jump to `c:d` when register 1 is less (signed 8-bit comparison in the upstream emulator) |
| `0xc` | `rdm r`, `wrm r`, `pop r`, `push r` | Read/write memory at `c:d`, pop/push hardware stack; subops `0..3` |
| `0xd` | `in r`, `out r` | `IN` and `OUT`; subops `0..1`. Both consume a following channel byte, which the current emulator ignores. |
| `0xe` | `ldo r`, `rnd r`, `sdw`, `rbt` | Load one, random byte, shut down, reboot; `rbt` is currently a no-op; subops `0..3` |
| `0xf` | `ldi r`, `adi r` | Load immediate byte or add immediate byte; subops `0..1`. Subops `2` and `3` are no-ops and consume no payload. |

The `je`, `jg`, and `jl` operations compare register bytes and use the shared jump address in `c:d`. They do not encode an address operand. The reference emulator stores registers as signed bytes, so `jg` and `jl` behave as signed comparisons. For unsigned relational comparisons, the compiler adds `0x80` to both operands, then uses the signed comparison operations; comparisons with constants often need only a test of the sign bit or for zero. `shr` uses the C right-shift of signed register values, which is arithmetic for negative values on common compilers; the compiler masks unsigned results to provide logical shifts for `uint`. The CPU has only a carry flag, no zero or sign flags.


## Flags, I/O, randomness, and stack

There is one global carry flag. In the table, `signed(v)` means reinterpret byte `v` as an `int8_t` value. The reference implementation updates carry with these expressions after storing the 8-bit result:

| Operation | Reference carry update |
|---|---|
| `add x,y` | `signed(x) < signed(y)` after `x += y` wraps to a byte |
| `sub x,y` | `signed(x) > signed(y)` after `x -= y` wraps to a byte |
| `inc x` | True exactly when the result byte is zero |
| `dec x` | `signed(result) < 0`; this is not a reliable borrow test |
| `adc x` | Add the old carry, then set carry to `signed(result) < signed(memory[pc])` |
| `sbc x` | Subtract the old carry, then set carry to `signed(result) < 1` |
| `and`, `or`, `xor`, `shr` | Clear carry |

`mov`, `je`/`jg`/`jl`, jumps, memory operations, I/O, miscellaneous operations, and `ldi`/`adi` preserve carry. `adc` and `sbc` consume the old carry before replacing it. These formulas come from the emulator implementation, not conventional unsigned carry/borrow rules; general compiler code must not assume they implement ordinary arithmetic flags.

`IN` and `OUT` first advance the program counter and read one channel byte. The current emulator ignores the channel. `OUT` prints the selected register as one character with `printf("%c", ...)`. `IN` waits for one key press and stores the character in the selected register. Older emulators called `scanf("%s", &registers[r])` instead, which could overwrite the other registers, so the compiler assumes that `in` changes all of them. The grouped encodings with sub-operation `2` or `3` still consume this channel byte and then do nothing.

`RND` writes `rand() % 256` and the upstream emulator does not seed the pseudo-random generator. `RBT` is a TODO no-op. `LDO` loads one, and `SDW` shuts the emulator down. The emulator’s hardware stack is a separate 65,536-byte array addressed by a 16-bit stack counter: `push` writes then increments, and `pop` decrements then reads. Popping from an empty stack or pushing to a full one stops the emulator with an error; older versions let the counter wrap.

## Registers and address word

There are exactly four 8-bit registers. `a` and `b` are the general-purpose registers. `c` is the high byte and `d` the low byte of the 16-bit address word. `rdm` reads `memory[(c << 8) | d]` into its operand register; `wrm` writes its register to that address. Jump operations also use `c:d`. The address word is therefore shared mutable state, not two extra general-purpose registers.

The CPU has byte arithmetic and a 16-bit address space. Compiler code forms addresses by loading both address bytes, then uses `rdm`/`wrm`. High/low byte composition must treat register bytes as unsigned. Upstream emulators before commit `1908bcf` promoted them as signed values, which corrupts addresses with a byte of `0x80` or more; for such versions the test runner corrects the composition in a temporary copy.

## How the compiler generates code

The compiler aims at the code an assembly programmer would write for the same statements. It has four stages:

| Stage | File | Job |
|---|---|---|
| Code generator | `src/compiler.cpp` | Turns each statement into register code |
| Intermediate form | `include/mupc/ir.hpp` | About one entry per CPU instruction, with symbolic addresses |
| Optimizer | `src/optimizer.cpp` | Inlining, dead code, redundant loads and stores, jumps |
| Backend | `src/backend.cpp` | Assigns addresses, shortens address loads, assembles |

**Expressions stay in registers.** A variable is a fixed RAM cell. An expression is computed in `a` or `b`, with a simple second operand loaded into `d`; constants are folded, and conditions become a compare and a jump rather than a stored 0 or 1. A value that must survive something larger is pushed on the hardware stack, which does not take any of the 64 KB of RAM. Only pointer and struct intermediates that fit no register get a RAM cell.

**Address loads shrink.** `:label` costs four bytes. The backend knows the final layout, so it loads only the half of `c:d` that differs, steps `d` with `inc`, or drops the load. Constants use `ldo`, `xor r,r`, or a register copy where one byte is enough. Small programs keep code and variables in one page and rarely reload `c`.

**RAM is shared.** Locals that are never live at the same time use the same bytes, in one function or across functions. A local that only ever lives in a register gets no RAM. Constant initializers of globals, and of arrays and structs in `main` outside loops, are stored in the image instead of being written by code.

**Calls.** The last argument travels in `a` (pointers in `b:a`) and the others in the callee's variables. The caller pushes the return address and jumps; the callee pops it into `c:d` and jumps back. Scalar results return in `a`, pointers in `b:a`, and structs in a buffer owned by the callee. A function called from one place is placed inline, as is one that is smaller than its calls. Functions that are never called are left out. A call saves nothing unless it is recursive; then the caller pushes the locals it still needs afterwards. Every activation of a function uses the same RAM addresses, so a pointer to a local of a recursive function refers to the slot, not to one activation.

**Multiplication and division** by constants become shifts and additions where possible. The general loops are placed inline when used once and shared when used more often. Division is repeated subtraction.

**Carry.** `add` and `sub` do not leave a dependable carry (see above), so 16-bit additions rebuild it from the operands. Steps by one use `inc` followed by `adc` or `sbc`, because a zero result sets carry after `inc` on every implementation.

Arrays, structs and strings of up to 255 bytes that are indexed at run time or walked by a pointer are placed inside one 256-byte page, so that an access or a `++` only has to compute the low address byte. This also applies to an array passed to a function that is placed inline. Pointer arithmetic that may leave the array, such as `p += 5` or `a + i`, keeps the full 16-bit addition unless the result is accessed directly. Where a register already holds a nearby address, as in `a[i]` followed by `a[i+1]`, the code steps from one to the other. Avoid hard-coding RAM addresses in programs or inline assembly; use source variables instead. Integer-valued results, including `sizeof`, occupy one byte; a computed size above 255 wraps.

Programs must not modify their own image and expect a restart to undo it: initial values are only present once, in the loaded image.

The `_inst(opcode, a, b)` intrinsic emits one encoded instruction byte. A mnemonic string uses the assembler's opcode table; a numeric opcode supplies the high nibble directly. Variable pointers in its operands are copied through the general-purpose registers, with the first pointer written back after the instruction. See the [language guide](language.md#built-ins) for operand rules, grouped mnemonics, and immediate payloads.

The `_sub_inst(opcode, a)` intrinsic emits one grouped sub-operation with register `a` bound to the byte at the supplied pointer. The compiler loads the pointed-to byte before the instruction and stores register `a` back afterward, preserving the other register and `c:d` state around address calculation wherever a later instruction can still observe them. Grouped op names include `inc`/`dec`/`adc`/`sbc`, `jmp`/`jz`/`jnz`/`jc`, `rdm`/`wrm`/`pop`/`push`, `in`/`out`, `ldo`/`rnd`/`sdw`/`rbt`, and `ldi`/`adi`; operations without a register operand (`jmp`, `sdw`, and `rbt`) cannot be used by this intrinsic. The CPU encoding and numeric opcode forms are detailed in the [language guide](language.md#built-ins).

## Assembly syntax

The embedded assembler follows the same basic syntax as the upstream [`mupc-asm`](https://github.com/DanielDe8/mupc-asm), with the CPU operation definitions from [`mupc-emu`](https://github.com/danielde8/mupc-emu):

```asm
.entry
    ldi a
    db 65
    out a
    db 0       ; I/O instruction consumes this channel byte
    sdw
```

- Instructions are case-insensitive; registers are `a` through `d`.
- `.label` defines a label; `:label` loads its 16-bit address into `c:d`.
- `db <label` and `db >label` emit the low and high byte of an address; `+N` adds an offset, as in `db <table+3`. This is an extension over `mupc-asm`.
- `db` emits one byte or a quoted byte string; `dw` emits a 16-bit big-endian word; pointer objects in compiler-managed RAM store low byte first, high byte second.
- Numeric values accept decimal, `0x` hexadecimal, and `0b` binary notation.
- `org N` sets one origin offset for labels and references without adding bytes to the flat binary. Load the output at address `N`; a second `org` is an error.
- `;` begins a comment through end of line.

The assembler resolves labels in a two-pass process and rejects undefined or duplicate labels. It allows digits after the first character in labels, unlike upstream `mupc-asm`, whose lexer stops a label before digits. Its assembler escapes are `\n`, `\t`, `\r`, `\b`, `\0`, `\\`, `\'`, and `\"`. The upstream string lexer mishandles escapes: a string beginning with a backslash is rejected, while later backslashes are left undecoded; its character lexer supports only `\n`, `\t`, `\r`, and `\b`. The C++ assembler decodes its listed escapes consistently. It also emits both bytes of `dw`, applies the single `org N` origin to all addresses without padding the flat image, and calculates the high byte of a label reference with a shift by eight bits. The upstream assembler reserves two bytes for `dw` but emits one and computes the high byte by dividing the address high-byte mask by 255. Inline assembly is inserted into generated code and shares the program’s symbol namespace. Source `_origin N;` emits the equivalent `org N` directive and no reset-address jump.
