#include "gcglue/memory.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace gcglue {

namespace {

constexpr std::array<char, 8> kSnapshotMagic = {'G', 'C', 'G', 'M', 'E', 'M', '1', '\0'};
constexpr std::uint32_t kSnapshotVersion = 1;

std::string RangeMessage(const char* action, std::uint32_t address, std::size_t size) {
  std::ostringstream out;
  out << action << " outside mapped runtime range: address=0x" << std::uppercase << std::hex
      << std::setw(8) << std::setfill('0') << address << " size=0x" << size;
  return out.str();
}

void SetMessage(std::string* message, std::string value) {
  if (message != nullptr) {
    *message = std::move(value);
  }
}

void WriteLe32(std::ostream& out, std::uint32_t value) {
  const char bytes[4] = {
      static_cast<char>(value & 0xFFu),
      static_cast<char>((value >> 8) & 0xFFu),
      static_cast<char>((value >> 16) & 0xFFu),
      static_cast<char>((value >> 24) & 0xFFu),
  };
  out.write(bytes, sizeof(bytes));
}

bool ReadLe32(std::istream& input, std::uint32_t& value) {
  char bytes[4] = {};
  input.read(bytes, sizeof(bytes));
  if (!input) {
    return false;
  }
  value = static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[0])) |
          (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[1])) << 8) |
          (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[2])) << 16) |
          (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[3])) << 24);
  return true;
}

} // namespace

Memory::Memory(std::uint32_t mem1_size, std::uint32_t aram_size)
    : mem1_(mem1_size, 0), aram_(aram_size, 0) {}

std::optional<std::uint32_t> Memory::Mem1Offset(std::uint32_t address, std::size_t size) const {
  std::uint64_t begin = address;
  std::uint64_t end = begin + size;
  if (begin >= kMem1CachedStart && end <= kMem1CachedStart + mem1_.size()) {
    return static_cast<std::uint32_t>(begin - kMem1CachedStart);
  }
  if (begin >= kMem1PhysicalStart && end <= kMem1PhysicalStart + mem1_.size()) {
    return static_cast<std::uint32_t>(begin - kMem1PhysicalStart);
  }
  if (begin >= kMem1UncachedStart && end <= kMem1UncachedStart + mem1_.size()) {
    return static_cast<std::uint32_t>(begin - kMem1UncachedStart);
  }
  return std::nullopt;
}

std::optional<std::uint32_t> Memory::AramOffset(std::uint32_t address, std::size_t size) const {
  std::uint64_t begin = address;
  std::uint64_t end = begin + size;
  if (begin >= kAramVirtualStart && end <= kAramVirtualStart + aram_.size()) {
    return static_cast<std::uint32_t>(begin - kAramVirtualStart);
  }
  return std::nullopt;
}

bool Memory::ContainsMem1Range(std::uint32_t address, std::size_t size) const {
  return Mem1Offset(address, size).has_value();
}

bool Memory::ContainsMappedRange(std::uint32_t address, std::size_t size) const {
  return Mem1Offset(address, size).has_value() || AramOffset(address, size).has_value();
}

void Memory::WriteBlock(std::uint32_t address, const std::uint8_t* data, std::size_t size) {
  auto offset = Mem1Offset(address, size);
  if (!offset) {
    if (auto aram_offset = AramOffset(address, size)) {
      std::copy(data, data + size, aram_.begin() + *aram_offset);
      return;
    }
    throw std::out_of_range(RangeMessage("memory write block", address, size));
  }
  std::copy(data, data + size, mem1_.begin() + *offset);
}

void Memory::Fill(std::uint32_t address, std::uint8_t value, std::size_t size) {
  auto offset = Mem1Offset(address, size);
  if (!offset) {
    if (auto aram_offset = AramOffset(address, size)) {
      std::fill(aram_.begin() + *aram_offset, aram_.begin() + *aram_offset + size, value);
      return;
    }
    throw std::out_of_range(RangeMessage("memory fill", address, size));
  }
  std::fill(mem1_.begin() + *offset, mem1_.begin() + *offset + size, value);
}

