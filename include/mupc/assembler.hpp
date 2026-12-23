#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>
namespace mupc {
struct Image {
  std::vector<uint8_t> bytes;
  std::map<std::string, int> symbols;
  int loadAddress = 0;
};
Image assemble(const std::string &source);
// Bytes the source would occupy. Label references need not resolve.
int assembledSize(const std::string &source);
// Labels a fragment defines and references, and its org if it has one.
struct FragmentInfo {
  std::vector<std::string> defined, referenced;
  std::vector<std::string> mnemonics; // lower case, in order
  int origin = -1;
};
FragmentInfo inspect(const std::string &source);
std::uint8_t encodeInstruction(const std::string &mnemonic, unsigned first,
                               unsigned second);
std::uint8_t encodeSubInstruction(const std::string &mnemonic,
                                  unsigned reg);
} // namespace mupc
