#include "gcglue/mmio.hpp"

#include <stdexcept>
#include <utility>

namespace gcglue {

void MmioRegistry::Register(std::string name, std::uint32_t base, std::uint32_t size) {
  for (const auto& device : devices_) {
    if (device.name == name && device.base == base && device.size == size) {
      return;
    }
  }
  devices_.push_back(MmioDevice{std::move(name), base, size, std::vector<std::uint8_t>(size, 0)});
}

void MmioRegistry::RegisterDefaultGameCubeDevices() {
  Register("CP", 0xCC000000u, 0x100u);
  Register("PE", 0xCC001000u, 0x100u);
  Register("PI", 0xCC003000u, 0x100u);
  Register("MI", 0xCC004000u, 0x100u);
  Register("DSP", 0xCC005000u, 0x200u);
  Register("DVD", 0xCC006000u, 0x100u);
  Register("SI", 0xCC006400u, 0x100u);
  Register("EXI", 0xCC006800u, 0x100u);
  Register("AI", 0xCC006C00u, 0x100u);
  Register("VI", 0xCC002000u, 0x100u);
  Register("GX/FIFO", 0xCC008000u, 0x100u);
}

const MmioDevice* MmioRegistry::Find(std::uint32_t address) const {
  for (const auto& device : devices_) {
    std::uint64_t begin = device.base;
    std::uint64_t end = begin + device.size;
    if (address >= begin && address < end) {
      return &device;
    }
  }
  return nullptr;
}

MmioDevice* MmioRegistry::Find(std::uint32_t address) {
  for (auto& device : devices_) {
    std::uint64_t begin = device.base;
    std::uint64_t end = begin + device.size;
    if (address >= begin && address < end) {
      return &device;
    }
  }
  return nullptr;
}

std::uint8_t MmioRegistry::Read8(std::uint32_t address) const {
  const MmioDevice* device = Find(address);
  if (!device) {
    throw std::out_of_range("MMIO read from unregistered device");
  }
  const std::uint32_t offset = address - device->base;
  std::uint8_t value = device->registers[offset];
  if (device->name == "DSP" && offset == 0x04 &&
      (device->registers[0x20] != 0 || device->registers[0x24] != 0 || device->registers[0x28] != 0)) {
    value |= 0x80;
  }
  if (device->name == "DSP" && offset == 0x00) {
    value &= static_cast<std::uint8_t>(~0x80u);
  }
  if (device->name == "DSP" && offset == 0x0B) {
    value |= 0x20;
    value &= static_cast<std::uint8_t>(~0x01u);
  }
  if (device->name == "DSP" && offset == 0x0A) {
    value &= static_cast<std::uint8_t>(~0x06u);
  }
  if (device->name == "DSP" && offset == 0x17) {
    value |= 0x01;
  }
  if (device->name == "CP" && offset == 0x01) {
    value |= 0x0C;
  }
  if (device->name == "PE" && offset == 0x0B) {
    value |= 0x0C;
  }
  if (device->name == "EXI" && (offset % 0x14u) == 0x0Fu) {
    value &= static_cast<std::uint8_t>(~0x01u);
  }
  return value;
}

std::uint16_t MmioRegistry::Read16(std::uint32_t address) const {
  return static_cast<std::uint16_t>((Read8(address) << 8) | Read8(address + 1));
}

std::uint32_t MmioRegistry::Read32(std::uint32_t address) const {
  return (static_cast<std::uint32_t>(Read8(address)) << 24) |
         (static_cast<std::uint32_t>(Read8(address + 1)) << 16) |
         (static_cast<std::uint32_t>(Read8(address + 2)) << 8) |
         static_cast<std::uint32_t>(Read8(address + 3));
}

void MmioRegistry::Write8(std::uint32_t address, std::uint8_t value) {
  MmioDevice* device = Find(address);
  if (!device) {
    throw std::out_of_range("MMIO write to unregistered device");
  }
  device->registers[address - device->base] = value;
}

void MmioRegistry::Write16(std::uint32_t address, std::uint16_t value) {
  Write8(address, static_cast<std::uint8_t>((value >> 8) & 0xFF));
  Write8(address + 1, static_cast<std::uint8_t>(value & 0xFF));
}

void MmioRegistry::Write32(std::uint32_t address, std::uint32_t value) {
  Write8(address, static_cast<std::uint8_t>((value >> 24) & 0xFF));
  Write8(address + 1, static_cast<std::uint8_t>((value >> 16) & 0xFF));
  Write8(address + 2, static_cast<std::uint8_t>((value >> 8) & 0xFF));
  Write8(address + 3, static_cast<std::uint8_t>(value & 0xFF));
}

} // namespace gcglue
