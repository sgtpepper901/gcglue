#pragma once

#include <cstddef>
#include <cstdint>

namespace gcglue {

enum class SectionKind : std::uint32_t {
  Text = 1,
  Data = 2,
};

struct ImageSection {
  const char* name;
  SectionKind kind;
  std::uint32_t address;
  std::uint32_t size;
  const std::uint8_t* bytes;
};

struct PPCFunction {
  std::uint32_t address;
  const char* name;
  std::uint32_t flags;
};

struct ImageDefinition {
  const char* name;
  const char* source_path;
  const char* sha256;
  std::uint32_t entrypoint;
  std::uint32_t bss_address;
  std::uint32_t bss_size;
  const ImageSection* sections;
  std::size_t section_count;
  const PPCFunction* functions;
  std::size_t function_count;
  const std::uint8_t* fst_bytes;
  std::uint32_t fst_size;
};

} // namespace gcglue