std::uint8_t& Memory::ByteRef(std::uint32_t address) {
  auto offset = Mem1Offset(address, 1);
  if (!offset) {
    if (auto aram_offset = AramOffset(address, 1)) {
      return aram_[*aram_offset];
    }
    throw std::out_of_range(RangeMessage("memory byte access", address, 1));
  }
  return mem1_[*offset];
}

const std::uint8_t& Memory::ByteRef(std::uint32_t address) const {
  auto offset = Mem1Offset(address, 1);
  if (!offset) {
    if (auto aram_offset = AramOffset(address, 1)) {
      return aram_[*aram_offset];
    }
    throw std::out_of_range(RangeMessage("memory byte access", address, 1));
  }
  return mem1_[*offset];
}

std::uint8_t Memory::Read8(std::uint32_t address) const {
  return ByteRef(address);
}

std::uint16_t Memory::Read16(std::uint32_t address) const {
  if (auto offset = Mem1Offset(address, 2)) {
    const std::uint8_t* data = mem1_.data() + *offset;
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[0]) << 8u) |
                                      static_cast<std::uint16_t>(data[1]));
  }
  if (auto offset = AramOffset(address, 2)) {
    const std::uint8_t* data = aram_.data() + *offset;
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[0]) << 8u) |
                                      static_cast<std::uint16_t>(data[1]));
  }
  throw std::out_of_range(RangeMessage("memory read16", address, 2));
}

std::uint32_t Memory::Read32(std::uint32_t address) const {
  if (auto offset = Mem1Offset(address, 4)) {
    const std::uint8_t* data = mem1_.data() + *offset;
    return (static_cast<std::uint32_t>(data[0]) << 24u) |
           (static_cast<std::uint32_t>(data[1]) << 16u) |
           (static_cast<std::uint32_t>(data[2]) << 8u) |
           static_cast<std::uint32_t>(data[3]);
  }
  if (auto offset = AramOffset(address, 4)) {
    const std::uint8_t* data = aram_.data() + *offset;
    return (static_cast<std::uint32_t>(data[0]) << 24u) |
           (static_cast<std::uint32_t>(data[1]) << 16u) |
           (static_cast<std::uint32_t>(data[2]) << 8u) |
           static_cast<std::uint32_t>(data[3]);
  }
  throw std::out_of_range(RangeMessage("memory read32", address, 4));
}

std::uint64_t Memory::Read64(std::uint32_t address) const {
  if (auto offset = Mem1Offset(address, 8)) {
    const std::uint8_t* data = mem1_.data() + *offset;
    return (static_cast<std::uint64_t>(data[0]) << 56u) |
           (static_cast<std::uint64_t>(data[1]) << 48u) |
           (static_cast<std::uint64_t>(data[2]) << 40u) |
           (static_cast<std::uint64_t>(data[3]) << 32u) |
           (static_cast<std::uint64_t>(data[4]) << 24u) |
           (static_cast<std::uint64_t>(data[5]) << 16u) |
           (static_cast<std::uint64_t>(data[6]) << 8u) |
           static_cast<std::uint64_t>(data[7]);
  }
  if (auto offset = AramOffset(address, 8)) {
    const std::uint8_t* data = aram_.data() + *offset;
    return (static_cast<std::uint64_t>(data[0]) << 56u) |
           (static_cast<std::uint64_t>(data[1]) << 48u) |
           (static_cast<std::uint64_t>(data[2]) << 40u) |
           (static_cast<std::uint64_t>(data[3]) << 32u) |
           (static_cast<std::uint64_t>(data[4]) << 24u) |
           (static_cast<std::uint64_t>(data[5]) << 16u) |
           (static_cast<std::uint64_t>(data[6]) << 8u) |
           static_cast<std::uint64_t>(data[7]);
  }
  throw std::out_of_range(RangeMessage("memory read64", address, 8));
}

bool Memory::TryRead8(std::uint32_t address, std::uint8_t& out, bool* is_mem1) const {
  if (auto offset = Mem1Offset(address, 1)) {
    out = mem1_[*offset];
    if (is_mem1 != nullptr) {
      *is_mem1 = true;
    }
    return true;
  }
  if (auto offset = AramOffset(address, 1)) {
    out = aram_[*offset];
    if (is_mem1 != nullptr) {
      *is_mem1 = false;
    }
    return true;
  }
  return false;
}

