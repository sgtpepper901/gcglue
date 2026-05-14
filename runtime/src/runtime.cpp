#include "gcglue/runtime.hpp"

#include <iomanip>
#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace gcglue {

namespace {

std::string Hex(std::uint32_t value) {
  std::ostringstream out;
  out << "0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << value;
  return out.str();
}

std::uint32_t AlignUp(std::uint32_t value, std::uint32_t alignment) {
  return (value + alignment - 1) & ~(alignment - 1);
}

std::uint32_t AlignDown(std::uint32_t value, std::uint32_t alignment) {
  return value & ~(alignment - 1);
}

} // namespace

Runtime::Runtime(RuntimeConfig config)
    : config_(config), memory_(config.mem1_size, config.aram_size) {}

void Runtime::RegisterDefaultDevices() {
  mmio_.RegisterDefaultGameCubeDevices();
  Log("registered default GameCube MMIO devices");
}

void Runtime::LoadImage(const ImageDefinition& image) {
  const std::uint32_t mem1_end = kMem1CachedStart + memory_.mem1_size();
  const std::uint32_t bss_end = AlignUp(image.bss_address + image.bss_size, 32);
  const std::uint32_t arena_low = std::max(bss_end, 0x80390000u);
  std::uint32_t arena_high = mem1_end - 0x13A0u;
  std::uint32_t fst_address = 0;
  if (image.fst_bytes != nullptr && image.fst_size != 0) {
    fst_address = AlignDown(arena_high - image.fst_size, 32);
    arena_high = fst_address;
  }
  memory_.Write32(0x8000001Cu, 0xC2339F3Du);
  memory_.Write32(0x80000020u, 0x0D15EA5Eu);
  memory_.Write32(0x80000024u, 0x00000001u);
  memory_.Write32(0x80000028u, memory_.mem1_size());
  memory_.Write32(0x8000002Cu, 0x00000023u);
  memory_.Write32(0x80000030u, arena_low);
  memory_.Write32(0x80000034u, arena_high);
  memory_.Write32(0x80000038u, fst_address);
  memory_.Write32(0x8000003Cu, image.fst_size);
  memory_.Write32(0x80000040u, image.fst_size);
  memory_.Write32(0x80000048u, 0x81340000u);
  memory_.Write32(0x800000ECu, mem1_end);
  memory_.Write32(0x800000F0u, memory_.mem1_size());
  memory_.Write32(0x800000F4u, 0x00000000u);
  memory_.Write32(0x800000F8u, 0x0E7BE2C0u);
  memory_.Write32(0x800000FCu, 0x2B73A840u);
  Log("seeded GameCube low memory arena " + Hex(arena_low) + "-" + Hex(arena_high));

  for (std::size_t i = 0; i < image.section_count; ++i) {
    const auto& section = image.sections[i];
    memory_.WriteBlock(section.address, section.bytes, section.size);
    Log(std::string("loaded ") + section.name + " at " + Hex(section.address));
  }
  if (image.bss_size != 0) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges = {
        {image.bss_address, image.bss_address + image.bss_size}};
    for (std::size_t i = 0; i < image.section_count; ++i) {
      const auto& section = image.sections[i];
      const std::uint32_t section_end = section.address + section.size;
      std::vector<std::pair<std::uint32_t, std::uint32_t>> next;
      for (const auto& range : ranges) {
        const std::uint32_t overlap_start = std::max(range.first, section.address);
        const std::uint32_t overlap_end = std::min(range.second, section_end);
        if (overlap_start >= overlap_end) {
          next.push_back(range);
          continue;
        }
        if (range.first < overlap_start) {
          next.push_back({range.first, overlap_start});
        }
        if (overlap_end < range.second) {
          next.push_back({overlap_end, range.second});
        }
      }
      ranges = std::move(next);
    }
    for (const auto& range : ranges) {
      memory_.Fill(range.first, 0, range.second - range.first);
      Log("zeroed BSS at " + Hex(range.first));
    }
  }
  if (image.fst_bytes != nullptr && image.fst_size != 0) {
    memory_.WriteBlock(fst_address, image.fst_bytes, image.fst_size);
    Log("loaded FST at " + Hex(fst_address));
  }
  if (memory_.ContainsMem1Range(0x80374758u, 4)) {
    memory_.Write32(0x80374758u, 0x80003040u);
    Log("seeded OS exception table pointer");
  }
}

RuntimeProbeResult Runtime::LaunchProbe(const ImageDefinition& image) const {
  bool entry_loaded = memory_.ContainsMem1Range(image.entrypoint, 4);
  bool entry_known = false;
  for (std::size_t i = 0; i < image.function_count; ++i) {
    if (image.functions[i].address == image.entrypoint) {
      entry_known = true;
      break;
    }
  }

  RuntimeProbeResult result;
  result.ok = entry_loaded && entry_known;
  std::ostringstream out;
  if (result.ok) {
    out << "GCGlue runtime probe succeeded: guest image loaded; entrypoint "
        << Hex(image.entrypoint) << "; sections " << image.section_count << "; functions "
        << image.function_count;
  } else {
    out << "GCGlue runtime probe failed: entrypoint_loaded=" << (entry_loaded ? "true" : "false")
        << " entrypoint_known=" << (entry_known ? "true" : "false");
  }
  result.message = out.str();
  return result;
}

void Runtime::Log(std::string event) {
  if (!config_.collect_events) {
    return;
  }
  events_.push_back(std::move(event));
}

} // namespace gcglue
