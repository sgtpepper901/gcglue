#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace gcglue {

enum class MmioDeviceKind {
  Generic,
  Cp,
  Pe,
  Dsp,
  Exi,
};

struct MmioDevice {
  std::string name;
  MmioDeviceKind kind = MmioDeviceKind::Generic;
  std::uint32_t base;
  std::uint32_t size;
  std::vector<std::uint8_t> registers;
};

class MmioRegistry {
 public:
  void Register(std::string name, std::uint32_t base, std::uint32_t size);
  void RegisterDefaultGameCubeDevices();
  const MmioDevice* Find(std::uint32_t address) const;
  MmioDevice* Find(std::uint32_t address);
  std::uint8_t Read8(std::uint32_t address) const;
  std::uint16_t Read16(std::uint32_t address) const;
  std::uint32_t Read32(std::uint32_t address) const;
  void Write8(std::uint32_t address, std::uint8_t value);
  void Write16(std::uint32_t address, std::uint16_t value);
  void Write32(std::uint32_t address, std::uint32_t value);
  const std::vector<MmioDevice>& devices() const { return devices_; }

 private:
  std::vector<MmioDevice> devices_;
};

} // namespace gcglue
