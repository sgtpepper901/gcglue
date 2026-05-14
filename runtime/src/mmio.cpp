#include "gcglue/mmio.hpp"

#include <stdexcept>
#include <utility>

namespace gcglue {

namespace {

std::uint8_t ReadDevice8(const MmioDevice& device, std::uint32_t offset) {
  std::uint8_t value = device.registers[offset];
  switch (device.kind) {
    case MmioDeviceKind::Dsp:
      if (offset == 0x04 &&
          (device.registers[0x20] != 0 || device.registers[0x24] != 0 ||
           device.registers[0x28] != 0)) {
        value |= 0x80;
      } else if (offset == 0x00) {
        value &= static_cast<std::uint8_t>(~0x80u);
      } else if (offset == 0x0B) {
        value |= 0x20;
        value &= static_cast<std::uint8_t>(~0x01u);
      } else if (offset == 0x0A) {
        value &= static_cast<std::uint8_t>(~0x06u);
      } else if (offset == 0x17) {
        value |= 0x01;
      }
      break;
    case MmioDeviceKind::Cp:
      if (offset == 0x01) {
        value |= 0x0C;
      }
      break;
    case MmioDeviceKind::Pe:
      if (offset == 0x0B) {
        value |= 0x0C;
      }
      break;
    case MmioDeviceKind::Exi:
      if ((offset % 0x14u) == 0x0Fu) {
        value &= static_cast<std::uint8_t>(~0x01u);
      }
      break;
    case MmioDeviceKind::Generic:
      break;
  }
  return value;
}

bool ContainsDeviceRange(const MmioDevice& device, std::uint32_t offset, std::uint32_t size) {
  return static_cast<std::uint64_t>(offset) + size <= device.registers.size();
}

MmioDeviceKind KindForName(const std::string& name) {
  if (name == "CP") {
    return MmioDeviceKind::Cp;
  }
  if (name == "PE") {
    return MmioDeviceKind::Pe;
  }
  if (name == "DSP") {
    return MmioDeviceKind::Dsp;
  }
  if (name == "EXI") {
    return MmioDeviceKind::Exi;
  }
  return MmioDeviceKind::Generic;
}

} // namespace

void MmioRegistry::Register(std::string name, std::uint32_t base, std::uint32_t size) {
  for (const auto& device : devices_) {
    if (device.name == name && device.base == base && device.size == size) {
      return;
    }
  }
  const MmioDeviceKind kind = KindForName(name);
  devices_.push_back(
      MmioDevice{std::move(name), kind, base, size, std::vector<std::uint8_t>(size, 0)});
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
  return ReadDevice8(*device, offset);
}

std::uint16_t MmioRegistry::Read16(std::uint32_t address) const {
  const MmioDevice* device = Find(address);
  if (!device) {
    throw std::out_of_range("MMIO read from unregistered device");
  }
  const std::uint32_t offset = address - device->base;
  if (!ContainsDeviceRange(*device, offset, 2)) {
    throw std::out_of_range("MMIO read from unregistered device");
  }
  return static_cast<std::uint16_t>(
      (static_cast<std::uint16_t>(ReadDevice8(*device, offset)) << 8u) |
      static_cast<std::uint16_t>(ReadDevice8(*device, offset + 1u)));
}

std::uint32_t MmioRegistry::Read32(std::uint32_t address) const {
  const MmioDevice* device = Find(address);
  if (!device) {
    throw std::out_of_range("MMIO read from unregistered device");
  }
  const std::uint32_t offset = address - device->base;
  if (!ContainsDeviceRange(*device, offset, 4)) {
    throw std::out_of_range("MMIO read from unregistered device");
  }
  return (static_cast<std::uint32_t>(ReadDevice8(*device, offset)) << 24u) |
         (static_cast<std::uint32_t>(ReadDevice8(*device, offset + 1u)) << 16u) |
         (static_cast<std::uint32_t>(ReadDevice8(*device, offset + 2u)) << 8u) |
         static_cast<std::uint32_t>(ReadDevice8(*device, offset + 3u));
}

void MmioRegistry::Write8(std::uint32_t address, std::uint8_t value) {
  MmioDevice* device = Find(address);
  if (!device) {
    throw std::out_of_range("MMIO write to unregistered device");
  }
  device->registers[address - device->base] = value;
}

void MmioRegistry::Write16(std::uint32_t address, std::uint16_t value) {
  MmioDevice* device = Find(address);
  if (!device) {
    throw std::out_of_range("MMIO write to unregistered device");
  }
  const std::uint32_t offset = address - device->base;
  if (!ContainsDeviceRange(*device, offset, 2)) {
    throw std::out_of_range("MMIO write to unregistered device");
  }
  device->registers[offset] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
  device->registers[offset + 1u] = static_cast<std::uint8_t>(value & 0xFFu);
}

void MmioRegistry::Write32(std::uint32_t address, std::uint32_t value) {
  MmioDevice* device = Find(address);
  if (!device) {
    throw std::out_of_range("MMIO write to unregistered device");
  }
  const std::uint32_t offset = address - device->base;
  if (!ContainsDeviceRange(*device, offset, 4)) {
    throw std::out_of_range("MMIO write to unregistered device");
  }
  device->registers[offset] = static_cast<std::uint8_t>((value >> 24u) & 0xFFu);
  device->registers[offset + 1u] = static_cast<std::uint8_t>((value >> 16u) & 0xFFu);
  device->registers[offset + 2u] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
  device->registers[offset + 3u] = static_cast<std::uint8_t>(value & 0xFFu);
}

} // namespace gcglue
