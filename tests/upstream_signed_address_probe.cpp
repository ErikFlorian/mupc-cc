/*
 * Probe how the unmodified upstream emulator forms addresses. Build this
 * against mupc-emu's operations.c and headers. For c:d = 0x0080, sources from
 * before the address_word() fix sign-extend the int8_t low byte and store
 * 0xff80 in jump_address instead of 0x0080. Both versions are accepted.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

extern "C" {
#include "main.h"
#include "operations.h"
}

int8_t memory[0x10000];
int8_t registers[4];
int8_t stack[0x10000];
uint16_t pc, sc, jump_address;
bool carry_f, jump_f;

int main(void) {
  registers[2] = 0;
  registers[3] = (int8_t)0x80;
  operations[8](0, 0); /* unconditional SJM/JMP using c:d */
  printf("c:d=0080 produced jump_address=%04x (%s)\n", jump_address,
         jump_address == 0x0080   ? "unsigned, correct"
         : jump_address == 0xff80 ? "signed-address bug"
                                  : "unexpected");
  return jump_address == 0x0080 || jump_address == 0xff80 ? 0 : 1;
}
