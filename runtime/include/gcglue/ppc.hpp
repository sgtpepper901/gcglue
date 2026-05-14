#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace gcglue {

struct PPCState {
  std::array<std::uint32_t, 32> gpr{};
  std::array<double, 32> fpr{};
  std::array<double, 32> ps1{};
  std::array<std::uint64_t, 32> fpr_bits{};
  std::array<std::uint32_t, 8> gqr{};
  std::uint32_t pc = 0;
  std::uint32_t lr = 0;
  std::uint32_t ctr = 0;
  std::uint32_t cr = 0;
  std::uint32_t xer = 0;
  std::uint32_t msr = 0;
  std::uint32_t srr0 = 0;
  std::uint32_t srr1 = 0;
  std::uint32_t opcode = 0;
  std::uint64_t instructions = 0;
};

struct ExecutionResult {
  bool ok = false;
  bool stopped = false;
  std::uint32_t pc = 0;
  std::uint32_t opcode = 0;
  std::uint64_t instructions = 0;
  std::string reason;
};

} // namespace gcglue