bool Memory::TryRead16(std::uint32_t address, std::uint16_t& out, bool* is_mem1) const {
  if (auto offset = Mem1Offset(address, 2)) {
    const std::uint8_t* data = mem1_.data() + *offset;
    out = static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[0]) << 8u) |
                                     static_cast<std::uint16_t>(data[1]));
    if (is_mem1 != nullptr) {
      *is_mem1 = true;
    }
    return true;
  }
  if (auto offset = AramOffset(address, 2)) {
    const std::uint8_t* data = aram_.data() + *offset;
    out = static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[0]) << 8u) |
                                     static_cast<std::uint16_t>(data[1]));
    if (is_mem1 != nullptr) {
      *is_mem1 = false;
    }
    return true;
  }
  return false;
}

bool Memory::TryRead32(std::uint32_t address, std::uint32_t& out, bool* is_mem1) const {
  if (auto offset = Mem1Offset(address, 4)) {
    const std::uint8_t* data = mem1_.data() + *offset;
    out = (static_cast<std::uint32_t>(data[0]) << 24u) |
          (static_cast<std::uint32_t>(data[1]) << 16u) |
          (static_cast<std::uint32_t>(data[2]) << 8u) |
          static_cast<std::uint32_t>(data[3]);
    if (is_mem1 != nullptr) {
      *is_mem1 = true;
    }
    return true;
  }
  if (auto offset = AramOffset(address, 4)) {
    const std::uint8_t* data = aram_.data() + *offset;
    out = (static_cast<std::uint32_t>(data[0]) << 24u) |
          (static_cast<std::uint32_t>(data[1]) << 16u) |
          (static_cast<std::uint32_t>(data[2]) << 8u) |
          static_cast<std::uint32_t>(data[3]);
    if (is_mem1 != nullptr) {
      *is_mem1 = false;
    }
    return true;
  }
  return false;
}

void Memory::Write8(std::uint32_t address, std::uint8_t value) {
  ByteRef(address) = value;
}

void Memory::Write16(std::uint32_t address, std::uint16_t value) {
  if (auto offset = Mem1Offset(address, 2)) {
    std::uint8_t* data = mem1_.data() + *offset;
    data[0] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
    data[1] = static_cast<std::uint8_t>(value & 0xFFu);
    return;
  }
  if (auto offset = AramOffset(address, 2)) {
    std::uint8_t* data = aram_.data() + *offset;
    data[0] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
    data[1] = static_cast<std::uint8_t>(value & 0xFFu);
    return;
  }
  throw std::out_of_range(RangeMessage("memory write16", address, 2));
}

void Memory::Write32(std::uint32_t address, std::uint32_t value) {
  if (auto offset = Mem1Offset(address, 4)) {
    std::uint8_t* data = mem1_.data() + *offset;
    data[0] = static_cast<std::uint8_t>((value >> 24u) & 0xFFu);
    data[1] = static_cast<std::uint8_t>((value >> 16u) & 0xFFu);
    data[2] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
    data[3] = static_cast<std::uint8_t>(value & 0xFFu);
    return;
  }
  if (auto offset = AramOffset(address, 4)) {
    std::uint8_t* data = aram_.data() + *offset;
    data[0] = static_cast<std::uint8_t>((value >> 24u) & 0xFFu);
    data[1] = static_cast<std::uint8_t>((value >> 16u) & 0xFFu);
    data[2] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
    data[3] = static_cast<std::uint8_t>(value & 0xFFu);
    return;
  }
  throw std::out_of_range(RangeMessage("memory write32", address, 4));
}

