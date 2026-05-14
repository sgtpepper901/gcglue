#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace gcglue {

inline constexpr std::uint32_t kMem1CachedStart = 0x80000000u;
inline constexpr std::uint32_t kMem1CachedEnd = 0x81800000u;
inline constexpr std::uint32_t kMem1PhysicalStart = 0x00000000u;
inline constexpr std::uint32_t kMem1PhysicalEnd = 0x01800000u;
inline constexpr std::uint32_t kMem1UncachedStart = 0xC0000000u;
inline constexpr std::uint32_t kMem1UncachedEnd = 0xC1800000u;
inline constexpr std::uint32_t kAramVirtualStart = 0x7E000000u;
inline constexpr std::uint32_t kAramVirtualEnd = 0x7F000000u;
inline constexpr std::uint32_t kDefaultMem1Size = 24u * 1024u * 1024u;
inline constexpr std::uint32_t kDefaultAramSize = 16u * 1024u * 1024u;

class Memory {
 public:
  Memory(std::uint32_t mem1_size = kDefaultMem1Size,
         std::uint32_t aram_size = kDefaultAramSize);

  std::uint32_t mem1_size() const { return static_cast<std::uint32_t>(mem1_.size()); }
  std::uint32_t aram_size() const { return static_cast<std::uint32_t>(aram_.size()); }
  const std::uint8_t* mem1_data() const { return mem1_.data(); }
  std::uint8_t* mutable_mem1_data() { return mem1_.data(); }
  const std::uint8_t* aram_data() const { return aram_.data(); }
  std::uint8_t* mutable_aram_data() { return aram_.data(); }

  std::optional<std::uint32_t> Mem1Offset(std::uint32_t address, std::size_t size = 1) const;
  std::optional<std::uint32_t> AramOffset(std::uint32_t address, std::size_t size = 1) const;
  bool ContainsMem1Range(std::uint32_t address, std::size_t size) const;
  bool ContainsMappedRange(std::uint32_t address, std::size_t size) const;
  void WriteBlock(std::uint32_t address, const std::uint8_t* data, std::size_t size);
  void Fill(std::uint32_t address, std::uint8_t value, std::size_t size);
  std::uint8_t Read8(std::uint32_t address) const;
  std::uint16_t Read16(std::uint32_t address) const;
  std::uint32_t Read32(std::uint32_t address) const;
  std::uint64_t Read64(std::uint32_t address) const;
  bool TryRead8(std::uint32_t address, std::uint8_t& out,
                bool* is_mem1 = nullptr) const;
  bool TryRead16(std::uint32_t address, std::uint16_t& out,
                 bool* is_mem1 = nullptr) const;
  bool TryRead32(std::uint32_t address, std::uint32_t& out,
                 bool* is_mem1 = nullptr) const;
  void Write8(std::uint32_t address, std::uint8_t value);
  void Write16(std::uint32_t address, std::uint16_t value);
  void Write32(std::uint32_t address, std::uint32_t value);
  void Write64(std::uint32_t address, std::uint64_t value);
  bool WriteSnapshot(const std::string& path, std::string* message = nullptr) const;
  bool ReadSnapshot(const std::string& path, std::string* message = nullptr);

 private:
  std::uint8_t& ByteRef(std::uint32_t address);
  const std::uint8_t& ByteRef(std::uint32_t address) const;

  std::vector<std::uint8_t> mem1_;
  std::vector<std::uint8_t> aram_;
};

} // namespace gcglue
