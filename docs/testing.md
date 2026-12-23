# Testing and upstream emulator

The harness runs compiler-produced images against both the untouched emulator (safe-address smoke only) and a prepared copy of the upstream MuPC operations. `make test-upstream` emits a set of compiler fixture images and runs each through the bounded operations runner and a standalone emulator. The script also accepts a single image path:

```sh
scripts/test-upstream.sh build/example.bin
```

It expects the upstream source at `/tmp/mupc-emu` by default; set `MUPC_EMU_DIR` to another checkout. For the bounded runner, the harness builds `tests/prepare_upstream.cpp`, which edits only a temporary copy of `operations.c` to turn shutdown into an observable flag and, for older upstream sources, to correct address-byte composition; it then links this copy with `tests/upstream.cpp`. The runner bounds the instruction count, captures stdout, and checks expected memory bytes. The suite also builds a standalone emulator from the upstream `main.c` and the temporary `operations.c`. To build that emulator for direct use, run:

```sh
MUPC_EXPECT_OUTPUT=OK scripts/test-upstream.sh build/hello.bin
scripts/test-upstream.sh build/result.bin --expect 0x0200 42
scripts/build-fixed-emu.sh build/mupc-emu-fixed
```

The reusable standalone executable built by `scripts/build-fixed-emu.sh` keeps upstream shutdown behavior. With current upstream sources it is the unmodified emulator; with older ones only 16-bit address composition is corrected. The bounded runner checks expected global bytes; standalone runs compare captured output for every fixture.

The standalone suite runs with `make test` and covers compiler behavior plus assembler encoding and diagnostics. The upstream harness never modifies the supplied source tree. `make probe-upstream-address` runs a small direct probe against unmodified `operations.c` and reports whether it has the signed-address bug described below.

## Upstream address behavior

The upstream emulator stores registers in signed 8-bit objects. Before commit `1908bcf` ("Fix unsigned address formation for jumps and memory access") it combined those bytes after integer promotion, so an address byte with its high bit set sign-extended and produced the wrong 16-bit address: with `c:d = 0x0080`, `sjm_op` set `jump_address = 0xff80`. Current sources form addresses in `address_word()` from unsigned bytes. `tests/prepare_upstream.cpp` accepts both: it casts the bytes to `uint8_t` in older sources and leaves current ones alone. `make probe-upstream-address` prints which behavior a checkout has.

On an emulator with the bug, compiler-generated code misbehaves as soon as a pointer or jump address contains a byte in `0x80..0xff`, so use a current checkout to run programs directly.

Current sources also stop with `STACK UNDERFLOW` and a failure status when the hardware stack is popped while empty or pushed while full, which the harness reports as a failed run. Carry updates still follow the signed formulas listed in [architecture.md](architecture.md#flags-io-randomness-and-stack), so the compiler does not use carry-dependent sequences that rely on ordinary carry and borrow.

## Repository test workflow

Build with `make`; run the compiler and assembler suites with `make test`. The simulator in `tests/test.cpp` can update carry either arithmetically or with the emulator's formulas, and `runCase` runs every program both ways. `tests/codegen_test.cpp` adds operator tables checked against a model of the language, more semantic cases, and a table of size budgets for the examples and a few typical programs; lower a budget when the generated code gets smaller. `make test-upstream` first compiles and runs a minimal `OK` program on the untouched emulator, then runs compiler-generated fixtures against both the bounded operation runner and the standalone emulator with output and selected memory checks. The raw smoke only checks instruction fetch, immediate loads, character output, and shutdown; it uses no RAM references or nonzero load addresses. The fixtures cover preprocessing, output, `_inst` mnemonic and numeric opcodes, `_sub_inst` mnemonic and numeric grouped opcodes, pointer operands and writeback, preservation of the other register, immediate instruction and I/O payloads, conditional, memory, and stack sub-operations, signed division, shifts, comparisons and 16-bit pointers, short-circuit logic, nested loops, pointer/struct strides, recursion, pointer returns and `sizeof`, nonzero `_origin`, diagnostics, and an integrated language program. The bounded runner loads flat images at their recorded origin; the standalone harness prepends a test-only transfer to run nonzero-origin fixtures. To run an individual example against this harness, set `MUPC_EXPECT_OUTPUT` to its expected output. The examples produce `AB6`, `6`, `Hi`, `@`, and `OK` respectively. Preserve compiler-produced assembly (`-S`) for debugging. Include pointer cases with address bytes of `0x80` and above when validating against an emulator.

The source snapshots inspected on 2026-10-10 are fingerprinted in [upstream-sources.sha256](upstream-sources.sha256). Paths in that manifest are relative to `/tmp`; it records the files used, rather than a Git commit.

That snapshot predates the address fix; the harness has since been run against both the parent of `1908bcf` and upstream `f3e5f69`, with 31 compiled images passing in both upstream runners. AddressSanitizer and UndefinedBehaviorSanitizer passed the in-tree suites with leak detection disabled because LeakSanitizer cannot run under this environment's tracing restrictions:

```sh
ASAN_OPTIONS=detect_leaks=0 make -j4 BUILD=build-sanitize \
  CXXFLAGS='-std=c++17 -O1 -g -Wall -Wextra -Wpedantic -fsanitize=address,undefined -fno-omit-frame-pointer' test
```

To run the upstream tests from a Git checkout:

```sh
git clone https://github.com/DanielDe8/mupc-emu.git /tmp/mupc-emu
make test-upstream
```