void Memory::Write64(std::uint32_t address, std::uint64_t value) {
  if (auto offset = Mem1Offset(address, 8)) {
    std::uint8_t* data = mem1_.data() + *offset;
    data[0] = static_cast<std::uint8_t>((value >> 56u) & 0xFFu);
    data[1] = static_cast<std::uint8_t>((value >> 48u) & 0xFFu);
    data[2] = static_cast<std::uint8_t>((value >> 40u) & 0xFFu);
    data[3] = static_cast<std::uint8_t>((value >> 32u) & 0xFFu);
    data[4] = static_cast<std::uint8_t>((value >> 24u) & 0xFFu);
    data[5] = static_cast<std::uint8_t>((value >> 16u) & 0xFFu);
    data[6] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
    data[7] = static_cast<std::uint8_t>(value & 0xFFu);
    return;
  }
  if (auto offset = AramOffset(address, 8)) {
    std::uint8_t* data = aram_.data() + *offset;
    data[0] = static_cast<std::uint8_t>((value >> 56u) & 0xFFu);
    data[1] = static_cast<std::uint8_t>((value >> 48u) & 0xFFu);
    data[2] = static_cast<std::uint8_t>((value >> 40u) & 0xFFu);
    data[3] = static_cast<std::uint8_t>((value >> 32u) & 0xFFu);
    data[4] = static_cast<std::uint8_t>((value >> 24u) & 0xFFu);
    data[5] = static_cast<std::uint8_t>((value >> 16u) & 0xFFu);
    data[6] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
    data[7] = static_cast<std::uint8_t>(value & 0xFFu);
    return;
  }
  throw std::out_of_range(RangeMessage("memory write64", address, 8));
}

bool Memory::WriteSnapshot(const std::string& path, std::string* message) const {
  std::ofstream output(path, std::ios::binary);
  if (!output) {
    SetMessage(message, "failed to open memory snapshot for write: " + path);
    return false;
  }
  output.write(kSnapshotMagic.data(), static_cast<std::streamsize>(kSnapshotMagic.size()));
  WriteLe32(output, kSnapshotVersion);
  WriteLe32(output, static_cast<std::uint32_t>(mem1_.size()));
  WriteLe32(output, static_cast<std::uint32_t>(aram_.size()));
  WriteLe32(output, 0);
  WriteLe32(output, 0);
  WriteLe32(output, 0);
  if (!mem1_.empty()) {
    output.write(reinterpret_cast<const char*>(mem1_.data()),
                 static_cast<std::streamsize>(mem1_.size()));
  }
  if (!aram_.empty()) {
    output.write(reinterpret_cast<const char*>(aram_.data()),
                 static_cast<std::streamsize>(aram_.size()));
  }
  if (!output) {
    SetMessage(message, "failed to write complete memory snapshot: " + path);
    return false;
  }
  std::ostringstream out;
  out << "wrote memory snapshot " << path << " mem1=" << mem1_.size()
      << " aram=" << aram_.size();
  SetMessage(message, out.str());
  return true;
}

bool Memory::ReadSnapshot(const std::string& path, std::string* message) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    SetMessage(message, "failed to open memory snapshot for read: " + path);
    return false;
  }
  std::array<char, 8> magic = {};
  input.read(magic.data(), static_cast<std::streamsize>(magic.size()));
  if (!input || magic != kSnapshotMagic) {
    SetMessage(message, "invalid memory snapshot magic: " + path);
    return false;
  }
  std::uint32_t version = 0;
  std::uint32_t mem1_size = 0;
  std::uint32_t aram_size = 0;
  std::uint32_t reserved = 0;
  if (!ReadLe32(input, version) || !ReadLe32(input, mem1_size) ||
      !ReadLe32(input, aram_size) || !ReadLe32(input, reserved) ||
      !ReadLe32(input, reserved) || !ReadLe32(input, reserved)) {
    SetMessage(message, "truncated memory snapshot header: " + path);
    return false;
  }
  if (version != kSnapshotVersion) {
    std::ostringstream out;
    out << "unsupported memory snapshot version " << version << ": " << path;
    SetMessage(message, out.str());
    return false;
  }
  std::vector<std::uint8_t> mem1(mem1_size);
  std::vector<std::uint8_t> aram(aram_size);
  if (!mem1.empty()) {
    input.read(reinterpret_cast<char*>(mem1.data()), static_cast<std::streamsize>(mem1.size()));
  }
  if (!aram.empty()) {
    input.read(reinterpret_cast<char*>(aram.data()), static_cast<std::streamsize>(aram.size()));
  }
  if (!input) {
    SetMessage(message, "truncated memory snapshot payload: " + path);
    return false;
  }
  mem1_ = std::move(mem1);
  aram_ = std::move(aram);
  std::ostringstream out;
  out << "loaded memory snapshot " << path << " mem1=" << mem1_.size()
      << " aram=" << aram_.size();
  SetMessage(message, out.str());
  return true;
}

} // namespace gcglue
