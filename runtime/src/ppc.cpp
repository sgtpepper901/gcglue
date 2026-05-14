#include "gcglue/runtime.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <vector>

namespace gcglue {

namespace {

constexpr std::uint32_t kXerCarry = 0x20000000u;
constexpr std::uint32_t kHleCallbackReturnPc = 0x7FFFFF00u;
constexpr float kGxTexCoordClampMax = 0.9999999403953552f;

std::int32_t SignExtend(std::uint32_t value, int bits) {
  const std::uint32_t sign = 1u << (bits - 1);
  return static_cast<std::int32_t>((value ^ sign) - sign);
}

std::uint32_t SprIndex(std::uint32_t word) {
  const std::uint32_t lo = (word >> 16) & 0x1F;
  const std::uint32_t hi = (word >> 11) & 0x1F;
  return (hi << 5) | lo;
}

std::uint32_t Rotl32(std::uint32_t value, std::uint32_t amount) {
  amount &= 31;
  return amount == 0 ? value : (value << amount) | (value >> (32 - amount));
}

std::uint32_t MaskMbMe(std::uint32_t mb, std::uint32_t me) {
  mb &= 31u;
  me &= 31u;
  const std::uint32_t begin_mask = 0xFFFFFFFFu >> mb;
  const std::uint32_t end_mask = 0xFFFFFFFFu << (31u - me);
  return mb <= me ? (begin_mask & end_mask) : (begin_mask | end_mask);
}

void SetCrBit(PPCState& state, std::uint32_t bit, bool value) {
  const std::uint32_t mask = 1u << (31 - bit);
  if (value) {
    state.cr |= mask;
  } else {
    state.cr &= ~mask;
  }
}

bool GetCrBit(const PPCState& state, std::uint32_t bit) {
  return ((state.cr >> (31 - bit)) & 1u) != 0;
}

void SetCrField(PPCState& state, std::uint32_t field, std::int64_t lhs, std::int64_t rhs) {
  const std::uint32_t base = field * 4;
  SetCrBit(state, base + 0, lhs < rhs);
  SetCrBit(state, base + 1, lhs > rhs);
  SetCrBit(state, base + 2, lhs == rhs);
  SetCrBit(state, base + 3, (state.xer & 0x80000000u) != 0);
}

void SetCrFieldUnsigned(PPCState& state, std::uint32_t field, std::uint32_t lhs, std::uint32_t rhs) {
  const std::uint32_t base = field * 4;
  SetCrBit(state, base + 0, lhs < rhs);
  SetCrBit(state, base + 1, lhs > rhs);
  SetCrBit(state, base + 2, lhs == rhs);
  SetCrBit(state, base + 3, (state.xer & 0x80000000u) != 0);
}

void SetCrFieldFloat(PPCState& state, std::uint32_t field, double lhs, double rhs) {
  const std::uint32_t base = field * 4;
  const bool unordered = std::isnan(lhs) || std::isnan(rhs);
  SetCrBit(state, base + 0, !unordered && lhs < rhs);
  SetCrBit(state, base + 1, !unordered && lhs > rhs);
  SetCrBit(state, base + 2, !unordered && lhs == rhs);
  SetCrBit(state, base + 3, unordered);
}

void MaybeSetRc(PPCState& state, std::uint32_t value, bool rc) {
  if (rc) {
    SetCrField(state, 0, static_cast<std::int32_t>(value), 0);
  }
}

bool CarrySet(const PPCState& state) {
  return (state.xer & kXerCarry) != 0;
}

void SetCarry(PPCState& state, bool value) {
  if (value) {
    state.xer |= kXerCarry;
  } else {
    state.xer &= ~kXerCarry;
  }
}

std::string Hex(std::uint32_t value) {
  std::ostringstream out;
  out << "0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << value;
  return out.str();
}

std::string Unsupported(std::uint32_t pc, std::uint32_t opcode, const char* detail) {
  std::ostringstream out;
  out << "unsupported PowerPC instruction at " << Hex(pc) << " opcode=" << Hex(opcode)
      << " (" << detail << ")";
  return out.str();
}

bool WriteRgbPpmFile(const std::string& path, std::uint32_t width,
                     std::uint32_t height,
                     const std::vector<std::uint8_t>& pixels,
                     std::string* error = nullptr) {
  const auto output_path = std::filesystem::path(path);
  if (output_path.has_parent_path()) {
    std::filesystem::create_directories(output_path.parent_path());
  }

  std::FILE* out = std::fopen(path.c_str(), "wb");
  if (out == nullptr) {
    if (error != nullptr) {
      *error = "failed to open PPM output " + path;
    }
    return false;
  }

  char header[64];
  const int header_size =
      std::snprintf(header, sizeof(header), "P6\n%u %u\n255\n", width, height);
  bool ok = header_size > 0 &&
            std::fwrite(header, 1u, static_cast<std::size_t>(header_size), out) ==
                static_cast<std::size_t>(header_size) &&
            std::fwrite(pixels.data(), 1u, pixels.size(), out) == pixels.size();
  if (std::fclose(out) != 0) {
    ok = false;
  }
  if (!ok && error != nullptr) {
    *error = "failed to write PPM output " + path;
  }
  return ok;
}

std::string RegisterSummary(const PPCState& state) {
  std::ostringstream out;
  out << " r0=" << Hex(state.gpr[0])
      << " r1=" << Hex(state.gpr[1])
      << " r3=" << Hex(state.gpr[3])
      << " r4=" << Hex(state.gpr[4])
      << " r5=" << Hex(state.gpr[5])
      << " r13=" << Hex(state.gpr[13])
      << " lr=" << Hex(state.lr)
      << " ctr=" << Hex(state.ctr)
      << " cr=" << Hex(state.cr)
      << " xer=" << Hex(state.xer)
      << " srr0=" << Hex(state.srr0)
      << " srr1=" << Hex(state.srr1);
  return out.str();
}

struct BranchTraceEntry {
  const char* kind = "";
  std::uint32_t from = 0;
  std::uint32_t to = 0;
  std::uint32_t lr = 0;
  std::uint32_t ctr = 0;
};

bool SameBranchTraceEntry(const BranchTraceEntry& lhs, const BranchTraceEntry& rhs) {
  return lhs.from == rhs.from && lhs.to == rhs.to && lhs.lr == rhs.lr &&
         lhs.ctr == rhs.ctr && std::strcmp(lhs.kind, rhs.kind) == 0;
}

std::string BranchSummary(const std::deque<BranchTraceEntry>& branch_trace) {
  if (branch_trace.empty()) {
    return "";
  }
  std::ostringstream out;
  out << " branch_trace=[";
  for (std::size_t i = 0; i < branch_trace.size(); ++i) {
    if (i != 0) {
      out << "; ";
    }
    const BranchTraceEntry& entry = branch_trace[i];
    out << entry.kind << ":" << Hex(entry.from) << "->" << Hex(entry.to)
        << " lr=" << Hex(entry.lr) << " ctr=" << Hex(entry.ctr);
  }
  out << "]";
  return out.str();
}

double DoubleFromBits(std::uint64_t value) {
  double out = 0.0;
  std::memcpy(&out, &value, sizeof(out));
  return out;
}

std::uint64_t BitsFromDouble(double value) {
  std::uint64_t out = 0;
  std::memcpy(&out, &value, sizeof(out));
  return out;
}

float FloatFromBits(std::uint32_t value) {
  float out = 0.0f;
  std::memcpy(&out, &value, sizeof(out));
  return out;
}

std::uint32_t BitsFromFloat(float value) {
  std::uint32_t out = 0;
  std::memcpy(&out, &value, sizeof(out));
  return out;
}

struct GxWireVertex {
  float x = 0.0f;
  float y = 0.0f;
  float z = 0.0f;
  float u = 0.0f;
  float v = 0.0f;
  std::array<float, 8> tex_u{};
  std::array<float, 8> tex_v{};
  std::array<bool, 8> has_texcoord{};
  std::array<std::uint8_t, 8> tex_format{};
  std::array<std::uint8_t, 8> tex_shift{};
  std::array<std::uint8_t, 8> tex_matrix{};
  std::array<bool, 8> has_tex_matrix{};
  float screen_x = 0.0f;
  float screen_y = 0.0f;
  float screen_z = 1.0f;
  float view_x = 0.0f;
  float view_y = 0.0f;
  float view_z = 0.0f;
  float normal_x = 0.0f;
  float normal_y = 0.0f;
  float normal_z = 1.0f;
  float clip_w = 1.0f;
  std::uint32_t position_matrix = 0;
  std::uint8_t r = 255;
  std::uint8_t g = 255;
  std::uint8_t b = 255;
  std::uint8_t a = 255;
  std::uint8_t r1 = 255;
  std::uint8_t g1 = 255;
  std::uint8_t b1 = 255;
  std::uint8_t a1 = 255;
  bool has_uv = false;
  bool has_screen = false;
  bool has_normal = false;
  bool has_color = false;
  bool has_color1 = false;
};

struct GxWireSegment {
  GxWireVertex a;
  GxWireVertex b;
};

struct GxTextureStageInfo {
  std::uint32_t address = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t format = 0;
  std::uint32_t wrap_s = 0;
  std::uint32_t wrap_t = 0;
  std::uint32_t mag_filter = 0;
  std::uint32_t min_filter = 0;
  std::uint32_t mipmap_filter = 0;
  float lod_bias = 0.0f;
  float min_lod = 0.0f;
  float max_lod = 10.0f;
  bool lod_clamp = false;
  bool diag_lod = false;
  std::uint32_t tlut_address = 0;
  std::uint32_t tlut_format = 0;
  std::uint32_t tlut_entries = 0;
  std::uint32_t texcoord = 0;
  std::uint32_t texmap = 0;
  std::uint32_t color_channel = 0;
  bool enabled = false;
  bool has_tlut = false;
};

struct GxTevStageInfo {
  GxTextureStageInfo texture;
  std::uint32_t color_env = 0;
  std::uint32_t alpha_env = 0;
  std::uint32_t ksel = 0;
};

struct GxWireTriangle {
  GxWireVertex a;
  GxWireVertex b;
  GxWireVertex c;
  std::uint32_t color = 0;
  std::uint32_t texture_address = 0;
  std::uint32_t texture_width = 0;
  std::uint32_t texture_height = 0;
  std::uint32_t texture_format = 0;
  std::uint32_t texture_wrap_s = 0;
  std::uint32_t texture_wrap_t = 0;
  std::uint32_t texture_mag_filter = 0;
  std::uint32_t texture_min_filter = 0;
  std::uint32_t texture_mipmap_filter = 0;
  float texture_lod_bias = 0.0f;
  float texture_min_lod = 0.0f;
  float texture_max_lod = 10.0f;
  bool texture_lod_clamp = false;
  bool texture_diag_lod = false;
  std::uint32_t texture_tlut_address = 0;
  std::uint32_t texture_tlut_format = 0;
  std::uint32_t texture_tlut_entries = 0;
  std::uint32_t z_mode = 0xFu;
  std::uint32_t blend_mode = 0x18u;
  std::uint32_t alpha_compare = 0x00FF00FFu;
  std::uint32_t cull_mode = 0;
  bool z_compare_before_tex = false;
  std::uint32_t xf_num_colors = 0;
  std::array<std::uint32_t, 2> xf_ambient{};
  std::array<std::uint32_t, 2> xf_material{};
  std::array<std::uint32_t, 2> xf_color_control{};
  std::array<std::uint32_t, 2> xf_alpha_control{};
  std::uint32_t xf_num_texgens = 0;
  std::array<std::uint32_t, 8> xf_texgen{};
  std::uint32_t xf_matrix_index_a = 0;
  std::uint32_t xf_matrix_index_b = 0;
  std::uint32_t xf_dual_tex = 0;
  std::uint32_t tev_stage_count = 1;
  std::array<GxTevStageInfo, 16> tev_stages{};
  std::array<std::uint32_t, 4> tev_ra{};
  std::array<std::uint32_t, 4> tev_bg{};
  std::array<std::uint32_t, 4> tev_kra{};
  std::array<std::uint32_t, 4> tev_kbg{};
  std::array<std::uint32_t, 8> tev_ksel{};
  bool texture_enabled = false;
  bool texture_has_tlut = false;
  bool scissor_enabled = false;
  int scissor_x0 = 0;
  int scissor_y0 = 0;
  int scissor_x1 = 640;
  int scissor_y1 = 480;
  std::uint32_t fog_param0 = 0;
  std::uint32_t fog_b_magnitude = 0;
  std::uint32_t fog_b_shift = 0;
  std::uint32_t fog_param3 = 0;
  std::uint32_t fog_color = 0;
  std::uint32_t fog_range_base = 0;
  std::array<std::uint32_t, 5> fog_range_k{};
};

struct GxTlutLoadInfo {
  std::uint32_t source_address = 0;
  std::uint32_t tmem_address = 0;
  std::uint32_t byte_count = 0;
  bool valid = false;
};

struct GxRenderEvent {
  enum class Kind {
    Triangle,
    Copy,
  };
  Kind kind = Kind::Triangle;
  std::uint32_t copy_control = 0;
  std::uint32_t copy_src_xy = 0;
  std::uint32_t copy_src_wh = 0;
  std::uint32_t copy_dest = 0;
  std::uint32_t copy_stride = 0;
  std::uint32_t copy_y_scale = 0;
  std::uint32_t clear_ar = 0;
  std::uint32_t clear_gb = 0;
  std::uint32_t clear_z = 0x00FFFFFFu;
  std::uint32_t triangle_index = 0;
};

struct StrikersOverflowFreeBlock {
  std::uint32_t payload = 0;
  std::uint32_t size = 0;
};

struct GxBrightPixelSource {
  std::uint32_t address = 0;
  std::uint32_t format = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t source = 0;
  std::uint32_t tev_stages = 0;
};

struct GxBrightSourceStats {
  GxBrightPixelSource source;
  std::uint32_t count = 0;
  std::uint32_t min_x = std::numeric_limits<std::uint32_t>::max();
  std::uint32_t min_y = std::numeric_limits<std::uint32_t>::max();
  std::uint32_t max_x = 0;
  std::uint32_t max_y = 0;
  float min_u = std::numeric_limits<float>::infinity();
  float max_u = -std::numeric_limits<float>::infinity();
  float min_v = std::numeric_limits<float>::infinity();
  float max_v = -std::numeric_limits<float>::infinity();
  float min_z = std::numeric_limits<float>::infinity();
  float max_z = -std::numeric_limits<float>::infinity();
  float min_lod = std::numeric_limits<float>::infinity();
  float max_lod = -std::numeric_limits<float>::infinity();
  std::uint32_t min_alpha = 255;
  std::uint32_t max_alpha = 0;
  std::uint32_t blend_mode = 0;
  std::uint32_t color_env = 0;
  std::uint32_t alpha_env = 0;
  std::uint32_t color_channel = 0;
  std::uint32_t triangle_id = 0;
  std::uint32_t stage_count = 0;
  std::array<std::uint32_t, 16> stage_color_env{};
  std::array<std::uint32_t, 16> stage_alpha_env{};
  std::array<std::uint32_t, 16> stage_ksel{};
  std::array<std::uint32_t, 16> stage_color_channel{};
  std::array<std::uint32_t, 16> stage_texture_address{};
  std::array<std::uint32_t, 16> stage_texture_format{};
  std::array<std::uint32_t, 16> stage_texture_texmap{};
  std::array<std::uint32_t, 16> stage_texture_texcoord{};
  std::array<std::uint32_t, 16> stage_texture_enabled{};
  std::uint32_t xf_num_colors = 0;
  std::array<std::uint32_t, 2> xf_ambient{};
  std::array<std::uint32_t, 2> xf_material{};
  std::array<std::uint32_t, 2> xf_color_control{};
  std::array<std::uint32_t, 2> xf_alpha_control{};
  std::array<int, 4> k0{};
  std::array<int, 4> min_ras0{255, 255, 255, 255};
  std::array<int, 4> max_ras0{};
  bool has_uv = false;
  bool has_z = false;
  bool has_lod = false;
  bool has_alpha = false;
  bool has_ras0 = false;
  bool has_state = false;
};

std::uint32_t ResolveGxTexcoordIndex(const GxWireTriangle& triangle,
                                     std::uint32_t texcoord) {
  texcoord &= 0x7u;
  if (triangle.xf_num_texgens != 0 && texcoord >= triangle.xf_num_texgens) {
    return 0;
  }
  return texcoord;
}

bool GxTextureUsesLinearFiltering(std::uint32_t mag_filter,
                                  std::uint32_t min_filter) {
  return (mag_filter & 0x1u) != 0 || (min_filter & 0x1u) != 0;
}

struct GxScissorRange {
  int offset = 0;
  int start = 0;
  int end = 0;
};

struct GxScissorRect {
  bool enabled = false;
  int x0 = 0;
  int y0 = 0;
  int x1 = 640;
  int y1 = 480;
};

struct GxScissorRangeList {
  std::array<GxScissorRange, 9> ranges{};
  std::size_t count = 0;
};

GxScissorRangeList ComputeGxScissorRanges(int start, int end,
                                          int offset, int dimension) {
  GxScissorRangeList out;
  for (int extra_offset = -4096; extra_offset <= 4096; extra_offset += 1024) {
    const int effective_offset = offset + extra_offset;
    const int clipped_start = std::clamp(start - effective_offset, 0, dimension);
    const int clipped_end = std::clamp(end - effective_offset + 1, 0, dimension);
    if (clipped_start < clipped_end && out.count < out.ranges.size()) {
      out.ranges[out.count++] =
          GxScissorRange{effective_offset, clipped_start, clipped_end};
    }
  }
  return out;
}

GxScissorRect ComputeGxScissorRect(const std::array<std::uint32_t, 256>& bp_regs,
                                   int width, int height) {
  GxScissorRect out;
  out.x1 = width;
  out.y1 = height;
  const std::uint32_t top_left = bp_regs[0x20];
  const std::uint32_t bottom_right = bp_regs[0x21];
  const std::uint32_t offset = bp_regs[0x59];
  if (top_left == 0 && bottom_right == 0 && offset == 0) {
    return out;
  }
  const int left = static_cast<int>((top_left >> 12) & 0x7FFu);
  const int top = static_cast<int>(top_left & 0x7FFu);
  const int right = static_cast<int>((bottom_right >> 12) & 0x7FFu);
  const int bottom = static_cast<int>(bottom_right & 0x7FFu);
  if (left > right || top > bottom) {
    out.enabled = true;
    out.x1 = 0;
    out.y1 = 0;
    return out;
  }
  const int x_offset = static_cast<int>(offset & 0x1FFu) << 1;
  const int y_offset = static_cast<int>((offset >> 10) & 0x1FFu) << 1;
  const GxScissorRangeList x_ranges =
      ComputeGxScissorRanges(left, right, x_offset, width);
  const GxScissorRangeList y_ranges =
      ComputeGxScissorRanges(top, bottom, y_offset, height);
  int best_area = -1;
  for (std::size_t xi = 0; xi < x_ranges.count; ++xi) {
    const GxScissorRange& x_range = x_ranges.ranges[xi];
    for (std::size_t yi = 0; yi < y_ranges.count; ++yi) {
      const GxScissorRange& y_range = y_ranges.ranges[yi];
      const int area = (x_range.end - x_range.start) * (y_range.end - y_range.start);
      if (area > best_area) {
        best_area = area;
        out.enabled = true;
        out.x0 = x_range.start;
        out.x1 = x_range.end;
        out.y0 = y_range.start;
        out.y1 = y_range.end;
      }
    }
  }
  if (best_area < 0) {
    out.enabled = true;
    out.x1 = 0;
    out.y1 = 0;
  }
  return out;
}

float InterpolateFloat(float av, float bv, float cv,
	                       float w0, float w1, float w2) {
  return av * w0 + bv * w1 + cv * w2;
}

float InterpolatePerspectiveFloat(const GxWireVertex& a, const GxWireVertex& b,
                                  const GxWireVertex& c,
                                  float av, float bv, float cv,
                                  float w0, float w1, float w2) {
  if (a.clip_w <= 0.000001f || b.clip_w <= 0.000001f ||
      c.clip_w <= 0.000001f || !std::isfinite(a.clip_w) ||
      !std::isfinite(b.clip_w) || !std::isfinite(c.clip_w)) {
    return InterpolateFloat(av, bv, cv, w0, w1, w2);
  }
  const float iaw = 1.0f / a.clip_w;
  const float ibw = 1.0f / b.clip_w;
  const float icw = 1.0f / c.clip_w;
  const float denom = iaw * w0 + ibw * w1 + icw * w2;
  if (!std::isfinite(denom) || std::fabs(denom) < 0.000001f) {
    return InterpolateFloat(av, bv, cv, w0, w1, w2);
  }
  return (av * iaw * w0 + bv * ibw * w1 + cv * icw * w2) / denom;
}

std::uint32_t ReadFifoU32(const std::uint8_t* data, std::size_t offset) {
  return (static_cast<std::uint32_t>(data[offset]) << 24) |
         (static_cast<std::uint32_t>(data[offset + 1]) << 16) |
         (static_cast<std::uint32_t>(data[offset + 2]) << 8) |
         static_cast<std::uint32_t>(data[offset + 3]);
}

void AppendFifoU32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFu));
  out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFu));
  out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
  out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
}

struct GxFifoState {
  std::array<std::uint32_t, 256> cp{};
  std::array<bool, 256> has_cp{};
  std::array<std::uint32_t, 256> bp{};
  std::array<bool, 256> has_bp{};
  std::array<std::uint32_t, 0x1100> xf{};
  std::array<bool, 0x1100> has_xf{};
};

std::size_t AppendGxStatePreamble(const GxFifoState& state,
                                  std::vector<std::uint8_t>& out) {
  const std::size_t begin = out.size();
  for (std::size_t reg = 0; reg < state.cp.size(); ++reg) {
    if (!state.has_cp[reg]) {
      continue;
    }
    out.push_back(0x08);
    out.push_back(static_cast<std::uint8_t>(reg));
    AppendFifoU32(out, state.cp[reg]);
  }
  for (std::size_t reg = 0; reg < state.bp.size(); ++reg) {
    if (!state.has_bp[reg]) {
      continue;
    }
    out.push_back(0x61);
    AppendFifoU32(out, (static_cast<std::uint32_t>(reg) << 24) |
                       (state.bp[reg] & 0x00FFFFFFu));
  }
  std::size_t reg = 0;
  while (reg < state.xf.size()) {
    if (!state.has_xf[reg]) {
      ++reg;
      continue;
    }
    const std::size_t start = reg;
    while (reg < state.xf.size() && state.has_xf[reg] && reg - start < 0x10000u) {
      ++reg;
    }
    const std::uint32_t count = static_cast<std::uint32_t>(reg - start);
    out.push_back(0x10);
    AppendFifoU32(out, ((count - 1u) << 16) | static_cast<std::uint32_t>(start));
    for (std::size_t i = start; i < reg; ++i) {
      AppendFifoU32(out, state.xf[i]);
    }
  }
  return out.size() - begin;
}

std::vector<std::uint8_t> GxFifoWithPreamble(const GxFifoState& state,
                                             const std::vector<std::uint8_t>& fifo,
                                             std::uint32_t& preamble_bytes) {
  std::vector<std::uint8_t> out;
  out.reserve(fifo.size() + 32u * 1024u);
  preamble_bytes = static_cast<std::uint32_t>(AppendGxStatePreamble(state, out));
  out.insert(out.end(), fifo.begin(), fifo.end());
  return out;
}

std::uint32_t NormalizeGcAddress(std::uint32_t address) {
  if (address < kMem1CachedEnd - kMem1CachedStart) {
    return kMem1CachedStart + address;
  }
  if (address >= kMem1UncachedStart && address < kMem1UncachedEnd) {
    return kMem1CachedStart + (address - kMem1UncachedStart);
  }
  return address;
}

std::uint32_t Expand3To8(std::uint32_t value) {
  value &= 0x7u;
  return (value << 5) | (value << 2) | (value >> 1);
}

std::uint32_t Expand5To8(std::uint32_t value) {
  value &= 0x1Fu;
  return (value << 3) | (value >> 2);
}

std::uint32_t Expand6To8(std::uint32_t value) {
  value &= 0x3Fu;
  return (value << 2) | (value >> 4);
}

std::uint16_t PackRgb565(std::uint8_t r, std::uint8_t g, std::uint8_t b) {
  return static_cast<std::uint16_t>(((static_cast<std::uint32_t>(r) * 31u / 255u) << 11) |
                                    ((static_cast<std::uint32_t>(g) * 63u / 255u) << 5) |
                                    (static_cast<std::uint32_t>(b) * 31u / 255u));
}

std::uint16_t PackRgb5A3(std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
  if (a >= 224) {
    return static_cast<std::uint16_t>(
        0x8000u | ((static_cast<std::uint32_t>(r) * 31u / 255u) << 10) |
        ((static_cast<std::uint32_t>(g) * 31u / 255u) << 5) |
        (static_cast<std::uint32_t>(b) * 31u / 255u));
  }
  return static_cast<std::uint16_t>(((static_cast<std::uint32_t>(a) * 7u / 255u) << 12) |
                                    ((static_cast<std::uint32_t>(r) >> 4) << 8) |
                                    ((static_cast<std::uint32_t>(g) >> 4) << 4) |
                                    (static_cast<std::uint32_t>(b) >> 4));
}

std::uint8_t GxLuma(std::uint8_t r, std::uint8_t g, std::uint8_t b) {
  return static_cast<std::uint8_t>(
      (77u * static_cast<std::uint32_t>(r) + 150u * static_cast<std::uint32_t>(g) +
       29u * static_cast<std::uint32_t>(b)) >>
      8);
}

std::uint32_t EfbCopyRealFormat(std::uint32_t copy_control) {
  const std::uint32_t target_format = (copy_control >> 3) & 0xFu;
  return target_format / 2u + (target_format & 1u) * 8u;
}

std::uint32_t EfbCopyBaseTextureFormat(std::uint32_t format) {
  switch (format) {
    case 0: // R4
      return 0; // I4
    case 1: // R8_0x1
    case 7: // A8
    case 8: // R8
    case 9: // G8
    case 10: // B8
      return 1; // I8
    case 2: // RA4
      return 2; // IA4
    case 3: // RA8
    case 11: // RG8
    case 12: // GB8
      return 3; // IA8
    case 4:
      return 4; // RGB565
    case 5:
      return 5; // RGB5A3
    case 6:
      return 6; // RGBA8
    case 15:
      return 15; // XFB
    default:
      return 0xFFFFFFFFu;
  }
}

std::uint32_t EfbCopyBlockWidth(std::uint32_t format) {
  switch (format) {
    case 0:
      return 8;
    case 1:
    case 2:
    case 7:
    case 8:
    case 9:
    case 10:
      return 8;
    case 3:
    case 4:
    case 5:
    case 6:
    case 11:
    case 12:
      return 4;
    case 15:
      return 16;
    default:
      return 0;
  }
}

std::uint32_t EfbCopyBlockHeight(std::uint32_t format) {
  switch (format) {
    case 0:
      return 8;
    case 1:
    case 2:
    case 7:
    case 8:
    case 9:
    case 10:
      return 4;
    case 3:
    case 4:
    case 5:
    case 6:
    case 11:
    case 12:
      return 4;
    case 15:
      return 1;
    default:
      return 0;
  }
}

std::uint32_t EfbCopyBlockBytes(std::uint32_t format) {
  return format == 6 ? 64u : 32u;
}

struct GxEfbCopybackResult {
  bool wrote = false;
  bool xfb = false;
  std::uint32_t bytes = 0;
  std::uint32_t format = 0;
  std::uint32_t dest = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t stride = 0;
  std::uint32_t control = 0;
  std::uint32_t src_xy = 0;
  std::uint32_t src_wh = 0;
  std::uint32_t y_scale = 0;
};

GxEfbCopybackResult WriteGxEfbCopyback(const GxRenderEvent& event, Memory& memory,
                                       const std::vector<std::uint8_t>& pixels,
                                       const std::vector<std::uint8_t>& alpha_pixels,
                                       int preview_width, int preview_height) {
  GxEfbCopybackResult result;
  if (preview_width <= 0 || preview_height <= 0 ||
      pixels.size() < static_cast<std::size_t>(preview_width) * preview_height * 3u ||
      alpha_pixels.size() < static_cast<std::size_t>(preview_width) * preview_height) {
    return result;
  }
  const bool copy_to_xfb = (event.copy_control & (1u << 14)) != 0;
  const bool half_scale = (event.copy_control & (1u << 9)) != 0;
  const bool intensity_auto = (event.copy_control & (1u << 15)) != 0 &&
                              (event.copy_control & (1u << 16)) != 0;
  const std::uint32_t format = copy_to_xfb ? 15u : EfbCopyRealFormat(event.copy_control);
  result.control = event.copy_control;
  result.src_xy = event.copy_src_xy;
  result.src_wh = event.copy_src_wh;
  result.y_scale = event.copy_y_scale;
  const std::uint32_t base_format = EfbCopyBaseTextureFormat(format);
  const std::uint32_t block_width = EfbCopyBlockWidth(format);
  const std::uint32_t block_height = EfbCopyBlockHeight(format);
  const std::uint32_t block_bytes = EfbCopyBlockBytes(format);
  if (base_format == 0xFFFFFFFFu || block_width == 0 || block_height == 0) {
    result.format = format;
    return result;
  }

  const std::uint32_t src_x = event.copy_src_xy & 0x3FFu;
  const std::uint32_t src_y = (event.copy_src_xy >> 10) & 0x3FFu;
  std::uint32_t src_w = (event.copy_src_wh & 0x3FFu) + 1u;
  std::uint32_t src_h = ((event.copy_src_wh >> 10) & 0x3FFu) + 1u;
  if (src_x >= static_cast<std::uint32_t>(preview_width) ||
      src_y >= static_cast<std::uint32_t>(preview_height)) {
    result.format = format;
    return result;
  }
  src_w = std::min<std::uint32_t>(src_w, static_cast<std::uint32_t>(preview_width) - src_x);
  src_h = std::min<std::uint32_t>(src_h, static_cast<std::uint32_t>(preview_height) - src_y);
  if (src_w == 0 || src_h == 0) {
    result.format = format;
    return result;
  }

  const std::uint32_t scale = half_scale ? 2u : 1u;
  const std::uint32_t copy_w = std::max<std::uint32_t>(1u, (src_w + scale - 1u) / scale);
  const std::uint32_t copy_h = std::max<std::uint32_t>(1u, (src_h + scale - 1u) / scale);
  const std::uint32_t blocks_x = (copy_w + block_width - 1u) / block_width;
  const std::uint32_t blocks_y = (copy_h + block_height - 1u) / block_height;
  const std::uint32_t bytes_per_row = blocks_x * block_bytes;
  const std::uint32_t dest_stride = (event.copy_stride & 0xFFFFFFu) << 5;
  const std::uint32_t dest = NormalizeGcAddress((event.copy_dest & 0xFFFFFFu) << 5);
  result.dest = dest;
  result.width = copy_w;
  result.height = copy_h;
  result.stride = dest_stride;
  if (dest_stride == 0 || dest_stride < bytes_per_row || blocks_y > 4096u ||
      bytes_per_row > 1024u * 1024u) {
    result.format = format;
    return result;
  }
  const std::uint64_t covered_range =
      static_cast<std::uint64_t>(blocks_y - 1u) * dest_stride + bytes_per_row;
  if (covered_range == 0 || covered_range > 8ull * 1024ull * 1024ull ||
      !memory.ContainsMappedRange(dest, static_cast<std::size_t>(covered_range))) {
    result.format = format;
    return result;
  }

  const auto sample = [&](std::uint32_t x, std::uint32_t y, std::uint8_t& r,
                          std::uint8_t& g, std::uint8_t& b, std::uint8_t& a) {
    const std::uint32_t clamped_x = std::min<std::uint32_t>(x, copy_w - 1u);
    const std::uint32_t clamped_y = std::min<std::uint32_t>(y, copy_h - 1u);
    const std::uint32_t sx = src_x + std::min<std::uint32_t>(src_w - 1u, clamped_x * scale);
    const std::uint32_t sy = src_y + std::min<std::uint32_t>(src_h - 1u, clamped_y * scale);
    const std::size_t offset =
        (static_cast<std::size_t>(sy) * static_cast<std::size_t>(preview_width) + sx) * 3u;
    const std::size_t alpha_offset =
        static_cast<std::size_t>(sy) * static_cast<std::size_t>(preview_width) + sx;
    r = pixels[offset + 0];
    g = pixels[offset + 1];
    b = pixels[offset + 2];
    a = alpha_pixels[alpha_offset];
  };
  const auto store16 = [](std::array<std::uint8_t, 64>& block, std::size_t offset,
                          std::uint16_t value) {
    block[offset + 0] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
    block[offset + 1] = static_cast<std::uint8_t>(value & 0xFFu);
  };
  const auto yuv = [](std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t& y,
                      std::uint8_t& u, std::uint8_t& v) {
    const int yy = ((66 * static_cast<int>(r) + 129 * static_cast<int>(g) +
                     25 * static_cast<int>(b) + 128) >>
                    8) +
                   16;
    const int uu = ((-38 * static_cast<int>(r) - 74 * static_cast<int>(g) +
                     112 * static_cast<int>(b) + 128) >>
                    8) +
                   128;
    const int vv = ((112 * static_cast<int>(r) - 94 * static_cast<int>(g) -
                     18 * static_cast<int>(b) + 128) >>
                    8) +
                   128;
    y = static_cast<std::uint8_t>(std::clamp(yy, 0, 255));
    u = static_cast<std::uint8_t>(std::clamp(uu, 0, 255));
    v = static_cast<std::uint8_t>(std::clamp(vv, 0, 255));
  };

  for (std::uint32_t block_y = 0; block_y < blocks_y; ++block_y) {
    for (std::uint32_t block_x = 0; block_x < blocks_x; ++block_x) {
      std::array<std::uint8_t, 64> block{};
      for (std::uint32_t local_y = 0; local_y < block_height; ++local_y) {
        for (std::uint32_t local_x = 0; local_x < block_width; ++local_x) {
          const std::uint32_t x = block_x * block_width + local_x;
          const std::uint32_t y = block_y * block_height + local_y;
          std::uint8_t r = 0;
          std::uint8_t g = 0;
          std::uint8_t b = 0;
          std::uint8_t a = 255;
          sample(x, y, r, g, b, a);
          const std::uint8_t luma = GxLuma(r, g, b);
          const std::uint8_t intensity = intensity_auto ? luma : r;
          if (base_format == 0) { // I4
            const std::size_t offset = static_cast<std::size_t>(local_y) * 4u + local_x / 2u;
            const std::uint8_t nibble = static_cast<std::uint8_t>(intensity >> 4);
            if ((local_x & 1u) == 0) {
              block[offset] = static_cast<std::uint8_t>((block[offset] & 0x0Fu) | (nibble << 4));
            } else {
              block[offset] = static_cast<std::uint8_t>((block[offset] & 0xF0u) | nibble);
            }
          } else if (base_format == 1) { // I8
            std::uint8_t value = intensity;
            if (format == 7) {
              value = a;
            } else if (format == 9) {
              value = g;
            } else if (format == 10) {
              value = b;
            } else if (intensity_auto) {
              value = luma;
            }
            block[static_cast<std::size_t>(local_y) * 8u + local_x] = value;
          } else if (base_format == 2) { // IA4
            const std::uint8_t value =
                static_cast<std::uint8_t>(((a >> 4) << 4) | (luma >> 4));
            block[static_cast<std::size_t>(local_y) * 8u + local_x] = value;
          } else if (base_format == 3) { // IA8
            const std::size_t offset = static_cast<std::size_t>(local_y) * 8u + local_x * 2u;
            block[offset + 0] = a;
            block[offset + 1] = luma;
          } else if (base_format == 4) { // RGB565
            const std::size_t offset = static_cast<std::size_t>(local_y) * 8u + local_x * 2u;
            store16(block, offset, PackRgb565(r, g, b));
          } else if (base_format == 5) { // RGB5A3
            const std::size_t offset = static_cast<std::size_t>(local_y) * 8u + local_x * 2u;
            store16(block, offset, PackRgb5A3(r, g, b, a));
          } else if (base_format == 6) { // RGBA8
            const std::size_t ar = static_cast<std::size_t>(local_y) * 8u + local_x * 2u;
            const std::size_t gb = 32u + ar;
            block[ar + 0] = a;
            block[ar + 1] = r;
            block[gb + 0] = g;
            block[gb + 1] = b;
          } else if (base_format == 15 && (local_x & 1u) == 0) { // XFB YUYV
            std::uint8_t r1 = r;
            std::uint8_t g1 = g;
            std::uint8_t b1 = b;
            std::uint8_t a1 = a;
            sample(x + 1u, y, r1, g1, b1, a1);
            std::uint8_t y0 = 16;
            std::uint8_t u0 = 128;
            std::uint8_t v0 = 128;
            std::uint8_t y1 = 16;
            std::uint8_t u1 = 128;
            std::uint8_t v1 = 128;
            yuv(r, g, b, y0, u0, v0);
            yuv(r1, g1, b1, y1, u1, v1);
            const std::size_t offset = (local_x / 2u) * 4u;
            block[offset + 0] = y0;
            block[offset + 1] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(u0) + u1) / 2u);
            block[offset + 2] = y1;
            block[offset + 3] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(v0) + v1) / 2u);
          }
        }
      }
      const std::uint32_t block_address = dest + block_y * dest_stride + block_x * block_bytes;
      memory.WriteBlock(block_address, block.data(), block_bytes);
      result.bytes += block_bytes;
    }
  }
  result.wrote = result.bytes != 0;
  result.xfb = copy_to_xfb;
  result.format = format;
  return result;
}

std::uint32_t GxIndexedAttributeBytes(std::uint32_t descriptor) {
  if (descriptor == 2) {
    return 1;
  }
  if (descriptor == 3) {
    return 2;
  }
  return 0;
}

std::uint32_t GxCoordComponentBytes(std::uint32_t format) {
  switch (format) {
    case 0: // u8
    case 1: // s8
      return 1;
    case 2: // u16
    case 3: // s16
      return 2;
    case 4: // f32
      return 4;
    default:
      return 0;
  }
}

std::uint32_t GxColorBytes(std::uint32_t format) {
  switch (format) {
    case 0: // rgb565
    case 3: // rgba4444
      return 2;
    case 1: // rgb888
    case 4: // rgba6666
      return 3;
    case 2: // rgb888x
    case 5: // rgba8888
      return 4;
    default:
      return 0;
  }
}

struct GxVertexLayout {
  std::uint32_t stride = 0;
  std::uint32_t position_matrix_offset = 0;
  bool has_position_matrix = false;
  bool has_position = false;
  std::uint32_t position_offset = 0;
  std::uint32_t position_index_bytes = 0;
  std::uint32_t position_direct_bytes = 0;
  std::uint32_t normal_offset = 0;
  std::uint32_t normal_index_bytes = 0;
  std::uint32_t normal_direct_bytes = 0;
  std::uint32_t color0_offset = 0;
  std::uint32_t color0_index_bytes = 0;
  std::uint32_t color0_direct_bytes = 0;
  std::uint32_t color1_offset = 0;
  std::uint32_t color1_index_bytes = 0;
  std::uint32_t color1_direct_bytes = 0;
  std::array<std::uint32_t, 8> tex_matrix_offset{};
  std::array<bool, 8> has_tex_matrix{};
  std::array<std::uint32_t, 8> tex_offset{};
  std::array<std::uint32_t, 8> tex_index_bytes{};
  std::array<std::uint32_t, 8> tex_direct_bytes{};
};

void AddGxAttribute(GxVertexLayout& layout, std::uint32_t descriptor,
                    std::uint32_t direct_bytes, bool position = false,
                    int texcoord = -1, int color_slot = -1,
                    bool normal = false) {
  if (descriptor == 0) {
    return;
  }
  const std::uint32_t bytes =
      descriptor == 1 ? direct_bytes : GxIndexedAttributeBytes(descriptor);
  if (position) {
    layout.has_position = true;
    layout.position_offset = layout.stride;
    layout.position_index_bytes = descriptor == 1 ? 0 : bytes;
    layout.position_direct_bytes = descriptor == 1 ? direct_bytes : 0;
  }
  if (normal) {
    layout.normal_offset = layout.stride;
    layout.normal_index_bytes = descriptor == 1 ? 0 : bytes;
    layout.normal_direct_bytes = descriptor == 1 ? direct_bytes : 0;
  }
  if (texcoord >= 0 && texcoord < 8) {
    const std::size_t index = static_cast<std::size_t>(texcoord);
    layout.tex_offset[index] = layout.stride;
    layout.tex_index_bytes[index] = descriptor == 1 ? 0 : bytes;
    layout.tex_direct_bytes[index] = descriptor == 1 ? direct_bytes : 0;
  }
  if (color_slot == 0) {
    layout.color0_offset = layout.stride;
    layout.color0_index_bytes = descriptor == 1 ? 0 : bytes;
    layout.color0_direct_bytes = descriptor == 1 ? direct_bytes : 0;
  } else if (color_slot == 1) {
    layout.color1_offset = layout.stride;
    layout.color1_index_bytes = descriptor == 1 ? 0 : bytes;
    layout.color1_direct_bytes = descriptor == 1 ? direct_bytes : 0;
  }
  layout.stride += bytes;
}

GxVertexLayout CurrentGxVertexLayout(const std::array<std::uint32_t, 256>& cp_regs,
                                     std::uint32_t vtxfmt) {
  vtxfmt &= 0x7u;
  const std::uint32_t vcd_lo = cp_regs[0x50 + vtxfmt];
  const std::uint32_t vcd_hi = cp_regs[0x60 + vtxfmt];
  const std::uint32_t vat_a = cp_regs[0x70 + vtxfmt];
  const std::uint32_t vat_b = cp_regs[0x80 + vtxfmt];
  const std::uint32_t vat_c = cp_regs[0x90 + vtxfmt];
  const std::uint32_t pos_bytes = ((vat_a & 1u) != 0 ? 3u : 2u) *
                                  GxCoordComponentBytes((vat_a >> 1) & 0x7u);
  const std::uint32_t normal_components = ((vat_a >> 9) & 1u) != 0 ? 9u : 3u;
  const std::uint32_t normal_bytes = normal_components *
                                     GxCoordComponentBytes((vat_a >> 10) & 0x7u);
  const std::uint32_t color0_bytes = GxColorBytes((vat_a >> 14) & 0x7u);
  const std::uint32_t color1_bytes = GxColorBytes((vat_a >> 18) & 0x7u);
  GxVertexLayout layout;
  if ((vcd_lo & 1u) != 0) {
    layout.position_matrix_offset = layout.stride;
    layout.has_position_matrix = true;
    layout.stride += 1;
  }
  for (std::uint32_t bit = 1; bit <= 8; ++bit) {
    if (((vcd_lo >> bit) & 1u) != 0) {
      const std::uint32_t tex = bit - 1u;
      layout.tex_matrix_offset[tex] = layout.stride;
      layout.has_tex_matrix[tex] = true;
      layout.stride += 1;
    }
  }
  AddGxAttribute(layout, (vcd_lo >> 9) & 0x3u, pos_bytes, true);
  AddGxAttribute(layout, (vcd_lo >> 11) & 0x3u, normal_bytes, false, -1, -1, true);
  AddGxAttribute(layout, (vcd_lo >> 13) & 0x3u, color0_bytes, false, -1, 0);
  AddGxAttribute(layout, (vcd_lo >> 15) & 0x3u, color1_bytes, false, -1, 1);
  for (std::uint32_t tex = 0; tex < 8; ++tex) {
    const std::uint32_t descriptor = (vcd_hi >> (tex * 2)) & 0x3u;
    std::uint32_t count = 0;
    std::uint32_t format = 0;
    if (tex == 0) {
      count = (vat_a >> 21) & 1u;
      format = (vat_a >> 22) & 0x7u;
    } else if (tex <= 3) {
      const std::uint32_t shift = (tex - 1u) * 9u;
      count = (vat_b >> shift) & 1u;
      format = (vat_b >> (shift + 1u)) & 0x7u;
    } else {
      const std::uint32_t shift = (tex - 4u) * 9u;
      count = (vat_c >> shift) & 1u;
      format = (vat_c >> (shift + 1u)) & 0x7u;
    }
    const std::uint32_t tex_bytes = (count != 0 ? 2u : 1u) * GxCoordComponentBytes(format);
    AddGxAttribute(layout, descriptor, tex_bytes, false, static_cast<int>(tex));
  }
  return layout;
}

void UpdateGxStateFromFifo(GxFifoState& state, const std::uint8_t* data,
                           std::size_t size) {
  std::size_t pos = 0;
  while (pos < size) {
    const std::uint8_t opcode = data[pos++];
    if (opcode == 0x00) {
      continue;
    }
    if (opcode == 0x08) {
      if (pos + 5 > size) {
        break;
      }
      const std::uint8_t reg = data[pos++];
      state.cp[reg] = ReadFifoU32(data, pos);
      state.has_cp[reg] = true;
      pos += 4;
      continue;
    }
    if (opcode == 0x10) {
      if (pos + 4 > size) {
        break;
      }
      const std::uint32_t header = ReadFifoU32(data, pos);
      pos += 4;
      const std::uint32_t count = ((header >> 16) & 0xFFFFu) + 1u;
      const std::uint32_t address = header & 0xFFFFu;
      const std::size_t bytes = static_cast<std::size_t>(count) * 4u;
      if (pos + bytes > size) {
        break;
      }
      for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t xf_address = address + i;
        if (xf_address < state.xf.size()) {
          state.xf[xf_address] = ReadFifoU32(data, pos + static_cast<std::size_t>(i) * 4u);
          state.has_xf[xf_address] = true;
        }
      }
      pos += bytes;
      continue;
    }
    if (opcode >= 0x20 && opcode <= 0x3F) {
      if (pos + 4 > size) {
        break;
      }
      pos += 4;
      continue;
    }
    if (opcode == 0x40) {
      if (pos + 8 > size) {
        break;
      }
      pos += 8;
      continue;
    }
    if (opcode == 0x48) {
      if (pos + 2 > size) {
        break;
      }
      pos += 2;
      continue;
    }
    if (opcode == 0x61) {
      if (pos + 4 > size) {
        break;
      }
      const std::uint32_t value = ReadFifoU32(data, pos);
      const std::uint8_t reg = static_cast<std::uint8_t>((value >> 24) & 0xFFu);
      state.bp[reg] = value & 0x00FFFFFFu;
      state.has_bp[reg] = true;
      pos += 4;
      continue;
    }
    const std::uint8_t primitive_opcode = opcode & 0xF8u;
    const std::uint32_t vtxfmt = opcode & 0x7u;
    const bool primitive =
        primitive_opcode == 0x80 || primitive_opcode == 0x90 ||
        primitive_opcode == 0x98 || primitive_opcode == 0xA0 ||
        primitive_opcode == 0xA8 || primitive_opcode == 0xB0 ||
        primitive_opcode == 0xB8;
    if (!primitive || pos + 2 > size) {
      break;
    }
    const std::uint32_t vertex_count =
        (static_cast<std::uint32_t>(data[pos]) << 8) | data[pos + 1];
    pos += 2;
    const GxVertexLayout layout = CurrentGxVertexLayout(state.cp, vtxfmt);
    const std::size_t vertex_bytes =
        static_cast<std::size_t>(layout.stride) * vertex_count;
    if (layout.stride == 0 || pos + vertex_bytes > size) {
      break;
    }
    pos += vertex_bytes;
  }
}

std::uint32_t CountGxPrimitives(const std::vector<std::uint8_t>& fifo) {
  GxFifoState state;
  std::uint32_t primitives = 0;
  const std::uint8_t* data = fifo.data();
  const std::size_t size = fifo.size();
  std::size_t pos = 0;
  while (pos < size) {
    const std::uint8_t opcode = data[pos++];
    if (opcode == 0x00) {
      continue;
    }
    if (opcode == 0x08) {
      if (pos + 5 > size) {
        break;
      }
      const std::uint8_t reg = data[pos++];
      state.cp[reg] = ReadFifoU32(data, pos);
      state.has_cp[reg] = true;
      pos += 4;
      continue;
    }
    if (opcode == 0x10) {
      if (pos + 4 > size) {
        break;
      }
      const std::uint32_t header = ReadFifoU32(data, pos);
      pos += 4;
      const std::uint32_t count = ((header >> 16) & 0xFFFFu) + 1u;
      const std::size_t bytes = static_cast<std::size_t>(count) * 4u;
      if (pos + bytes > size) {
        break;
      }
      pos += bytes;
      continue;
    }
    if (opcode >= 0x20 && opcode <= 0x3F) {
      if (pos + 4 > size) {
        break;
      }
      pos += 4;
      continue;
    }
    if (opcode == 0x40) {
      if (pos + 8 > size) {
        break;
      }
      pos += 8;
      continue;
    }
    if (opcode == 0x48) {
      if (pos + 2 > size) {
        break;
      }
      pos += 2;
      continue;
    }
    if (opcode == 0x61) {
      if (pos + 4 > size) {
        break;
      }
      pos += 4;
      continue;
    }
    const std::uint8_t primitive_opcode = opcode & 0xF8u;
    const std::uint32_t vtxfmt = opcode & 0x7u;
    const bool primitive =
        primitive_opcode == 0x80 || primitive_opcode == 0x90 ||
        primitive_opcode == 0x98 || primitive_opcode == 0xA0 ||
        primitive_opcode == 0xA8 || primitive_opcode == 0xB0 ||
        primitive_opcode == 0xB8;
    if (!primitive || pos + 2 > size) {
      break;
    }
    const std::uint32_t vertex_count =
        (static_cast<std::uint32_t>(data[pos]) << 8) | data[pos + 1];
    pos += 2;
    const GxVertexLayout layout = CurrentGxVertexLayout(state.cp, vtxfmt);
    const std::size_t vertex_bytes =
        static_cast<std::size_t>(layout.stride) * vertex_count;
    if (layout.stride == 0 || !layout.has_position || pos + vertex_bytes > size) {
      break;
    }
    ++primitives;
    pos += vertex_bytes;
  }
  return primitives;
}

bool ReadGxPosition(const Memory& memory, const std::array<std::uint32_t, 256>& cp_regs,
                    std::uint32_t vtxfmt, std::uint32_t index, GxWireVertex& out) {
  const std::uint32_t base = NormalizeGcAddress(cp_regs[0xA0]);
  const std::uint32_t stride = cp_regs[0xB0] == 0 ? 12u : cp_regs[0xB0];
  const std::uint32_t vat_a = cp_regs[0x70 + (vtxfmt & 0x7u)];
  const std::uint32_t count = (vat_a & 1u) != 0 ? 3u : 2u;
  const std::uint32_t format = (vat_a >> 1) & 0x7u;
  const std::uint32_t shift = (vat_a >> 4) & 0x1Fu;
  const std::uint32_t component_bytes = GxCoordComponentBytes(format);
  const std::uint32_t byte_count = count * component_bytes;
  const std::uint32_t address = base + index * stride;
  if (component_bytes == 0 || !memory.ContainsMappedRange(address, byte_count)) {
    return false;
  }
  const auto read_component = [&](std::uint32_t offset) -> float {
    const std::uint32_t component_address = address + offset * component_bytes;
    if (format == 4) {
      return FloatFromBits(memory.Read32(component_address));
    }
    const float scale = static_cast<float>(1u << std::min<std::uint32_t>(shift, 20));
    if (format == 0) {
      return static_cast<float>(memory.Read8(component_address)) / scale;
    }
    if (format == 1) {
      return static_cast<float>(static_cast<std::int8_t>(memory.Read8(component_address))) / scale;
    }
    if (format == 2) {
      return static_cast<float>(memory.Read16(component_address)) / scale;
    }
    return static_cast<float>(static_cast<std::int16_t>(memory.Read16(component_address))) / scale;
  };
  out.x = read_component(0);
  out.y = read_component(1);
  out.z = count == 3 ? read_component(2) : 0.0f;
  return std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.z);
}

bool DecodeGxDirectPosition(const std::array<std::uint32_t, 256>& cp_regs,
                            std::uint32_t vtxfmt, const std::uint8_t* bytes,
                            std::size_t byte_count, GxWireVertex& out) {
  const std::uint32_t vat_a = cp_regs[0x70 + (vtxfmt & 0x7u)];
  const std::uint32_t count = (vat_a & 1u) != 0 ? 3u : 2u;
  const std::uint32_t format = (vat_a >> 1) & 0x7u;
  const std::uint32_t shift = (vat_a >> 4) & 0x1Fu;
  const std::uint32_t component_bytes = GxCoordComponentBytes(format);
  if (component_bytes == 0 || byte_count < count * component_bytes) {
    return false;
  }
  const auto read_component = [&](std::uint32_t offset) -> float {
    const std::uint8_t* component = bytes + offset * component_bytes;
    if (format == 4) {
      const std::uint32_t raw = (static_cast<std::uint32_t>(component[0]) << 24) |
                                (static_cast<std::uint32_t>(component[1]) << 16) |
                                (static_cast<std::uint32_t>(component[2]) << 8) |
                                static_cast<std::uint32_t>(component[3]);
      return FloatFromBits(raw);
    }
    const float scale = static_cast<float>(1u << std::min<std::uint32_t>(shift, 20));
    if (format == 0) {
      return static_cast<float>(component[0]) / scale;
    }
    if (format == 1) {
      return static_cast<float>(static_cast<std::int8_t>(component[0])) / scale;
    }
    const std::uint16_t raw16 =
        static_cast<std::uint16_t>((static_cast<std::uint16_t>(component[0]) << 8) |
                                   component[1]);
    if (format == 2) {
      return static_cast<float>(raw16) / scale;
    }
    return static_cast<float>(static_cast<std::int16_t>(raw16)) / scale;
  };
  out.x = read_component(0);
  out.y = read_component(1);
  out.z = count == 3 ? read_component(2) : 0.0f;
  return std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.z);
}

bool DecodeGxNormal(const std::array<std::uint32_t, 256>& cp_regs,
                    std::uint32_t vtxfmt, const std::uint8_t* bytes,
                    std::size_t byte_count, GxWireVertex& out) {
  const std::uint32_t vat_a = cp_regs[0x70 + (vtxfmt & 0x7u)];
  const std::uint32_t component_count = ((vat_a >> 9) & 1u) != 0 ? 9u : 3u;
  const std::uint32_t format = (vat_a >> 10) & 0x7u;
  const std::uint32_t component_bytes = GxCoordComponentBytes(format);
  if (component_bytes == 0 || byte_count < component_count * component_bytes ||
      component_count < 3u) {
    return false;
  }
  const auto read_component = [&](std::uint32_t offset) -> float {
    const std::uint8_t* component = bytes + offset * component_bytes;
    if (format == 4) {
      const std::uint32_t raw = (static_cast<std::uint32_t>(component[0]) << 24) |
                                (static_cast<std::uint32_t>(component[1]) << 16) |
                                (static_cast<std::uint32_t>(component[2]) << 8) |
                                static_cast<std::uint32_t>(component[3]);
      return FloatFromBits(raw);
    }
    if (format == 0) {
      return (static_cast<float>(component[0]) / 127.5f) - 1.0f;
    }
    if (format == 1) {
      return std::max(-1.0f, static_cast<float>(static_cast<std::int8_t>(component[0])) / 127.0f);
    }
    const std::uint16_t raw16 =
        static_cast<std::uint16_t>((static_cast<std::uint16_t>(component[0]) << 8) |
                                   component[1]);
    if (format == 2) {
      return (static_cast<float>(raw16) / 32767.5f) - 1.0f;
    }
    return std::max(-1.0f, static_cast<float>(static_cast<std::int16_t>(raw16)) / 32767.0f);
  };
  out.normal_x = read_component(0);
  out.normal_y = read_component(1);
  out.normal_z = read_component(2);
  const float length = std::sqrt(out.normal_x * out.normal_x +
                                 out.normal_y * out.normal_y +
                                 out.normal_z * out.normal_z);
  if (!std::isfinite(length) || length <= 0.000001f) {
    return false;
  }
  out.normal_x /= length;
  out.normal_y /= length;
  out.normal_z /= length;
  out.has_normal = true;
  return true;
}

bool ReadGxNormal(const Memory& memory, const std::array<std::uint32_t, 256>& cp_regs,
                  std::uint32_t vtxfmt, std::uint32_t index, GxWireVertex& vertex) {
  const std::uint32_t vat_a = cp_regs[0x70 + (vtxfmt & 0x7u)];
  const std::uint32_t component_count = ((vat_a >> 9) & 1u) != 0 ? 9u : 3u;
  const std::uint32_t format = (vat_a >> 10) & 0x7u;
  const std::uint32_t component_bytes = GxCoordComponentBytes(format);
  const std::uint32_t byte_count = component_count * component_bytes;
  const std::uint32_t base = NormalizeGcAddress(cp_regs[0xA1]);
  const std::uint32_t stride = cp_regs[0xB1] == 0 ? byte_count : cp_regs[0xB1];
  const std::uint32_t address = base + index * stride;
  if (byte_count == 0 || byte_count > 36u ||
      !memory.ContainsMappedRange(address, byte_count)) {
    return false;
  }
  std::array<std::uint8_t, 36> normal_bytes{};
  for (std::uint32_t i = 0; i < byte_count && i < normal_bytes.size(); ++i) {
    normal_bytes[i] = memory.Read8(address + i);
  }
  return DecodeGxNormal(cp_regs, vtxfmt, normal_bytes.data(), byte_count, vertex);
}

void GxTexCoordFormat(const std::array<std::uint32_t, 256>& cp_regs, std::uint32_t vtxfmt,
                      std::uint32_t texcoord, std::uint32_t& count,
                      std::uint32_t& format, std::uint32_t& shift) {
  vtxfmt &= 0x7u;
  texcoord &= 0x7u;
  const std::uint32_t vat_a = cp_regs[0x70 + vtxfmt];
  const std::uint32_t vat_b = cp_regs[0x80 + vtxfmt];
  const std::uint32_t vat_c = cp_regs[0x90 + vtxfmt];
  if (texcoord == 0) {
    count = (vat_a >> 21) & 1u;
    format = (vat_a >> 22) & 0x7u;
    shift = (vat_a >> 25) & 0x1Fu;
  } else if (texcoord <= 3) {
    const std::uint32_t tex_shift = (texcoord - 1u) * 9u;
    count = (vat_b >> tex_shift) & 1u;
    format = (vat_b >> (tex_shift + 1u)) & 0x7u;
    shift = (vat_b >> (tex_shift + 4u)) & 0x1Fu;
  } else {
    const std::uint32_t tex_shift = (texcoord - 4u) * 9u;
    count = (vat_c >> tex_shift) & 1u;
    format = (vat_c >> (tex_shift + 1u)) & 0x7u;
    shift = (vat_c >> (tex_shift + 4u)) & 0x1Fu;
  }
}

bool DecodeGxTexCoord(const std::array<std::uint32_t, 256>& cp_regs,
                      std::uint32_t vtxfmt, std::uint32_t texcoord,
                      const std::uint8_t* bytes, std::size_t byte_count,
                      float& u, float& v) {
  std::uint32_t count = 0;
  std::uint32_t format = 0;
  std::uint32_t shift = 0;
  GxTexCoordFormat(cp_regs, vtxfmt, texcoord, count, format, shift);
  const std::uint32_t components = count != 0 ? 2u : 1u;
  const std::uint32_t component_bytes = GxCoordComponentBytes(format);
  if (component_bytes == 0 || byte_count < components * component_bytes) {
    return false;
  }
  const auto read_component = [&](std::uint32_t component_index) {
    const std::uint8_t* component = bytes + component_index * component_bytes;
    if (format == 4) {
      const std::uint32_t raw = (static_cast<std::uint32_t>(component[0]) << 24) |
                                (static_cast<std::uint32_t>(component[1]) << 16) |
                                (static_cast<std::uint32_t>(component[2]) << 8) |
                                static_cast<std::uint32_t>(component[3]);
      return FloatFromBits(raw);
    }
    const float scale = static_cast<float>(1u << std::min<std::uint32_t>(shift, 20));
    if (format == 0) {
      return static_cast<float>(component[0]) / scale;
    }
    if (format == 1) {
      return static_cast<float>(static_cast<std::int8_t>(component[0])) / scale;
    }
    const std::uint16_t raw16 =
        static_cast<std::uint16_t>((static_cast<std::uint16_t>(component[0]) << 8) |
                                   component[1]);
    if (format == 2) {
      return static_cast<float>(raw16) / scale;
    }
    return static_cast<float>(static_cast<std::int16_t>(raw16)) / scale;
  };
  u = read_component(0);
  v = components == 2 ? read_component(1) : 0.0f;
  return std::isfinite(u) && std::isfinite(v);
}

bool ReadGxTexCoord(const Memory& memory, const std::array<std::uint32_t, 256>& cp_regs,
                    std::uint32_t vtxfmt, std::uint32_t texcoord,
                    std::uint32_t index, float& u, float& v) {
  texcoord &= 0x7u;
  std::uint32_t count = 0;
  std::uint32_t format = 0;
  std::uint32_t shift = 0;
  GxTexCoordFormat(cp_regs, vtxfmt, texcoord, count, format, shift);
  const std::uint32_t component_bytes = GxCoordComponentBytes(format);
  const std::uint32_t byte_count = (count != 0 ? 2u : 1u) * component_bytes;
  const std::uint32_t base = NormalizeGcAddress(cp_regs[0xA4 + texcoord]);
  const std::uint32_t stride = cp_regs[0xB4 + texcoord] == 0 ? byte_count
                                                             : cp_regs[0xB4 + texcoord];
  const std::uint32_t address = base + index * stride;
  if (byte_count == 0 || !memory.ContainsMappedRange(address, byte_count)) {
    return false;
  }
  std::array<std::uint8_t, 8> bytes{};
  for (std::uint32_t i = 0; i < byte_count && i < bytes.size(); ++i) {
    bytes[i] = memory.Read8(address + i);
  }
  return DecodeGxTexCoord(cp_regs, vtxfmt, texcoord, bytes.data(), byte_count, u, v);
}

std::uint32_t ExpandRgb565(std::uint16_t value);

bool DecodeGxColorComponents(std::uint32_t format, const std::uint8_t* bytes,
                             std::uint8_t& r, std::uint8_t& g,
                             std::uint8_t& b, std::uint8_t& a) {
  if (format == 0) { // RGB565
    const std::uint16_t value =
        (static_cast<std::uint16_t>(bytes[0]) << 8) | bytes[1];
    const std::uint32_t color = ExpandRgb565(value);
    r = static_cast<std::uint8_t>((color >> 16) & 0xFFu);
    g = static_cast<std::uint8_t>((color >> 8) & 0xFFu);
    b = static_cast<std::uint8_t>(color & 0xFFu);
    a = 255;
    return true;
  }
  if (format == 1 || format == 2) { // RGB888 / RGB888X
    r = bytes[0];
    g = bytes[1];
    b = bytes[2];
    a = 255;
    return true;
  }
  if (format == 3) { // RGBA4444
    const std::uint16_t value =
        (static_cast<std::uint16_t>(bytes[0]) << 8) | bytes[1];
    r = static_cast<std::uint8_t>(((value >> 12) & 0xFu) * 17u);
    g = static_cast<std::uint8_t>(((value >> 8) & 0xFu) * 17u);
    b = static_cast<std::uint8_t>(((value >> 4) & 0xFu) * 17u);
    a = static_cast<std::uint8_t>((value & 0xFu) * 17u);
    return true;
  }
  if (format == 4) { // RGBA6666
    const std::uint32_t value =
        (static_cast<std::uint32_t>(bytes[0]) << 16) |
        (static_cast<std::uint32_t>(bytes[1]) << 8) | bytes[2];
    r = static_cast<std::uint8_t>(Expand6To8((value >> 18) & 0x3Fu));
    g = static_cast<std::uint8_t>(Expand6To8((value >> 12) & 0x3Fu));
    b = static_cast<std::uint8_t>(Expand6To8((value >> 6) & 0x3Fu));
    a = static_cast<std::uint8_t>(Expand6To8(value & 0x3Fu));
    return true;
  }
  if (format == 5) { // RGBA8888
    r = bytes[0];
    g = bytes[1];
    b = bytes[2];
    a = bytes[3];
    return true;
  }
  return false;
}

bool DecodeGxColor(std::uint32_t format, const std::uint8_t* bytes,
                   GxWireVertex& vertex, std::uint32_t color_slot) {
  std::uint8_t r = 255;
  std::uint8_t g = 255;
  std::uint8_t b = 255;
  std::uint8_t a = 255;
  if (!DecodeGxColorComponents(format, bytes, r, g, b, a)) {
    return false;
  }
  if (color_slot == 1) {
    vertex.r1 = r;
    vertex.g1 = g;
    vertex.b1 = b;
    vertex.a1 = a;
    vertex.has_color1 = true;
  } else {
    vertex.r = r;
    vertex.g = g;
    vertex.b = b;
    vertex.a = a;
    vertex.has_color = true;
  }
  return true;
}

bool ReadGxColor(const Memory& memory, const std::array<std::uint32_t, 256>& cp_regs,
                 std::uint32_t vtxfmt, std::uint32_t index, GxWireVertex& vertex,
                 std::uint32_t color_slot) {
  const std::uint32_t vat_a = cp_regs[0x70 + (vtxfmt & 0x7u)];
  const std::uint32_t slot = color_slot == 1 ? 1u : 0u;
  const std::uint32_t format = (vat_a >> (slot == 0 ? 14 : 18)) & 0x7u;
  const std::uint32_t byte_count = GxColorBytes(format);
  const std::uint32_t base = NormalizeGcAddress(cp_regs[0xA2 + slot]);
  const std::uint32_t stride =
      cp_regs[0xB2 + slot] == 0 ? byte_count : cp_regs[0xB2 + slot];
  const std::uint32_t address = base + index * stride;
  if (byte_count == 0 || !memory.ContainsMappedRange(address, byte_count)) {
    return false;
  }
  std::uint8_t bytes[4] = {0, 0, 0, 255};
  for (std::uint32_t i = 0; i < byte_count && i < 4; ++i) {
    bytes[i] = memory.Read8(address + i);
  }
  return DecodeGxColor(format, bytes, vertex, slot);
}

bool ProjectGxVertex(const std::array<std::uint32_t, 0x1100>& xf_regs,
                     GxWireVertex& vertex) {
  const std::uint32_t base = (vertex.position_matrix & 0x3Fu) * 4u;
  if (base + 11u >= 0x100u) {
    return false;
  }
  const auto xf_float = [&](std::uint32_t address) {
    return FloatFromBits(xf_regs[address]);
  };
  const float m0 = xf_float(base + 0u);
  const float m1 = xf_float(base + 1u);
  const float m2 = xf_float(base + 2u);
  const float m3 = xf_float(base + 3u);
  const float m4 = xf_float(base + 4u);
  const float m5 = xf_float(base + 5u);
  const float m6 = xf_float(base + 6u);
  const float m7 = xf_float(base + 7u);
  const float m8 = xf_float(base + 8u);
  const float m9 = xf_float(base + 9u);
  const float m10 = xf_float(base + 10u);
  const float m11 = xf_float(base + 11u);
  const float vx = m0 * vertex.x + m1 * vertex.y + m2 * vertex.z + m3;
  const float vy = m4 * vertex.x + m5 * vertex.y + m6 * vertex.z + m7;
  const float vz = m8 * vertex.x + m9 * vertex.y + m10 * vertex.z + m11;
  if (!std::isfinite(vx) || !std::isfinite(vy) || !std::isfinite(vz)) {
    return false;
  }
  vertex.view_x = vx;
  vertex.view_y = vy;
  vertex.view_z = vz;
  if (vertex.has_normal) {
    const std::uint32_t normal_base = 0x400u + (vertex.position_matrix & 0x1Fu) * 3u;
    float n0 = m0;
    float n1 = m1;
    float n2 = m2;
    float n3 = m4;
    float n4 = m5;
    float n5 = m6;
    float n6 = m8;
    float n7 = m9;
    float n8 = m10;
    if (normal_base + 8u < xf_regs.size()) {
      const float xf_n0 = xf_float(normal_base + 0u);
      const float xf_n1 = xf_float(normal_base + 1u);
      const float xf_n2 = xf_float(normal_base + 2u);
      const float xf_n3 = xf_float(normal_base + 3u);
      const float xf_n4 = xf_float(normal_base + 4u);
      const float xf_n5 = xf_float(normal_base + 5u);
      const float xf_n6 = xf_float(normal_base + 6u);
      const float xf_n7 = xf_float(normal_base + 7u);
      const float xf_n8 = xf_float(normal_base + 8u);
      const float normal_sum = std::fabs(xf_n0) + std::fabs(xf_n1) + std::fabs(xf_n2) +
                               std::fabs(xf_n3) + std::fabs(xf_n4) + std::fabs(xf_n5) +
                               std::fabs(xf_n6) + std::fabs(xf_n7) + std::fabs(xf_n8);
      if (std::isfinite(normal_sum) && normal_sum > 0.000001f) {
        n0 = xf_n0;
        n1 = xf_n1;
        n2 = xf_n2;
        n3 = xf_n3;
        n4 = xf_n4;
        n5 = xf_n5;
        n6 = xf_n6;
        n7 = xf_n7;
        n8 = xf_n8;
      }
    }
    const float tx = n0 * vertex.normal_x + n1 * vertex.normal_y + n2 * vertex.normal_z;
    const float ty = n3 * vertex.normal_x + n4 * vertex.normal_y + n5 * vertex.normal_z;
    const float tz = n6 * vertex.normal_x + n7 * vertex.normal_y + n8 * vertex.normal_z;
    const float nlen = std::sqrt(tx * tx + ty * ty + tz * tz);
    if (std::isfinite(nlen) && nlen > 0.000001f) {
      vertex.normal_x = tx / nlen;
      vertex.normal_y = ty / nlen;
      vertex.normal_z = tz / nlen;
    }
  }
  const float p0 = xf_float(0x1020u);
  const float p1 = xf_float(0x1021u);
  const float p2 = xf_float(0x1022u);
  const float p3 = xf_float(0x1023u);
  const float p4 = xf_float(0x1024u);
  const float p5 = xf_float(0x1025u);
  const bool orthographic = (xf_regs[0x1026u] & 1u) != 0;
  float clip_x = 0.0f;
  float clip_y = 0.0f;
  float clip_z = 0.0f;
  float clip_w = 1.0f;
  if (orthographic) {
    clip_x = p0 * vx + p1;
    clip_y = p2 * vy + p3;
    clip_z = p4 * vz + p5;
  } else {
    clip_x = p0 * vx + p1 * vz;
    clip_y = p2 * vy + p3 * vz;
    clip_z = p4 * vz + p5;
    clip_w = -vz;
  }
  const float wd = xf_float(0x101Au);
  const float ht = xf_float(0x101Bu);
  const float z_range = xf_float(0x101Cu);
  const float x_orig = xf_float(0x101Du);
  const float y_orig = xf_float(0x101Eu);
  const float far_z = xf_float(0x101Fu);
  if (!std::isfinite(clip_x) || !std::isfinite(clip_y) ||
      !std::isfinite(clip_w) ||
      (!orthographic && clip_w <= 0.000001f) ||
      (orthographic && std::fabs(clip_w) < 0.000001f) ||
      !std::isfinite(wd) || !std::isfinite(ht) ||
      !std::isfinite(z_range) || !std::isfinite(x_orig) ||
      !std::isfinite(y_orig) || !std::isfinite(far_z) ||
      (wd == 0.0f && ht == 0.0f)) {
    return false;
  }
  vertex.clip_w = clip_w;
  vertex.screen_x = (clip_x / clip_w) * wd + x_orig - 342.0f;
  vertex.screen_y = (clip_y / clip_w) * ht + y_orig - 342.0f;
  constexpr float kGxViewportDepthScale = 16777216.0f;
  const float ndc_z = clip_z / clip_w;
  const float viewport_z = (ndc_z * z_range + far_z) / kGxViewportDepthScale;
  vertex.screen_z = std::isfinite(viewport_z)
                        ? std::clamp(viewport_z, 0.0f, 1.0f)
                        : ndc_z;
  vertex.has_screen = std::isfinite(vertex.screen_x) && std::isfinite(vertex.screen_y);
  return vertex.has_screen;
}

std::uint32_t ExpandRgb565(std::uint16_t value) {
  const std::uint32_t r = Expand5To8((value >> 11) & 0x1Fu);
  const std::uint32_t g = Expand6To8((value >> 5) & 0x3Fu);
  const std::uint32_t b = Expand5To8(value & 0x1Fu);
  return (r << 16) | (g << 8) | b;
}

std::uint32_t ExpandRgb5A3(std::uint16_t value) {
  if ((value & 0x8000u) != 0) {
    const std::uint32_t r = Expand5To8((value >> 10) & 0x1Fu);
    const std::uint32_t g = Expand5To8((value >> 5) & 0x1Fu);
    const std::uint32_t b = Expand5To8(value & 0x1Fu);
    return (r << 16) | (g << 8) | b;
  }
  const std::uint32_t r = ((value >> 8) & 0xFu) * 17u;
  const std::uint32_t g = ((value >> 4) & 0xFu) * 17u;
  const std::uint32_t b = (value & 0xFu) * 17u;
  return (r << 16) | (g << 8) | b;
}

std::uint8_t AlphaRgb5A3(std::uint16_t value) {
  if ((value & 0x8000u) != 0) {
    return 255;
  }
  const std::uint32_t alpha = (value >> 12) & 0x7u;
  return static_cast<std::uint8_t>(Expand3To8(alpha));
}

std::uint32_t TiledTextureBlockAddress(std::uint32_t base, std::uint32_t width,
                                       std::uint32_t x, std::uint32_t y,
                                       std::uint32_t block_width,
                                       std::uint32_t block_height,
                                       std::uint32_t block_bytes) {
  const std::uint32_t blocks_w = (width + block_width - 1u) / block_width;
  return base + ((y / block_height) * blocks_w + (x / block_width)) * block_bytes;
}

bool GxTextureBlockLayout(std::uint32_t format, std::uint32_t& block_width,
                          std::uint32_t& block_height,
                          std::uint32_t& block_bytes) {
  switch (format) {
    case 0: // I4
    case 8: // C4
      block_width = 8;
      block_height = 8;
      block_bytes = 32;
      return true;
    case 1: // I8
    case 2: // IA4
    case 9: // C8
      block_width = 8;
      block_height = 4;
      block_bytes = 32;
      return true;
    case 3: // IA8
    case 4: // RGB565
    case 5: // RGB5A3
    case 10: // C14X2
      block_width = 4;
      block_height = 4;
      block_bytes = 32;
      return true;
    case 6: // RGBA8
      block_width = 4;
      block_height = 4;
      block_bytes = 64;
      return true;
    case 14: // CMPR
      block_width = 8;
      block_height = 8;
      block_bytes = 32;
      return true;
    default:
      return false;
  }
}

std::uint32_t GxTextureImageByteSize(std::uint32_t width, std::uint32_t height,
                                     std::uint32_t format) {
  std::uint32_t block_width = 0;
  std::uint32_t block_height = 0;
  std::uint32_t block_bytes = 0;
  if (width == 0 || height == 0 ||
      !GxTextureBlockLayout(format, block_width, block_height, block_bytes)) {
    return 0;
  }
  const std::uint32_t blocks_w = (width + block_width - 1u) / block_width;
  const std::uint32_t blocks_h = (height + block_height - 1u) / block_height;
  return blocks_w * blocks_h * block_bytes;
}

std::uint32_t GxTextureMipAddress(std::uint32_t base, std::uint32_t width,
                                  std::uint32_t height, std::uint32_t format,
                                  std::uint32_t level) {
  std::uint32_t address = base;
  for (std::uint32_t mip = 0; mip < level; ++mip) {
    const std::uint32_t mip_width = std::max<std::uint32_t>(1u, width >> mip);
    const std::uint32_t mip_height = std::max<std::uint32_t>(1u, height >> mip);
    const std::uint32_t size = GxTextureImageByteSize(mip_width, mip_height, format);
    if (size == 0) {
      return base;
    }
    address += size;
  }
  return address;
}

bool SampleCmprTexturePixel(const Memory& memory, std::uint32_t base,
                            std::uint32_t width, std::uint32_t height,
                            std::uint32_t x, std::uint32_t y,
                            std::uint8_t& r, std::uint8_t& g,
                            std::uint8_t& b, std::uint8_t& a) {
  if (width == 0 || height == 0 || x >= width || y >= height) {
    return false;
  }
  const std::uint32_t tiles_w = (width + 7u) / 8u;
  const std::uint32_t tile_x = x / 8u;
  const std::uint32_t tile_y = y / 8u;
  const std::uint32_t sub_x = (x & 4u) != 0 ? 1u : 0u;
  const std::uint32_t sub_y = (y & 4u) != 0 ? 1u : 0u;
  const std::uint32_t sub = sub_y * 2u + sub_x;
  const std::uint32_t block_address = base + ((tile_y * tiles_w + tile_x) * 32u) + sub * 8u;
  std::uint16_t c0 = 0;
  std::uint16_t c1 = 0;
  std::uint32_t indices = 0;
  if (!memory.TryRead16(block_address, c0) ||
      !memory.TryRead16(block_address + 2, c1) ||
      !memory.TryRead32(block_address + 4, indices)) {
    return false;
  }
  const std::uint32_t colors[4] = {
      ExpandRgb565(c0),
      ExpandRgb565(c1),
      0,
      0,
  };
  std::uint32_t palette[4] = {colors[0], colors[1], 0, 0};
  std::uint8_t alpha[4] = {255, 255, 255, 255};
  const auto mix = [](std::uint32_t a, std::uint32_t b, std::uint32_t wa,
                      std::uint32_t wb, std::uint32_t div) {
    const std::uint32_t ar = (a >> 16) & 0xFFu;
    const std::uint32_t ag = (a >> 8) & 0xFFu;
    const std::uint32_t ab = a & 0xFFu;
    const std::uint32_t br = (b >> 16) & 0xFFu;
    const std::uint32_t bg = (b >> 8) & 0xFFu;
    const std::uint32_t bb = b & 0xFFu;
    return (((ar * wa + br * wb) / div) << 16) |
           (((ag * wa + bg * wb) / div) << 8) |
           ((ab * wa + bb * wb) / div);
  };
  const auto dxt_blend = [&](std::uint32_t a, std::uint32_t b) {
    return mix(a, b, 3, 5, 8);
  };
  if (c0 > c1) {
    palette[2] = dxt_blend(palette[1], palette[0]);
    palette[3] = dxt_blend(palette[0], palette[1]);
  } else {
    palette[2] = mix(palette[0], palette[1], 1, 1, 2);
    palette[3] = palette[2];
    alpha[3] = 0;
  }
  const std::uint32_t pixel = ((y & 3u) * 4u) + (x & 3u);
  const std::uint32_t selector = (indices >> (30u - pixel * 2u)) & 0x3u;
  const std::uint32_t color = palette[selector];
  r = static_cast<std::uint8_t>((color >> 16) & 0xFFu);
  g = static_cast<std::uint8_t>((color >> 8) & 0xFFu);
  b = static_cast<std::uint8_t>(color & 0xFFu);
  a = alpha[selector];
  return true;
}

bool SampleTlutEntry(const Memory& memory, std::uint32_t tlut_address,
                     std::uint32_t tlut_format, std::uint32_t tlut_entries,
                     std::uint32_t index, std::uint8_t& r, std::uint8_t& g,
                     std::uint8_t& b, std::uint8_t& a) {
  if (index >= tlut_entries) {
    return false;
  }
  const std::uint32_t offset = tlut_address + index * 2u;
  std::uint16_t value = 0;
  if (!memory.TryRead16(offset, value)) {
    return false;
  }
  const auto set_rgb = [&](std::uint32_t rgb, std::uint8_t alpha = 255) {
    r = static_cast<std::uint8_t>((rgb >> 16) & 0xFFu);
    g = static_cast<std::uint8_t>((rgb >> 8) & 0xFFu);
    b = static_cast<std::uint8_t>(rgb & 0xFFu);
    a = alpha;
    return true;
  };
  if (tlut_format == 0) { // IA8 palette entries are alpha then intensity.
    a = static_cast<std::uint8_t>(value >> 8);
    r = g = b = static_cast<std::uint8_t>(value & 0xFFu);
    return true;
  }
  if (tlut_format == 1) {
    return set_rgb(ExpandRgb565(value));
  }
  if (tlut_format == 2) {
    return set_rgb(ExpandRgb5A3(value), AlphaRgb5A3(value));
  }
  return false;
}

std::uint32_t WrapGxTexturePixel(int coord, std::uint32_t size,
                                 std::uint32_t mode) {
  if (size == 0) {
    return 0;
  }
  if (mode == 1u) { // repeat
    int wrapped = coord % static_cast<int>(size);
    if (wrapped < 0) {
      wrapped += static_cast<int>(size);
    }
    return static_cast<std::uint32_t>(wrapped);
  }
  if (mode == 2u) { // mirror
    const int period = static_cast<int>(size * 2u);
    int mirrored = coord % period;
    if (mirrored < 0) {
      mirrored += period;
    }
    if (mirrored >= static_cast<int>(size)) {
      mirrored = period - 1 - mirrored;
    }
    return static_cast<std::uint32_t>(mirrored);
  }
  return static_cast<std::uint32_t>(
      std::clamp(coord, 0, static_cast<int>(size - 1u)));
}

struct GxTextureSampleKey {
  std::uint32_t base = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t format = 0;
  std::uint32_t x = 0;
  std::uint32_t y = 0;
  std::uint32_t tlut_address = 0;
  std::uint32_t tlut_entries = 0;
  std::uint32_t tlut_state = 0;
};

bool operator==(const GxTextureSampleKey& lhs,
                const GxTextureSampleKey& rhs) {
  return lhs.base == rhs.base && lhs.width == rhs.width &&
         lhs.height == rhs.height && lhs.format == rhs.format &&
         lhs.x == rhs.x && lhs.y == rhs.y &&
         lhs.tlut_address == rhs.tlut_address &&
         lhs.tlut_entries == rhs.tlut_entries &&
         lhs.tlut_state == rhs.tlut_state;
}

struct GxTextureMipKey {
  std::uint32_t base = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t format = 0;
  std::uint32_t level = 0;
};

bool operator==(const GxTextureMipKey& lhs,
                const GxTextureMipKey& rhs) {
  return lhs.base == rhs.base && lhs.width == rhs.width &&
         lhs.height == rhs.height && lhs.format == rhs.format &&
         lhs.level == rhs.level;
}

struct GxCachedTextureSample {
  bool ok = false;
  std::uint8_t r = 0;
  std::uint8_t g = 0;
  std::uint8_t b = 0;
  std::uint8_t a = 255;
};

struct GxResolvedTextureMip {
  bool ok = false;
  std::uint32_t base = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

class GxTextureSampleCache {
 public:
  explicit GxTextureSampleCache(std::size_t entry_count = 1u << 16)
      : entries_(entry_count),
        mip_entries_(std::max<std::size_t>(64u, entry_count / 8u)),
        sample_index_mask_(PowerOfTwoMask(entries_.size())),
        mip_index_mask_(PowerOfTwoMask(mip_entries_.size())) {}

  bool Lookup(const GxTextureSampleKey& key,
              GxCachedTextureSample& sample,
              std::size_t* slot = nullptr) const {
    if (entries_.empty()) {
      return false;
    }
    const std::size_t index = IndexFor(key);
    if (slot != nullptr) {
      *slot = index;
    }
    const GxTextureSampleCacheEntry& entry = entries_[index];
    if (!entry.valid || !(entry.key == key)) {
      return false;
    }
    sample = entry.sample;
    return true;
  }

  void Store(const GxTextureSampleKey& key,
             const GxCachedTextureSample& sample) {
    if (entries_.empty()) {
      return;
    }
    GxTextureSampleCacheEntry& entry = entries_[IndexFor(key)];
    entry.key = key;
    entry.sample = sample;
    entry.valid = true;
  }

  void StoreAtIndex(std::size_t index, const GxTextureSampleKey& key,
                    const GxCachedTextureSample& sample) {
    if (entries_.empty()) {
      return;
    }
    GxTextureSampleCacheEntry& entry = entries_[index];
    entry.key = key;
    entry.sample = sample;
    entry.valid = true;
  }

  bool ResolveMip(const Memory& memory, std::uint32_t base,
                  std::uint32_t width, std::uint32_t height,
                  std::uint32_t format, std::uint32_t requested_level,
                  std::uint32_t& out_base, std::uint32_t& out_width,
                  std::uint32_t& out_height) {
    if (mip_entries_.empty()) {
      return ResolveMipUncached(memory, base, width, height, format,
                                requested_level, out_base, out_width,
                                out_height);
    }
    const GxTextureMipKey key{
        base,
        width,
        height,
        format,
        std::min<std::uint32_t>(requested_level, 10u),
    };
    GxTextureMipCacheEntry& entry = mip_entries_[MipIndexFor(key)];
    if (entry.valid && entry.key == key) {
      if (entry.mip.ok) {
        out_base = entry.mip.base;
        out_width = entry.mip.width;
        out_height = entry.mip.height;
      }
      return entry.mip.ok;
    }
    GxResolvedTextureMip resolved;
    resolved.ok = ResolveMipUncached(memory, base, width, height, format,
                                     key.level, resolved.base, resolved.width,
                                     resolved.height);
    entry.key = key;
    entry.mip = resolved;
    entry.valid = true;
    if (resolved.ok) {
      out_base = resolved.base;
      out_width = resolved.width;
      out_height = resolved.height;
    }
    return resolved.ok;
  }

 private:
  struct GxTextureSampleCacheEntry {
    GxTextureSampleKey key;
    GxCachedTextureSample sample;
    bool valid = false;
  };

  struct GxTextureMipCacheEntry {
    GxTextureMipKey key;
    GxResolvedTextureMip mip;
    bool valid = false;
  };

  static std::size_t PowerOfTwoMask(std::size_t size) {
    return size != 0 && (size & (size - 1u)) == 0 ? size - 1u : 0u;
  }

  static std::uint64_t Hash(const GxTextureSampleKey& key) {
    std::uint64_t hash = 1469598103934665603ull;
    const auto mix = [&](std::uint32_t value) {
      hash ^= value;
      hash *= 1099511628211ull;
    };
    mix(key.base);
    mix(key.width);
    mix(key.height);
    mix(key.format);
    mix(key.x);
    mix(key.y);
    mix(key.tlut_address);
    mix(key.tlut_entries);
    mix(key.tlut_state);
    return hash;
  }

  static std::uint64_t Hash(const GxTextureMipKey& key) {
    std::uint64_t hash = 1469598103934665603ull;
    const auto mix = [&](std::uint32_t value) {
      hash ^= value;
      hash *= 1099511628211ull;
    };
    mix(key.base);
    mix(key.width);
    mix(key.height);
    mix(key.format);
    mix(key.level);
    return hash;
  }

  std::size_t IndexFor(const GxTextureSampleKey& key) const {
    const std::uint64_t hash = Hash(key);
    if (sample_index_mask_ != 0u) {
      return static_cast<std::size_t>(hash) & sample_index_mask_;
    }
    return static_cast<std::size_t>(hash % entries_.size());
  }

  std::size_t MipIndexFor(const GxTextureMipKey& key) const {
    const std::uint64_t hash = Hash(key);
    if (mip_index_mask_ != 0u) {
      return static_cast<std::size_t>(hash) & mip_index_mask_;
    }
    return static_cast<std::size_t>(hash % mip_entries_.size());
  }

  static bool ResolveMipUncached(const Memory& memory, std::uint32_t base,
                                 std::uint32_t width, std::uint32_t height,
                                 std::uint32_t format,
                                 std::uint32_t requested_level,
                                 std::uint32_t& out_base,
                                 std::uint32_t& out_width,
                                 std::uint32_t& out_height) {
    std::uint32_t level = std::min<std::uint32_t>(requested_level, 10u);
    while (true) {
      const std::uint32_t candidate_width =
          std::max<std::uint32_t>(1u, width >> level);
      const std::uint32_t candidate_height =
          std::max<std::uint32_t>(1u, height >> level);
      const std::uint32_t candidate_base =
          GxTextureMipAddress(base, width, height, format, level);
      const std::uint32_t level_size =
          GxTextureImageByteSize(candidate_width, candidate_height, format);
      if (level_size != 0 && memory.ContainsMappedRange(candidate_base, level_size)) {
        out_base = candidate_base;
        out_width = candidate_width;
        out_height = candidate_height;
        return true;
      }
      if (level == 0) {
        return false;
      }
      --level;
    }
  }

  std::vector<GxTextureSampleCacheEntry> entries_;
  std::vector<GxTextureMipCacheEntry> mip_entries_;
  std::size_t sample_index_mask_ = 0;
  std::size_t mip_index_mask_ = 0;
};

bool SampleGxTexturePixel(const Memory& memory, std::uint32_t base,
                          std::uint32_t width, std::uint32_t height,
                          std::uint32_t format, std::uint32_t x,
                          std::uint32_t y, std::uint8_t& r,
                          std::uint8_t& g, std::uint8_t& b,
                          std::uint8_t& a, std::uint32_t tlut_address = 0,
                          std::uint32_t tlut_format = 0,
                          std::uint32_t tlut_entries = 0,
                          bool has_tlut = false) {
  if (width == 0 || height == 0 || x >= width || y >= height) {
    return false;
  }
  if (format == 14) {
    return SampleCmprTexturePixel(memory, base, width, height, x, y, r, g, b, a);
  }
  const auto set_gray = [&](std::uint8_t intensity, std::uint8_t alpha) {
    r = intensity;
    g = intensity;
    b = intensity;
    a = alpha;
    return true;
  };
  const auto set_rgb = [&](std::uint32_t rgb, std::uint8_t alpha = 255) {
    r = static_cast<std::uint8_t>((rgb >> 16) & 0xFFu);
    g = static_cast<std::uint8_t>((rgb >> 8) & 0xFFu);
    b = static_cast<std::uint8_t>(rgb & 0xFFu);
    a = alpha;
    return true;
  };
  if (format == 0 || format == 8) { // I4 / C4 without TLUT: grayscale/index preview.
    const std::uint32_t block =
        TiledTextureBlockAddress(base, width, x, y, 8, 8, 32);
    const std::uint32_t offset = block + (y & 7u) * 4u + ((x & 7u) >> 1);
    std::uint8_t value = 0;
    if (!memory.TryRead8(offset, value)) {
      return false;
    }
    const std::uint8_t nibble = (x & 1u) == 0 ? value >> 4 : value & 0x0Fu;
    if (format == 8 && has_tlut &&
        SampleTlutEntry(memory, tlut_address, tlut_format, tlut_entries,
                        nibble, r, g, b, a)) {
      return true;
    }
    const std::uint8_t intensity = static_cast<std::uint8_t>(nibble * 17u);
    return set_gray(intensity, format == 8 ? 255 : intensity);
  }
  if (format == 1 || format == 9) { // I8 / C8 without TLUT: grayscale/index preview.
    const std::uint32_t block =
        TiledTextureBlockAddress(base, width, x, y, 8, 4, 32);
    const std::uint32_t offset = block + (y & 3u) * 8u + (x & 7u);
    std::uint8_t intensity = 0;
    if (!memory.TryRead8(offset, intensity)) {
      return false;
    }
    if (format == 9 && has_tlut &&
        SampleTlutEntry(memory, tlut_address, tlut_format, tlut_entries,
                        intensity, r, g, b, a)) {
      return true;
    }
    return set_gray(intensity, format == 9 ? 255 : intensity);
  }
  if (format == 10) { // C14X2 palette-indexed texture.
    const std::uint32_t block =
        TiledTextureBlockAddress(base, width, x, y, 4, 4, 32);
    const std::uint32_t offset = block + (((y & 3u) * 4u) + (x & 3u)) * 2u;
    std::uint16_t index_value = 0;
    if (!memory.TryRead16(offset, index_value)) {
      return false;
    }
    const std::uint32_t index = index_value & 0x3FFFu;
    if (has_tlut &&
        SampleTlutEntry(memory, tlut_address, tlut_format, tlut_entries,
                        index, r, g, b, a)) {
      return true;
    }
    const std::uint8_t intensity = static_cast<std::uint8_t>(index & 0xFFu);
    return set_gray(intensity, 255);
  }
  if (format == 2) { // IA4
    const std::uint32_t block =
        TiledTextureBlockAddress(base, width, x, y, 8, 4, 32);
    const std::uint32_t offset = block + (y & 3u) * 8u + (x & 7u);
    std::uint8_t value = 0;
    if (!memory.TryRead8(offset, value)) {
      return false;
    }
    a = static_cast<std::uint8_t>((value >> 4) * 17u);
    r = g = b = static_cast<std::uint8_t>((value & 0x0Fu) * 17u);
    return true;
  }
  if (format == 3) { // IA8
    const std::uint32_t block =
        TiledTextureBlockAddress(base, width, x, y, 4, 4, 32);
    const std::uint32_t offset = block + (y & 3u) * 8u + (x & 3u) * 2u;
    std::uint16_t value = 0;
    if (!memory.TryRead16(offset, value)) {
      return false;
    }
    a = static_cast<std::uint8_t>(value >> 8);
    r = g = b = static_cast<std::uint8_t>(value & 0xFFu);
    return true;
  }
  if (format == 4 || format == 5) { // RGB565 / RGB5A3
    const std::uint32_t block =
        TiledTextureBlockAddress(base, width, x, y, 4, 4, 32);
    const std::uint32_t offset = block + (y & 3u) * 8u + (x & 3u) * 2u;
    std::uint16_t value = 0;
    if (!memory.TryRead16(offset, value)) {
      return false;
    }
    return set_rgb(format == 4 ? ExpandRgb565(value) : ExpandRgb5A3(value),
                   format == 4 ? 255 : AlphaRgb5A3(value));
  }
  if (format == 6) { // RGBA8 stores 4x4 tiles as AR bytes, then GB bytes.
    const std::uint32_t block =
        TiledTextureBlockAddress(base, width, x, y, 4, 4, 64);
    const std::uint32_t ar = block + (y & 3u) * 8u + (x & 3u) * 2u;
    const std::uint32_t gb = block + 32u + (y & 3u) * 8u + (x & 3u) * 2u;
    std::uint16_t ar_pair = 0;
    std::uint16_t gb_pair = 0;
    if (!memory.TryRead16(ar, ar_pair) || !memory.TryRead16(gb, gb_pair)) {
      return false;
    }
    a = static_cast<std::uint8_t>(ar_pair >> 8);
    r = static_cast<std::uint8_t>(ar_pair & 0xFFu);
    g = static_cast<std::uint8_t>(gb_pair >> 8);
    b = static_cast<std::uint8_t>(gb_pair & 0xFFu);
    return true;
  }
  return false;
}

bool SampleGxTexturePixelCached(const Memory& memory, std::uint32_t base,
                                std::uint32_t width, std::uint32_t height,
                                std::uint32_t format, std::uint32_t x,
                                std::uint32_t y, std::uint8_t& r,
                                std::uint8_t& g, std::uint8_t& b,
                                std::uint8_t& a,
                                std::uint32_t tlut_address = 0,
                                std::uint32_t tlut_format = 0,
                                std::uint32_t tlut_entries = 0,
                                bool has_tlut = false,
                                GxTextureSampleCache* cache = nullptr) {
  if (cache == nullptr) {
    return SampleGxTexturePixel(memory, base, width, height, format, x, y,
                                r, g, b, a, tlut_address, tlut_format,
                                tlut_entries, has_tlut);
  }
  const GxTextureSampleKey key{
      base,
      width,
      height,
      format,
      x,
      y,
      tlut_address,
      tlut_entries,
      (tlut_format & 0xFFFFu) | (has_tlut ? 0x80000000u : 0u),
  };
  GxCachedTextureSample sample;
  std::size_t slot = 0;
  if (cache->Lookup(key, sample, &slot)) {
    if (sample.ok) {
      r = sample.r;
      g = sample.g;
      b = sample.b;
      a = sample.a;
    }
    return sample.ok;
  }
  sample.ok = SampleGxTexturePixel(memory, base, width, height, format, x, y,
                                   sample.r, sample.g, sample.b, sample.a,
                                   tlut_address, tlut_format, tlut_entries,
                                   has_tlut);
  cache->StoreAtIndex(slot, key, sample);
  if (sample.ok) {
    r = sample.r;
    g = sample.g;
    b = sample.b;
    a = sample.a;
  }
  return sample.ok;
}

bool SampleGxTexture(const Memory& memory, std::uint32_t base, std::uint32_t width,
                     std::uint32_t height, std::uint32_t format,
                     std::uint32_t wrap_s, std::uint32_t wrap_t, float u, float v,
                     std::uint8_t& r, std::uint8_t& g, std::uint8_t& b,
                     std::uint8_t& a, std::uint32_t tlut_address = 0,
                     std::uint32_t tlut_format = 0,
                     std::uint32_t tlut_entries = 0,
                     bool has_tlut = false,
                     GxTextureSampleCache* cache = nullptr) {
  if (width == 0 || height == 0) {
    return false;
  }
  const auto wrap_coord = [](float value, std::uint32_t mode) {
    if (mode == 1u) { // repeat
      return value - std::floor(value);
    }
    if (mode == 2u) { // mirror
      float repeated = std::fmod(value, 2.0f);
      if (repeated < 0.0f) {
        repeated += 2.0f;
      }
      return repeated <= 1.0f ? repeated : 2.0f - repeated;
    }
    return std::clamp(value, 0.0f, kGxTexCoordClampMax);
  };
  u = wrap_coord(u, wrap_s & 3u);
  v = wrap_coord(v, wrap_t & 3u);
  const std::uint32_t x =
      std::min<std::uint32_t>(static_cast<std::uint32_t>(u * width), width - 1);
  const std::uint32_t y =
      std::min<std::uint32_t>(static_cast<std::uint32_t>(v * height), height - 1);
  return SampleGxTexturePixelCached(memory, base, width, height, format, x, y,
                                    r, g, b, a, tlut_address, tlut_format,
                                    tlut_entries, has_tlut, cache);
}

struct GxPreviewColor {
  int r = 0;
  int g = 0;
  int b = 0;
  int a = 255;
};

bool SampleGxTextureFiltered(const Memory& memory, std::uint32_t base,
                             std::uint32_t width, std::uint32_t height,
                             std::uint32_t format, std::uint32_t wrap_s,
                             std::uint32_t wrap_t, std::uint32_t mag_filter,
                             std::uint32_t min_filter, float u, float v,
                             std::uint8_t& r, std::uint8_t& g,
                             std::uint8_t& b, std::uint8_t& a,
                             std::uint32_t tlut_address = 0,
                             std::uint32_t tlut_format = 0,
                             std::uint32_t tlut_entries = 0,
                             bool has_tlut = false,
                             std::uint32_t mipmap_filter = 0,
                             float lod = 0.0f,
                             float lod_bias = 0.0f,
                             float min_lod = 0.0f,
                             float max_lod = 10.0f,
                             bool lod_clamp = false,
                             GxTextureSampleCache* cache = nullptr) {
  const auto to_u8 = [](int value) {
    return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
  };
  const std::uint32_t base_address = base;
  const std::uint32_t base_width = width;
  const std::uint32_t base_height = height;
  float effective_lod = lod + lod_bias;
  if (lod_clamp || min_lod > 0.0f || max_lod > 0.0f) {
    const float clamp_max = max_lod > 0.0f ? max_lod : 10.0f;
    effective_lod = std::clamp(effective_lod, min_lod, clamp_max);
  }
  const auto resolve_mip = [&](std::uint32_t level,
                               std::uint32_t& out_base,
                               std::uint32_t& out_width,
                               std::uint32_t& out_height) {
    if (cache != nullptr) {
      return cache->ResolveMip(memory, base_address, base_width, base_height,
                               format, level, out_base, out_width, out_height);
    }
    level = std::min<std::uint32_t>(level, 10u);
    while (true) {
      const std::uint32_t candidate_width =
          std::max<std::uint32_t>(1u, base_width >> level);
      const std::uint32_t candidate_height =
          std::max<std::uint32_t>(1u, base_height >> level);
      const std::uint32_t candidate_base =
          GxTextureMipAddress(base_address, base_width, base_height, format, level);
      const std::uint32_t level_size =
          GxTextureImageByteSize(candidate_width, candidate_height, format);
      if (level_size != 0 && memory.ContainsMappedRange(candidate_base, level_size)) {
        out_base = candidate_base;
        out_width = candidate_width;
        out_height = candidate_height;
        return true;
      }
      if (level == 0) {
        return false;
      }
      --level;
    }
  };
  const auto sample_level = [&](std::uint32_t level_base,
                                std::uint32_t level_width,
                                std::uint32_t level_height,
                                bool linear_xy,
                                GxPreviewColor& out) {
    if (!linear_xy || level_width <= 1 || level_height <= 1) {
      std::uint8_t sr = 0;
      std::uint8_t sg = 0;
      std::uint8_t sb = 0;
      std::uint8_t sa = 255;
      if (!SampleGxTexture(memory, level_base, level_width, level_height,
                           format, wrap_s, wrap_t, u, v, sr, sg, sb, sa,
                           tlut_address, tlut_format, tlut_entries, has_tlut,
                           cache)) {
        return false;
      }
      out = GxPreviewColor{sr, sg, sb, sa};
      return true;
    }
    const float sx = u * static_cast<float>(level_width) - 0.5f;
    const float sy = v * static_cast<float>(level_height) - 0.5f;
    const int x0 = static_cast<int>(std::floor(sx));
    const int y0 = static_cast<int>(std::floor(sy));
    const float fx = std::clamp(sx - static_cast<float>(x0), 0.0f, 1.0f);
    const float fy = std::clamp(sy - static_cast<float>(y0), 0.0f, 1.0f);
    const auto sample = [&](int x, int y, GxPreviewColor& sample_out) {
      std::uint8_t sr = 0;
      std::uint8_t sg = 0;
      std::uint8_t sb = 0;
      std::uint8_t sa = 255;
      const std::uint32_t wrapped_x =
          WrapGxTexturePixel(x, level_width, wrap_s & 3u);
      const std::uint32_t wrapped_y =
          WrapGxTexturePixel(y, level_height, wrap_t & 3u);
      if (!SampleGxTexturePixelCached(
              memory, level_base, level_width, level_height, format,
              wrapped_x, wrapped_y, sr, sg, sb, sa, tlut_address,
              tlut_format, tlut_entries, has_tlut, cache)) {
        return false;
      }
      sample_out = GxPreviewColor{sr, sg, sb, sa};
      return true;
    };
    GxPreviewColor c00;
    GxPreviewColor c10;
    GxPreviewColor c01;
    GxPreviewColor c11;
    if (!sample(x0, y0, c00) || !sample(x0 + 1, y0, c10) ||
        !sample(x0, y0 + 1, c01) || !sample(x0 + 1, y0 + 1, c11)) {
      std::uint8_t sr = 0;
      std::uint8_t sg = 0;
      std::uint8_t sb = 0;
      std::uint8_t sa = 255;
      if (!SampleGxTexture(memory, level_base, level_width, level_height,
                           format, wrap_s, wrap_t, u, v, sr, sg, sb, sa,
                           tlut_address, tlut_format, tlut_entries, has_tlut,
                           cache)) {
        return false;
      }
      out = GxPreviewColor{sr, sg, sb, sa};
      return true;
    }
    const auto blend = [&](int p00, int p10, int p01, int p11) {
      const float top = p00 * (1.0f - fx) + p10 * fx;
      const float bottom = p01 * (1.0f - fx) + p11 * fx;
      return std::clamp(static_cast<int>(
          std::lround(top * (1.0f - fy) + bottom * fy)), 0, 255);
    };
    out.r = blend(c00.r, c10.r, c01.r, c11.r);
    out.g = blend(c00.g, c10.g, c01.g, c11.g);
    out.b = blend(c00.b, c10.b, c01.b, c11.b);
    out.a = blend(c00.a, c10.a, c01.a, c11.a);
    return true;
  };

  const bool use_mip = mipmap_filter != 0 && effective_lod >= 0.75f &&
                       base_width > 1 && base_height > 1;
  const bool linear_xy =
      use_mip ? (min_filter != 0) : GxTextureUsesLinearFiltering(mag_filter, min_filter);
  if (use_mip) {
    const float clamped_lod = std::clamp(effective_lod, 0.0f, 10.0f);
	    const std::uint32_t chosen_level =
	        mipmap_filter == 2u
	            ? static_cast<std::uint32_t>(std::floor(clamped_lod))
	            : static_cast<std::uint32_t>(
	                  std::clamp<int>(static_cast<int>(std::lround(clamped_lod)), 0, 10));
    std::uint32_t level_base = base_address;
    std::uint32_t level_width = base_width;
    std::uint32_t level_height = base_height;
	    if (!resolve_mip(chosen_level, level_base, level_width, level_height)) {
      return false;
    }
    GxPreviewColor c0;
    if (!sample_level(level_base, level_width, level_height, linear_xy, c0)) {
      return false;
    }
    if (mipmap_filter == 2u) {
      std::uint32_t next_base = base_address;
      std::uint32_t next_width = base_width;
      std::uint32_t next_height = base_height;
	      const std::uint32_t next_level = std::min<std::uint32_t>(chosen_level + 1u, 10u);
	      if (next_level != chosen_level &&
	          resolve_mip(next_level, next_base, next_width, next_height)) {
        GxPreviewColor c1;
        if (sample_level(next_base, next_width, next_height, linear_xy, c1)) {
          const float t =
              std::clamp(clamped_lod - std::floor(clamped_lod), 0.0f, 1.0f);
          const auto blend_mip = [&](int v0, int v1) {
            return to_u8(static_cast<int>(std::lround(
                static_cast<float>(v0) * (1.0f - t) +
                static_cast<float>(v1) * t)));
          };
          r = blend_mip(c0.r, c1.r);
          g = blend_mip(c0.g, c1.g);
          b = blend_mip(c0.b, c1.b);
          a = blend_mip(c0.a, c1.a);
          return true;
        }
      }
    }
    r = to_u8(c0.r);
    g = to_u8(c0.g);
    b = to_u8(c0.b);
    a = to_u8(c0.a);
    return true;
  }
  GxPreviewColor sampled;
  if (!sample_level(base_address, base_width, base_height, linear_xy, sampled)) {
    return false;
  }
  r = to_u8(sampled.r);
  g = to_u8(sampled.g);
  b = to_u8(sampled.b);
  a = to_u8(sampled.a);
  return true;
}

bool SupportedGxTextureFormat(std::uint32_t format) {
  return format <= 6u || format == 8u || format == 9u || format == 10u ||
         format == 14u;
}

bool WriteGxTexturePreviewPpm(const Memory& memory, const GxBrightPixelSource& source,
                              const std::string& path) {
  if (source.address == 0 || source.width == 0 || source.height == 0 ||
      !SupportedGxTextureFormat(source.format) ||
      !memory.ContainsMappedRange(source.address, 1)) {
    return false;
  }
  constexpr std::uint32_t kMaxPreviewSide = 512;
  const std::uint32_t out_width = std::max<std::uint32_t>(
      1u, std::min<std::uint32_t>(source.width, kMaxPreviewSide));
  const std::uint32_t out_height = std::max<std::uint32_t>(
      1u, std::min<std::uint32_t>(source.height, kMaxPreviewSide));
  std::vector<std::uint8_t> pixels(
      static_cast<std::size_t>(out_width) * out_height * 3u, 0);
  for (std::uint32_t y = 0; y < out_height; ++y) {
    for (std::uint32_t x = 0; x < out_width; ++x) {
      const float u = (static_cast<float>(x) + 0.5f) /
                      static_cast<float>(out_width);
      const float v = (static_cast<float>(y) + 0.5f) /
                      static_cast<float>(out_height);
      std::uint8_t r = 0;
      std::uint8_t g = 0;
      std::uint8_t b = 0;
      std::uint8_t a = 255;
      if (SampleGxTexture(memory, source.address, source.width, source.height,
                          source.format, 0, 0, u, v, r, g, b, a)) {
        const std::size_t offset =
            (static_cast<std::size_t>(y) * out_width + x) * 3u;
        pixels[offset + 0] = r;
        pixels[offset + 1] = g;
        pixels[offset + 2] = b;
      }
    }
  }
  return WriteRgbPpmFile(path, out_width, out_height, pixels);
}

int ClampTev(int value) {
  return std::clamp(value, 0, 255);
}

std::uint8_t ToU8(int value) {
  return static_cast<std::uint8_t>(ClampTev(value));
}

GxPreviewColor DecodeXfColor(std::uint32_t value) {
  return GxPreviewColor{
      static_cast<int>((value >> 24) & 0xFFu),
      static_cast<int>((value >> 16) & 0xFFu),
      static_cast<int>((value >> 8) & 0xFFu),
      static_cast<int>(value & 0xFFu),
  };
}

float DecodeGxFogFloat(std::uint32_t value, bool c_param) {
  const std::uint32_t mantissa = value & 0x7FFu;
  const std::uint32_t exponent = (value >> 11) & 0xFFu;
  const std::uint32_t sign = (value >> 19) & 0x1u;
  (void)c_param;
  return FloatFromBits((sign << 31) | (exponent << 23) | (mantissa << 12));
}

bool ApplyGxFog(const GxWireTriangle& triangle, int x, float z,
                std::uint8_t& r, std::uint8_t& g, std::uint8_t& b) {
  const std::uint32_t fog_type = (triangle.fog_param3 >> 21) & 0x7u;
  if (fog_type == 0u || !std::isfinite(z)) {
    return false;
  }
  const float fog_a = DecodeGxFogFloat(triangle.fog_param0, false);
  const float fog_c = DecodeGxFogFloat(triangle.fog_param3, true);
  float ze = 0.0f;
  constexpr float kGxDepthScale = 16777216.0f;
  const std::uint32_t z_coord = static_cast<std::uint32_t>(
      std::clamp(z, 0.0f, 1.0f) * kGxDepthScale);
  const bool orthographic = ((triangle.fog_param3 >> 20) & 0x1u) != 0;
  if (orthographic) {
    ze = fog_a * static_cast<float>(z_coord) / kGxDepthScale;
  } else {
    const std::uint32_t shift = std::min<std::uint32_t>(triangle.fog_b_shift, 31u);
    const std::int64_t denom = static_cast<std::int64_t>(triangle.fog_b_magnitude) -
                               static_cast<std::int64_t>(z_coord >> shift);
    if (denom == 0) {
      return false;
    }
    ze = (fog_a * kGxDepthScale) / static_cast<float>(denom);
  }
  if ((triangle.fog_range_base & (1u << 10)) != 0) {
    std::array<float, 10> fog_k{};
    for (std::size_t i = 0; i < triangle.fog_range_k.size(); ++i) {
      const std::uint32_t value = triangle.fog_range_k[i];
      fog_k[i * 2u] = static_cast<float>(value & 0xFFFu) / 256.0f * 4.0f;
      fog_k[i * 2u + 1u] = static_cast<float>((value >> 12) & 0xFFFu) / 256.0f * 4.0f;
    }
    const int center = static_cast<int>(triangle.fog_range_base & 0x3FFu) - 342;
    constexpr float kPreviewHalfWidth = 320.0f;
    const float offset =
        (static_cast<float>(x) - static_cast<float>(center)) / kPreviewHalfWidth;
    const float float_index = std::clamp(9.0f - std::fabs(offset) * 9.0f,
                                         0.0f, 9.0f);
    const std::uint32_t index_lower =
        std::min<std::uint32_t>(static_cast<std::uint32_t>(float_index), 9u);
    const std::uint32_t index_upper = std::min<std::uint32_t>(index_lower + 1u, 9u);
    const float frac = float_index - static_cast<float>(index_lower);
    const float k = fog_k[index_lower] * (1.0f - frac) + fog_k[index_upper] * frac;
    if (std::isfinite(k) && std::fabs(k) > 0.000001f &&
        std::isfinite(offset)) {
      ze *= std::sqrt(offset * offset + k * k) / k;
    }
  }
  float fog = std::clamp(ze - fog_c, 0.0f, 1.0f);
  if (fog_type == 4u) {
    fog = 1.0f - std::exp2(-8.0f * fog);
  } else if (fog_type == 5u) {
    fog = 1.0f - std::exp2(-8.0f * fog * fog);
  } else if (fog_type == 6u) {
    fog = std::exp2(-8.0f * (1.0f - fog));
  } else if (fog_type == 7u) {
    fog = 1.0f - fog;
    fog = std::exp2(-8.0f * fog * fog);
  } else if (fog_type != 2u) {
    return false;
  }
  if (!std::isfinite(fog)) {
    return false;
  }
  const int ifog = std::clamp(static_cast<int>(std::lround(fog * 256.0f)), 0, 256);
  if (ifog <= 0) {
    return false;
  }
  const int fog_r = static_cast<int>((triangle.fog_color >> 16) & 0xFFu);
  const int fog_g = static_cast<int>((triangle.fog_color >> 8) & 0xFFu);
  const int fog_b = static_cast<int>(triangle.fog_color & 0xFFu);
  r = ToU8((static_cast<int>(r) * (256 - ifog) + fog_r * ifog) >> 8);
  g = ToU8((static_cast<int>(g) * (256 - ifog) + fog_g * ifog) >> 8);
  b = ToU8((static_cast<int>(b) * (256 - ifog) + fog_b * ifog) >> 8);
  return true;
}

void ApplyGxXfColorChannels(const std::array<std::uint32_t, 0x1100>& xf_regs,
                            GxWireVertex& vertex) {
  const std::uint32_t num_colors = xf_regs[0x1009u] & 0x3u;
  const auto xf_float = [&](std::uint32_t address) {
    return FloatFromBits(xf_regs[address]);
  };
  const auto dot3 = [](float ax, float ay, float az, float bx, float by, float bz) {
    return ax * bx + ay * by + az * bz;
  };
  const auto normalize3 = [&](float& x, float& y, float& z) {
    const float length = std::sqrt(x * x + y * y + z * z);
    if (!std::isfinite(length) || length <= 0.000001f) {
      return false;
    }
    x /= length;
    y /= length;
    z /= length;
    return true;
  };
  const auto full_light_mask = [](std::uint32_t control) {
    if ((control & (1u << 1)) == 0) {
      return 0u;
    }
    return ((control >> 2) & 0xFu) | (((control >> 11) & 0xFu) << 4);
  };
  const auto light_component = [&](std::uint32_t light, bool alpha,
                                   std::uint32_t control, int component) {
    const std::uint32_t base = 0x600u + light * 16u;
    if (base + 15u >= xf_regs.size()) {
      return 0;
    }
    const GxPreviewColor light_color = DecodeXfColor(xf_regs[base + 3u]);
    float lx = xf_float(base + 10u) - vertex.view_x;
    float ly = xf_float(base + 11u) - vertex.view_y;
    float lz = xf_float(base + 12u) - vertex.view_z;
    const std::uint32_t diffuse = (control >> 7) & 0x3u;
    const std::uint32_t attenuation = (control >> 9) & 0x3u;
    float attn = 1.0f;
    if (attenuation == 0u || attenuation == 2u) {
      if (!normalize3(lx, ly, lz)) {
        lx = vertex.normal_x;
        ly = vertex.normal_y;
        lz = vertex.normal_z;
      }
      attn = 1.0f;
    } else if (attenuation == 1u) {
      if (!normalize3(lx, ly, lz)) {
        lx = vertex.normal_x;
        ly = vertex.normal_y;
        lz = vertex.normal_z;
      }
      const float normal_dot_light =
          dot3(vertex.normal_x, vertex.normal_y, vertex.normal_z, lx, ly, lz);
      const float dir_dot =
          dot3(vertex.normal_x, vertex.normal_y, vertex.normal_z,
               xf_float(base + 13u), xf_float(base + 14u), xf_float(base + 15u));
      attn = normal_dot_light >= 0.0f ? std::max(0.0f, dir_dot) : 0.0f;
      const float cos0 = xf_float(base + 4u);
      const float cos1 = xf_float(base + 5u);
      const float cos2 = xf_float(base + 6u);
      float dist0 = xf_float(base + 7u);
      float dist1 = xf_float(base + 8u);
      float dist2 = xf_float(base + 9u);
      if (diffuse != 0u) {
        normalize3(dist0, dist1, dist2);
      }
      const float denom = dist0 + dist1 * attn + dist2 * attn * attn;
      attn = std::fabs(denom) > 0.000001f
                 ? std::max(0.0f, cos0 + cos1 * attn + cos2 * attn * attn) / denom
                 : 0.0f;
    } else {
      const float dist2 = dot3(lx, ly, lz, lx, ly, lz);
      const float dist = std::sqrt(std::max(0.0f, dist2));
      if (dist > 0.000001f) {
        lx /= dist;
        ly /= dist;
        lz /= dist;
      }
      const float dir_dot =
          std::max(0.0f, dot3(lx, ly, lz, xf_float(base + 13u),
                              xf_float(base + 14u), xf_float(base + 15u)));
      const float denom = xf_float(base + 7u) + xf_float(base + 8u) * dist +
                          xf_float(base + 9u) * dist2;
      attn = std::fabs(denom) > 0.000001f
                 ? std::max(0.0f, xf_float(base + 4u) +
                                      xf_float(base + 5u) * dir_dot +
                                      xf_float(base + 6u) * dir_dot * dir_dot) /
                       denom
                 : 0.0f;
    }
    if (diffuse == 1u || diffuse == 2u) {
      float ndotl = dot3(lx, ly, lz, vertex.normal_x, vertex.normal_y, vertex.normal_z);
      if (diffuse == 2u) {
        ndotl = std::max(0.0f, ndotl);
      }
      attn *= ndotl;
    }
    const auto select_component = [](const GxPreviewColor& color, int component) {
      if (component == 0) {
        return color.r;
      }
      if (component == 1) {
        return color.g;
      }
      if (component == 2) {
        return color.b;
      }
      return color.a;
    };
    const int color_component =
        alpha ? light_color.a : select_component(light_color, component);
    return static_cast<int>(std::lround(attn * static_cast<float>(color_component)));
  };
  const auto apply_lighting = [&](const GxPreviewColor& input,
                                  bool has_input, std::uint32_t color_control,
                                  std::uint32_t alpha_control,
                                  const GxPreviewColor& ambient,
                                  const GxPreviewColor& material) {
    const bool color_from_vertex = (color_control & 0x1u) != 0;
    const bool alpha_from_vertex = (alpha_control & 0x1u) != 0;
    const bool color_ambient_from_vertex = ((color_control >> 6) & 0x1u) != 0;
    const bool alpha_ambient_from_vertex = ((alpha_control >> 6) & 0x1u) != 0;
    GxPreviewColor mat = color_from_vertex && has_input ? input : material;
    mat.a = alpha_from_vertex && has_input ? input.a : material.a;
    GxPreviewColor lacc;
    if ((color_control & (1u << 1)) != 0) {
      lacc = color_ambient_from_vertex && has_input ? input : ambient;
    } else {
      lacc = GxPreviewColor{255, 255, 255, 255};
    }
    if ((alpha_control & (1u << 1)) != 0) {
      lacc.a = alpha_ambient_from_vertex && has_input ? input.a : ambient.a;
    } else {
      lacc.a = 255;
    }
    if (vertex.has_normal) {
      const std::uint32_t color_mask = full_light_mask(color_control);
      for (std::uint32_t light = 0; light < 8; ++light) {
        if ((color_mask & (1u << light)) == 0) {
          continue;
        }
        lacc.r += light_component(light, false, color_control, 0);
        lacc.g += light_component(light, false, color_control, 1);
        lacc.b += light_component(light, false, color_control, 2);
      }
      const std::uint32_t alpha_mask = full_light_mask(alpha_control);
      for (std::uint32_t light = 0; light < 8; ++light) {
        if ((alpha_mask & (1u << light)) == 0) {
          continue;
        }
        lacc.a += light_component(light, true, alpha_control, 3);
      }
    }
    const auto apply_component = [](int mat_component, int light_accum) {
      light_accum = std::clamp(light_accum, 0, 255);
      return (mat_component * (light_accum + (light_accum >> 7))) >> 8;
    };
    return GxPreviewColor{
        apply_component(mat.r, lacc.r),
        apply_component(mat.g, lacc.g),
        apply_component(mat.b, lacc.b),
        apply_component(mat.a, lacc.a),
    };
  };
  const auto resolve_slot = [&](std::uint32_t slot,
                                const GxPreviewColor& input,
                                bool has_input,
                                GxPreviewColor& output,
                                bool& has_output) {
    if (num_colors <= slot) {
      return;
    }
    const GxPreviewColor material = DecodeXfColor(xf_regs[0x100Cu + slot]);
    const std::uint32_t color_control = xf_regs[0x100Eu + slot];
    const std::uint32_t alpha_control = xf_regs[0x1010u + slot];
    const GxPreviewColor ambient = DecodeXfColor(xf_regs[0x100Au + slot]);
    output = apply_lighting(input, has_input, color_control, alpha_control,
                            ambient, material);
    has_output = true;
  };

  GxPreviewColor color0{vertex.r, vertex.g, vertex.b, vertex.a};
  GxPreviewColor color1{vertex.r1, vertex.g1, vertex.b1, vertex.a1};
  bool has_color0 = vertex.has_color;
  bool has_color1 = vertex.has_color1;
  resolve_slot(0, color0, vertex.has_color, color0, has_color0);
  resolve_slot(1, color1, vertex.has_color1, color1, has_color1);
  vertex.r = ToU8(color0.r);
  vertex.g = ToU8(color0.g);
  vertex.b = ToU8(color0.b);
  vertex.a = ToU8(color0.a);
  vertex.has_color = has_color0;
  vertex.r1 = ToU8(color1.r);
  vertex.g1 = ToU8(color1.g);
  vertex.b1 = ToU8(color1.b);
  vertex.a1 = ToU8(color1.a);
  vertex.has_color1 = has_color1;
}

std::uint32_t DefaultGxTexMatrixIndex(
    const std::array<std::uint32_t, 0x1100>& xf_regs,
    const std::array<bool, 0x1100>& has_xf, std::uint32_t texcoord) {
  if (texcoord < 4u) {
    if (!has_xf[0x1018u]) {
      return 60u;
    }
    return (xf_regs[0x1018u] >> (6u + texcoord * 6u)) & 0x3Fu;
  }
  if (texcoord < 8u) {
    if (!has_xf[0x1019u]) {
      return 60u;
    }
    return (xf_regs[0x1019u] >> ((texcoord - 4u) * 6u)) & 0x3Fu;
  }
  return 60u; // GX_IDENTITY.
}

void ApplyGxXfTexgens(const std::array<std::uint32_t, 0x1100>& xf_regs,
                      const std::array<bool, 0x1100>& has_xf,
                      GxWireVertex& vertex) {
  const std::uint32_t num_tex = std::min<std::uint32_t>(xf_regs[0x103Fu] & 0xFu, 8u);
  const auto input_u = vertex.tex_u;
  const auto input_v = vertex.tex_v;
  const auto input_has = vertex.has_texcoord;
  const auto xf_float = [&](std::uint32_t address) {
    return FloatFromBits(xf_regs[address]);
  };
  const auto matrix_row_nonzero = [&](std::uint32_t row) {
    for (std::uint32_t i = 0; i < 4; ++i) {
      const float value = xf_float(row + i);
      if (!std::isfinite(value)) {
        return false;
      }
      if (std::fabs(value) > 0.000001f) {
        return true;
      }
    }
    return false;
  };

  for (std::uint32_t out_tex = 0; out_tex < num_tex; ++out_tex) {
    const std::uint32_t texgen_address = 0x1040u + out_tex;
    if (!has_xf[texgen_address]) {
      continue;
    }
    const std::uint32_t texgen = xf_regs[texgen_address];
    const std::uint32_t texgen_type = (texgen >> 4) & 0x7u;
    if (texgen_type != 0u) {
      continue;
    }
    const std::uint32_t source_row = (texgen >> 7) & 0x1Fu;
    const bool abc1 = ((texgen >> 2) & 0x1u) != 0;
    const bool project_stq = ((texgen >> 1) & 0x1u) != 0;
    float in_a = 0.0f;
    float in_b = 0.0f;
    float in_c = abc1 ? 0.0f : 1.0f;
    bool has_source = false;
    if (source_row == 0u) {
      in_a = vertex.x;
      in_b = vertex.y;
      in_c = abc1 ? vertex.z : 1.0f;
      has_source = true;
    } else if (source_row >= 5u && source_row <= 12u) {
      const std::uint32_t input_tex = source_row - 5u;
      if (input_has[input_tex]) {
        in_a = input_u[input_tex];
        in_b = input_v[input_tex];
        in_c = 1.0f;
        has_source = true;
      }
    }
    if (!has_source) {
      continue;
    }

    const std::uint32_t matrix_index =
        vertex.has_tex_matrix[out_tex] ? vertex.tex_matrix[out_tex]
                                       : DefaultGxTexMatrixIndex(xf_regs, has_xf, out_tex);
    if (matrix_index == 60u) { // GX_IDENTITY.
      vertex.tex_u[out_tex] = in_a;
      vertex.tex_v[out_tex] = in_b;
      vertex.has_texcoord[out_tex] = true;
      continue;
    }
    const std::uint32_t row0 = matrix_index * 4u;
    const std::uint32_t row1 = row0 + 4u;
    const std::uint32_t row2 = row0 + 8u;
    const std::uint32_t last_row = project_stq ? row2 : row1;
    if (last_row + 3u >= 0x100u || !matrix_row_nonzero(row0) ||
        !matrix_row_nonzero(row1) || (project_stq && !matrix_row_nonzero(row2))) {
      continue;
    }
    const auto row_dot = [&](std::uint32_t row) {
      return xf_float(row) * in_a + xf_float(row + 1u) * in_b +
             xf_float(row + 2u) * in_c + xf_float(row + 3u);
    };
    float s = row_dot(row0);
    float t = row_dot(row1);
    if (project_stq) {
      const float q = row_dot(row2);
      if (std::isfinite(q) && std::fabs(q) > 0.000001f) {
        s /= q;
        t /= q;
      }
    }
    if ((xf_regs[0x1012u] & 0x1u) != 0 && has_xf[0x1050u + out_tex]) {
      const std::uint32_t dual_tex = xf_regs[0x1050u + out_tex];
      const bool normalize = (dual_tex & (1u << 8)) != 0;
      const std::uint32_t dual_matrix = dual_tex & 0x3Fu;
      const std::uint32_t dual_row0 = 0x500u + dual_matrix * 4u;
      const std::uint32_t dual_row1 = dual_row0 + 4u;
      const std::uint32_t dual_row2 = dual_row0 + 8u;
      if (!normalize && dual_row2 + 3u < 0x600u &&
          matrix_row_nonzero(dual_row0) && matrix_row_nonzero(dual_row1) &&
          matrix_row_nonzero(dual_row2)) {
        const auto dual_dot = [&](std::uint32_t row) {
          return xf_float(row) * s + xf_float(row + 1u) * t +
                 xf_float(row + 2u) + xf_float(row + 3u);
        };
        const float ds = dual_dot(dual_row0);
        const float dt = dual_dot(dual_row1);
        const float dq = dual_dot(dual_row2);
        if (std::isfinite(ds) && std::isfinite(dt) &&
            std::isfinite(dq) && std::fabs(dq) > 0.000001f) {
          s = ds / dq;
          t = dt / dq;
        }
      }
    }
    if (std::isfinite(s) && std::isfinite(t)) {
      vertex.tex_u[out_tex] = s;
      vertex.tex_v[out_tex] = t;
      vertex.has_texcoord[out_tex] = true;
      if (out_tex == 0) {
        vertex.u = s;
        vertex.v = t;
        vertex.has_uv = true;
      }
    }
  }
}

bool PreferSampledTextureFallback(const GxPreviewColor& tev_color,
                                  const GxPreviewColor& sampled_color) {
  const int tev_sum = tev_color.r + tev_color.g + tev_color.b;
  const int sampled_sum = sampled_color.r + sampled_color.g + sampled_color.b;
  const int tev_range = std::max({tev_color.r, tev_color.g, tev_color.b}) -
                        std::min({tev_color.r, tev_color.g, tev_color.b});
  const int sampled_range =
      std::max({sampled_color.r, sampled_color.g, sampled_color.b}) -
      std::min({sampled_color.r, sampled_color.g, sampled_color.b});
  const bool tev_is_flat_bright = tev_sum > 610 && tev_range < 100;
  const bool sampled_is_greenish =
      sampled_color.g > sampled_color.r + 8 && sampled_color.g > sampled_color.b + 8;
  const bool sampled_has_better_chroma = sampled_range > 35 && sampled_sum + 64 < tev_sum;
  const bool sampled_has_surface_detail = sampled_sum > 80 && sampled_sum + 64 < tev_sum;
  return sampled_is_greenish ||
         (tev_is_flat_bright &&
          (sampled_has_better_chroma || sampled_has_surface_detail));
}

bool PreferRawTextureFallback(const GxPreviewColor& tev_color,
                              const GxPreviewColor& raw_texture_color) {
  const int tev_sum = tev_color.r + tev_color.g + tev_color.b;
  const int raw_sum =
      raw_texture_color.r + raw_texture_color.g + raw_texture_color.b;
  const int raw_range =
      std::max({raw_texture_color.r, raw_texture_color.g, raw_texture_color.b}) -
      std::min({raw_texture_color.r, raw_texture_color.g, raw_texture_color.b});
  const bool raw_is_near_white = raw_sum > 610 && raw_range < 96;
  return tev_sum < 72 && raw_sum > 80 && raw_range > 18 && !raw_is_near_white;
}

bool CompareU8(std::uint8_t value, std::uint8_t reference, std::uint32_t func) {
  switch (func & 0x7u) {
    case 0:
      return false;
    case 1:
      return value < reference;
    case 2:
      return value == reference;
    case 3:
      return value <= reference;
    case 4:
      return value > reference;
    case 5:
      return value != reference;
    case 6:
      return value >= reference;
    case 7:
    default:
      return true;
  }
}

bool AlphaComparePasses(std::uint32_t alpha_compare, std::uint8_t alpha) {
  const std::uint8_t ref0 = static_cast<std::uint8_t>(alpha_compare & 0xFFu);
  const std::uint8_t ref1 = static_cast<std::uint8_t>((alpha_compare >> 8) & 0xFFu);
  const bool pass0 = CompareU8(alpha, ref0, (alpha_compare >> 16) & 0x7u);
  const bool pass1 = CompareU8(alpha, ref1, (alpha_compare >> 19) & 0x7u);
  switch ((alpha_compare >> 22) & 0x3u) {
    case 0:
      return pass0 && pass1;
    case 1:
      return pass0 || pass1;
    case 2:
      return pass0 != pass1;
    case 3:
    default:
      return pass0 == pass1;
  }
}

int TevRegComponent(std::uint32_t value) {
  return SignExtend(value & 0x7FFu, 11);
}

GxPreviewColor DecodeTevReg(std::uint32_t ra, std::uint32_t bg) {
  GxPreviewColor color;
  color.r = TevRegComponent(ra);
  color.a = TevRegComponent((ra >> 12) & 0x7FFu);
  color.b = TevRegComponent(bg);
  color.g = TevRegComponent((bg >> 12) & 0x7FFu);
  return color;
}

int ColorComponent(const GxPreviewColor& color, int component) {
  switch (component) {
    case 0:
      return color.r;
    case 1:
      return color.g;
    case 2:
      return color.b;
    default:
      return color.a;
  }
}

int SelectKonstComponent(std::uint32_t selector, int component,
                         const std::array<GxPreviewColor, 4>& konst) {
  static constexpr std::array<int, 8> fixed{255, 223, 191, 159, 128, 96, 64, 32};
  if (selector < fixed.size()) {
    return fixed[selector];
  }
  if (selector >= 12u && selector <= 15u) {
    return ColorComponent(konst[selector - 12u], component);
  }
  if (selector >= 16u && selector <= 19u) {
    return konst[selector - 16u].r;
  }
  if (selector >= 20u && selector <= 23u) {
    return konst[selector - 20u].g;
  }
  if (selector >= 24u && selector <= 27u) {
    return konst[selector - 24u].b;
  }
  if (selector >= 28u && selector <= 31u) {
    return konst[selector - 28u].a;
  }
  return 0;
}

int SelectKonstAlphaComponent(std::uint32_t selector,
                              const std::array<GxPreviewColor, 4>& konst) {
  static constexpr std::array<int, 8> fixed{255, 223, 191, 159, 128, 96, 64, 32};
  if (selector < fixed.size()) {
    return fixed[selector];
  }
  if (selector >= 16u && selector <= 19u) {
    return konst[selector - 16u].r;
  }
  if (selector >= 20u && selector <= 23u) {
    return konst[selector - 20u].g;
  }
  if (selector >= 24u && selector <= 27u) {
    return konst[selector - 24u].b;
  }
  if (selector >= 28u && selector <= 31u) {
    return konst[selector - 28u].a;
  }
  return 0;
}

GxPreviewColor SelectKonstColor(std::uint32_t color_selector,
                                std::uint32_t alpha_selector,
                                const std::array<GxPreviewColor, 4>& konst) {
  return GxPreviewColor{
      SelectKonstComponent(color_selector, 0, konst),
      SelectKonstComponent(color_selector, 1, konst),
      SelectKonstComponent(color_selector, 2, konst),
      SelectKonstAlphaComponent(alpha_selector, konst),
  };
}

int TevColorArgValue(std::uint32_t arg, int component,
                     const std::array<GxPreviewColor, 4>& regs,
                     const GxPreviewColor& tex,
                     const GxPreviewColor& ras,
                     const GxPreviewColor& konst) {
  switch (arg & 0xFu) {
    case 0:
      return ColorComponent(regs[0], component);
    case 1:
      return regs[0].a;
    case 2:
      return ColorComponent(regs[1], component);
    case 3:
      return regs[1].a;
    case 4:
      return ColorComponent(regs[2], component);
    case 5:
      return regs[2].a;
    case 6:
      return ColorComponent(regs[3], component);
    case 7:
      return regs[3].a;
    case 8:
      return ColorComponent(tex, component);
    case 9:
      return tex.a;
    case 10:
      return ColorComponent(ras, component);
    case 11:
      return ras.a;
    case 12:
      return 255;
    case 13:
      return 128;
    case 14:
      return ColorComponent(konst, component);
    default:
      return 0;
  }
}

int TevAlphaArgValue(std::uint32_t arg, const std::array<GxPreviewColor, 4>& regs,
                     const GxPreviewColor& tex, const GxPreviewColor& ras,
                     const GxPreviewColor& konst) {
  switch (arg & 0x7u) {
    case 0:
      return regs[0].a;
    case 1:
      return regs[1].a;
    case 2:
      return regs[2].a;
    case 3:
      return regs[3].a;
    case 4:
      return tex.a;
    case 5:
      return ras.a;
    case 6:
      return konst.a;
    default:
      return 0;
  }
}

int TevInput8(int value) {
  return static_cast<int>(static_cast<std::uint32_t>(value) & 0xFFu);
}

int ClampTevSigned(int value, bool clamp) {
  if (clamp) {
    return ClampTev(value);
  }
  return std::clamp(value, -1024, 1023);
}

int EvalTevRegular(int a, int b, int c, int d, std::uint32_t bias,
                   bool subtract, std::uint32_t scale, bool clamp) {
  int d_term = d;
  if (bias == 1u) {
    d_term += 128;
  } else if (bias == 2u) {
    d_term -= 128;
  }
  const int left_shift = scale == 1u ? 1 : (scale == 2u ? 2 : 0);
  const int right_shift = scale == 3u ? 1 : 0;
  int result = d_term << left_shift;
  int lerp = ((a << 8) + (b - a) * (c + (c >> 7))) << left_shift;
  if (scale != 3u) {
    lerp += subtract ? 127 : 128;
  }
  lerp >>= 8;
  result = subtract ? result - lerp : result + lerp;
  if (right_shift != 0) {
    result >>= right_shift;
  }
  return ClampTevSigned(result, clamp);
}

int TevCompareDot16(const std::array<int, 3>& value) {
  return value[0] + value[1] * 256;
}

int TevCompareDot24(const std::array<int, 3>& value) {
  return value[0] + value[1] * 256 + value[2] * 65536;
}

bool TevComparePasses(int lhs, int rhs, bool equal_compare) {
  return equal_compare ? lhs == rhs : lhs > rhs;
}

int EvalTevCompareColor(const std::array<int, 3>& a,
                        const std::array<int, 3>& b,
                        const std::array<int, 3>& c,
                        const std::array<int, 3>& d,
                        std::uint32_t compare_mode,
                        bool equal_compare,
                        bool clamp,
                        int component) {
  bool pass = false;
  switch (compare_mode & 0x3u) {
    case 0: // R8
      pass = TevComparePasses(a[0], b[0], equal_compare);
      break;
    case 1: // GR16
      pass = TevComparePasses(TevCompareDot16(a), TevCompareDot16(b), equal_compare);
      break;
    case 2: // BGR24
      pass = TevComparePasses(TevCompareDot24(a), TevCompareDot24(b), equal_compare);
      break;
    case 3: // RGB8
    default:
      pass = equal_compare ? a[component] == b[component] : a[component] > b[component];
      break;
  }
  return ClampTevSigned(d[component] + (pass ? c[component] : 0), clamp);
}

int EvalTevCompareAlpha(const std::array<int, 4>& a,
                        const std::array<int, 4>& b,
                        int c,
                        int d,
                        std::uint32_t compare_mode,
                        bool equal_compare,
                        bool clamp) {
  bool pass = false;
  switch (compare_mode & 0x3u) {
    case 0: // R8
      pass = TevComparePasses(a[0], b[0], equal_compare);
      break;
    case 1: {
      const std::array<int, 3> ar{a[0], a[1], a[2]};
      const std::array<int, 3> br{b[0], b[1], b[2]};
      pass = TevComparePasses(TevCompareDot16(ar), TevCompareDot16(br), equal_compare);
      break;
    }
    case 2: {
      const std::array<int, 3> ar{a[0], a[1], a[2]};
      const std::array<int, 3> br{b[0], b[1], b[2]};
      pass = TevComparePasses(TevCompareDot24(ar), TevCompareDot24(br), equal_compare);
      break;
    }
    case 3: // A8
    default:
      pass = TevComparePasses(a[3], b[3], equal_compare);
      break;
  }
  return ClampTevSigned(d + (pass ? c : 0), clamp);
}

float EstimateTextureLodFromUv(const GxWireVertex& a, const GxWireVertex& b,
                               const GxWireVertex& c, float au, float av,
                               float bu, float bv, float cu, float cv,
                               std::uint32_t texture_width,
                               std::uint32_t texture_height,
                               bool diag_lod,
                               float bary0 = 1.0f / 3.0f,
                               float bary1 = 1.0f / 3.0f,
                               float bary2 = 1.0f / 3.0f) {
  if (texture_width <= 1 || texture_height <= 1 ||
      !a.has_screen || !b.has_screen || !c.has_screen ||
      !std::isfinite(a.screen_x) || !std::isfinite(a.screen_y) ||
      !std::isfinite(b.screen_x) || !std::isfinite(b.screen_y) ||
      !std::isfinite(c.screen_x) || !std::isfinite(c.screen_y) ||
      !std::isfinite(au) || !std::isfinite(av) ||
      !std::isfinite(bu) || !std::isfinite(bv) ||
      !std::isfinite(cu) || !std::isfinite(cv)) {
    return 0.0f;
  }

  const float x0 = a.screen_x;
  const float y0 = a.screen_y;
  const float x1 = b.screen_x;
  const float y1 = b.screen_y;
  const float x2 = c.screen_x;
  const float y2 = c.screen_y;
  const float denom = (x0 - x2) * (y1 - y2) - (x1 - x2) * (y0 - y2);
  if (!std::isfinite(denom) || std::fabs(denom) < 0.000001f) {
    return 0.0f;
  }

  const auto gradient_x = [&](float v0, float v1, float v2) {
    return ((v0 - v2) * (y1 - y2) - (v1 - v2) * (y0 - y2)) / denom;
  };
  const auto gradient_y = [&](float v0, float v1, float v2) {
    return ((x0 - x2) * (v1 - v2) - (x1 - x2) * (v0 - v2)) / denom;
  };
  const float du_dx = gradient_x(au, bu, cu);
  const float du_dy = gradient_y(au, bu, cu);
  const float dv_dx = gradient_x(av, bv, cv);
  const float dv_dy = gradient_y(av, bv, cv);
  float lod_du_dx = du_dx;
  float lod_du_dy = du_dy;
  float lod_dv_dx = dv_dx;
  float lod_dv_dy = dv_dy;
  if (a.clip_w > 0.000001f && b.clip_w > 0.000001f && c.clip_w > 0.000001f &&
      std::isfinite(a.clip_w) && std::isfinite(b.clip_w) && std::isfinite(c.clip_w)) {
    const float q0 = 1.0f / a.clip_w;
    const float q1 = 1.0f / b.clip_w;
    const float q2 = 1.0f / c.clip_w;
    const float uq0 = au * q0;
    const float uq1 = bu * q1;
    const float uq2 = cu * q2;
    const float vq0 = av * q0;
    const float vq1 = bv * q1;
    const float vq2 = cv * q2;
    const float dq_dx = gradient_x(q0, q1, q2);
    const float dq_dy = gradient_y(q0, q1, q2);
    const float duq_dx = gradient_x(uq0, uq1, uq2);
    const float duq_dy = gradient_y(uq0, uq1, uq2);
    const float dvq_dx = gradient_x(vq0, vq1, vq2);
    const float dvq_dy = gradient_y(vq0, vq1, vq2);
    const float q = q0 * bary0 + q1 * bary1 + q2 * bary2;
    const float uq = uq0 * bary0 + uq1 * bary1 + uq2 * bary2;
    const float vq = vq0 * bary0 + vq1 * bary1 + vq2 * bary2;
    if (std::isfinite(q) && std::fabs(q) > 0.000001f &&
        std::isfinite(dq_dx) && std::isfinite(dq_dy) &&
        std::isfinite(duq_dx) && std::isfinite(duq_dy) &&
        std::isfinite(dvq_dx) && std::isfinite(dvq_dy)) {
      const float inv_q2 = 1.0f / (q * q);
      lod_du_dx = (duq_dx * q - uq * dq_dx) * inv_q2;
      lod_du_dy = (duq_dy * q - uq * dq_dy) * inv_q2;
      lod_dv_dx = (dvq_dx * q - vq * dq_dx) * inv_q2;
      lod_dv_dy = (dvq_dy * q - vq * dq_dy) * inv_q2;
    }
  }
  if (!std::isfinite(lod_du_dx) || !std::isfinite(lod_du_dy) ||
      !std::isfinite(lod_dv_dx) || !std::isfinite(lod_dv_dy)) {
    return 0.0f;
  }

  const float delta_u = diag_lod
                            ? std::fabs(lod_du_dx) + std::fabs(lod_du_dy)
                            : std::max(std::fabs(lod_du_dx), std::fabs(lod_du_dy));
  const float delta_v = diag_lod
                            ? std::fabs(lod_dv_dx) + std::fabs(lod_dv_dy)
                            : std::max(std::fabs(lod_dv_dx), std::fabs(lod_dv_dy));
  const float rho =
      std::max(delta_u * static_cast<float>(texture_width),
               delta_v * static_cast<float>(texture_height));
  if (!std::isfinite(rho) || rho <= 1.0f) {
    return 0.0f;
  }
  return std::clamp(std::log2(rho), 0.0f, 10.0f);
}

float EstimateGxTextureLod(const GxWireTriangle& triangle,
                           const GxTextureStageInfo& texture,
                           float screen_span_x, float screen_span_y,
                           float bary0 = 1.0f / 3.0f,
                           float bary1 = 1.0f / 3.0f,
                           float bary2 = 1.0f / 3.0f) {
  const std::uint32_t texcoord = ResolveGxTexcoordIndex(triangle, texture.texcoord);
  if (!triangle.a.has_texcoord[texcoord] || !triangle.b.has_texcoord[texcoord] ||
      !triangle.c.has_texcoord[texcoord]) {
    return 0.0f;
  }
  (void)screen_span_x;
  (void)screen_span_y;
  return EstimateTextureLodFromUv(
      triangle.a, triangle.b, triangle.c,
      triangle.a.tex_u[texcoord], triangle.a.tex_v[texcoord],
      triangle.b.tex_u[texcoord], triangle.b.tex_v[texcoord],
      triangle.c.tex_u[texcoord], triangle.c.tex_v[texcoord],
      texture.width, texture.height, texture.diag_lod, bary0, bary1, bary2);
}

bool ShadeGxTevPixel(const Memory& memory, const GxWireTriangle& triangle,
                     float w0, float w1, float w2,
                     const GxPreviewColor& vertex_color0,
                     const GxPreviewColor& vertex_color1,
                     float screen_span_x, float screen_span_y,
                     GxPreviewColor& out_color, std::uint32_t& texture_misses,
                     std::uint32_t& ras_stages,
                     GxTextureSampleCache* texture_cache = nullptr) {
  const auto component = [](const GxPreviewColor& color, std::uint32_t channel) {
    switch (channel & 0x3u) {
      case 0:
        return color.r;
      case 1:
        return color.g;
      case 2:
        return color.b;
      default:
        return color.a;
    }
  };
  const auto apply_swap_table = [&](const GxPreviewColor& color, std::uint32_t table) {
    if (table >= 4u) {
      return color;
    }
    const std::uint32_t rg = triangle.tev_ksel[table * 2u];
    const std::uint32_t ba = triangle.tev_ksel[table * 2u + 1u];
    if (rg == 0 && ba == 0) {
      return color;
    }
    return GxPreviewColor{
        component(color, rg & 0x3u),
        component(color, (rg >> 2) & 0x3u),
        component(color, ba & 0x3u),
        component(color, (ba >> 2) & 0x3u),
    };
  };
  std::array<GxPreviewColor, 4> regs{};
  std::array<GxPreviewColor, 4> konst{};
  for (std::uint32_t i = 0; i < 4; ++i) {
    regs[i] = DecodeTevReg(triangle.tev_ra[i], triangle.tev_bg[i]);
    konst[i] = DecodeTevReg(triangle.tev_kra[i], triangle.tev_kbg[i]);
  }
  const std::uint32_t stage_count = std::clamp<std::uint32_t>(triangle.tev_stage_count, 1u, 16u);
  bool sampled_any_texture = false;
  for (std::uint32_t stage = 0; stage < stage_count; ++stage) {
    const GxTevStageInfo& tev = triangle.tev_stages[stage];
    const std::uint32_t cc = tev.color_env;
    const std::uint32_t ac = tev.alpha_env;
    const std::uint32_t cd = cc & 0xFu;
    const std::uint32_t c_arg = (cc >> 4) & 0xFu;
    const std::uint32_t cb = (cc >> 8) & 0xFu;
    const std::uint32_t ca = (cc >> 12) & 0xFu;
    const std::uint32_t ad = (ac >> 4) & 0x7u;
    const std::uint32_t ac_arg = (ac >> 7) & 0x7u;
    const std::uint32_t ab = (ac >> 10) & 0x7u;
    const std::uint32_t aa = (ac >> 13) & 0x7u;
    const auto color_arg_uses_texture = [](std::uint32_t arg) {
      return (arg & 0xFu) == 8u || (arg & 0xFu) == 9u;
    };
    const auto alpha_arg_uses_texture = [](std::uint32_t arg) {
      return (arg & 0x7u) == 4u;
    };
    const bool texture_referenced =
        color_arg_uses_texture(ca) || color_arg_uses_texture(cb) ||
        color_arg_uses_texture(c_arg) || color_arg_uses_texture(cd) ||
        alpha_arg_uses_texture(aa) || alpha_arg_uses_texture(ab) ||
        alpha_arg_uses_texture(ac_arg) || alpha_arg_uses_texture(ad);
    GxPreviewColor tex =
        triangle.xf_num_texgens == 0 ? GxPreviewColor{0, 0, 0, 0}
                                     : GxPreviewColor{255, 255, 255, 255};
    if ((tev.texture.enabled || texture_referenced) && triangle.xf_num_texgens != 0) {
      const std::uint32_t texcoord = ResolveGxTexcoordIndex(triangle, tev.texture.texcoord);
      bool sampled = false;
      if (triangle.a.has_texcoord[texcoord] && triangle.b.has_texcoord[texcoord] &&
          triangle.c.has_texcoord[texcoord] && SupportedGxTextureFormat(tev.texture.format) &&
          memory.ContainsMappedRange(tev.texture.address, 1)) {
        const float u = InterpolatePerspectiveFloat(
            triangle.a, triangle.b, triangle.c, triangle.a.tex_u[texcoord],
            triangle.b.tex_u[texcoord], triangle.c.tex_u[texcoord], w0, w1, w2);
        const float v = InterpolatePerspectiveFloat(
            triangle.a, triangle.b, triangle.c, triangle.a.tex_v[texcoord],
            triangle.b.tex_v[texcoord], triangle.c.tex_v[texcoord], w0, w1, w2);
        std::uint8_t tr = 0;
        std::uint8_t tg = 0;
        std::uint8_t tb = 0;
        std::uint8_t ta = 255;
        sampled = SampleGxTextureFiltered(
            memory, tev.texture.address, tev.texture.width, tev.texture.height,
            tev.texture.format, tev.texture.wrap_s, tev.texture.wrap_t,
            tev.texture.mag_filter, tev.texture.min_filter, u, v, tr, tg, tb, ta,
            tev.texture.tlut_address, tev.texture.tlut_format,
            tev.texture.tlut_entries, tev.texture.has_tlut,
            tev.texture.mipmap_filter,
            EstimateGxTextureLod(triangle, tev.texture, screen_span_x, screen_span_y,
                                 w0, w1, w2),
            tev.texture.lod_bias, tev.texture.min_lod, tev.texture.max_lod,
            tev.texture.lod_clamp, texture_cache);
        if (sampled) {
          tex = GxPreviewColor{tr, tg, tb, ta};
          sampled_any_texture = true;
        }
      }
      if (!sampled) {
        ++texture_misses;
      }
    }
    GxPreviewColor ras = vertex_color0;
    switch (tev.texture.color_channel & 0x7u) {
      case 0:
        ++ras_stages;
        break;
      case 1:
        ras = vertex_color1;
        ++ras_stages;
        break;
      case 5:
      case 6:
      case 7:
        // Alpha-bump raster channels depend on indirect TEV output; until that is
        // modeled, keep them from accidentally reusing color0 as a visible input.
        ras = GxPreviewColor{0, 0, 0, 0};
        break;
      default:
        break;
    }
    const std::uint32_t rswap = tev.alpha_env & 0x3u;
    const std::uint32_t tswap = (tev.alpha_env >> 2) & 0x3u;
    const GxPreviewColor tex_input = apply_swap_table(tex, tswap);
    const GxPreviewColor ras_input = apply_swap_table(ras, rswap);

    const std::uint32_t ksel = tev.ksel;
    const bool odd = (stage & 1u) != 0;
    const std::uint32_t kcsel = odd ? ((ksel >> 14) & 0x1Fu) : ((ksel >> 4) & 0x1Fu);
    const std::uint32_t kasel = odd ? ((ksel >> 19) & 0x1Fu) : ((ksel >> 9) & 0x1Fu);
    const GxPreviewColor konst_color = SelectKonstColor(kcsel, kasel, konst);

    const std::uint32_t cbias = (cc >> 16) & 0x3u;
    const bool cop_sub = ((cc >> 18) & 0x1u) != 0;
    const bool cclamp = ((cc >> 19) & 0x1u) != 0;
    const std::uint32_t cscale = (cc >> 20) & 0x3u;
    const std::uint32_t cdest = (cc >> 22) & 0x3u;
    std::array<int, 3> color_a{};
    std::array<int, 3> color_b{};
    std::array<int, 3> color_c{};
    std::array<int, 3> color_d{};
    for (int component = 0; component < 3; ++component) {
      color_a[component] = TevInput8(
          TevColorArgValue(ca, component, regs, tex_input, ras_input, konst_color));
      color_b[component] = TevInput8(
          TevColorArgValue(cb, component, regs, tex_input, ras_input, konst_color));
      color_c[component] = TevInput8(
          TevColorArgValue(c_arg, component, regs, tex_input, ras_input, konst_color));
      color_d[component] = TevColorArgValue(cd, component, regs, tex_input, ras_input, konst_color);
    }
    for (int component = 0; component < 3; ++component) {
      const int value =
          cbias == 3u
              ? EvalTevCompareColor(color_a, color_b, color_c, color_d,
                                    cscale, cop_sub, cclamp, component)
              : EvalTevRegular(color_a[component], color_b[component],
                               color_c[component], color_d[component],
                               cbias, cop_sub, cscale, cclamp);
      if (component == 0) {
        regs[cdest].r = value;
      } else if (component == 1) {
        regs[cdest].g = value;
      } else {
        regs[cdest].b = value;
      }
    }

    const std::uint32_t abias = (ac >> 16) & 0x3u;
    const bool aop_sub = ((ac >> 18) & 0x1u) != 0;
    const bool aclamp = ((ac >> 19) & 0x1u) != 0;
    const std::uint32_t ascale = (ac >> 20) & 0x3u;
    const std::uint32_t adest = (ac >> 22) & 0x3u;
    const int alpha_a = TevInput8(TevAlphaArgValue(aa, regs, tex_input, ras_input, konst_color));
    const int alpha_b = TevInput8(TevAlphaArgValue(ab, regs, tex_input, ras_input, konst_color));
    const int alpha_c = TevInput8(TevAlphaArgValue(ac_arg, regs, tex_input, ras_input, konst_color));
    const int alpha_d = TevAlphaArgValue(ad, regs, tex_input, ras_input, konst_color);
    const std::array<int, 4> alpha_compare_a{
        color_a[0], color_a[1], color_a[2], alpha_a};
    const std::array<int, 4> alpha_compare_b{
        color_b[0], color_b[1], color_b[2], alpha_b};
    regs[adest].a =
        abias == 3u
            ? EvalTevCompareAlpha(alpha_compare_a, alpha_compare_b,
                                  alpha_c, alpha_d, ascale, aop_sub, aclamp)
            : EvalTevRegular(alpha_a, alpha_b, alpha_c, alpha_d,
                             abias, aop_sub, ascale, aclamp);
  }
  const GxTevStageInfo& final_stage = triangle.tev_stages[stage_count - 1u];
  const std::uint32_t final_color_dest = (final_stage.color_env >> 22) & 0x3u;
  const std::uint32_t final_alpha_dest = (final_stage.alpha_env >> 22) & 0x3u;
  out_color = GxPreviewColor{regs[final_color_dest].r, regs[final_color_dest].g,
                             regs[final_color_dest].b, regs[final_alpha_dest].a};
  return sampled_any_texture || stage_count != 1 || triangle.texture_enabled;
}

void AddPrimitiveWireSegments(std::vector<GxWireSegment>& segments,
                              std::vector<GxWireTriangle>& triangles,
                              std::vector<GxRenderEvent>& events,
                              const std::vector<GxWireVertex>& vertices,
                              std::uint8_t primitive,
                              const std::array<std::uint32_t, 256>& bp_regs,
                              const std::array<std::uint32_t, 0x1100>& xf_regs,
                              const std::array<std::uint32_t, 4>& tev_color_ra,
                              const std::array<std::uint32_t, 4>& tev_color_bg,
                              const std::array<std::uint32_t, 4>& tev_konst_ra,
                              const std::array<std::uint32_t, 4>& tev_konst_bg,
                              const std::array<GxTlutLoadInfo, 1024>& tlut_slots,
                              bool capture_segments = true) {
  constexpr std::size_t kMaxSegments = 300000;
  constexpr std::size_t kMaxTriangles = 160000;
  const auto add_edge = [&](const GxWireVertex& a, const GxWireVertex& b) {
    if (capture_segments && segments.size() < kMaxSegments) {
      segments.push_back(GxWireSegment{a, b});
    }
  };
  const auto add_triangle = [&](const GxWireVertex& a, const GxWireVertex& b,
                                const GxWireVertex& c) {
    if (triangles.size() < kMaxTriangles) {
      const std::uint32_t triangle_index =
          static_cast<std::uint32_t>(triangles.size());
      GxWireTriangle& triangle = triangles.emplace_back();
      triangle.a = a;
      triangle.b = b;
      triangle.c = c;
      triangle.color = triangle_index;
      triangle.z_mode = bp_regs[0x40];
      triangle.blend_mode = bp_regs[0x41];
      triangle.alpha_compare = bp_regs[0xF3];
      triangle.cull_mode = (bp_regs[0x00] >> 14) & 0x3u;
      triangle.z_compare_before_tex = (bp_regs[0x43] & (1u << 6)) != 0;
      triangle.xf_num_colors = xf_regs[0x1009u] & 0x3u;
      for (std::uint32_t slot = 0; slot < 2; ++slot) {
        triangle.xf_ambient[slot] = xf_regs[0x100Au + slot];
        triangle.xf_material[slot] = xf_regs[0x100Cu + slot];
        triangle.xf_color_control[slot] = xf_regs[0x100Eu + slot];
        triangle.xf_alpha_control[slot] = xf_regs[0x1010u + slot];
      }
      triangle.xf_matrix_index_a = xf_regs[0x1018u];
      triangle.xf_matrix_index_b = xf_regs[0x1019u];
      triangle.xf_dual_tex = xf_regs[0x1012u];
      triangle.xf_num_texgens = xf_regs[0x103Fu] & 0xFu;
      for (std::uint32_t tex = 0; tex < triangle.xf_texgen.size(); ++tex) {
        triangle.xf_texgen[tex] = xf_regs[0x1040u + tex];
      }
      const GxScissorRect scissor = ComputeGxScissorRect(bp_regs, 640, 480);
      triangle.scissor_enabled = scissor.enabled;
      triangle.scissor_x0 = scissor.x0;
      triangle.scissor_y0 = scissor.y0;
      triangle.scissor_x1 = scissor.x1;
      triangle.scissor_y1 = scissor.y1;
      triangle.fog_param0 = bp_regs[0xEE];
      triangle.fog_b_magnitude = bp_regs[0xEF];
      triangle.fog_b_shift = bp_regs[0xF0];
      triangle.fog_param3 = bp_regs[0xF1];
      triangle.fog_color = bp_regs[0xF2];
      triangle.fog_range_base = bp_regs[0xE8];
      for (std::uint32_t fog_index = 0; fog_index < triangle.fog_range_k.size();
           ++fog_index) {
        triangle.fog_range_k[fog_index] = bp_regs[0xE9 + fog_index];
      }
      triangle.tev_stage_count =
          std::min<std::uint32_t>(((bp_regs[0x00] >> 10) & 0xFu) + 1u, 16u);
      if (triangle.tev_stage_count == 0) {
        triangle.tev_stage_count = 1;
      }
      const std::uint32_t legacy_order0 = bp_regs[0x28];
      const std::uint32_t legacy_texmap = legacy_order0 & 0x7u;
      const std::uint32_t legacy_unit_offset =
          (legacy_texmap & 0x3u) | ((legacy_texmap & 0x4u) << 3);
      const std::uint32_t legacy_mode0 = bp_regs[0x80 + legacy_unit_offset];
      const std::uint32_t legacy_mode1 = bp_regs[0x84 + legacy_unit_offset];
      const std::uint32_t legacy_image0 = bp_regs[0x88 + legacy_unit_offset];
      const std::uint32_t legacy_image3 = bp_regs[0x94 + legacy_unit_offset];
      const auto apply_lod = [](GxTextureStageInfo& texture, std::uint32_t mode0,
                                std::uint32_t mode1) {
        texture.mipmap_filter = (mode0 >> 5) & 0x3u;
        texture.lod_bias = static_cast<float>(SignExtend((mode0 >> 9) & 0xFFu, 8)) / 32.0f;
        texture.lod_clamp = ((mode0 >> 21) & 0x1u) != 0;
        texture.diag_lod = ((mode0 >> 8) & 0x1u) != 0;
        texture.min_lod = static_cast<float>(mode1 & 0xFFu) / 16.0f;
        texture.max_lod = static_cast<float>((mode1 >> 8) & 0xFFu) / 16.0f;
      };
      const auto apply_tlut = [&](GxTextureStageInfo& texture,
                                  std::uint32_t unit_offset) {
        const std::uint32_t tlut = bp_regs[0x98 + unit_offset];
        const std::uint32_t tmem_address = (tlut & 0x3FFu) << 9;
        const GxTlutLoadInfo& loaded = tlut_slots[tmem_address >> 9];
        texture.tlut_format = (tlut >> 10) & 0x3u;
        if (loaded.valid && loaded.byte_count != 0 &&
            tmem_address >= loaded.tmem_address &&
            tmem_address < loaded.tmem_address + loaded.byte_count) {
          const std::uint32_t source_delta = tmem_address - loaded.tmem_address;
          const std::uint32_t bytes_available = loaded.byte_count - source_delta;
          texture.tlut_address = loaded.source_address + source_delta;
          texture.tlut_entries = bytes_available / 2u;
          texture.has_tlut = texture.tlut_entries != 0 && texture.tlut_format <= 2u;
        }
      };
      triangle.texture_width = (legacy_image0 & 0x3FFu) + 1u;
      triangle.texture_height = ((legacy_image0 >> 10) & 0x3FFu) + 1u;
      triangle.texture_format = (legacy_image0 >> 20) & 0xFu;
      triangle.texture_address = NormalizeGcAddress((legacy_image3 & 0xFFFFFFu) << 5);
      triangle.texture_wrap_s = legacy_mode0 & 0x3u;
      triangle.texture_wrap_t = (legacy_mode0 >> 2) & 0x3u;
      triangle.texture_mag_filter = (legacy_mode0 >> 4) & 0x1u;
      triangle.texture_min_filter = (legacy_mode0 >> 7) & 0x1u;
      GxTextureStageInfo legacy_texture_for_tlut;
      apply_lod(legacy_texture_for_tlut, legacy_mode0, legacy_mode1);
      triangle.texture_mipmap_filter = legacy_texture_for_tlut.mipmap_filter;
      triangle.texture_lod_bias = legacy_texture_for_tlut.lod_bias;
      triangle.texture_min_lod = legacy_texture_for_tlut.min_lod;
      triangle.texture_max_lod = legacy_texture_for_tlut.max_lod;
      triangle.texture_lod_clamp = legacy_texture_for_tlut.lod_clamp;
      triangle.texture_diag_lod = legacy_texture_for_tlut.diag_lod;
      apply_tlut(legacy_texture_for_tlut, legacy_unit_offset);
      triangle.texture_tlut_address = legacy_texture_for_tlut.tlut_address;
      triangle.texture_tlut_format = legacy_texture_for_tlut.tlut_format;
      triangle.texture_tlut_entries = legacy_texture_for_tlut.tlut_entries;
      triangle.texture_has_tlut = legacy_texture_for_tlut.has_tlut;
      triangle.texture_enabled =
          ((legacy_order0 >> 6) & 0x1u) != 0 || ((legacy_order0 >> 18) & 0x1u) != 0;
      for (std::uint32_t reg = 0; reg < 4; ++reg) {
        triangle.tev_ra[reg] = tev_color_ra[reg];
        triangle.tev_bg[reg] = tev_color_bg[reg];
        triangle.tev_kra[reg] = tev_konst_ra[reg];
        triangle.tev_kbg[reg] = tev_konst_bg[reg];
      }
      for (std::uint32_t reg = 0; reg < 8; ++reg) {
        triangle.tev_ksel[reg] = bp_regs[0xF6 + reg];
      }
      for (std::uint32_t stage = 0; stage < triangle.tev_stage_count; ++stage) {
        const std::uint32_t order = bp_regs[0x28 + (stage >> 1)];
        const bool odd = (stage & 1u) != 0;
        const std::uint32_t texmap = odd ? ((order >> 12) & 0x7u) : (order & 0x7u);
        const std::uint32_t texcoord = odd ? ((order >> 15) & 0x7u) : ((order >> 3) & 0x7u);
        const bool texture_enabled =
            ((order >> (odd ? 18u : 6u)) & 0x1u) != 0;
        const std::uint32_t color_channel =
            odd ? ((order >> 19) & 0x7u) : ((order >> 7) & 0x7u);
        const std::uint32_t unit_offset = (texmap & 0x3u) | ((texmap & 0x4u) << 3);
        const std::uint32_t mode0 = bp_regs[0x80 + unit_offset];
        const std::uint32_t mode1 = bp_regs[0x84 + unit_offset];
        const std::uint32_t image0 = bp_regs[0x88 + unit_offset];
        const std::uint32_t image3 = bp_regs[0x94 + unit_offset];
        GxTevStageInfo& stage_info = triangle.tev_stages[stage];
        stage_info.texture.width = (image0 & 0x3FFu) + 1u;
        stage_info.texture.height = ((image0 >> 10) & 0x3FFu) + 1u;
        stage_info.texture.format = (image0 >> 20) & 0xFu;
        stage_info.texture.address = NormalizeGcAddress((image3 & 0xFFFFFFu) << 5);
        stage_info.texture.wrap_s = mode0 & 0x3u;
        stage_info.texture.wrap_t = (mode0 >> 2) & 0x3u;
        stage_info.texture.mag_filter = (mode0 >> 4) & 0x1u;
        stage_info.texture.min_filter = (mode0 >> 7) & 0x1u;
        apply_lod(stage_info.texture, mode0, mode1);
        stage_info.texture.texcoord = texcoord;
        stage_info.texture.texmap = texmap;
        stage_info.texture.color_channel = color_channel;
        stage_info.texture.enabled = texture_enabled;
        apply_tlut(stage_info.texture, unit_offset);
        stage_info.color_env = bp_regs[0xC0 + stage * 2u];
        stage_info.alpha_env = bp_regs[0xC1 + stage * 2u];
        stage_info.ksel = bp_regs[0xF6 + (stage >> 1)];
        if (texture_enabled) {
          triangle.texture_enabled = true;
        }
      }
      GxRenderEvent event;
      event.kind = GxRenderEvent::Kind::Triangle;
      event.triangle_index = triangle_index;
      events.push_back(event);
    }
  };
  if (primitive == 0x80) { // quads
    for (std::size_t i = 0; i + 3 < vertices.size(); i += 4) {
      add_edge(vertices[i], vertices[i + 1]);
      add_edge(vertices[i + 1], vertices[i + 2]);
      add_edge(vertices[i + 2], vertices[i + 3]);
      add_edge(vertices[i + 3], vertices[i]);
      add_triangle(vertices[i], vertices[i + 1], vertices[i + 2]);
      add_triangle(vertices[i], vertices[i + 2], vertices[i + 3]);
    }
  } else if (primitive == 0x90) { // triangles
    for (std::size_t i = 0; i + 2 < vertices.size(); i += 3) {
      add_edge(vertices[i], vertices[i + 1]);
      add_edge(vertices[i + 1], vertices[i + 2]);
      add_edge(vertices[i + 2], vertices[i]);
      add_triangle(vertices[i], vertices[i + 1], vertices[i + 2]);
    }
  } else if (primitive == 0x98) { // triangle strip
    for (std::size_t i = 0; i + 2 < vertices.size(); ++i) {
      add_edge(vertices[i], vertices[i + 1]);
      add_edge(vertices[i + 1], vertices[i + 2]);
      add_edge(vertices[i + 2], vertices[i]);
      if ((i & 1u) == 0) {
        add_triangle(vertices[i], vertices[i + 1], vertices[i + 2]);
      } else {
        add_triangle(vertices[i + 1], vertices[i], vertices[i + 2]);
      }
    }
  } else if (primitive == 0xA0) { // triangle fan
    for (std::size_t i = 1; i + 1 < vertices.size(); ++i) {
      add_edge(vertices[0], vertices[i]);
      add_edge(vertices[i], vertices[i + 1]);
      add_edge(vertices[i + 1], vertices[0]);
      add_triangle(vertices[0], vertices[i], vertices[i + 1]);
    }
  } else if (primitive == 0xA8 || primitive == 0xB0) { // lines / line strip
    const std::size_t step = primitive == 0xA8 ? 2 : 1;
    for (std::size_t i = 0; i + 1 < vertices.size(); i += step) {
      add_edge(vertices[i], vertices[i + 1]);
    }
  } else if (primitive == 0xB8) { // points
    for (const auto& vertex : vertices) {
      GxWireVertex b = vertex;
      b.x += 0.01f;
      add_edge(vertex, b);
    }
  }
}

bool WriteGxWireframePpm(const std::vector<std::uint8_t>& fifo, Memory& memory,
                         const std::vector<std::uint32_t>* efb_argb,
                         const std::string& path, std::string& message,
                         std::vector<std::uint32_t>* output_argb = nullptr,
                         const std::string& texture_dump_dir = std::string(),
                         bool force_wire_overlay = false,
                         bool fast_preview = false) {
  std::array<std::uint32_t, 256> cp_regs{};
  std::array<std::uint32_t, 256> bp_regs{};
  std::array<std::uint32_t, 0x1100> xf_regs{};
  std::array<bool, 0x1100> xf_has{};
  xf_regs[0x100Cu] = 0xFFFFFFFFu;
  xf_regs[0x100Du] = 0xFFFFFFFFu;
  xf_regs[0x100Eu] = 0x00000401u;
  xf_regs[0x100Fu] = 0x00000401u;
  xf_regs[0x1010u] = 0x00000401u;
  xf_regs[0x1011u] = 0x00000401u;
  std::array<GxTlutLoadInfo, 1024> tlut_slots{};
  std::array<std::uint32_t, 4> tev_color_ra{};
  std::array<std::uint32_t, 4> tev_color_bg{};
  std::array<std::uint32_t, 4> tev_konst_ra{};
  std::array<std::uint32_t, 4> tev_konst_bg{};
  std::vector<GxWireSegment> segments;
  std::vector<GxWireTriangle> triangles;
  std::vector<GxRenderEvent> render_events;
  const bool capture_wire_segments = force_wire_overlay || !fast_preview;
  const std::size_t estimated_triangles =
      std::min<std::size_t>(160000u, (fifo.size() / 8u) + 1024u);
  triangles.reserve(estimated_triangles);
  render_events.reserve(estimated_triangles + 256u);
  if (capture_wire_segments) {
    segments.reserve(std::min<std::size_t>(300000u, estimated_triangles * 3u));
  }
  std::uint32_t primitive_count = 0;
  std::uint32_t vertex_count_total = 0;
  std::uint32_t screen_vertex_count = 0;
  std::uint32_t display_list_count = 0;
  std::uint32_t display_list_bytes = 0;
  const auto parse_fifo = [&](auto&& self, const std::uint8_t* data,
                              std::size_t size, std::uint32_t depth) -> void {
    std::size_t pos = 0;
    while (pos < size) {
      const std::size_t start = pos;
      const std::uint8_t opcode = data[pos++];
      if (opcode == 0x00) {
        continue;
      }
      if (opcode == 0x08) {
        if (pos + 5 > size) {
          break;
        }
        const std::uint8_t reg = data[pos++];
        cp_regs[reg] = ReadFifoU32(data, pos);
        pos += 4;
        continue;
      }
      if (opcode == 0x10) {
        if (pos + 4 > size) {
          break;
        }
        const std::uint32_t header = ReadFifoU32(data, pos);
        pos += 4;
        const std::uint32_t count = ((header >> 16) & 0xFFFFu) + 1u;
        const std::uint32_t address = header & 0xFFFFu;
        const std::size_t bytes = static_cast<std::size_t>(count) * 4u;
        if (pos + bytes > size) {
          break;
        }
        for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t xf_address = address + i;
        if (xf_address < xf_regs.size()) {
          xf_regs[xf_address] = ReadFifoU32(data, pos + static_cast<std::size_t>(i) * 4u);
          xf_has[xf_address] = true;
        }
      }
        pos += bytes;
        continue;
      }
      if (opcode >= 0x20 && opcode <= 0x3F) {
        if (pos + 4 > size) {
          break;
        }
        pos += 4;
        continue;
      }
      if (opcode == 0x40) {
        if (pos + 8 > size) {
          break;
        }
        const std::uint32_t address = NormalizeGcAddress(ReadFifoU32(data, pos));
        const std::uint32_t byte_count = ReadFifoU32(data, pos + 4);
        pos += 8;
        if (depth < 4 && byte_count != 0 &&
            byte_count <= 4u * 1024u * 1024u &&
            memory.ContainsMappedRange(address, byte_count)) {
          std::vector<std::uint8_t> display_list(byte_count);
          for (std::uint32_t i = 0; i < byte_count; ++i) {
            display_list[i] = memory.Read8(address + i);
          }
          ++display_list_count;
          display_list_bytes += byte_count;
          self(self, display_list.data(), display_list.size(), depth + 1u);
        }
        continue;
      }
      if (opcode == 0x48) {
        if (pos + 2 > size) {
          break;
        }
        pos += 2;
        continue;
      }
      if (opcode == 0x61) {
        if (pos + 4 > size) {
          break;
        }
        const std::uint32_t value = ReadFifoU32(data, pos);
        const std::uint32_t reg = (value >> 24) & 0xFFu;
        const std::uint32_t payload = value & 0xFFFFFFu;
        bp_regs[reg] = payload;
        if (reg >= 0xE0u && reg <= 0xE7u) {
          const std::uint32_t tev_reg = (reg >> 1) & 0x3u;
          const bool constant = (payload & (1u << 23)) != 0;
          if ((reg & 1u) == 0) {
            (constant ? tev_konst_ra : tev_color_ra)[tev_reg] = payload;
          } else {
            (constant ? tev_konst_bg : tev_color_bg)[tev_reg] = payload;
          }
        }
        if (reg == 0x65u) {
          const std::uint32_t tmem_address = (payload & 0x3FFu) << 9;
          const std::uint32_t byte_count = ((payload >> 10) & 0x7FFu) * 32u;
          const std::uint32_t source_address =
              NormalizeGcAddress((bp_regs[0x64] & 0xFFFFFFu) << 5);
          if (byte_count != 0 && memory.ContainsMappedRange(source_address, byte_count)) {
            const std::uint32_t first_slot = tmem_address >> 9;
            const std::uint32_t last_slot =
                std::min<std::uint32_t>((tmem_address + byte_count + 511u) >> 9,
                                        static_cast<std::uint32_t>(tlut_slots.size()));
            for (std::uint32_t slot = first_slot; slot < last_slot; ++slot) {
              const std::uint32_t slot_tmem = slot << 9;
              GxTlutLoadInfo& info = tlut_slots[slot];
              info.source_address = source_address + (slot_tmem - tmem_address);
              info.tmem_address = slot_tmem;
              info.byte_count = byte_count - (slot_tmem - tmem_address);
              info.valid = true;
            }
          }
        }
        if (reg == 0x52u) {
          GxRenderEvent event;
          event.kind = GxRenderEvent::Kind::Copy;
          event.copy_control = payload;
          event.copy_src_xy = bp_regs[0x49];
          event.copy_src_wh = bp_regs[0x4A];
          event.copy_dest = bp_regs[0x4B];
          event.copy_stride = bp_regs[0x4D];
          event.copy_y_scale = bp_regs[0x4E];
          event.clear_ar = bp_regs[0x4F];
          event.clear_gb = bp_regs[0x50];
          event.clear_z = bp_regs[0x51];
          event.triangle_index = static_cast<std::uint32_t>(triangles.size());
          render_events.push_back(event);
        }
        pos += 4;
        continue;
      }
      const std::uint8_t primitive_opcode = opcode & 0xF8u;
      const std::uint32_t vtxfmt = opcode & 0x7u;
      const bool primitive =
          primitive_opcode == 0x80 || primitive_opcode == 0x90 ||
          primitive_opcode == 0x98 || primitive_opcode == 0xA0 ||
          primitive_opcode == 0xA8 || primitive_opcode == 0xB0 ||
          primitive_opcode == 0xB8;
      if (!primitive) {
        break;
      }
      if (pos + 2 > size) {
        break;
      }
      const std::uint32_t vertex_count =
          (static_cast<std::uint32_t>(data[pos]) << 8) | data[pos + 1];
      pos += 2;
      const GxVertexLayout layout = CurrentGxVertexLayout(cp_regs, vtxfmt);
      if (layout.stride == 0 || !layout.has_position ||
          pos + static_cast<std::size_t>(layout.stride) * vertex_count > size) {
        pos = start;
        break;
      }
      std::vector<GxWireVertex> vertices;
      vertices.reserve(vertex_count);
      for (std::uint32_t i = 0; i < vertex_count; ++i) {
        const std::size_t vertex_offset = pos;
        GxWireVertex vertex;
        for (std::uint32_t tex = 0; tex < 8; ++tex) {
          if (layout.has_tex_matrix[tex]) {
            vertex.tex_matrix[tex] =
                data[vertex_offset + layout.tex_matrix_offset[tex]] & 0x3Fu;
            vertex.has_tex_matrix[tex] = true;
          }
        }
        bool has_position = false;
        if (layout.position_index_bytes != 0) {
          std::uint32_t index = 0;
          if (layout.position_index_bytes == 1) {
            index = data[vertex_offset + layout.position_offset];
          } else {
            index =
                (static_cast<std::uint32_t>(data[vertex_offset + layout.position_offset]) << 8) |
                data[vertex_offset + layout.position_offset + 1];
          }
          has_position = ReadGxPosition(memory, cp_regs, vtxfmt, index, vertex);
        } else {
          has_position = DecodeGxDirectPosition(
              cp_regs, vtxfmt, data + vertex_offset + layout.position_offset,
              layout.position_direct_bytes, vertex);
        }
        if (has_position) {
          if (layout.normal_index_bytes != 0) {
            std::uint32_t normal_index = 0;
            if (layout.normal_index_bytes == 1) {
              normal_index = data[vertex_offset + layout.normal_offset];
            } else {
              normal_index =
                  (static_cast<std::uint32_t>(data[vertex_offset + layout.normal_offset]) << 8) |
                  data[vertex_offset + layout.normal_offset + 1];
            }
            ReadGxNormal(memory, cp_regs, vtxfmt, normal_index, vertex);
          } else if (layout.normal_direct_bytes != 0) {
            DecodeGxNormal(cp_regs, vtxfmt,
                           data + vertex_offset + layout.normal_offset,
                           layout.normal_direct_bytes, vertex);
          }
          vertex.position_matrix = cp_regs[0x30] & 0x3Fu;
          if (layout.has_position_matrix) {
            vertex.position_matrix = data[vertex_offset + layout.position_matrix_offset] & 0x3Fu;
          }
          if (ProjectGxVertex(xf_regs, vertex)) {
            ++screen_vertex_count;
          }
          for (std::uint32_t tex = 0; tex < 8; ++tex) {
            bool has_texcoord = false;
            float tex_u = 0.0f;
            float tex_v = 0.0f;
            if (layout.tex_index_bytes[tex] != 0) {
              std::uint32_t tex_index = 0;
              if (layout.tex_index_bytes[tex] == 1) {
                tex_index = data[vertex_offset + layout.tex_offset[tex]];
              } else {
                tex_index =
                    (static_cast<std::uint32_t>(data[vertex_offset + layout.tex_offset[tex]]) << 8) |
                    data[vertex_offset + layout.tex_offset[tex] + 1];
              }
              has_texcoord =
                  ReadGxTexCoord(memory, cp_regs, vtxfmt, tex, tex_index, tex_u, tex_v);
            } else if (layout.tex_direct_bytes[tex] != 0) {
              has_texcoord = DecodeGxTexCoord(
                  cp_regs, vtxfmt, tex, data + vertex_offset + layout.tex_offset[tex],
                  layout.tex_direct_bytes[tex], tex_u, tex_v);
            }
            if (has_texcoord) {
              std::uint32_t tex_count = 0;
              std::uint32_t tex_format = 0;
              std::uint32_t tex_shift = 0;
              GxTexCoordFormat(cp_regs, vtxfmt, tex, tex_count, tex_format, tex_shift);
              vertex.tex_u[tex] = tex_u;
              vertex.tex_v[tex] = tex_v;
              vertex.has_texcoord[tex] = true;
              vertex.tex_format[tex] = static_cast<std::uint8_t>(tex_format & 0xFFu);
              vertex.tex_shift[tex] = static_cast<std::uint8_t>(tex_shift & 0xFFu);
              if (tex == 0) {
                vertex.u = tex_u;
                vertex.v = tex_v;
                vertex.has_uv = true;
              }
            }
          }
          if (layout.color0_index_bytes != 0) {
            std::uint32_t color_index = 0;
            if (layout.color0_index_bytes == 1) {
              color_index = data[vertex_offset + layout.color0_offset];
            } else {
              color_index =
                  (static_cast<std::uint32_t>(data[vertex_offset + layout.color0_offset]) << 8) |
                  data[vertex_offset + layout.color0_offset + 1];
            }
            ReadGxColor(memory, cp_regs, vtxfmt, color_index, vertex, 0);
          } else if (layout.color0_direct_bytes != 0) {
            DecodeGxColor((cp_regs[0x70 + (vtxfmt & 0x7u)] >> 14) & 0x7u,
                          data + vertex_offset + layout.color0_offset, vertex, 0);
          }
          if (layout.color1_index_bytes != 0) {
            std::uint32_t color_index = 0;
            if (layout.color1_index_bytes == 1) {
              color_index = data[vertex_offset + layout.color1_offset];
            } else {
              color_index =
                  (static_cast<std::uint32_t>(data[vertex_offset + layout.color1_offset]) << 8) |
                  data[vertex_offset + layout.color1_offset + 1];
            }
            ReadGxColor(memory, cp_regs, vtxfmt, color_index, vertex, 1);
          } else if (layout.color1_direct_bytes != 0) {
            DecodeGxColor((cp_regs[0x70 + (vtxfmt & 0x7u)] >> 18) & 0x7u,
                          data + vertex_offset + layout.color1_offset, vertex, 1);
          }
          ApplyGxXfTexgens(xf_regs, xf_has, vertex);
          ApplyGxXfColorChannels(xf_regs, vertex);
          vertices.push_back(vertex);
        }
        pos += layout.stride;
      }
      if (!vertices.empty()) {
          ++primitive_count;
          vertex_count_total += static_cast<std::uint32_t>(vertices.size());
          AddPrimitiveWireSegments(segments, triangles, render_events, vertices,
                                   primitive_opcode, bp_regs, xf_regs, tev_color_ra,
                                   tev_color_bg, tev_konst_ra, tev_konst_bg,
                                   tlut_slots, capture_wire_segments);
      }
    }
  };
  parse_fifo(parse_fifo, fifo.data(), fifo.size(), 0);
  if (triangles.empty() && segments.empty()) {
    message = "no GX position primitives were available for wireframe dump";
    return false;
  }

  bool needs_fallback_projection = force_wire_overlay || (!fast_preview && triangles.empty());
  if (!fast_preview && !needs_fallback_projection) {
    for (const auto& triangle : triangles) {
      if (!triangle.a.has_screen || !triangle.b.has_screen || !triangle.c.has_screen) {
        needs_fallback_projection = true;
        break;
      }
    }
  }
  std::array<float, 3> min_v{0.0f, 0.0f, 0.0f};
  std::array<float, 3> max_v{1.0f, 1.0f, 1.0f};
  std::array<std::uint32_t, 3> axes{0, 1, 2};
  if (needs_fallback_projection) {
    std::array<std::vector<float>, 3> axis_values;
    const auto include = [&](const GxWireVertex& vertex) {
      const std::array<float, 3> values{vertex.x, vertex.y, vertex.z};
      for (std::size_t axis = 0; axis < values.size(); ++axis) {
        if (std::isfinite(values[axis])) {
          axis_values[axis].push_back(values[axis]);
        }
      }
    };
    if (!segments.empty()) {
      for (const auto& segment : segments) {
        include(segment.a);
        include(segment.b);
      }
    } else {
      for (const auto& triangle : triangles) {
        include(triangle.a);
        include(triangle.b);
        include(triangle.c);
      }
    }
    for (std::size_t axis = 0; axis < axis_values.size(); ++axis) {
      auto& values = axis_values[axis];
      if (values.empty()) {
        continue;
      }
      std::sort(values.begin(), values.end());
      const std::size_t low = values.size() / 50;
      const std::size_t high = values.size() - 1 - low;
      min_v[axis] = values[low];
      max_v[axis] = values[std::max(low, high)];
    }
    std::sort(axes.begin(), axes.end(), [&](std::uint32_t lhs, std::uint32_t rhs) {
      return (max_v[lhs] - min_v[lhs]) > (max_v[rhs] - min_v[rhs]);
    });
  }
  const std::uint32_t axis_x = axes[0];
  const std::uint32_t axis_y = axes[1];
  float range_x = max_v[axis_x] - min_v[axis_x];
  float range_y = max_v[axis_y] - min_v[axis_y];
  if (range_x < 0.0001f) {
    range_x = 1.0f;
  }
  if (range_y < 0.0001f) {
    range_y = 1.0f;
  }

  constexpr int kWidth = 640;
  constexpr int kHeight = 480;
  std::vector<std::uint8_t> pixels(kWidth * kHeight * 3, 10);
  std::vector<std::uint8_t> alpha_pixels(kWidth * kHeight, 255);
  std::vector<float> depth_buffer(kWidth * kHeight,
                                  std::numeric_limits<float>::infinity());
  if (efb_argb != nullptr && efb_argb->size() >= static_cast<std::size_t>(kWidth * kHeight)) {
    for (int y = 0; y < kHeight; ++y) {
      for (int x = 0; x < kWidth; ++x) {
        const std::uint32_t argb = (*efb_argb)[static_cast<std::size_t>(y) * kWidth + x];
        if (argb == 0) {
          continue;
        }
        const std::size_t offset = (static_cast<std::size_t>(y) * kWidth + x) * 3;
        pixels[offset + 0] = static_cast<std::uint8_t>((argb >> 16) & 0xFFu);
        pixels[offset + 1] = static_cast<std::uint8_t>((argb >> 8) & 0xFFu);
        pixels[offset + 2] = static_cast<std::uint8_t>(argb & 0xFFu);
        alpha_pixels[static_cast<std::size_t>(y) * kWidth + x] =
            static_cast<std::uint8_t>((argb >> 24) & 0xFFu);
      }
    }
  }
  const auto project = [&](const GxWireVertex& vertex) {
    if (vertex.has_screen) {
      const int x =
          std::clamp(static_cast<int>(std::lround(vertex.screen_x)), 0, kWidth - 1);
      const int y =
          std::clamp(static_cast<int>(std::lround(vertex.screen_y)), 0, kHeight - 1);
      return std::pair<int, int>{x, y};
    }
    const std::array<float, 3> values{vertex.x, vertex.y, vertex.z};
    const float nx = (values[axis_x] - min_v[axis_x]) / range_x;
    const float ny = (values[axis_y] - min_v[axis_y]) / range_y;
    const int x = std::clamp(static_cast<int>(nx * (kWidth - 41)) + 20, 0, kWidth - 1);
    const int y = std::clamp(kHeight - 21 - static_cast<int>(ny * (kHeight - 41)), 0, kHeight - 1);
    return std::pair<int, int>{x, y};
  };
  float screen_min_x = std::numeric_limits<float>::infinity();
  float screen_min_y = std::numeric_limits<float>::infinity();
  float screen_max_x = -std::numeric_limits<float>::infinity();
  float screen_max_y = -std::numeric_limits<float>::infinity();
  std::uint32_t raw_screen_vertices = 0;
  std::uint32_t raw_screen_in_bounds = 0;
  const bool collect_diagnostics = !fast_preview;
  GxTextureSampleCache texture_sample_cache(fast_preview ? (1u << 15) : (1u << 16));
  std::unordered_map<std::uint64_t, GxBrightSourceStats> bright_probe_sources;
  std::unordered_map<std::uint64_t, GxBrightSourceStats> bright_probe_triangles;
  std::unordered_map<std::uint64_t, GxBrightSourceStats> dark_probe_sources;
  std::unordered_map<std::uint64_t, GxBrightSourceStats> dark_probe_triangles;
  std::unordered_map<std::uint64_t, GxBrightSourceStats> orange_probe_sources;
  std::unordered_map<std::uint64_t, GxBrightSourceStats> orange_probe_triangles;
  std::uint32_t bright_probe_pixels = 0;
  std::uint32_t dark_probe_pixels = 0;
  std::uint32_t orange_probe_pixels = 0;
  struct GxPixelProbeStats {
    int x = 0;
    int y = 0;
    std::uint32_t covered = 0;
    std::uint32_t passed = 0;
    std::uint32_t alpha_failed = 0;
    std::uint32_t depth_failed = 0;
    std::uint32_t span_rejected_cover = 0;
    std::uint32_t scissor_rejected_cover = 0;
    std::uint32_t cull_rejected_cover = 0;
    std::uint32_t degenerate_rejected_cover = 0;
    std::uint32_t writes = 0;
    std::uint32_t last_triangle = 0;
    std::uint32_t last_source = 0;
    std::uint32_t last_texture = 0;
    std::uint32_t last_format = 0;
    std::uint32_t last_blend = 0;
    std::uint32_t last_z_mode = 0;
    std::uint32_t last_color_env = 0;
    std::uint32_t last_alpha_env = 0;
    std::uint32_t last_channel = 0;
    std::uint32_t last_wrap_s = 0;
    std::uint32_t last_wrap_t = 0;
    std::uint32_t last_min_filter = 0;
    std::uint32_t last_mag_filter = 0;
    std::uint32_t last_mipmap_filter = 0;
    std::uint32_t last_texcoord = 0;
    std::uint32_t last_texgen = 0;
    std::uint32_t last_matrix_index = 0;
    std::uint32_t last_dual_tex = 0;
    std::uint32_t last_tex_format = 0;
    std::uint32_t last_tex_shift = 0;
    std::array<std::uint8_t, 4> last_rgba{};
    std::array<int, 4> last_ras0{};
    float last_z = 0.0f;
    float last_u = std::numeric_limits<float>::quiet_NaN();
    float last_v = std::numeric_limits<float>::quiet_NaN();
    float last_lod = std::numeric_limits<float>::quiet_NaN();
  };
  std::array<GxPixelProbeStats, 5> pixel_probes{{
      {450, 250},
      {500, 350},
      {520, 300},
      {580, 350},
      {610, 430},
  }};
  const auto find_pixel_probe = [&](int x, int y) -> GxPixelProbeStats* {
    if (!collect_diagnostics) {
      return nullptr;
    }
    for (auto& probe : pixel_probes) {
      if (probe.x == x && probe.y == y) {
        return &probe;
      }
    }
    return nullptr;
  };
  const auto triangle_covers_probe_raw = [&](const GxWireTriangle& triangle,
                                             int x, int y) {
    const auto raw_edge = [](float ax, float ay, float bx, float by, float px,
                             float py) {
      return (px - ax) * (by - ay) - (py - ay) * (bx - ax);
    };
    if (!triangle.a.has_screen || !triangle.b.has_screen || !triangle.c.has_screen) {
      return false;
    }
    const float ax = triangle.a.screen_x;
    const float ay = triangle.a.screen_y;
    const float bx = triangle.b.screen_x;
    const float by = triangle.b.screen_y;
    const float cx = triangle.c.screen_x;
    const float cy = triangle.c.screen_y;
    if (!std::isfinite(ax) || !std::isfinite(ay) || !std::isfinite(bx) ||
        !std::isfinite(by) || !std::isfinite(cx) || !std::isfinite(cy)) {
      return false;
    }
    const float area = raw_edge(ax, ay, bx, by, cx, cy);
    if (std::fabs(area) < 0.5f) {
      return false;
    }
    const float px = static_cast<float>(x) + 0.5f;
    const float py = static_cast<float>(y) + 0.5f;
    const float e0 = raw_edge(ax, ay, bx, by, px, py);
    const float e1 = raw_edge(bx, by, cx, cy, px, py);
    const float e2 = raw_edge(cx, cy, ax, ay, px, py);
    return (e0 >= 0.0f && e1 >= 0.0f && e2 >= 0.0f) ||
           (e0 <= 0.0f && e1 <= 0.0f && e2 <= 0.0f);
  };
  const auto record_probe_reject_cover = [&](const GxWireTriangle& triangle,
                                             std::uint32_t reject_kind) {
    if (!collect_diagnostics) {
      return;
    }
    for (auto& probe : pixel_probes) {
      if (!triangle_covers_probe_raw(triangle, probe.x, probe.y)) {
        continue;
      }
      switch (reject_kind) {
        case 0:
          ++probe.span_rejected_cover;
          break;
        case 1:
          ++probe.scissor_rejected_cover;
          break;
        case 2:
          ++probe.cull_rejected_cover;
          break;
        case 3:
          ++probe.degenerate_rejected_cover;
          break;
      }
    }
  };
  const auto record_pixel_probe_write = [&](int x, int y, std::uint8_t r,
                                            std::uint8_t g, std::uint8_t b,
                                            std::uint8_t a,
                                            GxBrightPixelSource source,
                                            float u, float v, float lod,
                                            float z,
                                            const GxPreviewColor& ras0,
                                            const GxWireTriangle& triangle,
                                            std::uint32_t triangle_id) {
    if (!collect_diagnostics) {
      return;
    }
    GxPixelProbeStats* probe = find_pixel_probe(x, y);
    if (probe == nullptr) {
      return;
    }
    ++probe->writes;
    probe->last_triangle = triangle_id;
    probe->last_source = source.source;
    probe->last_texture = source.address;
    probe->last_format = source.format;
    probe->last_blend = triangle.blend_mode;
    probe->last_z_mode = triangle.z_mode;
    probe->last_color_env = triangle.tev_stages[0].color_env;
    probe->last_alpha_env = triangle.tev_stages[0].alpha_env;
    probe->last_channel = triangle.tev_stages[0].texture.color_channel;
    if (source.address == triangle.texture_address && source.format == triangle.texture_format) {
      probe->last_wrap_s = triangle.texture_wrap_s;
      probe->last_wrap_t = triangle.texture_wrap_t;
      probe->last_min_filter = triangle.texture_min_filter;
      probe->last_mag_filter = triangle.texture_mag_filter;
      probe->last_mipmap_filter = triangle.texture_mipmap_filter;
      probe->last_texcoord = 0;
    }
    for (std::uint32_t stage = 0;
         stage < std::clamp<std::uint32_t>(triangle.tev_stage_count, 1u, 16u);
         ++stage) {
      const GxTextureStageInfo& texture = triangle.tev_stages[stage].texture;
      if (source.address == texture.address && source.format == texture.format &&
          source.width == texture.width && source.height == texture.height) {
        probe->last_wrap_s = texture.wrap_s;
        probe->last_wrap_t = texture.wrap_t;
        probe->last_min_filter = texture.min_filter;
        probe->last_mag_filter = texture.mag_filter;
        probe->last_mipmap_filter = texture.mipmap_filter;
        probe->last_texcoord = texture.texcoord;
        const std::uint32_t texcoord = texture.texcoord & 0x7u;
        probe->last_texgen = triangle.xf_texgen[texcoord];
        probe->last_tex_format = triangle.a.tex_format[texcoord];
        probe->last_tex_shift = triangle.a.tex_shift[texcoord];
        probe->last_matrix_index =
            texcoord < 4u
                ? (triangle.xf_matrix_index_a >> (6u + texcoord * 6u)) & 0x3Fu
                : (triangle.xf_matrix_index_b >> ((texcoord - 4u) * 6u)) & 0x3Fu;
        probe->last_dual_tex = triangle.xf_dual_tex;
        break;
      }
    }
    probe->last_rgba = {r, g, b, a};
    probe->last_ras0 = {ras0.r, ras0.g, ras0.b, ras0.a};
    probe->last_z = z;
    probe->last_u = u;
    probe->last_v = v;
    probe->last_lod = lod;
  };
  const auto bright_source_key = [](std::uint32_t source, std::uint32_t format,
                                    std::uint32_t address,
                                    std::uint32_t tev_stages) {
    return (static_cast<std::uint64_t>(source & 0xFFu) << 56) |
           (static_cast<std::uint64_t>(format & 0xFFu) << 48) |
           (static_cast<std::uint64_t>(tev_stages & 0xFFu) << 40) |
           static_cast<std::uint64_t>(address);
  };
  const auto record_bright_probe = [&](int x, int y, std::uint8_t r,
                                       std::uint8_t g, std::uint8_t b,
                                       GxBrightPixelSource source,
                                       float u, float v, float z, std::uint8_t alpha,
                                       float lod,
                                       const GxPreviewColor& ras0,
                                       const GxWireTriangle& triangle,
                                       std::uint32_t triangle_id) {
    if (!collect_diagnostics) {
      return;
    }
    constexpr int kProbeMinX = 340;
    constexpr int kProbeMinY = 220;
    if (x < kProbeMinX || y < kProbeMinY) {
      return;
    }
    const int sum = static_cast<int>(r) + static_cast<int>(g) + static_cast<int>(b);
    const int range = std::max({static_cast<int>(r), static_cast<int>(g), static_cast<int>(b)}) -
                      std::min({static_cast<int>(r), static_cast<int>(g), static_cast<int>(b)});
    if (sum < 500 || range > 130) {
      return;
    }
    ++bright_probe_pixels;
    const auto update_stats = [&](GxBrightSourceStats& stats) {
      if (stats.count == 0) {
        stats.source = source;
        stats.triangle_id = triangle_id;
        stats.blend_mode = triangle.blend_mode;
        stats.color_env = triangle.tev_stages[0].color_env;
        stats.alpha_env = triangle.tev_stages[0].alpha_env;
        stats.color_channel = triangle.tev_stages[0].texture.color_channel;
        const GxPreviewColor k0 = DecodeTevReg(triangle.tev_kra[0], triangle.tev_kbg[0]);
        stats.k0 = {k0.r, k0.g, k0.b, k0.a};
        stats.stage_count = std::clamp<std::uint32_t>(triangle.tev_stage_count, 1u, 16u);
        stats.xf_num_colors = triangle.xf_num_colors;
        stats.xf_ambient = triangle.xf_ambient;
        stats.xf_material = triangle.xf_material;
        stats.xf_color_control = triangle.xf_color_control;
        stats.xf_alpha_control = triangle.xf_alpha_control;
        for (std::uint32_t stage = 0; stage < stats.stage_count; ++stage) {
          stats.stage_color_env[stage] = triangle.tev_stages[stage].color_env;
          stats.stage_alpha_env[stage] = triangle.tev_stages[stage].alpha_env;
          stats.stage_ksel[stage] = triangle.tev_stages[stage].ksel;
          stats.stage_color_channel[stage] =
              triangle.tev_stages[stage].texture.color_channel;
          stats.stage_texture_address[stage] =
              triangle.tev_stages[stage].texture.address;
          stats.stage_texture_format[stage] =
              triangle.tev_stages[stage].texture.format;
          stats.stage_texture_texmap[stage] =
              triangle.tev_stages[stage].texture.texmap;
          stats.stage_texture_texcoord[stage] =
              triangle.tev_stages[stage].texture.texcoord;
          stats.stage_texture_enabled[stage] =
              triangle.tev_stages[stage].texture.enabled ? 1u : 0u;
        }
        stats.has_state = true;
      }
      ++stats.count;
      stats.min_x = std::min(stats.min_x, static_cast<std::uint32_t>(x));
      stats.min_y = std::min(stats.min_y, static_cast<std::uint32_t>(y));
      stats.max_x = std::max(stats.max_x, static_cast<std::uint32_t>(x));
      stats.max_y = std::max(stats.max_y, static_cast<std::uint32_t>(y));
      if (std::isfinite(u) && std::isfinite(v)) {
        stats.has_uv = true;
        stats.min_u = std::min(stats.min_u, u);
        stats.max_u = std::max(stats.max_u, u);
        stats.min_v = std::min(stats.min_v, v);
        stats.max_v = std::max(stats.max_v, v);
      }
      if (std::isfinite(z)) {
        stats.has_z = true;
        stats.min_z = std::min(stats.min_z, z);
        stats.max_z = std::max(stats.max_z, z);
      }
      if (std::isfinite(lod)) {
        stats.has_lod = true;
        stats.min_lod = std::min(stats.min_lod, lod);
        stats.max_lod = std::max(stats.max_lod, lod);
      }
      stats.has_ras0 = true;
      const std::array<int, 4> ras_components{ras0.r, ras0.g, ras0.b, ras0.a};
      for (std::size_t component = 0; component < ras_components.size(); ++component) {
        stats.min_ras0[component] = std::min(stats.min_ras0[component], ras_components[component]);
        stats.max_ras0[component] = std::max(stats.max_ras0[component], ras_components[component]);
      }
      stats.has_alpha = true;
      stats.min_alpha = std::min<std::uint32_t>(stats.min_alpha, alpha);
      stats.max_alpha = std::max<std::uint32_t>(stats.max_alpha, alpha);
    };
    const std::uint64_t source_key =
        bright_source_key(source.source, source.format, source.address,
                          source.tev_stages);
    update_stats(bright_probe_sources[source_key]);
    const std::uint64_t triangle_key =
        source_key ^ (static_cast<std::uint64_t>(triangle_id) * 0x9E3779B97F4A7C15ull);
    update_stats(bright_probe_triangles[triangle_key]);
  };
  const auto record_dark_probe = [&](int x, int y, std::uint8_t r,
                                     std::uint8_t g, std::uint8_t b,
                                     GxBrightPixelSource source,
                                     float u, float v, float z, std::uint8_t alpha,
                                     const GxPreviewColor& ras0,
                                     const GxWireTriangle& triangle,
                                     std::uint32_t triangle_id) {
    if (!collect_diagnostics) {
      return;
    }
    constexpr int kProbeMinY = 120;
    if (y < kProbeMinY) {
      return;
    }
    const int sum = static_cast<int>(r) + static_cast<int>(g) + static_cast<int>(b);
    const int range = std::max({static_cast<int>(r), static_cast<int>(g), static_cast<int>(b)}) -
                      std::min({static_cast<int>(r), static_cast<int>(g), static_cast<int>(b)});
    if (sum > 96 || range > 72) {
      return;
    }
    ++dark_probe_pixels;
    const auto update_stats = [&](GxBrightSourceStats& stats) {
      if (stats.count == 0) {
        stats.source = source;
        stats.triangle_id = triangle_id;
        stats.blend_mode = triangle.blend_mode;
        stats.color_env = triangle.tev_stages[0].color_env;
        stats.alpha_env = triangle.tev_stages[0].alpha_env;
        stats.color_channel = triangle.tev_stages[0].texture.color_channel;
        const GxPreviewColor k0 = DecodeTevReg(triangle.tev_kra[0], triangle.tev_kbg[0]);
        stats.k0 = {k0.r, k0.g, k0.b, k0.a};
        stats.stage_count = std::clamp<std::uint32_t>(triangle.tev_stage_count, 1u, 16u);
        stats.xf_num_colors = triangle.xf_num_colors;
        stats.xf_ambient = triangle.xf_ambient;
        stats.xf_material = triangle.xf_material;
        stats.xf_color_control = triangle.xf_color_control;
        stats.xf_alpha_control = triangle.xf_alpha_control;
        for (std::uint32_t stage = 0; stage < stats.stage_count; ++stage) {
          stats.stage_color_env[stage] = triangle.tev_stages[stage].color_env;
          stats.stage_alpha_env[stage] = triangle.tev_stages[stage].alpha_env;
          stats.stage_ksel[stage] = triangle.tev_stages[stage].ksel;
          stats.stage_color_channel[stage] =
              triangle.tev_stages[stage].texture.color_channel;
          stats.stage_texture_address[stage] =
              triangle.tev_stages[stage].texture.address;
          stats.stage_texture_format[stage] =
              triangle.tev_stages[stage].texture.format;
          stats.stage_texture_texmap[stage] =
              triangle.tev_stages[stage].texture.texmap;
          stats.stage_texture_texcoord[stage] =
              triangle.tev_stages[stage].texture.texcoord;
          stats.stage_texture_enabled[stage] =
              triangle.tev_stages[stage].texture.enabled ? 1u : 0u;
        }
        stats.has_state = true;
      }
      ++stats.count;
      stats.min_x = std::min(stats.min_x, static_cast<std::uint32_t>(x));
      stats.min_y = std::min(stats.min_y, static_cast<std::uint32_t>(y));
      stats.max_x = std::max(stats.max_x, static_cast<std::uint32_t>(x));
      stats.max_y = std::max(stats.max_y, static_cast<std::uint32_t>(y));
      if (std::isfinite(u) && std::isfinite(v)) {
        stats.has_uv = true;
        stats.min_u = std::min(stats.min_u, u);
        stats.max_u = std::max(stats.max_u, u);
        stats.min_v = std::min(stats.min_v, v);
        stats.max_v = std::max(stats.max_v, v);
      }
      if (std::isfinite(z)) {
        stats.has_z = true;
        stats.min_z = std::min(stats.min_z, z);
        stats.max_z = std::max(stats.max_z, z);
      }
      stats.has_ras0 = true;
      const std::array<int, 4> ras_components{ras0.r, ras0.g, ras0.b, ras0.a};
      for (std::size_t component = 0; component < ras_components.size(); ++component) {
        stats.min_ras0[component] = std::min(stats.min_ras0[component], ras_components[component]);
        stats.max_ras0[component] = std::max(stats.max_ras0[component], ras_components[component]);
      }
      stats.has_alpha = true;
      stats.min_alpha = std::min<std::uint32_t>(stats.min_alpha, alpha);
      stats.max_alpha = std::max<std::uint32_t>(stats.max_alpha, alpha);
    };
    const std::uint64_t source_key =
        bright_source_key(source.source, source.format, source.address,
                          source.tev_stages);
    update_stats(dark_probe_sources[source_key]);
    const std::uint64_t triangle_key =
        source_key ^ (static_cast<std::uint64_t>(triangle_id) * 0x9E3779B97F4A7C15ull);
    update_stats(dark_probe_triangles[triangle_key]);
  };
  const auto record_orange_probe = [&](int x, int y, std::uint8_t r,
                                       std::uint8_t g, std::uint8_t b,
                                       GxBrightPixelSource source,
                                       float u, float v, float z, std::uint8_t alpha,
                                       const GxPreviewColor& ras0,
                                       const GxWireTriangle& triangle,
                                       std::uint32_t triangle_id) {
    if (!collect_diagnostics) {
      return;
    }
    if (y > 150 || r < 180 || g < 70 || g > 210 || b > 96 ||
        r < g + 36 || g < b + 36) {
      return;
    }
    ++orange_probe_pixels;
    const auto update_stats = [&](GxBrightSourceStats& stats) {
      if (stats.count == 0) {
        stats.source = source;
        stats.triangle_id = triangle_id;
        stats.blend_mode = triangle.blend_mode;
        stats.color_env = triangle.tev_stages[0].color_env;
        stats.alpha_env = triangle.tev_stages[0].alpha_env;
        stats.color_channel = triangle.tev_stages[0].texture.color_channel;
        const GxPreviewColor k0 = DecodeTevReg(triangle.tev_kra[0], triangle.tev_kbg[0]);
        stats.k0 = {k0.r, k0.g, k0.b, k0.a};
        stats.stage_count = std::clamp<std::uint32_t>(triangle.tev_stage_count, 1u, 16u);
        stats.xf_num_colors = triangle.xf_num_colors;
        stats.xf_ambient = triangle.xf_ambient;
        stats.xf_material = triangle.xf_material;
        stats.xf_color_control = triangle.xf_color_control;
        stats.xf_alpha_control = triangle.xf_alpha_control;
        for (std::uint32_t stage = 0; stage < stats.stage_count; ++stage) {
          stats.stage_color_env[stage] = triangle.tev_stages[stage].color_env;
          stats.stage_alpha_env[stage] = triangle.tev_stages[stage].alpha_env;
          stats.stage_ksel[stage] = triangle.tev_stages[stage].ksel;
          stats.stage_color_channel[stage] =
              triangle.tev_stages[stage].texture.color_channel;
          stats.stage_texture_address[stage] =
              triangle.tev_stages[stage].texture.address;
          stats.stage_texture_format[stage] =
              triangle.tev_stages[stage].texture.format;
          stats.stage_texture_texmap[stage] =
              triangle.tev_stages[stage].texture.texmap;
          stats.stage_texture_texcoord[stage] =
              triangle.tev_stages[stage].texture.texcoord;
          stats.stage_texture_enabled[stage] =
              triangle.tev_stages[stage].texture.enabled ? 1u : 0u;
        }
        stats.has_state = true;
      }
      ++stats.count;
      stats.min_x = std::min(stats.min_x, static_cast<std::uint32_t>(x));
      stats.min_y = std::min(stats.min_y, static_cast<std::uint32_t>(y));
      stats.max_x = std::max(stats.max_x, static_cast<std::uint32_t>(x));
      stats.max_y = std::max(stats.max_y, static_cast<std::uint32_t>(y));
      if (std::isfinite(u) && std::isfinite(v)) {
        stats.has_uv = true;
        stats.min_u = std::min(stats.min_u, u);
        stats.max_u = std::max(stats.max_u, u);
        stats.min_v = std::min(stats.min_v, v);
        stats.max_v = std::max(stats.max_v, v);
      }
      if (std::isfinite(z)) {
        stats.has_z = true;
        stats.min_z = std::min(stats.min_z, z);
        stats.max_z = std::max(stats.max_z, z);
      }
      stats.has_ras0 = true;
      const std::array<int, 4> ras_components{ras0.r, ras0.g, ras0.b, ras0.a};
      for (std::size_t component = 0; component < ras_components.size(); ++component) {
        stats.min_ras0[component] = std::min(stats.min_ras0[component], ras_components[component]);
        stats.max_ras0[component] = std::max(stats.max_ras0[component], ras_components[component]);
      }
      stats.has_alpha = true;
      stats.min_alpha = std::min<std::uint32_t>(stats.min_alpha, alpha);
      stats.max_alpha = std::max<std::uint32_t>(stats.max_alpha, alpha);
    };
    const std::uint64_t source_key =
        bright_source_key(source.source, source.format, source.address,
                          source.tev_stages);
    update_stats(orange_probe_sources[source_key]);
    const std::uint64_t triangle_key =
        source_key ^ (static_cast<std::uint64_t>(triangle_id) * 0x9E3779B97F4A7C15ull);
    update_stats(orange_probe_triangles[triangle_key]);
  };
  const auto include_screen = [&](const GxWireVertex& vertex) {
    if (!vertex.has_screen || !std::isfinite(vertex.screen_x) ||
        !std::isfinite(vertex.screen_y)) {
      return;
    }
    ++raw_screen_vertices;
    screen_min_x = std::min(screen_min_x, vertex.screen_x);
    screen_min_y = std::min(screen_min_y, vertex.screen_y);
    screen_max_x = std::max(screen_max_x, vertex.screen_x);
    screen_max_y = std::max(screen_max_y, vertex.screen_y);
    if (vertex.screen_x >= 0.0f && vertex.screen_x < static_cast<float>(kWidth) &&
        vertex.screen_y >= 0.0f && vertex.screen_y < static_cast<float>(kHeight)) {
      ++raw_screen_in_bounds;
    }
  };
  for (const auto& triangle : triangles) {
    include_screen(triangle.a);
    include_screen(triangle.b);
    include_screen(triangle.c);
  }
  const auto put = [&](int x, int y, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    if (x < 0 || x >= kWidth || y < 0 || y >= kHeight) {
      return;
    }
    const std::size_t offset = (static_cast<std::size_t>(y) * kWidth + x) * 3;
    pixels[offset + 0] = std::max(pixels[offset + 0], r);
    pixels[offset + 1] = std::max(pixels[offset + 1], g);
    pixels[offset + 2] = std::max(pixels[offset + 2], b);
  };
  const auto set_pixel = [&](int x, int y, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    if (x < 0 || x >= kWidth || y < 0 || y >= kHeight) {
      return;
    }
    const std::size_t offset = (static_cast<std::size_t>(y) * kWidth + x) * 3;
    pixels[offset + 0] = r;
    pixels[offset + 1] = g;
    pixels[offset + 2] = b;
  };
  bool color_draw_since_clear = false;
  const auto clear_depth = [&](std::uint32_t clear_z) {
    const float normalized =
        static_cast<float>(clear_z & 0x00FFFFFFu) / static_cast<float>(0x00FFFFFFu);
    std::fill(depth_buffer.begin(), depth_buffer.end(), normalized);
  };
  const auto clear_color = [&](std::uint32_t clear_ar, std::uint32_t clear_gb) {
    const std::uint8_t a = static_cast<std::uint8_t>((clear_ar >> 8) & 0xFFu);
    const std::uint8_t r = static_cast<std::uint8_t>(clear_ar & 0xFFu);
    const std::uint8_t g = static_cast<std::uint8_t>((clear_gb >> 8) & 0xFFu);
    const std::uint8_t b = static_cast<std::uint8_t>(clear_gb & 0xFFu);
    for (std::size_t offset = 0; offset + 2 < pixels.size(); offset += 3) {
      pixels[offset + 0] = r;
      pixels[offset + 1] = g;
      pixels[offset + 2] = b;
    }
    std::fill(alpha_pixels.begin(), alpha_pixels.end(), a);
    color_draw_since_clear = false;
  };
  std::vector<std::uint8_t> presented_pixels;
  std::vector<std::uint8_t> presented_alpha_pixels;
  bool has_presented_pixels = false;
  const auto decode_xfb_to_present = [&](const GxEfbCopybackResult& copyback) {
    if (!copyback.xfb || copyback.width == 0 || copyback.height == 0 ||
        copyback.width > static_cast<std::uint32_t>(kWidth) ||
        copyback.height > static_cast<std::uint32_t>(kHeight) ||
        copyback.stride == 0) {
      return false;
    }
    const std::uint64_t covered_range =
        static_cast<std::uint64_t>(copyback.height - 1u) * copyback.stride +
        ((copyback.width + 1u) / 2u) * 4u;
    if (covered_range == 0 ||
        !memory.ContainsMappedRange(copyback.dest, static_cast<std::size_t>(covered_range))) {
      return false;
    }
    std::vector<std::uint8_t> xfb_pixels(kWidth * kHeight * 3, 0);
    std::vector<std::uint8_t> xfb_alpha(kWidth * kHeight, 255);
    const auto to_rgb = [](std::uint8_t y, std::uint8_t u, std::uint8_t v,
                           std::uint8_t& r, std::uint8_t& g, std::uint8_t& b) {
      const int c = static_cast<int>(y) - 16;
      const int d = static_cast<int>(u) - 128;
      const int e = static_cast<int>(v) - 128;
      r = ToU8((298 * c + 409 * e + 128) >> 8);
      g = ToU8((298 * c - 100 * d - 208 * e + 128) >> 8);
      b = ToU8((298 * c + 516 * d + 128) >> 8);
    };
    for (std::uint32_t y = 0; y < copyback.height; ++y) {
      for (std::uint32_t x = 0; x < copyback.width; x += 2u) {
        const std::uint32_t address = copyback.dest + y * copyback.stride + (x / 2u) * 4u;
        std::uint32_t yuyv = 0;
        if (!memory.TryRead32(address, yuyv)) {
          return false;
        }
        const std::uint8_t y0 = static_cast<std::uint8_t>(yuyv >> 24);
        const std::uint8_t u = static_cast<std::uint8_t>((yuyv >> 16) & 0xFFu);
        const std::uint8_t y1 = static_cast<std::uint8_t>((yuyv >> 8) & 0xFFu);
        const std::uint8_t v = static_cast<std::uint8_t>(yuyv & 0xFFu);
        std::uint8_t r = 0;
        std::uint8_t g = 0;
        std::uint8_t b = 0;
        to_rgb(y0, u, v, r, g, b);
        std::size_t offset =
            (static_cast<std::size_t>(y) * kWidth + x) * 3u;
        xfb_pixels[offset + 0] = r;
        xfb_pixels[offset + 1] = g;
        xfb_pixels[offset + 2] = b;
        if (x + 1u < copyback.width) {
          to_rgb(y1, u, v, r, g, b);
          offset += 3u;
          xfb_pixels[offset + 0] = r;
          xfb_pixels[offset + 1] = g;
          xfb_pixels[offset + 2] = b;
        }
      }
    }
    presented_pixels = std::move(xfb_pixels);
    presented_alpha_pixels = std::move(xfb_alpha);
    has_presented_pixels = true;
    return true;
  };
  const auto compare_depth = [](float incoming, float current, std::uint32_t func) {
    if (!std::isfinite(incoming)) {
      return false;
    }
    switch (func & 0x7u) {
      case 0: // Never
        return false;
      case 1: // Less
        return incoming < current;
      case 2: // Equal
        return std::fabs(incoming - current) <= 0.00001f;
      case 3: // LEqual
        return incoming <= current || std::fabs(incoming - current) <= 0.00001f;
      case 4: // Greater
        return incoming > current;
      case 5: // NEqual
        return std::fabs(incoming - current) > 0.00001f;
      case 6: // GEqual
        return incoming >= current || std::fabs(incoming - current) <= 0.00001f;
      case 7: // Always
      default:
        return true;
    }
  };
  const auto blend_pixel = [&](int x, int y, std::uint8_t r, std::uint8_t g,
                               std::uint8_t b, std::uint8_t a,
                               std::uint32_t blend_mode,
                               bool color_update_enabled,
                               bool alpha_update_enabled) {
    if (x < 0 || x >= kWidth || y < 0 || y >= kHeight) {
      return;
    }
    const bool blend_enabled = (blend_mode & 0x1u) != 0;
    const bool subtract_blend = (blend_mode & (1u << 11)) != 0;
    const std::size_t alpha_offset = static_cast<std::size_t>(y) * kWidth + x;
    if (!color_update_enabled) {
      if (alpha_update_enabled) {
        alpha_pixels[alpha_offset] = a;
      }
      return;
    }
    if (!blend_enabled) {
      set_pixel(x, y, r, g, b);
      if (alpha_update_enabled) {
        alpha_pixels[alpha_offset] = a;
      }
      return;
    }
    const std::size_t offset = (static_cast<std::size_t>(y) * kWidth + x) * 3;
    const std::array<std::uint8_t, 3> src{r, g, b};
    const std::array<std::uint8_t, 3> dst{pixels[offset + 0], pixels[offset + 1],
                                          pixels[offset + 2]};
    const std::uint8_t dst_alpha = alpha_pixels[alpha_offset];
    const std::uint32_t dst_factor = (blend_mode >> 5) & 0x7u;
    const std::uint32_t src_factor = (blend_mode >> 8) & 0x7u;
    const auto src_blend_factor_alpha = [&](std::uint32_t factor) {
      switch (factor) {
        case 0: return 0;
        case 1: return 255;
        case 2: return static_cast<int>(dst_alpha);
        case 3: return 255 - static_cast<int>(dst_alpha);
        case 4: return static_cast<int>(a);
        case 5: return 255 - static_cast<int>(a);
        case 6: return static_cast<int>(dst_alpha);
        case 7: return 255 - static_cast<int>(dst_alpha);
      }
      return 255;
    };
    const auto dst_blend_factor_alpha = [&](std::uint32_t factor) {
      switch (factor) {
        case 0: return 0;
        case 1: return 255;
        case 2: return static_cast<int>(a);
        case 3: return 255 - static_cast<int>(a);
        case 4: return static_cast<int>(a);
        case 5: return 255 - static_cast<int>(a);
        case 6: return static_cast<int>(dst_alpha);
        case 7: return 255 - static_cast<int>(dst_alpha);
      }
      return 255;
    };
    const auto src_blend_factor = [&](std::uint32_t factor, std::size_t channel) {
      switch (factor) {
        case 0: return 0;
        case 1: return 255;
        case 2: return static_cast<int>(dst[channel]);
        case 3: return 255 - static_cast<int>(dst[channel]);
        case 4: return static_cast<int>(a);
        case 5: return 255 - static_cast<int>(a);
        case 6: return static_cast<int>(dst_alpha);
        case 7: return 255 - static_cast<int>(dst_alpha);
      }
      return 255;
    };
    const auto dst_blend_factor = [&](std::uint32_t factor, std::size_t channel) {
      switch (factor) {
        case 0: return 0;
        case 1: return 255;
        case 2: return static_cast<int>(src[channel]);
        case 3: return 255 - static_cast<int>(src[channel]);
        case 4: return static_cast<int>(a);
        case 5: return 255 - static_cast<int>(a);
        case 6: return static_cast<int>(dst_alpha);
        case 7: return 255 - static_cast<int>(dst_alpha);
      }
      return 255;
    };
    for (std::size_t channel = 0; channel < 3; ++channel) {
      const int src_term =
          static_cast<int>(src[channel]) * src_blend_factor(src_factor, channel) / 255;
      const int dst_term =
          static_cast<int>(dst[channel]) * dst_blend_factor(dst_factor, channel) / 255;
      const int value = subtract_blend ? dst_term - src_term : src_term + dst_term;
      pixels[offset + channel] =
          static_cast<std::uint8_t>(std::clamp(value, 0, 255));
    }
    if (alpha_update_enabled) {
      const int src_alpha_term =
          static_cast<int>(a) * src_blend_factor_alpha(src_factor) / 255;
      const int dst_alpha_term =
          static_cast<int>(dst_alpha) * dst_blend_factor_alpha(dst_factor) / 255;
      const int alpha_value =
          subtract_blend ? dst_alpha_term - src_alpha_term
                         : src_alpha_term + dst_alpha_term;
      alpha_pixels[alpha_offset] =
          static_cast<std::uint8_t>(std::clamp(alpha_value, 0, 255));
    }
  };
  const auto line = [&](int x0, int y0, int x1, int y1) {
    const int dx = std::abs(x1 - x0);
    const int sx = x0 < x1 ? 1 : -1;
    const int dy = -std::abs(y1 - y0);
    const int sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    while (true) {
      put(x0, y0, 80, 230, 255);
      put(x0 + 1, y0, 50, 160, 220);
      if (x0 == x1 && y0 == y1) {
        break;
      }
      const int e2 = 2 * err;
      if (e2 >= dy) {
        err += dy;
        x0 += sx;
      }
      if (e2 <= dx) {
        err += dx;
        y0 += sy;
      }
    }
  };
  const auto edge = [](float ax, float ay, float bx, float by, float px, float py) {
    return (px - ax) * (by - ay) - (py - ay) * (bx - ax);
  };
  constexpr std::size_t kPreviewTriangleBudget = 98304;
  constexpr std::uint32_t kFilledTriangleBudget = 65536;
  std::uint32_t filled_triangles = 0;
  std::uint32_t processed_triangles = 0;
  std::uint32_t textured_triangles = 0;
  std::uint32_t linear_filtered_triangles = 0;
  std::uint32_t mip_filtered_triangles = 0;
  std::uint32_t sampled_textured_triangles = 0;
  std::uint64_t sampled_texture_fallback_pixels = 0;
  std::uint64_t raw_texture_fallback_pixels = 0;
  std::uint32_t tev_shaded_pixels = 0;
  std::uint32_t tev_texture_misses = 0;
  std::uint32_t tev_ras_stages = 0;
  std::uint32_t max_tev_stages = 0;
  std::uint32_t fogged_pixels = 0;
  std::array<std::uint64_t, 8> ras_channel_stage_counts{};
  std::uint32_t indexed_textured_triangles = 0;
  std::uint32_t tlut_textured_triangles = 0;
  std::uint32_t alpha_rejected_pixels = 0;
  std::uint32_t degenerate_triangles = 0;
  std::uint32_t large_untextured_triangles = 0;
  std::uint32_t projected_span_rejects = 0;
  std::uint32_t cull_rejected_triangles = 0;
  std::uint32_t scissor_clipped_triangles = 0;
  std::uint32_t scissor_rejected_triangles = 0;
  std::uint32_t color_disabled_triangles = 0;
  std::uint32_t blend_enabled_triangles = 0;
  std::uint32_t subtract_blend_triangles = 0;
  std::uint32_t logic_op_triangles = 0;
  std::uint32_t alpha_update_triangles = 0;
  std::uint32_t dst_alpha_blend_triangles = 0;
  std::uint32_t early_z_triangles = 0;
  std::uint32_t late_z_triangles = 0;
  std::uint64_t depth_tested_pixels = 0;
  std::uint64_t depth_rejected_pixels = 0;
  std::uint64_t depth_written_pixels = 0;
  float mip_lod_min = std::numeric_limits<float>::infinity();
  float mip_lod_max = -std::numeric_limits<float>::infinity();
  float depth_min = std::numeric_limits<float>::infinity();
  float depth_max = -std::numeric_limits<float>::infinity();
  std::uint32_t copy_clears = 0;
  std::uint32_t presented_copies = 0;
  std::uint32_t presented_copies_in_range = 0;
  std::uint32_t efb_copies_written = 0;
  std::uint32_t efb_texture_copies_written = 0;
  std::uint32_t xfb_copies_written = 0;
  std::uint32_t efb_copy_skipped = 0;
  std::uint32_t efb_copy_bytes = 0;
  std::vector<GxEfbCopybackResult> efb_copyback_details;
  std::size_t last_presented_triangle_index = 0;
  std::uint32_t last_presented_copy_height = 0;
  std::uint32_t scaled_present_height = 0;
  for (const auto& event : render_events) {
    if (event.kind == GxRenderEvent::Kind::Copy &&
        (event.copy_control & (1u << 14)) != 0) {
      last_presented_triangle_index =
          std::min<std::size_t>(event.triangle_index, triangles.size());
      last_presented_copy_height = ((event.copy_src_wh >> 10) & 0x3FFu) + 1u;
      ++presented_copies;
    }
  }
  const std::size_t post_presented_triangles =
      triangles.size() > last_presented_triangle_index
          ? triangles.size() - last_presented_triangle_index
          : 0;
  std::size_t triangle_begin =
      presented_copies != 0 && post_presented_triangles != 0
          ? last_presented_triangle_index
          : (triangles.size() > kPreviewTriangleBudget
                 ? triangles.size() - kPreviewTriangleBudget
                 : 0);
  if (triangles.size() - triangle_begin > kPreviewTriangleBudget) {
    triangle_begin = triangles.size() - kPreviewTriangleBudget;
  }
  for (const auto& event : render_events) {
    if (event.kind == GxRenderEvent::Kind::Copy) {
      const bool present_copy =
          event.triangle_index >= triangle_begin && (event.copy_control & (1u << 14)) != 0 &&
          (color_draw_since_clear || !has_presented_pixels);
      if (present_copy) {
        presented_pixels = pixels;
        presented_alpha_pixels = alpha_pixels;
        has_presented_pixels = true;
        ++presented_copies_in_range;
      }
      if (event.triangle_index >= triangle_begin &&
          (event.copy_dest != 0 || event.copy_stride != 0)) {
        const GxEfbCopybackResult copyback =
            WriteGxEfbCopyback(event, memory, pixels, alpha_pixels, kWidth, kHeight);
        if (copyback.wrote) {
          ++efb_copies_written;
          efb_copy_bytes += copyback.bytes;
          if (efb_copyback_details.size() < 8) {
            efb_copyback_details.push_back(copyback);
          }
          if (copyback.xfb) {
            ++xfb_copies_written;
            if (present_copy) {
              (void)decode_xfb_to_present(copyback);
            }
          } else {
            ++efb_texture_copies_written;
          }
        } else {
          ++efb_copy_skipped;
        }
      }
      if ((event.copy_control & (1u << 11)) != 0) {
        clear_color(event.clear_ar, event.clear_gb);
        clear_depth(event.clear_z);
        ++copy_clears;
      }
      continue;
    }
    if (event.triangle_index < triangle_begin) {
      continue;
    }
    if (event.triangle_index >= triangles.size()) {
      continue;
    }
    const auto& triangle = triangles[event.triangle_index];
    if (!triangle.a.has_screen || !triangle.b.has_screen || !triangle.c.has_screen) {
      ++projected_span_rejects;
      record_probe_reject_cover(triangle, 0);
      continue;
    }
    const float raw_min_x = std::min({triangle.a.screen_x, triangle.b.screen_x,
                                      triangle.c.screen_x});
    const float raw_max_x = std::max({triangle.a.screen_x, triangle.b.screen_x,
                                      triangle.c.screen_x});
    const float raw_min_y = std::min({triangle.a.screen_y, triangle.b.screen_y,
                                      triangle.c.screen_y});
    const float raw_max_y = std::max({triangle.a.screen_y, triangle.b.screen_y,
                                      triangle.c.screen_y});
    constexpr float kMaxProjectedSpan = 4096.0f;
    if (!std::isfinite(raw_min_x) || !std::isfinite(raw_max_x) ||
        !std::isfinite(raw_min_y) || !std::isfinite(raw_max_y) ||
        raw_max_x - raw_min_x > kMaxProjectedSpan ||
        raw_max_y - raw_min_y > kMaxProjectedSpan ||
        raw_max_x < -kMaxProjectedSpan ||
        raw_min_x > static_cast<float>(kWidth) + kMaxProjectedSpan ||
        raw_max_y < -kMaxProjectedSpan ||
        raw_min_y > static_cast<float>(kHeight) + kMaxProjectedSpan) {
      ++projected_span_rejects;
      record_probe_reject_cover(triangle, 0);
      continue;
    }
    ++processed_triangles;
    const auto [ax, ay] = project(triangle.a);
    const auto [bx, by] = project(triangle.b);
    const auto [cx, cy] = project(triangle.c);
    int min_x = std::clamp(std::min({ax, bx, cx}), 0, kWidth - 1);
    int max_x = std::clamp(std::max({ax, bx, cx}), 0, kWidth - 1);
    int min_y = std::clamp(std::min({ay, by, cy}), 0, kHeight - 1);
    int max_y = std::clamp(std::max({ay, by, cy}), 0, kHeight - 1);
    if (triangle.scissor_enabled) {
      const int clipped_min_x = std::max(min_x, triangle.scissor_x0);
      const int clipped_max_x = std::min(max_x, triangle.scissor_x1 - 1);
      const int clipped_min_y = std::max(min_y, triangle.scissor_y0);
      const int clipped_max_y = std::min(max_y, triangle.scissor_y1 - 1);
      if (clipped_min_x > clipped_max_x || clipped_min_y > clipped_max_y) {
        ++scissor_rejected_triangles;
        record_probe_reject_cover(triangle, 1);
        continue;
      }
      if (clipped_min_x != min_x || clipped_max_x != max_x ||
          clipped_min_y != min_y || clipped_max_y != max_y) {
        ++scissor_clipped_triangles;
      }
      min_x = clipped_min_x;
      max_x = clipped_max_x;
      min_y = clipped_min_y;
      max_y = clipped_max_y;
    }
    const int bbox_area = (max_x - min_x + 1) * (max_y - min_y + 1);
    const float area = edge(static_cast<float>(ax), static_cast<float>(ay),
                            static_cast<float>(bx), static_cast<float>(by),
                            static_cast<float>(cx), static_cast<float>(cy));
    if (std::fabs(area) < 0.5f) {
      ++degenerate_triangles;
      record_probe_reject_cover(triangle, 3);
      continue;
    }
    // GameCube treats clockwise screen-space winding as front-facing.
    const bool front_facing = area < 0.0f;
    if (triangle.cull_mode == 3u ||
        (triangle.cull_mode == 1u && !front_facing) ||
        (triangle.cull_mode == 2u && front_facing)) {
      ++cull_rejected_triangles;
      record_probe_reject_cover(triangle, 2);
      continue;
    }
    const GxTextureStageInfo* fallback_texture = nullptr;
    for (std::uint32_t stage = 0; stage < std::clamp<std::uint32_t>(triangle.tev_stage_count, 1u, 16u);
         ++stage) {
      const GxTextureStageInfo& texture = triangle.tev_stages[stage].texture;
      const std::uint32_t texcoord = texture.texcoord & 0x7u;
      if (texture.enabled && triangle.a.has_texcoord[texcoord] &&
          triangle.b.has_texcoord[texcoord] && triangle.c.has_texcoord[texcoord] &&
          SupportedGxTextureFormat(texture.format) &&
          memory.ContainsMappedRange(texture.address, 1)) {
        fallback_texture = &texture;
        break;
      }
    }
    const bool textured = fallback_texture != nullptr;
    for (std::uint32_t stage = 0;
         stage < std::clamp<std::uint32_t>(triangle.tev_stage_count, 1u, 16u);
         ++stage) {
      ++ras_channel_stage_counts[triangle.tev_stages[stage].texture.color_channel & 0x7u];
    }
    bool linear_filtered = false;
    if (textured) {
      ++textured_triangles;
      linear_filtered =
          GxTextureUsesLinearFiltering(fallback_texture->mag_filter,
                                       fallback_texture->min_filter);
      if (fallback_texture->format == 8u || fallback_texture->format == 9u ||
          fallback_texture->format == 10u) {
        ++indexed_textured_triangles;
        if (fallback_texture->has_tlut) {
          ++tlut_textured_triangles;
        }
      }
    }
    if (!linear_filtered && triangle.texture_enabled) {
      linear_filtered =
          GxTextureUsesLinearFiltering(triangle.texture_mag_filter,
                                       triangle.texture_min_filter);
    }
    if (!linear_filtered) {
      for (std::uint32_t stage = 0;
           stage < std::clamp<std::uint32_t>(triangle.tev_stage_count, 1u, 16u);
           ++stage) {
        const auto& texture = triangle.tev_stages[stage].texture;
        if (texture.enabled &&
            GxTextureUsesLinearFiltering(texture.mag_filter, texture.min_filter)) {
          linear_filtered = true;
          break;
        }
      }
    }
    if (linear_filtered) {
      ++linear_filtered_triangles;
    }
    const float screen_span_x =
        static_cast<float>(std::max(1, max_x - min_x + 1));
    const float screen_span_y =
        static_cast<float>(std::max(1, max_y - min_y + 1));
    const float fallback_lod =
        fallback_texture != nullptr
            ? EstimateGxTextureLod(triangle, *fallback_texture, screen_span_x, screen_span_y)
            : 0.0f;
    const float legacy_lod =
        triangle.a.has_uv && triangle.b.has_uv && triangle.c.has_uv
            ? EstimateTextureLodFromUv(
                  triangle.a, triangle.b, triangle.c,
                  triangle.a.u, triangle.a.v, triangle.b.u, triangle.b.v,
                  triangle.c.u, triangle.c.v, triangle.texture_width,
                  triangle.texture_height, triangle.texture_diag_lod)
            : 0.0f;
    if ((fallback_texture != nullptr && fallback_texture->mipmap_filter != 0 &&
         fallback_lod >= 0.75f) ||
        (triangle.texture_enabled && triangle.texture_mipmap_filter != 0 &&
         legacy_lod >= 0.75f)) {
      ++mip_filtered_triangles;
      const float lod = std::max(fallback_lod, legacy_lod);
      mip_lod_min = std::min(mip_lod_min, lod);
      mip_lod_max = std::max(mip_lod_max, lod);
    }
    max_tev_stages = std::max(max_tev_stages, triangle.tev_stage_count);
    if (!textured && bbox_area > (kWidth * kHeight * 3) / 4) {
      ++large_untextured_triangles;
      continue;
    }
    if (filled_triangles >= kFilledTriangleBudget) {
      continue;
    }
    const std::uint8_t r =
        static_cast<std::uint8_t>(30 + ((triangle.color * 73u) % 170u));
    const std::uint8_t g =
        static_cast<std::uint8_t>(40 + ((triangle.color * 47u) % 180u));
    const std::uint8_t b =
        static_cast<std::uint8_t>(55 + ((triangle.color * 97u) % 180u));
    const bool colored = triangle.a.has_color && triangle.b.has_color && triangle.c.has_color;
    const bool colored1 =
        triangle.a.has_color1 && triangle.b.has_color1 && triangle.c.has_color1;
    const bool z_test_enabled = (triangle.z_mode & 0x1u) != 0;
    const std::uint32_t z_func = (triangle.z_mode >> 1) & 0x7u;
    const bool z_update_enabled = (triangle.z_mode & 0x10u) != 0;
    if (triangle.z_compare_before_tex) {
      ++early_z_triangles;
    } else {
      ++late_z_triangles;
    }
    const bool color_update_enabled =
        triangle.blend_mode == 0 || (triangle.blend_mode & 0x8u) != 0;
    const bool alpha_update_enabled =
        triangle.blend_mode == 0 || (triangle.blend_mode & 0x10u) != 0;
    if (!color_update_enabled) {
      ++color_disabled_triangles;
    }
    if ((triangle.blend_mode & 0x1u) != 0) {
      ++blend_enabled_triangles;
      const std::uint32_t dst_factor = (triangle.blend_mode >> 5) & 0x7u;
      const std::uint32_t src_factor = (triangle.blend_mode >> 8) & 0x7u;
      if (dst_factor >= 6u || src_factor >= 6u) {
        ++dst_alpha_blend_triangles;
      }
    }
    if ((triangle.blend_mode & (1u << 11)) != 0) {
      ++subtract_blend_triangles;
    }
    if ((triangle.blend_mode & 0x2u) != 0) {
      ++logic_op_triangles;
    }
    if (alpha_update_enabled) {
      ++alpha_update_triangles;
    }
    const auto alpha_passes = [&](std::uint8_t alpha) {
      if (!AlphaComparePasses(triangle.alpha_compare, alpha)) {
        ++alpha_rejected_pixels;
        return false;
      }
      return true;
    };
    const auto interp_byte = [](std::uint8_t av, std::uint8_t bv, std::uint8_t cv,
                                float w0, float w1, float w2) {
      return static_cast<std::uint8_t>(std::clamp(
          static_cast<int>(std::lround(av * w0 + bv * w1 + cv * w2)), 0, 255));
    };
    const auto interp_float = [](float av, float bv, float cv,
                                 float w0, float w1, float w2) {
      return av * w0 + bv * w1 + cv * w2;
    };
    const auto interp_perspective_float = [&](float av, float bv, float cv,
                                              float w0, float w1, float w2) {
      const float aw = triangle.a.clip_w;
      const float bw = triangle.b.clip_w;
      const float cw = triangle.c.clip_w;
      if (aw <= 0.000001f || bw <= 0.000001f || cw <= 0.000001f ||
          !std::isfinite(aw) || !std::isfinite(bw) || !std::isfinite(cw)) {
        return interp_float(av, bv, cv, w0, w1, w2);
      }
      const float iaw = 1.0f / aw;
      const float ibw = 1.0f / bw;
      const float icw = 1.0f / cw;
      const float denom = iaw * w0 + ibw * w1 + icw * w2;
      if (!std::isfinite(denom) || std::fabs(denom) < 0.000001f) {
        return interp_float(av, bv, cv, w0, w1, w2);
      }
      return (av * iaw * w0 + bv * ibw * w1 + cv * icw * w2) / denom;
    };
    for (int y = min_y; y <= max_y; ++y) {
      for (int x = min_x; x <= max_x; ++x) {
        const float px = static_cast<float>(x) + 0.5f;
        const float py = static_cast<float>(y) + 0.5f;
        const float e0 = edge(static_cast<float>(ax), static_cast<float>(ay),
                              static_cast<float>(bx), static_cast<float>(by), px, py);
        const float e1 = edge(static_cast<float>(bx), static_cast<float>(by),
                              static_cast<float>(cx), static_cast<float>(cy), px, py);
        const float e2 = edge(static_cast<float>(cx), static_cast<float>(cy),
                              static_cast<float>(ax), static_cast<float>(ay), px, py);
        if ((e0 >= 0.0f && e1 >= 0.0f && e2 >= 0.0f) ||
            (e0 <= 0.0f && e1 <= 0.0f && e2 <= 0.0f)) {
          GxPixelProbeStats* pixel_probe = find_pixel_probe(x, y);
          if (pixel_probe != nullptr) {
            ++pixel_probe->covered;
          }
          const float w0 = edge(static_cast<float>(bx), static_cast<float>(by),
                                static_cast<float>(cx), static_cast<float>(cy), px, py) /
                           area;
          const float w1 = edge(static_cast<float>(cx), static_cast<float>(cy),
                                static_cast<float>(ax), static_cast<float>(ay), px, py) /
                           area;
          const float w2 = 1.0f - w0 - w1;
          const float z = triangle.a.screen_z * w0 + triangle.b.screen_z * w1 +
                          triangle.c.screen_z * w2;
          if (std::isfinite(z)) {
            depth_min = std::min(depth_min, z);
            depth_max = std::max(depth_max, z);
          }
          const std::size_t depth_offset = static_cast<std::size_t>(y) * kWidth + x;
          if (triangle.z_compare_before_tex && z_test_enabled) {
            ++depth_tested_pixels;
            if (!compare_depth(z, depth_buffer[depth_offset], z_func)) {
              ++depth_rejected_pixels;
              if (pixel_probe != nullptr) {
                ++pixel_probe->depth_failed;
              }
              continue;
            }
          }
          if (triangle.z_compare_before_tex && z_update_enabled) {
            depth_buffer[depth_offset] = z;
            ++depth_written_pixels;
          }
          if (color_update_enabled) {
            color_draw_since_clear = true;
          }
          const std::uint8_t vr = colored ? interp_byte(triangle.a.r, triangle.b.r, triangle.c.r,
                                                        w0, w1, w2) : 255;
          const std::uint8_t vg = colored ? interp_byte(triangle.a.g, triangle.b.g, triangle.c.g,
                                                        w0, w1, w2) : 255;
          const std::uint8_t vb = colored ? interp_byte(triangle.a.b, triangle.b.b, triangle.c.b,
                                                        w0, w1, w2) : 255;
          const std::uint8_t va = colored ? interp_byte(triangle.a.a, triangle.b.a, triangle.c.a,
                                                        w0, w1, w2) : 255;
          const std::uint8_t vr1 =
              colored1 ? interp_byte(triangle.a.r1, triangle.b.r1, triangle.c.r1,
                                      w0, w1, w2)
                       : vr;
          const std::uint8_t vg1 =
              colored1 ? interp_byte(triangle.a.g1, triangle.b.g1, triangle.c.g1,
                                      w0, w1, w2)
                       : vg;
          const std::uint8_t vb1 =
              colored1 ? interp_byte(triangle.a.b1, triangle.b.b1, triangle.c.b1,
                                      w0, w1, w2)
                       : vb;
          const std::uint8_t va1 =
              colored1 ? interp_byte(triangle.a.a1, triangle.b.a1, triangle.c.a1,
                                      w0, w1, w2)
                       : va;
          const GxPreviewColor vertex_color{vr, vg, vb, va};
          const GxPreviewColor vertex_color1{vr1, vg1, vb1, va1};
          const auto output_tests_pass = [&](std::uint8_t alpha) {
            if (!alpha_passes(alpha)) {
              if (pixel_probe != nullptr) {
                ++pixel_probe->alpha_failed;
              }
              return false;
            }
            if (!triangle.z_compare_before_tex && z_test_enabled) {
              ++depth_tested_pixels;
              if (!compare_depth(z, depth_buffer[depth_offset], z_func)) {
                ++depth_rejected_pixels;
                if (pixel_probe != nullptr) {
                  ++pixel_probe->depth_failed;
                }
                return false;
              }
            }
            if (!triangle.z_compare_before_tex && z_update_enabled) {
              depth_buffer[depth_offset] = z;
              ++depth_written_pixels;
            }
            if (pixel_probe != nullptr) {
              ++pixel_probe->passed;
            }
            return true;
          };
          GxPreviewColor fallback_color;
          GxPreviewColor fallback_raw_color;
          bool fallback_sampled = false;
          float fallback_u = std::numeric_limits<float>::quiet_NaN();
          float fallback_v = std::numeric_limits<float>::quiet_NaN();
          GxPreviewColor legacy_color;
          GxPreviewColor legacy_raw_color;
          bool legacy_sampled = false;
          bool fallback_sample_attempted = false;
          bool legacy_sample_attempted = false;
          float legacy_u = std::numeric_limits<float>::quiet_NaN();
          float legacy_v = std::numeric_limits<float>::quiet_NaN();
          float fallback_lod_pixel = fallback_lod;
          float legacy_lod_pixel = legacy_lod;
          const bool tev_configured = triangle.tev_stage_count > 1u ||
                                      triangle.tev_stages[0].color_env != 0 ||
                                      triangle.tev_stages[0].alpha_env != 0;
          const auto sample_fallback_texture = [&]() {
            if (fallback_sample_attempted) {
              return fallback_sampled;
            }
            fallback_sample_attempted = true;
            if (!textured || fallback_texture == nullptr) {
              return false;
            }
            const std::uint32_t texcoord =
                ResolveGxTexcoordIndex(triangle, fallback_texture->texcoord);
            const float u = interp_perspective_float(triangle.a.tex_u[texcoord],
                                                     triangle.b.tex_u[texcoord],
                                                     triangle.c.tex_u[texcoord],
                                                     w0, w1, w2);
            const float v = interp_perspective_float(triangle.a.tex_v[texcoord],
                                                     triangle.b.tex_v[texcoord],
                                                     triangle.c.tex_v[texcoord],
                                                     w0, w1, w2);
            fallback_u = u;
            fallback_v = v;
            fallback_lod_pixel = EstimateGxTextureLod(
                triangle, *fallback_texture, screen_span_x, screen_span_y,
                w0, w1, w2);
            std::uint8_t tr = 0;
            std::uint8_t tg = 0;
            std::uint8_t tb = 0;
            std::uint8_t ta = 255;
            if (SampleGxTextureFiltered(
                    memory, fallback_texture->address, fallback_texture->width,
                    fallback_texture->height, fallback_texture->format,
                    fallback_texture->wrap_s, fallback_texture->wrap_t,
                    fallback_texture->mag_filter, fallback_texture->min_filter,
                    u, v, tr, tg, tb, ta, fallback_texture->tlut_address,
                    fallback_texture->tlut_format, fallback_texture->tlut_entries,
                    fallback_texture->has_tlut, fallback_texture->mipmap_filter,
                    fallback_lod_pixel, fallback_texture->lod_bias,
                    fallback_texture->min_lod, fallback_texture->max_lod,
                    fallback_texture->lod_clamp, &texture_sample_cache)) {
              fallback_raw_color = GxPreviewColor{tr, tg, tb, ta};
              fallback_color.r = (static_cast<std::uint32_t>(tr) * vr) / 255u;
              fallback_color.g = (static_cast<std::uint32_t>(tg) * vg) / 255u;
              fallback_color.b = (static_cast<std::uint32_t>(tb) * vb) / 255u;
              fallback_color.a = (static_cast<std::uint32_t>(ta) * va) / 255u;
              fallback_sampled = true;
            }
            return fallback_sampled;
          };
          const auto sample_legacy_texture = [&]() {
            if (legacy_sample_attempted) {
              return legacy_sampled;
            }
            legacy_sample_attempted = true;
            if (!triangle.texture_enabled || !triangle.a.has_uv || !triangle.b.has_uv ||
                !triangle.c.has_uv || !SupportedGxTextureFormat(triangle.texture_format) ||
                !memory.ContainsMappedRange(triangle.texture_address, 1)) {
              return false;
            }
            const float u = interp_perspective_float(triangle.a.u, triangle.b.u,
                                                     triangle.c.u, w0, w1, w2);
            const float v = interp_perspective_float(triangle.a.v, triangle.b.v,
                                                     triangle.c.v, w0, w1, w2);
            legacy_u = u;
            legacy_v = v;
            legacy_lod_pixel = EstimateTextureLodFromUv(
                triangle.a, triangle.b, triangle.c,
                triangle.a.u, triangle.a.v, triangle.b.u, triangle.b.v,
                triangle.c.u, triangle.c.v, triangle.texture_width,
                triangle.texture_height, triangle.texture_diag_lod,
                w0, w1, w2);
            std::uint8_t tr = 0;
            std::uint8_t tg = 0;
            std::uint8_t tb = 0;
            std::uint8_t ta = 255;
            if (SampleGxTextureFiltered(
                    memory, triangle.texture_address, triangle.texture_width,
                    triangle.texture_height, triangle.texture_format,
                    triangle.texture_wrap_s, triangle.texture_wrap_t,
                    triangle.texture_mag_filter, triangle.texture_min_filter,
                    u, v, tr, tg, tb, ta, triangle.texture_tlut_address,
                    triangle.texture_tlut_format, triangle.texture_tlut_entries,
                    triangle.texture_has_tlut, triangle.texture_mipmap_filter,
                    legacy_lod_pixel, triangle.texture_lod_bias,
                    triangle.texture_min_lod, triangle.texture_max_lod,
                    triangle.texture_lod_clamp, &texture_sample_cache)) {
              legacy_raw_color = GxPreviewColor{tr, tg, tb, ta};
              legacy_color.r = (static_cast<std::uint32_t>(tr) * vr) / 255u;
              legacy_color.g = (static_cast<std::uint32_t>(tg) * vg) / 255u;
              legacy_color.b = (static_cast<std::uint32_t>(tb) * vb) / 255u;
              legacy_color.a = (static_cast<std::uint32_t>(ta) * va) / 255u;
              legacy_sampled = true;
            }
            return legacy_sampled;
          };
          if (!tev_configured || collect_diagnostics) {
            (void)sample_fallback_texture();
            (void)sample_legacy_texture();
          }
          const auto legacy_source = [&](std::uint32_t source) {
            return GxBrightPixelSource{triangle.texture_address, triangle.texture_format,
                                       triangle.texture_width, triangle.texture_height,
                                       source, triangle.tev_stage_count};
          };
          const auto stage_source = [&](std::uint32_t source,
                                        const GxTextureStageInfo* texture) {
            if (texture == nullptr) {
              return GxBrightPixelSource{0, 0, 0, 0, source, triangle.tev_stage_count};
            }
            return GxBrightPixelSource{texture->address, texture->format,
                                       texture->width, texture->height,
                                       source, triangle.tev_stage_count};
          };
          const auto flat_source = [&](std::uint32_t source) {
            return GxBrightPixelSource{0, 0, 0, 0, source, triangle.tev_stage_count};
          };
          if (tev_configured) {
            GxPreviewColor shaded;
            const std::uint32_t tev_misses_before = tev_texture_misses;
            if (ShadeGxTevPixel(memory, triangle, w0, w1, w2, vertex_color,
                                vertex_color1, screen_span_x, screen_span_y, shaded,
                                tev_texture_misses, tev_ras_stages,
                                &texture_sample_cache)) {
              const bool allow_texture_fallback =
                  tev_texture_misses != tev_misses_before;
              if (allow_texture_fallback) {
                (void)sample_legacy_texture();
                (void)sample_fallback_texture();
              }
              GxBrightPixelSource bright_source =
                  fallback_texture != nullptr ? stage_source(1, fallback_texture)
                                              : flat_source(1);
              if (allow_texture_fallback && legacy_sampled &&
                  PreferSampledTextureFallback(shaded, legacy_color)) {
                ++sampled_texture_fallback_pixels;
                shaded = legacy_color;
                bright_source = legacy_source(2);
              } else if (allow_texture_fallback && fallback_sampled &&
                         PreferSampledTextureFallback(shaded, fallback_color)) {
                ++sampled_texture_fallback_pixels;
                shaded = fallback_color;
                bright_source = stage_source(3, fallback_texture);
              } else if (allow_texture_fallback && legacy_sampled &&
                         PreferRawTextureFallback(shaded, legacy_raw_color)) {
                ++raw_texture_fallback_pixels;
                shaded = legacy_raw_color;
                bright_source = legacy_source(4);
              } else if (allow_texture_fallback && fallback_sampled &&
                         PreferRawTextureFallback(shaded, fallback_raw_color)) {
                ++raw_texture_fallback_pixels;
                shaded = fallback_raw_color;
                bright_source = stage_source(5, fallback_texture);
              }
              float bright_u = std::numeric_limits<float>::quiet_NaN();
              float bright_v = std::numeric_limits<float>::quiet_NaN();
              if (bright_source.source == 2u || bright_source.source == 4u) {
                bright_u = legacy_u;
                bright_v = legacy_v;
              } else if (bright_source.source == 1u || bright_source.source == 3u ||
                         bright_source.source == 5u) {
                bright_u = fallback_u;
                bright_v = fallback_v;
              }
              const float bright_lod =
                  (bright_source.source == 2u || bright_source.source == 4u)
                      ? legacy_lod_pixel
                      : fallback_lod_pixel;
              const std::uint8_t out_alpha = ToU8(shaded.a);
              if (output_tests_pass(out_alpha)) {
                std::uint8_t out_r = ToU8(shaded.r);
                std::uint8_t out_g = ToU8(shaded.g);
                std::uint8_t out_b = ToU8(shaded.b);
                if (ApplyGxFog(triangle, x, z, out_r, out_g, out_b)) {
                  ++fogged_pixels;
                }
                record_bright_probe(x, y, out_r, out_g, out_b, bright_source,
                                    bright_u, bright_v, z, out_alpha,
                                    bright_lod, vertex_color, triangle,
                                    triangle.color);
                record_dark_probe(x, y, out_r, out_g, out_b, bright_source,
                                  bright_u, bright_v, z, out_alpha,
                                  vertex_color, triangle, triangle.color);
                record_orange_probe(x, y, out_r, out_g, out_b, bright_source,
                                    bright_u, bright_v, z, out_alpha,
                                    vertex_color, triangle, triangle.color);
                record_pixel_probe_write(x, y, out_r, out_g, out_b, out_alpha,
                                         bright_source, bright_u, bright_v,
                                         bright_lod, z, vertex_color, triangle,
                                         triangle.color);
                blend_pixel(x, y, out_r, out_g, out_b, out_alpha,
                            triangle.blend_mode, color_update_enabled,
                            alpha_update_enabled);
                ++tev_shaded_pixels;
                if (textured) {
                  ++sampled_textured_triangles;
                }
              }
            }
          } else if (legacy_sampled) {
            const std::uint8_t out_alpha = ToU8(legacy_color.a);
            if (output_tests_pass(out_alpha)) {
              std::uint8_t out_r = ToU8(legacy_color.r);
              std::uint8_t out_g = ToU8(legacy_color.g);
              std::uint8_t out_b = ToU8(legacy_color.b);
              if (ApplyGxFog(triangle, x, z, out_r, out_g, out_b)) {
                ++fogged_pixels;
              }
              record_bright_probe(x, y, out_r, out_g, out_b, legacy_source(6),
                                  legacy_u, legacy_v, z, out_alpha,
                                  legacy_lod_pixel, vertex_color, triangle,
                                  triangle.color);
              record_dark_probe(x, y, out_r, out_g, out_b, legacy_source(6),
                                legacy_u, legacy_v, z, out_alpha,
                                vertex_color, triangle, triangle.color);
              record_orange_probe(x, y, out_r, out_g, out_b, legacy_source(6),
                                  legacy_u, legacy_v, z, out_alpha,
                                  vertex_color, triangle, triangle.color);
              record_pixel_probe_write(x, y, out_r, out_g, out_b, out_alpha,
                                       legacy_source(6), legacy_u, legacy_v,
                                       legacy_lod_pixel, z, vertex_color,
                                       triangle, triangle.color);
              blend_pixel(x, y, out_r, out_g, out_b, out_alpha, triangle.blend_mode,
                          color_update_enabled, alpha_update_enabled);
              ++sampled_textured_triangles;
            }
          } else if (fallback_sampled) {
            const std::uint8_t out_alpha = ToU8(fallback_color.a);
            if (output_tests_pass(out_alpha)) {
              std::uint8_t out_r = ToU8(fallback_color.r);
              std::uint8_t out_g = ToU8(fallback_color.g);
              std::uint8_t out_b = ToU8(fallback_color.b);
              if (ApplyGxFog(triangle, x, z, out_r, out_g, out_b)) {
                ++fogged_pixels;
              }
              record_bright_probe(x, y, out_r, out_g, out_b,
                                  stage_source(7, fallback_texture),
                                  fallback_u, fallback_v, z, out_alpha,
                                  fallback_lod_pixel, vertex_color, triangle,
                                  triangle.color);
              record_dark_probe(x, y, out_r, out_g, out_b,
                                stage_source(7, fallback_texture),
                                fallback_u, fallback_v, z, out_alpha,
                                vertex_color, triangle, triangle.color);
              record_orange_probe(x, y, out_r, out_g, out_b,
                                  stage_source(7, fallback_texture),
                                  fallback_u, fallback_v, z, out_alpha,
                                  vertex_color, triangle, triangle.color);
              record_pixel_probe_write(x, y, out_r, out_g, out_b, out_alpha,
                                       stage_source(7, fallback_texture),
                                       fallback_u, fallback_v, fallback_lod_pixel,
                                       z, vertex_color, triangle, triangle.color);
              blend_pixel(x, y, out_r, out_g, out_b, out_alpha, triangle.blend_mode,
                          color_update_enabled, alpha_update_enabled);
              ++sampled_textured_triangles;
            }
          } else if (colored) {
            if (output_tests_pass(va)) {
              std::uint8_t out_r = vr;
              std::uint8_t out_g = vg;
              std::uint8_t out_b = vb;
              if (ApplyGxFog(triangle, x, z, out_r, out_g, out_b)) {
                ++fogged_pixels;
              }
              record_bright_probe(x, y, out_r, out_g, out_b, flat_source(8),
                                  std::numeric_limits<float>::quiet_NaN(),
                                  std::numeric_limits<float>::quiet_NaN(),
                                  z, va, std::numeric_limits<float>::quiet_NaN(),
                                  vertex_color, triangle, triangle.color);
              record_dark_probe(x, y, out_r, out_g, out_b, flat_source(8),
                                std::numeric_limits<float>::quiet_NaN(),
                                std::numeric_limits<float>::quiet_NaN(),
                                z, va, vertex_color, triangle, triangle.color);
              record_orange_probe(x, y, out_r, out_g, out_b, flat_source(8),
                                  std::numeric_limits<float>::quiet_NaN(),
                                  std::numeric_limits<float>::quiet_NaN(),
                                  z, va, vertex_color, triangle, triangle.color);
              record_pixel_probe_write(x, y, out_r, out_g, out_b, va,
                                       flat_source(8),
                                       std::numeric_limits<float>::quiet_NaN(),
                                       std::numeric_limits<float>::quiet_NaN(),
                                       std::numeric_limits<float>::quiet_NaN(),
                                       z, vertex_color, triangle, triangle.color);
              blend_pixel(x, y, out_r, out_g, out_b, va, triangle.blend_mode,
                          color_update_enabled, alpha_update_enabled);
            }
          } else {
            if (output_tests_pass(255)) {
              std::uint8_t out_r = r;
              std::uint8_t out_g = g;
              std::uint8_t out_b = b;
              if (ApplyGxFog(triangle, x, z, out_r, out_g, out_b)) {
                ++fogged_pixels;
              }
              record_bright_probe(x, y, out_r, out_g, out_b, flat_source(9),
                                  std::numeric_limits<float>::quiet_NaN(),
                                  std::numeric_limits<float>::quiet_NaN(),
                                  z, 255, std::numeric_limits<float>::quiet_NaN(),
                                  vertex_color, triangle, triangle.color);
              record_dark_probe(x, y, out_r, out_g, out_b, flat_source(9),
                                std::numeric_limits<float>::quiet_NaN(),
                                std::numeric_limits<float>::quiet_NaN(),
                                z, 255, vertex_color, triangle, triangle.color);
              record_orange_probe(x, y, out_r, out_g, out_b, flat_source(9),
                                  std::numeric_limits<float>::quiet_NaN(),
                                  std::numeric_limits<float>::quiet_NaN(),
                                  z, 255, vertex_color, triangle, triangle.color);
              record_pixel_probe_write(x, y, out_r, out_g, out_b, 255,
                                       flat_source(9),
                                       std::numeric_limits<float>::quiet_NaN(),
                                       std::numeric_limits<float>::quiet_NaN(),
                                       std::numeric_limits<float>::quiet_NaN(),
                                       z, vertex_color, triangle, triangle.color);
              blend_pixel(x, y, out_r, out_g, out_b, 255, triangle.blend_mode,
                          color_update_enabled, alpha_update_enabled);
            }
          }
        }
      }
    }
    ++filled_triangles;
  }
  if (has_presented_pixels && last_presented_triangle_index == triangles.size()) {
    pixels = std::move(presented_pixels);
    alpha_pixels = std::move(presented_alpha_pixels);
  }
  if (last_presented_copy_height > 0 && last_presented_copy_height < kHeight &&
      last_presented_copy_height >= kHeight / 2u) {
    std::vector<std::uint8_t> scaled_pixels(kWidth * kHeight * 3, 0);
    std::vector<std::uint8_t> scaled_alpha(kWidth * kHeight, 255);
    for (int y = 0; y < kHeight; ++y) {
      const int source_y = std::min<int>(
          static_cast<int>(last_presented_copy_height) - 1,
          static_cast<int>((static_cast<std::uint64_t>(y) * last_presented_copy_height) /
                           static_cast<std::uint32_t>(kHeight)));
      for (int x = 0; x < kWidth; ++x) {
        const std::size_t dst_pixel = static_cast<std::size_t>(y) * kWidth + x;
        const std::size_t src_pixel = static_cast<std::size_t>(source_y) * kWidth + x;
        const std::size_t dst_rgb = dst_pixel * 3u;
        const std::size_t src_rgb = src_pixel * 3u;
        scaled_pixels[dst_rgb + 0] = pixels[src_rgb + 0];
        scaled_pixels[dst_rgb + 1] = pixels[src_rgb + 1];
        scaled_pixels[dst_rgb + 2] = pixels[src_rgb + 2];
        scaled_alpha[dst_pixel] = alpha_pixels[src_pixel];
      }
    }
    pixels = std::move(scaled_pixels);
    alpha_pixels = std::move(scaled_alpha);
    scaled_present_height = last_presented_copy_height;
  }
  const bool draw_wire_overlay = force_wire_overlay || (!fast_preview && filled_triangles < 8);
  if (draw_wire_overlay) {
    for (const auto& segment : segments) {
      const auto [x0, y0] = project(segment.a);
      const auto [x1, y1] = project(segment.b);
      line(x0, y0, x1, y1);
    }
  }
  if (output_argb != nullptr) {
    output_argb->assign(kWidth * kHeight, 0);
    for (int y = 0; y < kHeight; ++y) {
      for (int x = 0; x < kWidth; ++x) {
        const std::size_t pixel_offset = static_cast<std::size_t>(y) * kWidth + x;
        const std::size_t rgb_offset = pixel_offset * 3;
        (*output_argb)[pixel_offset] =
            (static_cast<std::uint32_t>(alpha_pixels[pixel_offset]) << 24) |
            (static_cast<std::uint32_t>(pixels[rgb_offset + 0]) << 16) |
            (static_cast<std::uint32_t>(pixels[rgb_offset + 1]) << 8) |
            static_cast<std::uint32_t>(pixels[rgb_offset + 2]);
      }
    }
  }

  if (!WriteRgbPpmFile(path, kWidth, kHeight, pixels, &message)) {
    return false;
  }
  if (fast_preview) {
    message.clear();
    return true;
  }
  std::ostringstream detail;
  detail << "wrote native GX wireframe " << path << " primitives=" << primitive_count
         << " vertices=" << vertex_count_total << " segments=" << segments.size()
         << " triangles=" << triangles.size() << " filled=" << filled_triangles
         << " processed=" << processed_triangles
         << " render_begin=" << triangle_begin
         << " textured=" << textured_triangles
         << " linear_filtered=" << linear_filtered_triangles
         << " mip_filtered=" << mip_filtered_triangles
         << " sampled_texels=" << sampled_textured_triangles
         << " sampled_fallback_pixels=" << sampled_texture_fallback_pixels
         << " raw_fallback_pixels=" << raw_texture_fallback_pixels
         << " bright_probe_pixels=" << bright_probe_pixels
         << " dark_probe_pixels=" << dark_probe_pixels
         << " orange_probe_pixels=" << orange_probe_pixels
         << " tev_pixels=" << tev_shaded_pixels
         << " tev_misses=" << tev_texture_misses
         << " tev_ras=" << tev_ras_stages
         << " max_tev=" << max_tev_stages
         << " fogged=" << fogged_pixels
         << " indexed=" << indexed_textured_triangles
         << " tlut=" << tlut_textured_triangles
         << " alpha_reject=" << alpha_rejected_pixels
         << " screen_vertices=" << screen_vertex_count
         << " raw_screen_vertices=" << raw_screen_vertices
         << " raw_screen_in_bounds=" << raw_screen_in_bounds;
  if (raw_screen_vertices != 0) {
    detail << std::fixed << std::setprecision(1)
           << " raw_screen_bbox=" << screen_min_x << "," << screen_min_y
           << "-" << screen_max_x << "," << screen_max_y
           << std::defaultfloat;
  }
  if (std::any_of(ras_channel_stage_counts.begin(), ras_channel_stage_counts.end(),
                  [](std::uint64_t count) { return count != 0; })) {
    detail << " ras_channels=";
    bool first_channel = true;
    for (std::size_t channel = 0; channel < ras_channel_stage_counts.size(); ++channel) {
      const std::uint64_t count = ras_channel_stage_counts[channel];
      if (count == 0) {
        continue;
      }
      if (!first_channel) {
        detail << ",";
      }
      first_channel = false;
      detail << channel << ":" << count;
    }
  }
  if (!bright_probe_sources.empty()) {
    std::vector<std::pair<std::uint64_t, GxBrightSourceStats>> bright_sources(
        bright_probe_sources.begin(), bright_probe_sources.end());
    std::sort(bright_sources.begin(), bright_sources.end(),
              [](const auto& lhs, const auto& rhs) {
                return lhs.second.count > rhs.second.count;
              });
    const auto source_name = [](std::uint32_t source) {
      switch (source) {
        case 1: return "tev";
        case 2: return "legacy-sampled-fallback";
        case 3: return "stage-sampled-fallback";
        case 4: return "legacy-raw-fallback";
        case 5: return "stage-raw-fallback";
        case 6: return "legacy-direct";
        case 7: return "stage-direct";
        case 8: return "vertex-color";
        case 9: return "flat";
        default: return "unknown";
      }
    };
    detail << " bright_sources=";
    const std::size_t count = std::min<std::size_t>(bright_sources.size(), 6);
    for (std::size_t i = 0; i < count; ++i) {
      if (i != 0) {
        detail << ",";
      }
      const std::uint64_t key = bright_sources[i].first;
      const GxBrightSourceStats& stats = bright_sources[i].second;
      const std::uint32_t source = static_cast<std::uint32_t>((key >> 56) & 0xFFu);
      const std::uint32_t format = static_cast<std::uint32_t>((key >> 48) & 0xFFu);
      const std::uint32_t tev_stages = static_cast<std::uint32_t>((key >> 40) & 0xFFu);
      const std::uint32_t address = static_cast<std::uint32_t>(key & 0xFFFFFFFFu);
      detail << source_name(source) << ":fmt" << format
             << ":" << stats.source.width << "x" << stats.source.height
             << ":tev" << tev_stages << ":addr" << Hex(address)
             << "=" << stats.count
             << ":xy" << stats.min_x << "," << stats.min_y
             << "-" << stats.max_x << "," << stats.max_y;
      if (stats.has_uv) {
        detail << std::fixed << std::setprecision(2)
               << ":uv" << stats.min_u << "," << stats.min_v
               << "-" << stats.max_u << "," << stats.max_v
               << std::defaultfloat;
      }
	      if (stats.has_z) {
	        detail << std::fixed << std::setprecision(3)
	               << ":z" << stats.min_z << "-" << stats.max_z
	               << std::defaultfloat;
	      }
	      if (stats.has_lod) {
	        detail << std::fixed << std::setprecision(2)
	               << ":lod" << stats.min_lod << "-" << stats.max_lod
	               << std::defaultfloat;
	      }
      if (stats.has_alpha) {
        detail << ":a" << stats.min_alpha << "-" << stats.max_alpha;
      }
      if (stats.has_state) {
        detail << ":bm" << Hex(stats.blend_mode)
               << ":cc" << Hex(stats.color_env)
               << ":ac" << Hex(stats.alpha_env)
               << ":chan" << stats.color_channel;
        if (i == 0 && stats.stage_count > 1) {
          detail << ":stage_state";
          for (std::uint32_t stage = 0; stage < stats.stage_count; ++stage) {
            detail << (stage == 0 ? "=" : "|") << stage
                   << "/cc" << Hex(stats.stage_color_env[stage])
                   << "/ac" << Hex(stats.stage_alpha_env[stage])
                   << "/ks" << Hex(stats.stage_ksel[stage])
                   << "/ch" << stats.stage_color_channel[stage]
                   << "/te" << stats.stage_texture_enabled[stage]
                   << "/tm" << stats.stage_texture_texmap[stage]
                   << "/tc" << stats.stage_texture_texcoord[stage]
                   << "/tf" << stats.stage_texture_format[stage]
                   << "/ta" << Hex(stats.stage_texture_address[stage]);
          }
        }
        if (i == 0) {
          detail << ":k0" << stats.k0[0] << "/" << stats.k0[1] << "/"
                 << stats.k0[2] << "/" << stats.k0[3];
          detail << ":xfcolors" << stats.xf_num_colors;
          const std::uint32_t xf_slots = std::min<std::uint32_t>(stats.xf_num_colors, 2u);
          for (std::uint32_t slot = 0; slot < xf_slots; ++slot) {
            detail << ":xf" << slot
                   << "/amb" << Hex(stats.xf_ambient[slot])
                   << "/mat" << Hex(stats.xf_material[slot])
                   << "/cc" << Hex(stats.xf_color_control[slot])
                   << "/ac" << Hex(stats.xf_alpha_control[slot]);
          }
          if (stats.has_ras0) {
            detail << ":ras0" << stats.min_ras0[0] << "/" << stats.min_ras0[1]
                   << "/" << stats.min_ras0[2] << "/" << stats.min_ras0[3]
                   << "-" << stats.max_ras0[0] << "/" << stats.max_ras0[1]
                   << "/" << stats.max_ras0[2] << "/" << stats.max_ras0[3];
          }
        }
      }
    }
    if (!bright_probe_triangles.empty()) {
      std::vector<std::pair<std::uint64_t, GxBrightSourceStats>> bright_triangles(
          bright_probe_triangles.begin(), bright_probe_triangles.end());
      std::sort(bright_triangles.begin(), bright_triangles.end(),
                [](const auto& lhs, const auto& rhs) {
                  return lhs.second.count > rhs.second.count;
                });
      detail << " bright_triangles=";
      const std::size_t triangle_count = std::min<std::size_t>(bright_triangles.size(), 6);
      for (std::size_t i = 0; i < triangle_count; ++i) {
        if (i != 0) {
          detail << ",";
        }
        const GxBrightSourceStats& stats = bright_triangles[i].second;
        detail << "tri" << stats.triangle_id << ":"
               << source_name(stats.source.source) << ":fmt" << stats.source.format
               << ":" << stats.source.width << "x" << stats.source.height
               << ":addr" << Hex(stats.source.address)
               << "=" << stats.count
               << ":xy" << stats.min_x << "," << stats.min_y
               << "-" << stats.max_x << "," << stats.max_y;
        if (stats.has_uv) {
          detail << std::fixed << std::setprecision(2)
                 << ":uv" << stats.min_u << "," << stats.min_v
                 << "-" << stats.max_u << "," << stats.max_v
                 << std::defaultfloat;
        }
        if (stats.has_z) {
          detail << std::fixed << std::setprecision(3)
                 << ":z" << stats.min_z << "-" << stats.max_z
                 << std::defaultfloat;
        }
      }
    }
    if (!texture_dump_dir.empty()) {
      const std::filesystem::path frame_stem =
          std::filesystem::path(path).stem();
      std::set<std::uint64_t> dumped_textures;
      const std::size_t texture_count = std::min<std::size_t>(bright_sources.size(), 8);
      for (std::size_t i = 0; i < texture_count; ++i) {
        const GxBrightPixelSource& source = bright_sources[i].second.source;
        const std::uint64_t texture_key =
            (static_cast<std::uint64_t>(source.format & 0xFFu) << 56) |
            (static_cast<std::uint64_t>(source.width & 0xFFFu) << 44) |
            (static_cast<std::uint64_t>(source.height & 0xFFFu) << 32) |
            source.address;
        if (!dumped_textures.insert(texture_key).second || source.address == 0) {
          continue;
        }
        std::ostringstream name;
        name << texture_dump_dir << "/" << frame_stem.string() << "_bright_"
             << std::setw(2) << std::setfill('0') << i
             << "_fmt" << std::dec << source.format << "_" << source.width
             << "x" << source.height << "_addr" << std::uppercase << std::hex
             << source.address << std::nouppercase << std::dec << ".ppm";
        (void)WriteGxTexturePreviewPpm(memory, source, name.str());
      }
    }
  }
  if (!dark_probe_sources.empty()) {
    std::vector<std::pair<std::uint64_t, GxBrightSourceStats>> dark_sources(
        dark_probe_sources.begin(), dark_probe_sources.end());
    std::sort(dark_sources.begin(), dark_sources.end(),
              [](const auto& lhs, const auto& rhs) {
                return lhs.second.count > rhs.second.count;
              });
    const auto source_name = [](std::uint32_t source) {
      switch (source) {
        case 1: return "tev";
        case 2: return "legacy-sampled-fallback";
        case 3: return "stage-sampled-fallback";
        case 4: return "legacy-raw-fallback";
        case 5: return "stage-raw-fallback";
        case 6: return "legacy-direct";
        case 7: return "stage-direct";
        case 8: return "vertex-color";
        case 9: return "flat";
        default: return "unknown";
      }
    };
    detail << " dark_sources=";
    const std::size_t count = std::min<std::size_t>(dark_sources.size(), 6);
    for (std::size_t i = 0; i < count; ++i) {
      if (i != 0) {
        detail << ",";
      }
      const std::uint64_t key = dark_sources[i].first;
      const GxBrightSourceStats& stats = dark_sources[i].second;
      const std::uint32_t source = static_cast<std::uint32_t>((key >> 56) & 0xFFu);
      const std::uint32_t format = static_cast<std::uint32_t>((key >> 48) & 0xFFu);
      const std::uint32_t tev_stages = static_cast<std::uint32_t>((key >> 40) & 0xFFu);
      const std::uint32_t address = static_cast<std::uint32_t>(key & 0xFFFFFFFFu);
      detail << source_name(source) << ":fmt" << format
             << ":" << stats.source.width << "x" << stats.source.height
             << ":tev" << tev_stages << ":addr" << Hex(address)
             << "=" << stats.count
             << ":xy" << stats.min_x << "," << stats.min_y
             << "-" << stats.max_x << "," << stats.max_y;
      if (stats.has_uv) {
        detail << std::fixed << std::setprecision(2)
               << ":uv" << stats.min_u << "," << stats.min_v
               << "-" << stats.max_u << "," << stats.max_v
               << std::defaultfloat;
      }
      if (stats.has_z) {
        detail << std::fixed << std::setprecision(3)
               << ":z" << stats.min_z << "-" << stats.max_z
               << std::defaultfloat;
      }
      if (stats.has_ras0) {
        detail << ":ras0" << stats.min_ras0[0] << "/" << stats.min_ras0[1]
               << "/" << stats.min_ras0[2] << "/" << stats.min_ras0[3]
               << "-" << stats.max_ras0[0] << "/" << stats.max_ras0[1]
               << "/" << stats.max_ras0[2] << "/" << stats.max_ras0[3];
      }
    }
    if (!dark_probe_triangles.empty()) {
      std::vector<std::pair<std::uint64_t, GxBrightSourceStats>> dark_triangles(
          dark_probe_triangles.begin(), dark_probe_triangles.end());
      std::sort(dark_triangles.begin(), dark_triangles.end(),
                [](const auto& lhs, const auto& rhs) {
                  return lhs.second.count > rhs.second.count;
                });
      detail << " dark_triangles=";
      const std::size_t triangle_count = std::min<std::size_t>(dark_triangles.size(), 6);
      for (std::size_t i = 0; i < triangle_count; ++i) {
        if (i != 0) {
          detail << ",";
        }
        const GxBrightSourceStats& stats = dark_triangles[i].second;
        detail << "tri" << stats.triangle_id << ":"
               << source_name(stats.source.source) << ":fmt" << stats.source.format
               << ":" << stats.source.width << "x" << stats.source.height
               << ":addr" << Hex(stats.source.address)
               << "=" << stats.count
               << ":xy" << stats.min_x << "," << stats.min_y
               << "-" << stats.max_x << "," << stats.max_y;
        if (stats.has_uv) {
          detail << std::fixed << std::setprecision(2)
                 << ":uv" << stats.min_u << "," << stats.min_v
                 << "-" << stats.max_u << "," << stats.max_v
                 << std::defaultfloat;
        }
        if (stats.has_z) {
          detail << std::fixed << std::setprecision(3)
                 << ":z" << stats.min_z << "-" << stats.max_z
                 << std::defaultfloat;
        }
        if (stats.has_alpha) {
          detail << ":a" << stats.min_alpha << "-" << stats.max_alpha;
        }
        if (stats.has_ras0) {
          detail << ":ras0" << stats.min_ras0[0] << "/" << stats.min_ras0[1]
                 << "/" << stats.min_ras0[2] << "/" << stats.min_ras0[3]
                 << "-" << stats.max_ras0[0] << "/" << stats.max_ras0[1]
                 << "/" << stats.max_ras0[2] << "/" << stats.max_ras0[3];
        }
        if (stats.has_state) {
          detail << ":bm" << Hex(stats.blend_mode)
                 << ":cc" << Hex(stats.color_env)
                 << ":ac" << Hex(stats.alpha_env)
                 << ":chan" << stats.color_channel;
        }
      }
    }
  }
  if (!orange_probe_sources.empty()) {
    std::vector<std::pair<std::uint64_t, GxBrightSourceStats>> orange_sources(
        orange_probe_sources.begin(), orange_probe_sources.end());
    std::sort(orange_sources.begin(), orange_sources.end(),
              [](const auto& lhs, const auto& rhs) {
                return lhs.second.count > rhs.second.count;
              });
    const auto source_name = [](std::uint32_t source) {
      switch (source) {
        case 1: return "tev";
        case 2: return "legacy-sampled-fallback";
        case 3: return "stage-sampled-fallback";
        case 4: return "legacy-raw-fallback";
        case 5: return "stage-raw-fallback";
        case 6: return "legacy-direct";
        case 7: return "stage-direct";
        case 8: return "vertex-color";
        case 9: return "flat";
        default: return "unknown";
      }
    };
    detail << " orange_sources=";
    const std::size_t count = std::min<std::size_t>(orange_sources.size(), 6);
    for (std::size_t i = 0; i < count; ++i) {
      if (i != 0) {
        detail << ",";
      }
      const std::uint64_t key = orange_sources[i].first;
      const GxBrightSourceStats& stats = orange_sources[i].second;
      const std::uint32_t source = static_cast<std::uint32_t>((key >> 56) & 0xFFu);
      const std::uint32_t format = static_cast<std::uint32_t>((key >> 48) & 0xFFu);
      const std::uint32_t tev_stages = static_cast<std::uint32_t>((key >> 40) & 0xFFu);
      const std::uint32_t address = static_cast<std::uint32_t>(key & 0xFFFFFFFFu);
      detail << source_name(source) << ":fmt" << format
             << ":" << stats.source.width << "x" << stats.source.height
             << ":tev" << tev_stages << ":addr" << Hex(address)
             << "=" << stats.count
             << ":xy" << stats.min_x << "," << stats.min_y
             << "-" << stats.max_x << "," << stats.max_y;
      if (stats.has_uv) {
        detail << std::fixed << std::setprecision(2)
               << ":uv" << stats.min_u << "," << stats.min_v
               << "-" << stats.max_u << "," << stats.max_v
               << std::defaultfloat;
      }
      if (stats.has_z) {
        detail << std::fixed << std::setprecision(3)
               << ":z" << stats.min_z << "-" << stats.max_z
               << std::defaultfloat;
      }
      if (stats.has_alpha) {
        detail << ":a" << stats.min_alpha << "-" << stats.max_alpha;
      }
      if (stats.has_ras0) {
        detail << ":ras0" << stats.min_ras0[0] << "/" << stats.min_ras0[1]
               << "/" << stats.min_ras0[2] << "/" << stats.min_ras0[3]
               << "-" << stats.max_ras0[0] << "/" << stats.max_ras0[1]
               << "/" << stats.max_ras0[2] << "/" << stats.max_ras0[3];
      }
      if (stats.has_state) {
        detail << ":bm" << Hex(stats.blend_mode)
               << ":cc" << Hex(stats.color_env)
               << ":ac" << Hex(stats.alpha_env)
               << ":chan" << stats.color_channel;
      }
    }
    if (!orange_probe_triangles.empty()) {
      std::vector<std::pair<std::uint64_t, GxBrightSourceStats>> orange_triangles(
          orange_probe_triangles.begin(), orange_probe_triangles.end());
      std::sort(orange_triangles.begin(), orange_triangles.end(),
                [](const auto& lhs, const auto& rhs) {
                  return lhs.second.count > rhs.second.count;
                });
      detail << " orange_triangles=";
      const std::size_t triangle_count = std::min<std::size_t>(orange_triangles.size(), 6);
      for (std::size_t i = 0; i < triangle_count; ++i) {
        if (i != 0) {
          detail << ",";
        }
        const GxBrightSourceStats& stats = orange_triangles[i].second;
        detail << "tri" << stats.triangle_id << ":"
               << source_name(stats.source.source) << ":fmt" << stats.source.format
               << ":" << stats.source.width << "x" << stats.source.height
               << ":addr" << Hex(stats.source.address)
               << "=" << stats.count
               << ":xy" << stats.min_x << "," << stats.min_y
               << "-" << stats.max_x << "," << stats.max_y;
        if (stats.has_uv) {
          detail << std::fixed << std::setprecision(2)
                 << ":uv" << stats.min_u << "," << stats.min_v
                 << "-" << stats.max_u << "," << stats.max_v
                 << std::defaultfloat;
        }
        if (stats.has_z) {
          detail << std::fixed << std::setprecision(3)
                 << ":z" << stats.min_z << "-" << stats.max_z
                 << std::defaultfloat;
        }
        if (stats.has_alpha) {
          detail << ":a" << stats.min_alpha << "-" << stats.max_alpha;
        }
        if (stats.has_ras0) {
          detail << ":ras0" << stats.min_ras0[0] << "/" << stats.min_ras0[1]
                 << "/" << stats.min_ras0[2] << "/" << stats.min_ras0[3]
                 << "-" << stats.max_ras0[0] << "/" << stats.max_ras0[1]
                 << "/" << stats.max_ras0[2] << "/" << stats.max_ras0[3];
        }
        if (stats.has_state) {
          detail << ":bm" << Hex(stats.blend_mode)
                 << ":cc" << Hex(stats.color_env)
                 << ":ac" << Hex(stats.alpha_env)
                 << ":chan" << stats.color_channel;
        }
      }
    }
  }
  detail << " pixel_probes=";
  for (std::size_t i = 0; i < pixel_probes.size(); ++i) {
    if (i != 0) {
      detail << ",";
    }
    const GxPixelProbeStats& probe = pixel_probes[i];
    detail << probe.x << "x" << probe.y
           << "/covered" << probe.covered
           << "/passed" << probe.passed
           << "/alpha_fail" << probe.alpha_failed
           << "/depth_fail" << probe.depth_failed
           << "/span_reject_cover" << probe.span_rejected_cover
           << "/scissor_reject_cover" << probe.scissor_rejected_cover
           << "/cull_reject_cover" << probe.cull_rejected_cover
           << "/degenerate_reject_cover" << probe.degenerate_rejected_cover
           << "/writes" << probe.writes
           << "/last_tri" << probe.last_triangle
           << "/src" << probe.last_source
           << "/tex" << Hex(probe.last_texture)
           << "/fmt" << probe.last_format
           << "/rgba" << static_cast<int>(probe.last_rgba[0]) << "/"
           << static_cast<int>(probe.last_rgba[1]) << "/"
           << static_cast<int>(probe.last_rgba[2]) << "/"
           << static_cast<int>(probe.last_rgba[3])
           << "/ras" << probe.last_ras0[0] << "/" << probe.last_ras0[1]
           << "/" << probe.last_ras0[2] << "/" << probe.last_ras0[3]
           << "/uv" << std::fixed << std::setprecision(3)
           << probe.last_u << "/" << probe.last_v
           << "/lod" << probe.last_lod
           << "/z" << std::fixed << std::setprecision(4) << probe.last_z
           << std::defaultfloat
           << "/bm" << Hex(probe.last_blend)
           << "/zm" << Hex(probe.last_z_mode)
           << "/cc" << Hex(probe.last_color_env)
           << "/ac" << Hex(probe.last_alpha_env)
           << "/chan" << probe.last_channel
           << "/wrap" << probe.last_wrap_s << "/" << probe.last_wrap_t
           << "/filter" << probe.last_mag_filter << "/"
           << probe.last_min_filter << "/" << probe.last_mipmap_filter
           << "/tc" << probe.last_texcoord
           << "/tfmt" << probe.last_tex_format
           << "/tshift" << probe.last_tex_shift
           << "/texgen" << Hex(probe.last_texgen)
           << "/mtx" << probe.last_matrix_index
           << "/dual" << Hex(probe.last_dual_tex);
  }
  detail << " degenerate=" << degenerate_triangles
         << " large_untextured=" << large_untextured_triangles
         << " projected_span_rejects=" << projected_span_rejects
         << " cull_reject=" << cull_rejected_triangles
         << " scissor_clip=" << scissor_clipped_triangles
         << " scissor_reject=" << scissor_rejected_triangles
         << " color_disabled=" << color_disabled_triangles
         << " blend_enabled=" << blend_enabled_triangles
         << " alpha_update=" << alpha_update_triangles
         << " dst_alpha_blend=" << dst_alpha_blend_triangles
         << " subtract_blend=" << subtract_blend_triangles
         << " logic_op=" << logic_op_triangles
         << " early_z=" << early_z_triangles
         << " late_z=" << late_z_triangles
         << " depth_tested=" << depth_tested_pixels
         << " depth_reject=" << depth_rejected_pixels
         << " depth_written=" << depth_written_pixels;
  if (std::isfinite(mip_lod_min) && std::isfinite(mip_lod_max)) {
    detail << std::fixed << std::setprecision(2)
           << " mip_lod_range=" << mip_lod_min << "-" << mip_lod_max
           << std::defaultfloat;
  }
  if (std::isfinite(depth_min) && std::isfinite(depth_max)) {
    detail << std::fixed << std::setprecision(4)
           << " depth_range=" << depth_min << "-" << depth_max
           << std::defaultfloat;
  }
  detail
         << " wire_overlay=" << (draw_wire_overlay ? 1 : 0)
         << " presented_copies=" << presented_copies
         << " presented_in_range=" << presented_copies_in_range
         << " efb_copybacks=" << efb_copies_written
         << " efb_tex_copybacks=" << efb_texture_copies_written
         << " xfb_copybacks=" << xfb_copies_written
         << " efb_copyback_bytes=" << efb_copy_bytes
         << " efb_copyback_skipped=" << efb_copy_skipped
         << " copy_clears=" << copy_clears
         << " last_copy_triangle=" << last_presented_triangle_index
         << " post_copy_triangles=" << post_presented_triangles
         << " present_scale_height=" << scaled_present_height
	         << " display_lists=" << display_list_count
	         << " display_list_bytes=" << display_list_bytes
	         << " axes=" << axis_x << "," << axis_y;
  if (!efb_copyback_details.empty()) {
    detail << " copybacks=";
    for (std::size_t i = 0; i < efb_copyback_details.size(); ++i) {
      if (i != 0) {
        detail << ",";
      }
      const GxEfbCopybackResult& copy = efb_copyback_details[i];
      detail << Hex(copy.dest) << "/" << copy.width << "x" << copy.height
             << "/fmt" << copy.format << "/bytes" << copy.bytes
             << (copy.xfb ? "/xfb" : "/tex")
             << "/ctl" << Hex(copy.control)
             << "/src" << Hex(copy.src_xy)
             << "/wh" << Hex(copy.src_wh)
             << "/ys" << Hex(copy.y_scale);
    }
  }
  message = detail.str();
  return true;
}

std::int32_t SignedGqrScale(std::uint32_t scale) {
  return SignExtend(scale & 0x3Fu, 6);
}

double DequantizeScale(std::uint32_t scale) {
  return std::ldexp(1.0, -SignedGqrScale(scale));
}

double QuantizeScale(std::uint32_t scale) {
  return std::ldexp(1.0, SignedGqrScale(scale));
}

template <typename T>
T ClampIntegral(double value, double minimum, double maximum) {
  if (std::isnan(value)) {
    value = 0.0;
  }
  value = std::clamp(value, minimum, maximum);
  return static_cast<T>(value);
}

struct HleReturn {
  std::uint32_t pc = 0;
  std::uint32_t r3 = 0;
  std::uint32_t r4 = 0;
  bool restore_state = false;
  PPCState state{};
};

struct PendingCallback {
  std::uint32_t target = 0;
  std::uint32_t r3 = 0;
  std::uint32_t r4 = 0;
  std::uint64_t fire_at = 0;
};

constexpr std::uint32_t kDvdStatusBreak = 0x00000001u;
constexpr std::uint32_t kDvdStatusDeMask = 0x00000002u;
constexpr std::uint32_t kDvdStatusDeInt = 0x00000004u;
constexpr std::uint32_t kDvdStatusTcMask = 0x00000008u;
constexpr std::uint32_t kDvdStatusTcInt = 0x00000010u;
constexpr std::uint32_t kDvdStatusBreakMask = 0x00000020u;
constexpr std::uint32_t kDvdStatusBreakInt = 0x00000040u;
constexpr std::uint32_t kDvdControlStart = 0x00000001u;
constexpr std::uint32_t kDvdControlDma = 0x00000002u;
constexpr std::uint32_t kDvdControlMode = 0x00000004u;
constexpr std::uint32_t kPiInterruptCauseDi = 0x00000004u;
constexpr std::uint32_t kPiInterruptCauseExi = 0x00000010u;
constexpr std::uint32_t kPiInterruptCauseDsp = 0x00000040u;
constexpr std::uint32_t kPiInterruptCauseVi = 0x00000100u;
constexpr std::uint32_t kPiInterruptCausePeFinish = 0x00000400u;
constexpr std::uint32_t kPiInterruptCauseRegister = 0xCC003000u;
constexpr std::uint32_t kPiInterruptMaskRegister = 0xCC003004u;
constexpr std::uint32_t kPiFifoBaseRegister = 0xCC00300Cu;
constexpr std::uint32_t kPiFifoEndRegister = 0xCC003010u;
constexpr std::uint32_t kPiFifoWritePointerRegister = 0xCC003014u;
constexpr std::uint32_t kPeControlRegister = 0xCC00100Au;
constexpr std::uint16_t kPeTokenEnable = 0x0001u;
constexpr std::uint16_t kPeFinishEnable = 0x0002u;
constexpr std::uint16_t kPeFinishAck = 0x0008u;
constexpr std::uint16_t kPeControlEnableBits = kPeTokenEnable | kPeFinishEnable;
constexpr std::uint32_t kViPreretraceRegister = 0xCC002030u;
constexpr std::uint32_t kViPostretraceRegister = 0xCC002034u;
constexpr std::uint32_t kViDisplayInterrupt2Register = 0xCC002038u;
constexpr std::uint32_t kViDisplayInterrupt3Register = 0xCC00203Cu;
constexpr std::uint16_t kViInterruptMaskBit = 0x1000u;
constexpr std::uint16_t kViInterruptStatusBit = 0x8000u;
constexpr std::uint32_t kDspControlRegister = 0xCC00500Au;
constexpr std::uint16_t kDspInterruptAid = 0x0008u;
constexpr std::uint16_t kDspInterruptAram = 0x0020u;
constexpr std::uint16_t kDspInterruptDsp = 0x0080u;
constexpr std::uint16_t kDspInterruptStatusBits =
    kDspInterruptAid | kDspInterruptAram | kDspInterruptDsp;
constexpr std::uint32_t kExiBase = 0xCC006800u;
constexpr std::uint32_t kExiChannelStride = 0x14u;
constexpr std::uint32_t kExiChannelCount = 3u;
constexpr std::uint32_t kExiStatusOffset = 0x00u;
constexpr std::uint32_t kExiDmaAddressOffset = 0x04u;
constexpr std::uint32_t kExiDmaLengthOffset = 0x08u;
constexpr std::uint32_t kExiControlOffset = 0x0Cu;
constexpr std::uint32_t kExiDataOffset = 0x10u;
constexpr std::uint32_t kExiStatusExiInterruptMask = 0x00000001u;
constexpr std::uint32_t kExiStatusExiInterrupt = 0x00000002u;
constexpr std::uint32_t kExiStatusTransferInterruptMask = 0x00000004u;
constexpr std::uint32_t kExiStatusTransferInterrupt = 0x00000008u;
constexpr std::uint32_t kExiStatusClockMask = 0x00000070u;
constexpr std::uint32_t kExiStatusChipSelectMask = 0x00000380u;
constexpr std::uint32_t kExiStatusExternalInterruptMask = 0x00000400u;
constexpr std::uint32_t kExiStatusExternalInterrupt = 0x00000800u;
constexpr std::uint32_t kExiStatusExternalDevice = 0x00001000u;
constexpr std::uint32_t kExiStatusRomDisable = 0x00002000u;
constexpr std::uint32_t kExiControlStart = 0x00000001u;
constexpr std::uint32_t kExiControlDma = 0x00000002u;
constexpr std::uint32_t kExiControlRwMask = 0x0000000Cu;
constexpr std::uint32_t kExiControlTransferLengthMask = 0x00000030u;
constexpr std::uint8_t kMemoryCardStatusBusy = 0x80u;
constexpr std::uint8_t kMemoryCardStatusUnlocked = 0x40u;
constexpr std::uint8_t kMemoryCardStatusReady = 0x01u;
constexpr std::uint8_t kMemoryCardStatusEraseError = 0x10u;
constexpr std::uint8_t kMemoryCardStatusProgramError = 0x08u;
constexpr std::uint8_t kMemoryCardCommandNintendoId = 0x00u;
constexpr std::uint8_t kMemoryCardCommandReadArray = 0x52u;
constexpr std::uint8_t kMemoryCardCommandSetInterrupt = 0x81u;
constexpr std::uint8_t kMemoryCardCommandReadStatus = 0x83u;
constexpr std::uint8_t kMemoryCardCommandReadId = 0x85u;
constexpr std::uint8_t kMemoryCardCommandClearStatus = 0x89u;
constexpr std::uint8_t kMemoryCardCommandSectorErase = 0xF1u;
constexpr std::uint8_t kMemoryCardCommandPageProgram = 0xF2u;
constexpr std::uint32_t kMemoryCard251Id = 0x00000010u;
constexpr std::uint16_t kMemoryCardNintendoMakerId = 0xC221u;
constexpr std::uint32_t kMemoryCardBlockSize = 0x2000u;
constexpr std::uint32_t kMemoryCard251Mbits = 16u;
constexpr std::uint32_t kMemoryCard251Blocks = 256u;
constexpr std::uint32_t kMemoryCardSystemBlocks = 5u;
constexpr std::uint32_t kMemoryCard251Size = kMemoryCard251Blocks * kMemoryCardBlockSize;
constexpr std::uint32_t kIplSramBase = 0x00800000u;
constexpr std::uint32_t kIplSramSize = 0x44u;
constexpr std::uint32_t kStrikersOsSramCacheAddress = 0x80347DC0u;
constexpr std::uint32_t kLockedCacheStart = 0xE0000000u;
constexpr std::size_t kLockedCacheSize = 0x4000u;
constexpr std::uint32_t kInvalidLockedCacheOffset = 0xFFFFFFFFu;
constexpr std::uint32_t kPpcMsrExternalInterruptEnable = 0x00008000u;
constexpr std::uint32_t kPpcExceptionSavedMsrMask = 0x87C0FFFFu;
constexpr std::uint32_t kPpcExceptionClearMsrMask = 0x0004EF36u;
constexpr std::uint32_t kPpcExternalInterruptVector = 0x00000500u;
constexpr bool kDeliverProcessorExternalInterrupts = true;
constexpr std::uint32_t kPiExternallyDeliveredInterrupts =
    kPiInterruptCauseExi | kPiInterruptCauseDsp | kPiInterruptCauseVi |
    kPiInterruptCausePeFinish;

struct ExiMemoryCardState {
  bool present = false;
  bool selected = false;
  bool interrupt_enabled = false;
  std::uint8_t command = kMemoryCardCommandNintendoId;
  std::uint32_t position = 0;
  std::uint32_t address = 0;
  std::uint8_t status =
      kMemoryCardStatusBusy | kMemoryCardStatusUnlocked | kMemoryCardStatusReady;
  std::uint32_t card_id = kMemoryCard251Id;
  std::uint16_t maker_id = kMemoryCardNintendoMakerId;
  std::vector<std::uint8_t> storage;
  std::array<std::uint8_t, 128> programming_buffer{};
};

std::uint32_t LockedCacheOffset(std::uint32_t address, std::size_t size) {
  const std::uint64_t begin = address;
  const std::uint64_t end = begin + size;
  if (begin >= kLockedCacheStart && end <= kLockedCacheStart + kLockedCacheSize) {
    return static_cast<std::uint32_t>(begin - kLockedCacheStart);
  }
  return kInvalidLockedCacheOffset;
}

struct ExiIplState {
  bool selected = false;
  std::uint32_t command = 0;
  std::uint32_t command_bytes_received = 0;
  std::uint32_t cursor = 0;
  std::array<std::uint8_t, kIplSramSize> sram{};
};

std::uint16_t ReadBe16(const std::vector<std::uint8_t>& data, std::size_t offset) {
  return static_cast<std::uint16_t>(
      (static_cast<std::uint16_t>(data[offset]) << 8u) |
      static_cast<std::uint16_t>(data[offset + 1u]));
}

void WriteBe16(std::vector<std::uint8_t>& data, std::size_t offset, std::uint16_t value) {
  data[offset] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
  data[offset + 1u] = static_cast<std::uint8_t>(value & 0xFFu);
}

void WriteBe32(std::vector<std::uint8_t>& data, std::size_t offset, std::uint32_t value) {
  data[offset] = static_cast<std::uint8_t>((value >> 24u) & 0xFFu);
  data[offset + 1u] = static_cast<std::uint8_t>((value >> 16u) & 0xFFu);
  data[offset + 2u] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
  data[offset + 3u] = static_cast<std::uint8_t>(value & 0xFFu);
}

std::pair<std::uint16_t, std::uint16_t> MemoryCardChecksums(
    const std::vector<std::uint8_t>& data, std::size_t offset, std::size_t size) {
  std::uint32_t checksum = 0;
  std::uint32_t inverse = 0;
  for (std::size_t i = 0; i < size; i += 2u) {
    const std::uint16_t word = ReadBe16(data, offset + i);
    checksum = (checksum + word) & 0xFFFFu;
    inverse = (inverse + (word ^ 0xFFFFu)) & 0xFFFFu;
  }
  if (checksum == 0xFFFFu) {
    checksum = 0;
  }
  if (inverse == 0xFFFFu) {
    inverse = 0;
  }
  return {static_cast<std::uint16_t>(checksum), static_cast<std::uint16_t>(inverse)};
}

void WriteMemoryCardChecksums(std::vector<std::uint8_t>& data, std::size_t offset,
                              std::size_t size, std::size_t checksum_offset) {
  const auto [checksum, inverse] = MemoryCardChecksums(data, offset, size);
  WriteBe16(data, checksum_offset, checksum);
  WriteBe16(data, checksum_offset + 2u, inverse);
}

std::vector<std::uint8_t> MakeFormattedMemoryCard251() {
  std::vector<std::uint8_t> data(kMemoryCard251Size, 0xFFu);

  // Header block. The serial is deterministic because this in-memory card is
  // recreated each run; save encryption only needs it to be stable within a run.
  for (std::size_t i = 0; i < 12u; ++i) {
    data[i] = static_cast<std::uint8_t>(0x21u + i);
  }
  WriteBe32(data, 0x14u, 0); // SRAM bias
  WriteBe32(data, 0x18u, 0); // language
  WriteBe32(data, 0x1Cu, 0); // DTV status
  WriteBe16(data, 0x20u, 0); // slot A
  WriteBe16(data, 0x22u, static_cast<std::uint16_t>(kMemoryCard251Mbits));
  WriteBe16(data, 0x24u, 0); // Windows-1252 encoding
  WriteMemoryCardChecksums(data, 0, 0x1FCu, 0x1FCu);

  // Two empty directory blocks.
  for (std::uint32_t block = 1; block <= 2; ++block) {
    const std::size_t base = block * kMemoryCardBlockSize;
    WriteBe16(data, base + 0x1FFAu, 0); // update counter
    WriteMemoryCardChecksums(data, base, 0x1FFCu, base + 0x1FFCu);
  }

  // Two empty block-allocation tables.
  for (std::uint32_t block = 3; block <= 4; ++block) {
    const std::size_t base = block * kMemoryCardBlockSize;
    std::fill(data.begin() + static_cast<std::ptrdiff_t>(base),
              data.begin() + static_cast<std::ptrdiff_t>(base + kMemoryCardBlockSize), 0);
    WriteBe16(data, base + 0x04u, 0); // update counter
    WriteBe16(data, base + 0x06u,
              static_cast<std::uint16_t>(kMemoryCard251Blocks - kMemoryCardSystemBlocks));
    WriteBe16(data, base + 0x08u, static_cast<std::uint16_t>(kMemoryCardSystemBlocks - 1u));
    WriteMemoryCardChecksums(data, base + 0x04u, kMemoryCardBlockSize - 4u, base);
  }

  return data;
}

std::array<std::uint8_t, kIplSramSize> MakeDefaultIplSram() {
  std::array<std::uint8_t, kIplSramSize> sram{};
  sram[0x04] = 0x00u;
  sram[0x05] = 0x2Cu;
  sram[0x06] = 0xFFu;
  sram[0x07] = 0xD0u;
  sram[0x17] = 0x2Cu; // OOBE done, stereo, default IPL settings.
  constexpr std::array<std::uint8_t, 12> kSlotAFlashId = {
      'D', 'O', 'L', 'P', 'H', 'I', 'N', 'S', 'L', 'O', 'T', 'A'};
  constexpr std::array<std::uint8_t, 12> kSlotBFlashId = {
      'D', 'O', 'L', 'P', 'H', 'I', 'N', 'S', 'L', 'O', 'T', 'B'};
  std::copy(kSlotAFlashId.begin(), kSlotAFlashId.end(), sram.begin() + 0x18u);
  std::copy(kSlotBFlashId.begin(), kSlotBFlashId.end(), sram.begin() + 0x24u);
  sram[0x3Eu] = 0x6Eu;
  sram[0x3Fu] = 0x6Du;
  return sram;
}

void SeedLibogcSramCache(Memory& memory, std::uint32_t address,
                         const std::array<std::uint8_t, kIplSramSize>& sram) {
  if (!memory.ContainsMappedRange(address, 0x40u)) {
    return;
  }
  // libogc's Scb cache starts at syssram, while IPL SRAM includes a 4-byte RTC
  // prefix before syssram. Copy syssram + syssramex and leave Scb lock fields.
  memory.WriteBlock(address, sram.data() + 4u, 0x40u);
}

void BeginMemoryCardSelect(ExiMemoryCardState& card) {
  card.selected = true;
  card.command = kMemoryCardCommandNintendoId;
  card.position = 0;
}

void EndMemoryCardSelect(ExiMemoryCardState& card) {
  if (card.command == kMemoryCardCommandSectorErase && card.position > 2u && !card.storage.empty()) {
    const std::uint32_t sector = card.address & ~(kMemoryCardBlockSize - 1u);
    if (sector < card.storage.size()) {
      const std::uint32_t end =
          std::min<std::uint32_t>(sector + kMemoryCardBlockSize,
                                  static_cast<std::uint32_t>(card.storage.size()));
      std::fill(card.storage.begin() + sector, card.storage.begin() + end, 0xFFu);
    }
    card.status |= kMemoryCardStatusReady;
    card.status &= ~kMemoryCardStatusBusy;
  } else if (card.command == kMemoryCardCommandPageProgram &&
             card.position >= 5u && !card.storage.empty()) {
    std::uint32_t count = card.position - 5u;
    std::uint32_t index = 0;
    while (count-- != 0) {
      card.storage[card.address & (card.storage.size() - 1u)] =
          card.programming_buffer[index & 0x7Fu];
      ++index;
      card.address = (card.address & ~0x1FFu) | ((card.address + 1u) & 0x1FFu);
    }
    card.status |= kMemoryCardStatusReady;
    card.status &= ~kMemoryCardStatusBusy;
  }
  card.selected = false;
}

std::uint8_t TransferMemoryCardByte(ExiMemoryCardState& card, std::uint8_t byte) {
  std::uint8_t response = 0xFFu;
  if (card.position == 0) {
    card.command = byte;
    if (card.command == kMemoryCardCommandClearStatus) {
      card.status &= static_cast<std::uint8_t>(
          ~(kMemoryCardStatusEraseError | kMemoryCardStatusProgramError));
      card.status |= kMemoryCardStatusReady;
      card.position = 0;
      return response;
    }
    card.position++;
    return response;
  }

  switch (card.command) {
  case kMemoryCardCommandNintendoId:
    if (card.position == 1u) {
      response = 0x80u;
    } else {
      const std::uint32_t shift = 24u - (((card.position - 2u) & 3u) * 8u);
      response = static_cast<std::uint8_t>((card.card_id >> shift) & 0xFFu);
    }
    break;
  case kMemoryCardCommandReadArray:
    if (card.position == 1u) {
      card.address = static_cast<std::uint32_t>(byte) << 17u;
    } else if (card.position == 2u) {
      card.address |= static_cast<std::uint32_t>(byte) << 9u;
    } else if (card.position == 3u) {
      card.address |= static_cast<std::uint32_t>(byte & 0x03u) << 7u;
    } else if (card.position == 4u) {
      card.address |= static_cast<std::uint32_t>(byte & 0x7Fu);
    }
    if (card.position > 1u && !card.storage.empty()) {
      response = card.storage[card.address & (card.storage.size() - 1u)];
      if (card.position >= 9u) {
        card.address = (card.address & ~0x1FFu) | ((card.address + 1u) & 0x1FFu);
      }
    }
    break;
  case kMemoryCardCommandReadStatus:
    response = card.status;
    break;
  case kMemoryCardCommandReadId:
    if (card.position == 1u) {
      response = static_cast<std::uint8_t>((card.maker_id >> 8u) & 0xFFu);
    } else {
      response = static_cast<std::uint8_t>(
          ((card.position & 1u) != 0 ? card.maker_id : (card.maker_id >> 8u)) & 0xFFu);
    }
    break;
  case kMemoryCardCommandSectorErase:
    if (card.position == 1u) {
      card.address = static_cast<std::uint32_t>(byte & 0x7Fu) << 17u;
    } else if (card.position == 2u) {
      card.address |= static_cast<std::uint32_t>(byte) << 9u;
    }
    break;
  case kMemoryCardCommandSetInterrupt:
    if (card.position == 1u) {
      card.interrupt_enabled = byte != 0;
    }
    break;
  case kMemoryCardCommandPageProgram:
    if (card.position == 1u) {
      card.address = static_cast<std::uint32_t>(byte) << 17u;
    } else if (card.position == 2u) {
      card.address |= static_cast<std::uint32_t>(byte) << 9u;
    } else if (card.position == 3u) {
      card.address |= static_cast<std::uint32_t>(byte & 0x03u) << 7u;
    } else if (card.position == 4u) {
      card.address |= static_cast<std::uint32_t>(byte & 0x7Fu);
    } else {
      card.programming_buffer[(card.position - 5u) & 0x7Fu] = byte;
    }
    break;
  default:
    break;
  }
  card.position++;
  return response;
}

void BeginIplSelect(ExiIplState& ipl) {
  ipl.selected = true;
  ipl.command = 0;
  ipl.command_bytes_received = 0;
  ipl.cursor = 0;
}

void EndIplSelect(ExiIplState& ipl) {
  ipl.selected = false;
}

std::uint8_t TransferIplByte(ExiIplState& ipl, std::uint8_t byte) {
  if (ipl.command_bytes_received < 4u) {
    ipl.command = (ipl.command << 8u) | byte;
    ++ipl.command_bytes_received;
    return 0xFFu;
  }

  const bool is_write = (ipl.command & 0x80000000u) != 0;
  const std::uint32_t address = (ipl.command >> 6u) & 0x01FFFFFFu;
  std::uint8_t response = 0;
  if (address >= kIplSramBase && address < kIplSramBase + kIplSramSize) {
    const std::uint32_t offset = (address - kIplSramBase + ipl.cursor) % kIplSramSize;
    if (is_write) {
      ipl.sram[offset] = byte;
      response = 0xFFu;
    } else {
      response = ipl.sram[offset];
    }
    ++ipl.cursor;
  } else {
    response = is_write ? 0xFFu : 0x00u;
    ++ipl.cursor;
  }
  return response;
}

} // namespace

bool Runtime::RenderGxFifoPreview(const std::vector<std::uint8_t>& fifo,
                                  const std::string& output_path,
                                  const std::vector<std::uint32_t>* background_argb,
                                  bool force_wire_overlay,
                                  bool fast_preview,
                                  const std::string& texture_dump_dir) {
  std::string message;
  const bool ok = WriteGxWireframePpm(fifo, memory_, background_argb, output_path, message,
                                      nullptr, texture_dump_dir, force_wire_overlay,
                                      fast_preview);
  if (!message.empty()) {
    Log(message);
  }
  return ok;
}

ExecutionResult Runtime::ExecuteEntrypoint(const ImageDefinition& image, std::uint64_t max_instructions) {
  PPCState state;
  state.pc = image.entrypoint;
  state.gpr[1] = kMem1CachedStart + memory_.mem1_size() - 0x20;
  state.gpr[2] = 0x80000000u;
  state.gpr[13] = 0x80000000u;
  Log("starting PowerPC execution at " + Hex(state.pc));
  const bool is_strikers_image =
      image.sha256 != nullptr &&
      std::string(image.sha256) == "6e7706aa3ff24719fdf00266a22ace5a7d92820236a6aabc5a05e9a6b1d191e6";
  std::uint32_t ai_sample_counter = 0;
  const auto IsEfbCpuAccess = [](std::uint32_t address, std::uint32_t size) {
    const std::uint64_t begin = address;
    const std::uint64_t end = begin + size;
    return begin >= 0xC8000000ull && end <= 0xCC000000ull;
  };
  std::array<std::uint8_t, kLockedCacheSize> locked_cache{};
  bool logged_locked_cache_access = false;
  const auto LogLockedCacheAccess = [&](const char* action, std::uint32_t address,
                                        std::size_t size) {
    if (!logged_locked_cache_access) {
      Log(std::string(action) + " GameCube locked cache at " + Hex(address) +
          " size=" + Hex(static_cast<std::uint32_t>(size)));
      logged_locked_cache_access = true;
    }
  };
  constexpr std::uint32_t kEfbPreviewWidth = 640;
  constexpr std::uint32_t kEfbPreviewHeight = 480;
  std::vector<std::uint32_t> efb_argb(kEfbPreviewWidth * kEfbPreviewHeight, 0);
  std::vector<std::uint32_t> gx_preview_argb(kEfbPreviewWidth * kEfbPreviewHeight, 0);
  bool gx_preview_has_pixels = false;
  ExiIplState ipl_device;
  ipl_device.sram = MakeDefaultIplSram();
  ExiMemoryCardState memory_card_slot_a;
  if (config_.memory_card_slot_a) {
    memory_card_slot_a.present = true;
    memory_card_slot_a.storage = MakeFormattedMemoryCard251();
    Log("mounted formatted in-memory Memory Card 251 in Slot A");
  }
  const auto EfbPixelAddress = [](std::uint32_t address, std::uint32_t& x,
                                  std::uint32_t& y) -> bool {
    if (address < 0xC8000000u || address >= 0xCC000000u) {
      return false;
    }
    const std::uint32_t offset = address - 0xC8000000u;
    x = (offset & 0xFFFu) >> 2;
    y = (offset >> 12) & 0x3FFu;
    return true;
  };
  struct Pad0LiveState {
    std::uint16_t buttons = 0;
    std::int8_t stick_x = 0;
    std::int8_t stick_y = 0;
    std::int8_t substick_x = 0;
    std::int8_t substick_y = 0;
  };
  Pad0LiveState pad0_state_file;
  std::uint64_t pad0_state_file_last_poll = std::numeric_limits<std::uint64_t>::max();
  std::filesystem::file_time_type pad0_state_file_last_mtime{};
  bool pad0_state_file_has_mtime = false;
  bool pad0_state_file_logged_ready = false;
  bool pad0_state_file_logged_missing = false;
  bool pad0_state_file_logged_invalid = false;
  const auto ClampS8 = [](long value) -> std::int8_t {
    if (value < -128) {
      return -128;
    }
    if (value > 127) {
      return 127;
    }
    return static_cast<std::int8_t>(value);
  };
  const auto ParseSignedNumber = [](const std::string& token, long& value) -> bool {
    char* end = nullptr;
    value = std::strtol(token.c_str(), &end, 0);
    return end != token.c_str();
  };
  const auto PollPad0StateFile = [&]() {
    if (config_.pad0_state_path.empty()) {
      return;
    }
    if (pad0_state_file_last_poll != std::numeric_limits<std::uint64_t>::max() &&
        state.instructions >= pad0_state_file_last_poll &&
        state.instructions - pad0_state_file_last_poll < 50000) {
      return;
    }
    pad0_state_file_last_poll = state.instructions;
    std::error_code mtime_error;
    const std::filesystem::file_time_type pad0_state_file_mtime =
        std::filesystem::last_write_time(config_.pad0_state_path, mtime_error);
    if (mtime_error) {
      if (!pad0_state_file_logged_missing) {
        Log("pad0 state file not yet readable " + config_.pad0_state_path);
        pad0_state_file_logged_missing = true;
      }
      return;
    }
    if (pad0_state_file_has_mtime && pad0_state_file_mtime == pad0_state_file_last_mtime) {
      return;
    }
    pad0_state_file_last_mtime = pad0_state_file_mtime;
    pad0_state_file_has_mtime = true;
    std::ifstream input(config_.pad0_state_path);
    if (!input) {
      if (!pad0_state_file_logged_missing) {
        Log("pad0 state file not yet readable " + config_.pad0_state_path);
        pad0_state_file_logged_missing = true;
      }
      return;
    }
    std::vector<std::string> tokens;
    std::string token;
    while (input >> token) {
      tokens.push_back(token);
    }
    Pad0LiveState next;
    bool parsed_any = false;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
      std::string key;
      std::string value_token = tokens[i];
      const std::size_t equals = tokens[i].find('=');
      if (equals != std::string::npos) {
        key = tokens[i].substr(0, equals);
        value_token = tokens[i].substr(equals + 1);
      }
      long value = 0;
      if (!ParseSignedNumber(value_token, value)) {
        continue;
      }
      parsed_any = true;
      if (key == "buttons" || key == "mask") {
        next.buttons = static_cast<std::uint16_t>(value & 0xFFFFu);
      } else if (key == "stick_x" || (key.empty() && i == 1)) {
        next.stick_x = ClampS8(value);
      } else if (key == "stick_y" || (key.empty() && i == 2)) {
        next.stick_y = ClampS8(value);
      } else if (key == "substick_x" || (key.empty() && i == 3)) {
        next.substick_x = ClampS8(value);
      } else if (key == "substick_y" || (key.empty() && i == 4)) {
        next.substick_y = ClampS8(value);
      } else if (key.empty() && i == 0) {
        next.buttons = static_cast<std::uint16_t>(value & 0xFFFFu);
      }
    }
    if (!parsed_any) {
      if (!pad0_state_file_logged_invalid) {
        Log("ignored invalid pad0 state file");
        pad0_state_file_logged_invalid = true;
      }
      return;
    }
    if (!pad0_state_file_logged_ready || next.buttons != pad0_state_file.buttons ||
        next.stick_x != pad0_state_file.stick_x || next.stick_y != pad0_state_file.stick_y ||
        next.substick_x != pad0_state_file.substick_x ||
        next.substick_y != pad0_state_file.substick_y) {
      Log("read pad0 state file buttons=" + Hex(next.buttons) +
          " stick=(" + std::to_string(static_cast<int>(next.stick_x)) + "," +
          std::to_string(static_cast<int>(next.stick_y)) + ")" +
          " c=(" + std::to_string(static_cast<int>(next.substick_x)) + "," +
          std::to_string(static_cast<int>(next.substick_y)) + ")" +
          " instructions=" + std::to_string(state.instructions));
      pad0_state_file_logged_ready = true;
    }
    pad0_state_file = next;
  };
  const auto Pad0State = [&]() -> Pad0LiveState {
    PollPad0StateFile();
    Pad0LiveState pad = pad0_state_file;
    pad.buttons |= config_.pad0_buttons;
    for (const auto& window : config_.pad0_script) {
      if (state.instructions >= window.start_instruction &&
          state.instructions < window.end_instruction) {
        pad.buttons |= window.buttons;
        if (window.has_stick) {
          pad.stick_x = window.stick_x;
          pad.stick_y = window.stick_y;
        }
        if (window.has_substick) {
          pad.substick_x = window.substick_x;
          pad.substick_y = window.substick_y;
        }
      }
    }
    return pad;
  };
  const auto AxisToHardware = [](std::int8_t value) -> std::uint8_t {
    const int centered = 128 + static_cast<int>(value);
    return static_cast<std::uint8_t>(std::clamp(centered, 0, 255));
  };
  const auto Pad0High = [&]() -> std::uint32_t {
    constexpr std::uint16_t kPadUseOrigin = 0x0080u;
    Pad0LiveState pad = Pad0State();
    std::uint16_t buttons = pad.buttons;
    buttons |= kPadUseOrigin;
    return (static_cast<std::uint32_t>(buttons) << 16) |
           (static_cast<std::uint32_t>(AxisToHardware(pad.stick_x)) << 8) |
           AxisToHardware(pad.stick_y);
  };
  const auto Pad0Low = [&]() -> std::uint32_t {
    const Pad0LiveState pad = Pad0State();
    const std::uint8_t trigger_l = (pad.buttons & 0x0040u) != 0 ? 0xFF : 0x00;
    const std::uint8_t trigger_r = (pad.buttons & 0x0020u) != 0 ? 0xFF : 0x00;
    return (static_cast<std::uint32_t>(AxisToHardware(pad.substick_x)) << 24) |
           (static_cast<std::uint32_t>(AxisToHardware(pad.substick_y)) << 16) |
           (static_cast<std::uint32_t>(trigger_l) << 8) |
           trigger_r;
  };
  const auto ReadSiRegister = [&](std::uint32_t aligned_address, std::uint32_t& out) -> bool {
    if (aligned_address == 0xCC006404u) {
      out = Pad0High();
      return true;
    }
    if (aligned_address == 0xCC006408u) {
      out = Pad0Low();
      return true;
    }
    if (aligned_address == 0xCC006434u) {
      out = mmio_.Read32(aligned_address) & ~0x80000001u;
      return true;
    }
    if (aligned_address == 0xCC006438u) {
      out = 0x20000000u;
      return true;
    }
    return false;
  };
  const auto ExiChannelFromAddress =
      [&](std::uint32_t address, std::uint32_t& channel, std::uint32_t& offset) -> bool {
    if (address < kExiBase) {
      return false;
    }
    const std::uint32_t exi_offset = address - kExiBase;
    channel = exi_offset / kExiChannelStride;
    offset = exi_offset % kExiChannelStride;
    return channel < kExiChannelCount;
  };
  const auto ExiRegisterAddress =
      [](std::uint32_t channel, std::uint32_t offset) -> std::uint32_t {
    return kExiBase + channel * kExiChannelStride + offset;
  };
  const auto ReadExiStatus = [&](std::uint32_t channel) -> std::uint32_t {
    std::uint32_t status = mmio_.Read32(ExiRegisterAddress(channel, kExiStatusOffset));
    if (channel == 0 && memory_card_slot_a.present) {
      status |= kExiStatusExternalDevice;
    } else {
      status &= ~kExiStatusExternalDevice;
    }
    return status;
  };
  const auto SelectedMemoryCard = [&](std::uint32_t channel,
                                      std::uint32_t chip_select) -> ExiMemoryCardState* {
    if (channel == 0 && chip_select == 1u && memory_card_slot_a.present) {
      return &memory_card_slot_a;
    }
    return nullptr;
  };
  const auto SelectedIpl = [&](std::uint32_t channel,
                               std::uint32_t chip_select) -> ExiIplState* {
    if (channel == 0 && chip_select == 4u) {
      return &ipl_device;
    }
    return nullptr;
  };
  const auto ReadExiRegister = [&](std::uint32_t aligned_address, std::uint32_t& out) -> bool {
    std::uint32_t channel = 0;
    std::uint32_t offset = 0;
    if (!ExiChannelFromAddress(aligned_address, channel, offset)) {
      return false;
    }
    if (offset == kExiStatusOffset) {
      out = ReadExiStatus(channel);
      return true;
    }
    if (offset == kExiControlOffset) {
      out = mmio_.Read32(aligned_address) & ~kExiControlStart;
      return true;
    }
    return false;
  };
  const std::uint32_t mem1_size = memory_.mem1_size();
  const std::uint32_t aram_size = memory_.aram_size();
  std::uint8_t* const mem1_data = memory_.mutable_mem1_data();
  std::uint8_t* const aram_data = memory_.mutable_aram_data();
  const auto MappedPointer = [&](std::uint32_t address, std::size_t size,
                                 bool* is_mem1 = nullptr) -> std::uint8_t* {
    const std::uint64_t begin = address;
    const std::uint64_t end = begin + size;
    if (begin >= kMem1CachedStart &&
        end <= static_cast<std::uint64_t>(kMem1CachedStart) + mem1_size) {
      if (is_mem1 != nullptr) {
        *is_mem1 = true;
      }
      return mem1_data + (begin - kMem1CachedStart);
    }
    if (begin >= kMem1PhysicalStart &&
        end <= static_cast<std::uint64_t>(kMem1PhysicalStart) + mem1_size) {
      if (is_mem1 != nullptr) {
        *is_mem1 = true;
      }
      return mem1_data + (begin - kMem1PhysicalStart);
    }
    if (begin >= kMem1UncachedStart &&
        end <= static_cast<std::uint64_t>(kMem1UncachedStart) + mem1_size) {
      if (is_mem1 != nullptr) {
        *is_mem1 = true;
      }
      return mem1_data + (begin - kMem1UncachedStart);
    }
    if (begin >= kAramVirtualStart &&
        end <= static_cast<std::uint64_t>(kAramVirtualStart) + aram_size) {
      if (is_mem1 != nullptr) {
        *is_mem1 = false;
      }
      return aram_data + (begin - kAramVirtualStart);
    }
    return nullptr;
  };
  const auto ReadBe16Mapped = [](const std::uint8_t* data) -> std::uint16_t {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[0]) << 8u) |
                                      static_cast<std::uint16_t>(data[1]));
  };
  const auto ReadBe32Mapped = [](const std::uint8_t* data) -> std::uint32_t {
    return (static_cast<std::uint32_t>(data[0]) << 24u) |
           (static_cast<std::uint32_t>(data[1]) << 16u) |
           (static_cast<std::uint32_t>(data[2]) << 8u) |
           static_cast<std::uint32_t>(data[3]);
  };
  const auto WriteBe16Mapped = [](std::uint8_t* data, std::uint16_t value) {
    data[0] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
    data[1] = static_cast<std::uint8_t>(value & 0xFFu);
  };
  const auto WriteBe32Mapped = [](std::uint8_t* data, std::uint32_t value) {
    data[0] = static_cast<std::uint8_t>((value >> 24u) & 0xFFu);
    data[1] = static_cast<std::uint8_t>((value >> 16u) & 0xFFu);
    data[2] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
    data[3] = static_cast<std::uint8_t>(value & 0xFFu);
  };
  const auto Read8 = [&](std::uint32_t address) -> std::uint8_t {
    if (const std::uint8_t* memory_value = MappedPointer(address, 1)) {
      return memory_value[0];
    }
    if (const std::uint32_t offset = LockedCacheOffset(address, 1);
        offset != kInvalidLockedCacheOffset) {
      LogLockedCacheAccess("accessed", address, 1);
      return locked_cache[offset];
    }
    if (IsEfbCpuAccess(address, 1)) {
      return 0;
    }
    if (mmio_.Find(address)) {
      std::uint32_t value = 0;
      if (ReadSiRegister(address & ~3u, value)) {
        const std::uint32_t shift = (3u - (address & 3u)) * 8u;
        return static_cast<std::uint8_t>((value >> shift) & 0xFFu);
      }
      if (ReadExiRegister(address & ~3u, value)) {
        const std::uint32_t shift = (3u - (address & 3u)) * 8u;
        return static_cast<std::uint8_t>((value >> shift) & 0xFFu);
      }
      return mmio_.Read8(address);
    }
    throw std::out_of_range("read8 outside mapped runtime space: address=" + Hex(address));
  };
  const auto Read16 = [&](std::uint32_t address) -> std::uint16_t {
    if (const std::uint8_t* memory_value = MappedPointer(address, 2)) {
      return ReadBe16Mapped(memory_value);
    }
    if (const std::uint32_t offset = LockedCacheOffset(address, 2);
        offset != kInvalidLockedCacheOffset) {
      LogLockedCacheAccess("accessed", address, 2);
      return static_cast<std::uint16_t>(
          (static_cast<std::uint16_t>(locked_cache[offset]) << 8u) |
          locked_cache[offset + 1u]);
    }
    if (IsEfbCpuAccess(address, 2)) {
      return 0;
    }
    if (mmio_.Find(address)) {
      std::uint32_t value = 0;
      if ((address & 1u) == 0 && ReadSiRegister(address & ~3u, value)) {
        const std::uint32_t shift = (2u - (address & 2u)) * 8u;
        return static_cast<std::uint16_t>((value >> shift) & 0xFFFFu);
      }
      if ((address & 1u) == 0 && ReadExiRegister(address & ~3u, value)) {
        const std::uint32_t shift = (2u - (address & 2u)) * 8u;
        return static_cast<std::uint16_t>((value >> shift) & 0xFFFFu);
      }
      return mmio_.Read16(address);
    }
    throw std::out_of_range("read16 outside mapped runtime space: address=" + Hex(address));
  };
  const auto Read32 = [&](std::uint32_t address) -> std::uint32_t {
    bool is_mem1 = false;
    if (const std::uint8_t* memory_data = MappedPointer(address, 4, &is_mem1)) {
      const std::uint32_t memory_value = ReadBe32Mapped(memory_data);
      if (is_mem1 && address == 0x80374758u && memory_value == 0) {
        return 0x80003040u;
      }
      return memory_value;
    }
    if (const std::uint32_t offset = LockedCacheOffset(address, 4);
        offset != kInvalidLockedCacheOffset) {
      LogLockedCacheAccess("accessed", address, 4);
      return (static_cast<std::uint32_t>(locked_cache[offset]) << 24u) |
             (static_cast<std::uint32_t>(locked_cache[offset + 1u]) << 16u) |
             (static_cast<std::uint32_t>(locked_cache[offset + 2u]) << 8u) |
             locked_cache[offset + 3u];
    }
    if (IsEfbCpuAccess(address, 4)) {
      std::uint32_t x = 0;
      std::uint32_t y = 0;
      if (EfbPixelAddress(address, x, y) &&
          x < kEfbPreviewWidth && y < kEfbPreviewHeight) {
        return efb_argb[static_cast<std::size_t>(y) * kEfbPreviewWidth + x];
      }
      return 0;
    }
    if (mmio_.Find(address)) {
      std::uint32_t value = 0;
      if (ReadSiRegister(address, value)) {
        return value;
      }
      if (ReadExiRegister(address, value)) {
        return value;
      }
      if (address == 0xCC006C08u) {
        return ++ai_sample_counter;
      }
      return mmio_.Read32(address);
    }
    throw std::out_of_range("read32 outside mapped runtime space: address=" + Hex(address));
  };
  const auto Read64 = [&](std::uint32_t address) -> std::uint64_t {
    return (static_cast<std::uint64_t>(Read32(address)) << 32) | Read32(address + 4);
  };
  std::set<std::uint32_t> traced_mmio_writes;
  std::vector<std::uint8_t> gx_fifo_bytes;
  std::vector<std::uint8_t> all_gx_fifo_bytes;
  std::vector<std::uint8_t> last_gx_frame_bytes;
  bool gx_fifo_truncated = false;
  bool all_gx_fifo_truncated = false;
  bool last_gx_frame_truncated = false;
  std::uint32_t last_gx_frame_preamble_bytes = 0;
  std::uint32_t last_gx_frame_primitives = 0;
  std::vector<std::uint8_t> best_gx_frame_bytes;
  bool best_gx_frame_truncated = false;
  std::uint32_t best_gx_frame_preamble_bytes = 0;
  std::uint32_t best_gx_frame_primitives = 0;
  std::uint32_t gx_frame_boundary_count = 0;
  std::uint32_t gx_frame_dump_count = 0;
  std::uint32_t gx_frame_fifo_dump_count = 0;
  std::uint32_t gx_frame_memory_dump_count = 0;
  std::uint32_t gx_latest_frame_seen_count = 0;
  GxFifoState gx_fifo_state;
  GxFifoState gx_live_fifo_state;
  std::vector<std::uint8_t> gx_live_parse_bytes;
  bool logged_cp_memory_fifo = false;
  bool cp_fifo_valid = false;
  std::uint32_t cp_fifo_base = 0;
  std::uint32_t cp_fifo_end = 0;
  bool logged_gx_frame_retrace_tick = false;
  bool logged_gx_xfb_retrace_tick = false;
  bool logged_vi_retrace_service = false;
  bool logged_gx_draw_done_signal = false;
  bool logged_dsp_task_signal = false;
  bool logged_gx_copy_frame_boundary = false;
  std::uint64_t vi_retrace_service_count = 0;
  std::uint64_t gx_draw_done_signal_count = 0;
  std::uint64_t dsp_task_signal_count = 0;
  std::uint16_t strikers_pad0_host_previous_buttons = 0;
  std::uint16_t strikers_pad0_transition_latch = 0;
  std::uint32_t strikers_pad0_transition_latch_log_count = 0;
  std::uint32_t strikers_fe_input_pop_guard_hle_count = 0;
  bool gx_live_copy_boundary_pending = false;
  std::function<void()> CaptureGxFrameBoundary;
  const std::size_t max_gx_fifo_capture =
      std::max<std::size_t>(config_.gx_fifo_capture_limit, 1024u);
  const auto Mem1PhysicalAddress = [&](std::uint32_t address) -> std::uint32_t {
    if (address >= kMem1CachedStart && address < kMem1CachedStart + memory_.mem1_size()) {
      return address - kMem1CachedStart;
    }
    if (address >= kMem1UncachedStart && address < kMem1UncachedStart + memory_.mem1_size()) {
      return address - kMem1UncachedStart;
    }
    if (address < memory_.mem1_size()) {
      return address;
    }
    return 0xFFFFFFFFu;
  };
  MmioDevice* pi_interrupt_device = mmio_.Find(kPiInterruptCauseRegister);
  const auto ReadPiRegister = [&](std::uint32_t address) -> std::uint32_t {
    if (pi_interrupt_device == nullptr || address < pi_interrupt_device->base) {
      return 0;
    }
    const std::uint32_t offset = address - pi_interrupt_device->base;
    if (static_cast<std::uint64_t>(offset) + 4u > pi_interrupt_device->registers.size()) {
      return 0;
    }
    const auto& registers = pi_interrupt_device->registers;
    return (static_cast<std::uint32_t>(registers[offset]) << 24u) |
           (static_cast<std::uint32_t>(registers[offset + 1u]) << 16u) |
           (static_cast<std::uint32_t>(registers[offset + 2u]) << 8u) |
           static_cast<std::uint32_t>(registers[offset + 3u]);
  };
  const auto WritePiRegister = [&](std::uint32_t address, std::uint32_t value) {
    if (pi_interrupt_device == nullptr || address < pi_interrupt_device->base) {
      return;
    }
    const std::uint32_t offset = address - pi_interrupt_device->base;
    if (static_cast<std::uint64_t>(offset) + 4u > pi_interrupt_device->registers.size()) {
      return;
    }
    auto& registers = pi_interrupt_device->registers;
    registers[offset] = static_cast<std::uint8_t>((value >> 24u) & 0xFFu);
    registers[offset + 1u] = static_cast<std::uint8_t>((value >> 16u) & 0xFFu);
    registers[offset + 2u] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
    registers[offset + 3u] = static_cast<std::uint8_t>(value & 0xFFu);
  };
  const auto RaiseProcessorInterrupt = [&](std::uint32_t mask) {
    if (pi_interrupt_device != nullptr) {
      WritePiRegister(kPiInterruptCauseRegister,
                      ReadPiRegister(kPiInterruptCauseRegister) | mask);
    }
  };
  const auto SetProcessorInterrupt = [&](std::uint32_t mask, bool set) {
    if (pi_interrupt_device != nullptr) {
      const std::uint32_t cause = ReadPiRegister(kPiInterruptCauseRegister);
      WritePiRegister(kPiInterruptCauseRegister, set ? (cause | mask) : (cause & ~mask));
    }
  };
  bool logged_exi_transfer_completion = false;
  bool logged_exi_memory_card_transfer_completion = false;
  std::uint32_t exi_memory_card_transfer_log_count = 0;
  std::uint32_t exi_ipl_transfer_log_count = 0;
  bool seeded_strikers_sram_cache_for_card_mount = false;
  const auto UpdateExiInterruptCause = [&]() {
    if (pi_interrupt_device == nullptr) {
      return;
    }
    bool pending = false;
    for (std::uint32_t channel = 0; channel < kExiChannelCount; ++channel) {
      const std::uint32_t status = ReadExiStatus(channel);
      if (((status & (kExiStatusExiInterrupt | kExiStatusExiInterruptMask)) ==
           (kExiStatusExiInterrupt | kExiStatusExiInterruptMask)) ||
          ((status & (kExiStatusTransferInterrupt | kExiStatusTransferInterruptMask)) ==
           (kExiStatusTransferInterrupt | kExiStatusTransferInterruptMask)) ||
          ((status & (kExiStatusExternalInterrupt | kExiStatusExternalInterruptMask)) ==
           (kExiStatusExternalInterrupt | kExiStatusExternalInterruptMask))) {
        pending = true;
        break;
      }
    }
    SetProcessorInterrupt(kPiInterruptCauseExi, pending);
  };
  const auto WriteExiStatus = [&](std::uint32_t channel, std::uint32_t value) {
    const std::uint32_t address = ExiRegisterAddress(channel, kExiStatusOffset);
    const std::uint32_t current = mmio_.Read32(address);
    const std::uint32_t old_chip_select = (current & kExiStatusChipSelectMask) >> 7u;
    constexpr std::uint32_t kWritableControlBits =
        kExiStatusExiInterruptMask | kExiStatusTransferInterruptMask |
        kExiStatusClockMask | kExiStatusChipSelectMask |
        kExiStatusExternalInterruptMask | kExiStatusRomDisable;
    std::uint32_t next = (current & ~kWritableControlBits) | (value & kWritableControlBits);
    if (channel == 0 && memory_card_slot_a.present) {
      next |= kExiStatusExternalDevice;
    } else {
      next &= ~kExiStatusExternalDevice;
    }
    next = (value & kExiStatusExiInterrupt) != 0
               ? (next & ~kExiStatusExiInterrupt)
               : ((next & ~kExiStatusExiInterrupt) | (current & kExiStatusExiInterrupt));
    next = (value & kExiStatusTransferInterrupt) != 0
               ? (next & ~kExiStatusTransferInterrupt)
               : ((next & ~kExiStatusTransferInterrupt) |
                  (current & kExiStatusTransferInterrupt));
    next = (value & kExiStatusExternalInterrupt) != 0
               ? (next & ~kExiStatusExternalInterrupt)
               : ((next & ~kExiStatusExternalInterrupt) |
                  (current & kExiStatusExternalInterrupt));
    if (channel != 0) {
      next &= ~kExiStatusRomDisable;
    }
    const std::uint32_t new_chip_select = (next & kExiStatusChipSelectMask) >> 7u;
    if (old_chip_select != new_chip_select && channel == 0) {
      if (old_chip_select == 1u) {
        EndMemoryCardSelect(memory_card_slot_a);
      }
      if (old_chip_select == 4u) {
        EndIplSelect(ipl_device);
      }
      if (new_chip_select == 1u) {
        if (memory_card_slot_a.present) {
          BeginMemoryCardSelect(memory_card_slot_a);
        }
      }
      if (new_chip_select == 4u) {
        BeginIplSelect(ipl_device);
      }
    }
    mmio_.Write32(address, next);
    UpdateExiInterruptCause();
  };
  const auto CompleteExiTransfer = [&](std::uint32_t channel) {
    const std::uint32_t status_address = ExiRegisterAddress(channel, kExiStatusOffset);
    const std::uint32_t control_address = ExiRegisterAddress(channel, kExiControlOffset);
    mmio_.Write32(control_address, mmio_.Read32(control_address) & ~kExiControlStart);
    mmio_.Write32(status_address, mmio_.Read32(status_address) | kExiStatusTransferInterrupt);
    UpdateExiInterruptCause();
  };
  const auto WriteExiControl = [&](std::uint32_t channel, std::uint32_t value) {
    const std::uint32_t control_address = ExiRegisterAddress(channel, kExiControlOffset);
    const std::uint32_t data_address = ExiRegisterAddress(channel, kExiDataOffset);
    const std::uint32_t dma_address = ExiRegisterAddress(channel, kExiDmaAddressOffset);
    const std::uint32_t length_address = ExiRegisterAddress(channel, kExiDmaLengthOffset);
    const std::uint32_t control =
        value & (kExiControlStart | kExiControlDma | kExiControlRwMask |
                 kExiControlTransferLengthMask);
    mmio_.Write32(control_address, control);
    if ((control & kExiControlStart) == 0) {
      UpdateExiInterruptCause();
      return;
    }

    const std::uint32_t rw = (control & kExiControlRwMask) >> 2u;
    const std::uint32_t status = ReadExiStatus(channel);
    const std::uint32_t chip_select =
        (status & kExiStatusChipSelectMask) >> 7u;
    if (ExiMemoryCardState* card = SelectedMemoryCard(channel, chip_select)) {
      if (is_strikers_image && !seeded_strikers_sram_cache_for_card_mount) {
        SeedLibogcSramCache(memory_, kStrikersOsSramCacheAddress, ipl_device.sram);
        Log("seeded Strikers libogc SRAM cache for Slot A flash ID");
        seeded_strikers_sram_cache_for_card_mount = true;
      }
      const std::uint8_t command_before = card->command;
      const std::uint32_t position_before = card->position;
      const std::uint32_t address_before = card->address;
      std::uint32_t immediate_input = 0;
      std::uint32_t immediate_output = 0;
      if ((control & kExiControlDma) != 0) {
        const std::uint32_t destination = mmio_.Read32(dma_address);
        const std::uint32_t length = mmio_.Read32(length_address);
        if (length != 0 && memory_.ContainsMappedRange(destination, length) &&
            !card->storage.empty()) {
          if (rw == 0u || rw == 2u) {
            std::vector<std::uint8_t> bytes(length);
            for (std::uint32_t i = 0; i < length; ++i) {
              bytes[i] = card->storage[(card->address + i) & (card->storage.size() - 1u)];
            }
            memory_.WriteBlock(destination, bytes.data(), bytes.size());
          } else if (rw == 1u) {
            for (std::uint32_t i = 0; i < length; ++i) {
              card->storage[(card->address + i) & (card->storage.size() - 1u)] =
                  memory_.Read8(destination + i);
            }
            card->status |= kMemoryCardStatusReady;
            card->status &= ~kMemoryCardStatusBusy;
          }
        }
      } else {
        const std::uint32_t transfer_size =
            ((control & kExiControlTransferLengthMask) >> 4u) + 1u;
        const std::uint32_t input = mmio_.Read32(data_address);
        immediate_input = input;
        std::uint32_t output = 0;
        for (std::uint32_t i = 0; i < transfer_size; ++i) {
          const std::uint32_t shift = (3u - i) * 8u;
          const std::uint8_t input_byte = static_cast<std::uint8_t>((input >> shift) & 0xFFu);
          std::uint8_t output_byte = 0xFFu;
          if (rw == 0u) {
            output_byte = TransferMemoryCardByte(*card, 0xFFu);
          } else if (rw == 1u) {
            output_byte = TransferMemoryCardByte(*card, input_byte);
          } else if (rw == 2u) {
            output_byte = TransferMemoryCardByte(*card, input_byte);
          }
          output |= static_cast<std::uint32_t>(output_byte) << shift;
        }
        immediate_output = output;
        if (rw == 0u || rw == 2u) {
          mmio_.Write32(data_address, output);
        }
      }
      if (exi_memory_card_transfer_log_count < 32u) {
        std::ostringstream out;
        out << "exi-card transfer"
            << " channel=" << Hex(channel)
            << " rw=" << Hex(rw)
            << " control=" << Hex(control)
            << " command_before=" << Hex(command_before)
            << " command_after=" << Hex(card->command)
            << " pos_before=" << Hex(position_before)
            << " pos_after=" << Hex(card->position)
            << " addr_before=" << Hex(address_before)
            << " addr_after=" << Hex(card->address);
        if ((control & kExiControlDma) != 0) {
          out << " dma_addr=" << Hex(mmio_.Read32(dma_address))
              << " dma_len=" << Hex(mmio_.Read32(length_address));
        } else {
          out << " data_in=" << Hex(immediate_input)
              << " data_out=" << Hex(immediate_output);
        }
        Log(out.str());
      }
      ++exi_memory_card_transfer_log_count;
      if (!logged_exi_memory_card_transfer_completion) {
        Log("completed EXI memory card transfer channel=" + Hex(channel) +
            " control=" + Hex(control));
        logged_exi_memory_card_transfer_completion = true;
      }
      CompleteExiTransfer(channel);
      return;
    }
    if (ExiIplState* ipl = SelectedIpl(channel, chip_select)) {
      const std::uint32_t command_before = ipl->command;
      const std::uint32_t command_bytes_before = ipl->command_bytes_received;
      const std::uint32_t cursor_before = ipl->cursor;
      std::uint32_t immediate_input = 0;
      std::uint32_t immediate_output = 0;
      if ((control & kExiControlDma) != 0) {
        const std::uint32_t destination = mmio_.Read32(dma_address);
        const std::uint32_t length = mmio_.Read32(length_address);
        if (length != 0 && memory_.ContainsMappedRange(destination, length)) {
          if (rw == 0u || rw == 2u) {
            std::vector<std::uint8_t> bytes(length);
            for (std::uint32_t i = 0; i < length; ++i) {
              bytes[i] = TransferIplByte(*ipl, 0xFFu);
            }
            memory_.WriteBlock(destination, bytes.data(), bytes.size());
          } else if (rw == 1u) {
            for (std::uint32_t i = 0; i < length; ++i) {
              (void)TransferIplByte(*ipl, memory_.Read8(destination + i));
            }
          }
        }
      } else {
        const std::uint32_t transfer_size =
            ((control & kExiControlTransferLengthMask) >> 4u) + 1u;
        const std::uint32_t input = mmio_.Read32(data_address);
        immediate_input = input;
        std::uint32_t output = 0;
        for (std::uint32_t i = 0; i < transfer_size; ++i) {
          const std::uint32_t shift = (3u - i) * 8u;
          const std::uint8_t input_byte = static_cast<std::uint8_t>((input >> shift) & 0xFFu);
          std::uint8_t output_byte = 0xFFu;
          if (rw == 0u) {
            output_byte = TransferIplByte(*ipl, 0xFFu);
          } else if (rw == 1u) {
            output_byte = TransferIplByte(*ipl, input_byte);
          } else if (rw == 2u) {
            output_byte = TransferIplByte(*ipl, input_byte);
          }
          output |= static_cast<std::uint32_t>(output_byte) << shift;
        }
        immediate_output = output;
        if (rw == 0u || rw == 2u) {
          mmio_.Write32(data_address, output);
        }
      }
      if (exi_ipl_transfer_log_count < 32u) {
        std::ostringstream out;
        out << "exi-ipl transfer"
            << " channel=" << Hex(channel)
            << " rw=" << Hex(rw)
            << " control=" << Hex(control)
            << " command_before=" << Hex(command_before)
            << " command_after=" << Hex(ipl->command)
            << " command_bytes_before=" << Hex(command_bytes_before)
            << " command_bytes_after=" << Hex(ipl->command_bytes_received)
            << " cursor_before=" << Hex(cursor_before)
            << " cursor_after=" << Hex(ipl->cursor);
        if ((control & kExiControlDma) != 0) {
          out << " dma_addr=" << Hex(mmio_.Read32(dma_address))
              << " dma_len=" << Hex(mmio_.Read32(length_address));
        } else {
          out << " data_in=" << Hex(immediate_input)
              << " data_out=" << Hex(immediate_output);
        }
        Log(out.str());
      }
      ++exi_ipl_transfer_log_count;
      if (!logged_exi_transfer_completion) {
        Log("completed EXI IPL transfer channel=" + Hex(channel) +
            " control=" + Hex(control));
        logged_exi_transfer_completion = true;
      }
      CompleteExiTransfer(channel);
      return;
    }
    if ((control & kExiControlDma) != 0) {
      const std::uint32_t destination = mmio_.Read32(dma_address);
      const std::uint32_t length = mmio_.Read32(length_address);
      if ((rw == 0u || rw == 2u) && length != 0 &&
          memory_.ContainsMappedRange(destination, length)) {
        memory_.Fill(destination, 0, length);
      }
    } else {
      const std::uint32_t transfer_size =
          ((control & kExiControlTransferLengthMask) >> 4u) + 1u;
      if (rw == 0u || rw == 2u) {
        (void)transfer_size;
        // With no memory card mounted, reads complete on the bus with zero data.
        mmio_.Write32(data_address, 0);
      }
    }

    if (!logged_exi_transfer_completion) {
      Log("completed EXI transfer channel=" + Hex(channel) +
          " chip_select=" + Hex(chip_select) +
          " control=" + Hex(control));
      logged_exi_transfer_completion = true;
    }
    CompleteExiTransfer(channel);
  };
  const auto ReadMmioRaw16 = [&](std::uint32_t address) -> std::uint16_t {
    const MmioDevice* device = mmio_.Find(address);
    if (device == nullptr || address + 1u >= device->base + device->size) {
      return 0;
    }
    const std::uint32_t offset = address - device->base;
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(device->registers[offset]) << 8) |
        device->registers[offset + 1u]);
  };
  bool pe_finish_interrupt_pending = false;
  const auto UpdatePeInterruptCause = [&]() {
    if (pi_interrupt_device == nullptr || mmio_.Find(kPeControlRegister) == nullptr) {
      return;
    }
    const std::uint16_t control = ReadMmioRaw16(kPeControlRegister);
    SetProcessorInterrupt(kPiInterruptCausePeFinish,
                          pe_finish_interrupt_pending &&
                              ((control & kPeFinishEnable) != 0));
  };
  const auto SignalPeFinishInterrupt = [&]() {
    pe_finish_interrupt_pending = true;
    UpdatePeInterruptCause();
  };
  const auto WritePeControlMasked = [&](std::uint16_t value, std::uint16_t write_mask) {
    const std::uint16_t current = ReadMmioRaw16(kPeControlRegister);
    const std::uint16_t next =
        static_cast<std::uint16_t>(((current & kPeControlEnableBits) &
                                    ~(write_mask & kPeControlEnableBits)) |
                                   (value & write_mask & kPeControlEnableBits));
    if ((value & write_mask & kPeFinishAck) != 0) {
      pe_finish_interrupt_pending = false;
    }
    mmio_.Write16(kPeControlRegister, next);
    UpdatePeInterruptCause();
  };
  const auto WritePeControl = [&](std::uint16_t value) {
    WritePeControlMasked(value, 0xFFFFu);
  };
  const auto IsVideoInterruptHighRegister = [](std::uint32_t address) {
    return address == kViPreretraceRegister || address == kViPostretraceRegister ||
           address == kViDisplayInterrupt2Register || address == kViDisplayInterrupt3Register;
  };
  const auto UpdateVideoInterruptCause = [&]() {
    if (pi_interrupt_device == nullptr || mmio_.Find(kViPreretraceRegister) == nullptr) {
      return;
    }
    bool pending = false;
    for (const std::uint32_t address :
         {kViPreretraceRegister, kViPostretraceRegister, kViDisplayInterrupt2Register,
          kViDisplayInterrupt3Register}) {
      const std::uint16_t high = mmio_.Read16(address);
      if ((high & (kViInterruptMaskBit | kViInterruptStatusBit)) ==
          (kViInterruptMaskBit | kViInterruptStatusBit)) {
        pending = true;
        break;
      }
    }
    SetProcessorInterrupt(kPiInterruptCauseVi, pending);
  };
  const auto SignalVideoInterrupt = [&]() {
    bool signaled = false;
    for (const std::uint32_t address :
         {kViPreretraceRegister, kViPostretraceRegister, kViDisplayInterrupt2Register,
          kViDisplayInterrupt3Register}) {
      const std::uint16_t high = ReadMmioRaw16(address);
      if ((high & kViInterruptMaskBit) == 0) {
        continue;
      }
      mmio_.Write16(address, static_cast<std::uint16_t>(high | kViInterruptStatusBit));
      signaled = true;
      break;
    }
    UpdateVideoInterruptCause();
    return signaled;
  };
  const auto UpdateDspInterruptCause = [&]() {
    if (pi_interrupt_device == nullptr || mmio_.Find(kDspControlRegister) == nullptr) {
      return;
    }
    const std::uint16_t control = ReadMmioRaw16(kDspControlRegister);
    const bool pending = (((control >> 1u) & control & kDspInterruptStatusBits) != 0);
    SetProcessorInterrupt(kPiInterruptCauseDsp, pending);
  };
  const auto SetDspInterruptStatus = [&](std::uint16_t status_bit) {
    if (mmio_.Find(kDspControlRegister) == nullptr) {
      RaiseProcessorInterrupt(kPiInterruptCauseDsp);
      return;
    }
    mmio_.Write16(kDspControlRegister, ReadMmioRaw16(kDspControlRegister) | status_bit);
    UpdateDspInterruptCause();
  };
  const auto WriteDspControlMasked = [&](std::uint16_t value, std::uint16_t write_mask) {
    const std::uint16_t current = ReadMmioRaw16(kDspControlRegister);
    const std::uint16_t status_clear =
        static_cast<std::uint16_t>(value & write_mask & kDspInterruptStatusBits);
    const std::uint16_t next_status =
        static_cast<std::uint16_t>((current & kDspInterruptStatusBits) & ~status_clear);
    const std::uint16_t next_control =
        static_cast<std::uint16_t>(((current & ~kDspInterruptStatusBits) & ~write_mask) |
                                   (value & write_mask & ~kDspInterruptStatusBits));
    const std::uint16_t next =
        static_cast<std::uint16_t>(next_control | next_status);
    mmio_.Write16(kDspControlRegister, next);
    UpdateDspInterruptCause();
  };
  const auto WriteDspControl = [&](std::uint16_t value) {
    WriteDspControlMasked(value, 0xFFFFu);
  };
  const auto ServiceViRetrace = [&](const char* source) {
    if (state.gpr[13] == 0) {
      return;
    }
    const std::uint32_t retrace_count_address = state.gpr[13] - 0x4834u;
    if (!memory_.ContainsMappedRange(retrace_count_address, 4)) {
      return;
    }
    const std::uint32_t retrace_count = memory_.Read32(retrace_count_address);
    memory_.Write32(retrace_count_address, retrace_count + 1u);
    SignalVideoInterrupt();
    ++vi_retrace_service_count;
    if (!logged_vi_retrace_service) {
      Log(std::string("serviced VI retrace event from ") + source +
          " count=" + Hex(retrace_count + 1u));
      logged_vi_retrace_service = true;
    }
  };
  const auto TickRetraceFromGxXfbCopy = [&]() {
    ServiceViRetrace("GX XFB copy");
    if (!logged_gx_xfb_retrace_tick) {
      Log("ticked VI retrace count from GX XFB copy");
      logged_gx_xfb_retrace_tick = true;
    }
  };
  const auto FeedGxLiveParser = [&](std::uint8_t byte) {
    gx_live_parse_bytes.push_back(byte);
    while (!gx_live_parse_bytes.empty()) {
      const std::uint8_t opcode = gx_live_parse_bytes[0];
      if (opcode == 0x00) {
        gx_live_parse_bytes.erase(gx_live_parse_bytes.begin());
        continue;
      }
      if (opcode == 0x08) {
        if (gx_live_parse_bytes.size() < 6) {
          return;
        }
        const std::uint8_t reg = gx_live_parse_bytes[1];
        gx_live_fifo_state.cp[reg] = ReadFifoU32(gx_live_parse_bytes.data(), 2);
        gx_live_fifo_state.has_cp[reg] = true;
        gx_live_parse_bytes.erase(gx_live_parse_bytes.begin(),
                                  gx_live_parse_bytes.begin() + 6);
        continue;
      }
      if (opcode == 0x10) {
        if (gx_live_parse_bytes.size() < 5) {
          return;
        }
        const std::uint32_t header = ReadFifoU32(gx_live_parse_bytes.data(), 1);
        const std::uint32_t count = ((header >> 16) & 0xFFFFu) + 1u;
        const std::size_t byte_count = 5u + static_cast<std::size_t>(count) * 4u;
        if (gx_live_parse_bytes.size() < byte_count) {
          return;
        }
        const std::uint32_t address = header & 0xFFFFu;
        for (std::uint32_t i = 0; i < count; ++i) {
          const std::uint32_t xf_address = address + i;
          if (xf_address < gx_live_fifo_state.xf.size()) {
            gx_live_fifo_state.xf[xf_address] =
                ReadFifoU32(gx_live_parse_bytes.data(), 5u + static_cast<std::size_t>(i) * 4u);
            gx_live_fifo_state.has_xf[xf_address] = true;
          }
        }
        gx_live_parse_bytes.erase(gx_live_parse_bytes.begin(),
                                  gx_live_parse_bytes.begin() + byte_count);
        continue;
      }
      if (opcode >= 0x20 && opcode <= 0x3F) {
        if (gx_live_parse_bytes.size() < 5) {
          return;
        }
        gx_live_parse_bytes.erase(gx_live_parse_bytes.begin(),
                                  gx_live_parse_bytes.begin() + 5);
        continue;
      }
      if (opcode == 0x40) {
        if (gx_live_parse_bytes.size() < 9) {
          return;
        }
        gx_live_parse_bytes.erase(gx_live_parse_bytes.begin(),
                                  gx_live_parse_bytes.begin() + 9);
        continue;
      }
      if (opcode == 0x48) {
        if (gx_live_parse_bytes.size() < 3) {
          return;
        }
        gx_live_parse_bytes.erase(gx_live_parse_bytes.begin(),
                                  gx_live_parse_bytes.begin() + 3);
        continue;
      }
      if (opcode == 0x61) {
        if (gx_live_parse_bytes.size() < 5) {
          return;
        }
        const std::uint32_t value = ReadFifoU32(gx_live_parse_bytes.data(), 1);
        const std::uint8_t reg = static_cast<std::uint8_t>((value >> 24) & 0xFFu);
        const std::uint32_t payload = value & 0x00FFFFFFu;
        gx_live_fifo_state.bp[reg] = payload;
        gx_live_fifo_state.has_bp[reg] = true;
        if (reg == 0x52u && (payload & (1u << 14)) != 0) {
          TickRetraceFromGxXfbCopy();
          gx_live_copy_boundary_pending = true;
        }
        gx_live_parse_bytes.erase(gx_live_parse_bytes.begin(),
                                  gx_live_parse_bytes.begin() + 5);
        continue;
      }
      const std::uint8_t primitive_opcode = opcode & 0xF8u;
      const bool primitive =
          primitive_opcode == 0x80 || primitive_opcode == 0x90 ||
          primitive_opcode == 0x98 || primitive_opcode == 0xA0 ||
          primitive_opcode == 0xA8 || primitive_opcode == 0xB0 ||
          primitive_opcode == 0xB8;
      if (!primitive) {
        gx_live_parse_bytes.clear();
        return;
      }
      if (gx_live_parse_bytes.size() < 3) {
        return;
      }
      const std::uint32_t vertex_count =
          (static_cast<std::uint32_t>(gx_live_parse_bytes[1]) << 8) |
          gx_live_parse_bytes[2];
      const GxVertexLayout layout = CurrentGxVertexLayout(gx_live_fifo_state.cp, opcode & 0x7u);
      if (layout.stride == 0) {
        return;
      }
      const std::size_t byte_count =
          3u + static_cast<std::size_t>(layout.stride) * vertex_count;
      if (gx_live_parse_bytes.size() < byte_count) {
        return;
      }
      gx_live_parse_bytes.erase(gx_live_parse_bytes.begin(),
                                gx_live_parse_bytes.begin() + byte_count);
    }
  };
  const auto CaptureFifoBytes = [&](std::uint32_t value, std::uint32_t bits) {
    const std::uint32_t byte_count = bits / 8;
    std::array<std::uint8_t, 4> captured_bytes{};
    for (std::uint32_t i = 0; i < byte_count && i < captured_bytes.size(); ++i) {
      const std::uint32_t shift = (byte_count - 1 - i) * 8;
      captured_bytes[i] = static_cast<std::uint8_t>((value >> shift) & 0xFFu);
      FeedGxLiveParser(captured_bytes[i]);
    }
    if (config_.gx_fifo_dump_all) {
      if (all_gx_fifo_bytes.size() + byte_count <= max_gx_fifo_capture) {
        for (std::uint32_t i = 0; i < byte_count; ++i) {
          all_gx_fifo_bytes.push_back(captured_bytes[i]);
        }
      } else {
        all_gx_fifo_truncated = true;
      }
    }
    if (gx_fifo_bytes.size() + byte_count > max_gx_fifo_capture) {
      gx_fifo_truncated = true;
      return;
    }
    for (std::uint32_t i = 0; i < byte_count; ++i) {
      gx_fifo_bytes.push_back(captured_bytes[i]);
    }
    if (gx_live_copy_boundary_pending && CaptureGxFrameBoundary) {
      gx_live_copy_boundary_pending = false;
      if (!logged_gx_copy_frame_boundary) {
        Log("capturing GX frame boundary from BP EFB copy trigger");
        logged_gx_copy_frame_boundary = true;
      }
      CaptureGxFrameBoundary();
    }
  };
  const auto CaptureCpMemoryFifo = [&](std::uint32_t address, std::uint32_t value,
                                       std::uint32_t bits) {
    if (!cp_fifo_valid) {
      return;
    }
    const std::uint32_t byte_count = bits / 8;
    const std::uint32_t physical = Mem1PhysicalAddress(address);
    if (physical == 0xFFFFFFFFu || physical < cp_fifo_base ||
        physical + byte_count - 1 > cp_fifo_end) {
      return;
    }
    if (!logged_cp_memory_fifo) {
      Log("capturing CP memory FIFO writes at " + Hex(kMem1CachedStart + cp_fifo_base) +
          "-" + Hex(kMem1CachedStart + cp_fifo_end));
      logged_cp_memory_fifo = true;
    }
    CaptureFifoBytes(value, bits);
  };
  CaptureGxFrameBoundary = [&]() {
    if (gx_fifo_bytes.empty()) {
      return;
    }
    bool should_render_latest_frame = false;
    if (!config_.gx_latest_frame_path.empty() &&
        state.instructions >= config_.gx_frame_start_instruction) {
      const std::uint32_t latest_stride =
          std::max<std::uint32_t>(config_.gx_latest_frame_stride, 1u);
      should_render_latest_frame = (gx_latest_frame_seen_count % latest_stride) == 0;
      ++gx_latest_frame_seen_count;
    }
    const bool wants_frame_fifo_dump =
        !config_.gx_frame_fifos_dir.empty() &&
        state.instructions >= config_.gx_frame_start_instruction &&
        gx_frame_fifo_dump_count < config_.gx_frame_dump_limit;
    const bool wants_frame_memory_dump =
        !config_.gx_frame_memory_dir.empty() &&
        state.instructions >= config_.gx_frame_start_instruction &&
        gx_frame_memory_dump_count < config_.gx_frame_dump_limit;
    const bool wants_frame_preview =
        !config_.gx_frames_dir.empty() &&
        state.instructions >= config_.gx_frame_start_instruction &&
        gx_frame_dump_count < config_.gx_frame_dump_limit;
    const bool wants_stop_packet =
        !config_.gx_fifo_dump_path.empty() || !config_.gx_wireframe_dump_path.empty();
    const bool needs_full_frame_packet =
        wants_frame_fifo_dump || wants_frame_memory_dump || wants_frame_preview ||
        should_render_latest_frame || wants_stop_packet;
    if (!needs_full_frame_packet) {
      const std::uint32_t raw_frame_bytes =
          static_cast<std::uint32_t>(gx_fifo_bytes.size());
      UpdateGxStateFromFifo(gx_fifo_state, gx_fifo_bytes.data(), gx_fifo_bytes.size());
      gx_fifo_bytes.clear();
      gx_fifo_truncated = false;
      if (gx_frame_boundary_count < 8) {
        Log("captured native GX frame FIFO boundary bytes=" +
            Hex(raw_frame_bytes) + " skipped_preview=1");
      }
      if (state.gpr[13] != 0) {
        ServiceViRetrace("GX frame boundary");
        if (!logged_gx_frame_retrace_tick) {
          Log("ticked VI retrace count from GX frame boundary");
          logged_gx_frame_retrace_tick = true;
        }
        const std::uint32_t gx_done_address = state.gpr[13] - 0x4968u;
        if (memory_.ContainsMappedRange(gx_done_address, 1)) {
          memory_.Write8(gx_done_address, 1);
          SignalPeFinishInterrupt();
          ++gx_draw_done_signal_count;
          if (!logged_gx_draw_done_signal) {
            Log("signaled GX draw-done from native GX frame boundary");
            logged_gx_draw_done_signal = true;
          }
        }
      }
      if (strikers_pad0_transition_latch != 0 &&
          (strikers_pad0_transition_latch & Pad0State().buttons) == 0) {
        if (strikers_pad0_transition_latch_log_count < 24u) {
          Log("cleared released Strikers pad0 transition latch at GX frame boundary buttons=" +
              Hex(strikers_pad0_transition_latch) +
              " frame=" + Hex(gx_frame_boundary_count) +
              " instructions=" + std::to_string(state.instructions));
        }
        ++strikers_pad0_transition_latch_log_count;
        strikers_pad0_transition_latch = 0;
      }
      ++gx_frame_boundary_count;
      return;
    }
    last_gx_frame_bytes =
        GxFifoWithPreamble(gx_fifo_state, gx_fifo_bytes, last_gx_frame_preamble_bytes);
    last_gx_frame_truncated = gx_fifo_truncated;
    last_gx_frame_primitives = CountGxPrimitives(last_gx_frame_bytes);
    if (last_gx_frame_primitives > best_gx_frame_primitives ||
        (last_gx_frame_primitives == best_gx_frame_primitives &&
         last_gx_frame_bytes.size() > best_gx_frame_bytes.size())) {
      best_gx_frame_bytes = last_gx_frame_bytes;
      best_gx_frame_truncated = last_gx_frame_truncated;
      best_gx_frame_preamble_bytes = last_gx_frame_preamble_bytes;
      best_gx_frame_primitives = last_gx_frame_primitives;
    }
    if (!config_.gx_frame_fifos_dir.empty() && last_gx_frame_primitives != 0 &&
        state.instructions >= config_.gx_frame_start_instruction &&
        gx_frame_fifo_dump_count < config_.gx_frame_dump_limit) {
      try {
        std::filesystem::create_directories(config_.gx_frame_fifos_dir);
        std::ostringstream name;
        name << config_.gx_frame_fifos_dir << "/frame_" << std::setw(6)
             << std::setfill('0') << gx_frame_fifo_dump_count << ".gxfifo.bin";
        std::ofstream dump(name.str(), std::ios::binary);
        if (dump) {
          dump.write(reinterpret_cast<const char*>(last_gx_frame_bytes.data()),
                     static_cast<std::streamsize>(last_gx_frame_bytes.size()));
          if (gx_frame_fifo_dump_count < 8) {
            std::ostringstream detail;
            detail << "wrote native GX frame FIFO " << name.str()
                   << " bytes=" << last_gx_frame_bytes.size()
                   << " state_preamble=" << last_gx_frame_preamble_bytes
                   << " primitives=" << last_gx_frame_primitives;
            if (last_gx_frame_truncated) {
              detail << " truncated=1";
            }
            Log(detail.str());
          }
        } else if (gx_frame_fifo_dump_count < 8) {
          Log("failed to write native GX frame FIFO " + name.str());
        }
        ++gx_frame_fifo_dump_count;
      } catch (const std::exception& exc) {
        if (gx_frame_fifo_dump_count == 0) {
          Log(std::string("failed native GX frame FIFO directory: ") + exc.what());
        }
        gx_frame_fifo_dump_count = config_.gx_frame_dump_limit;
      }
    }
    if (!config_.gx_frame_memory_dir.empty() && last_gx_frame_primitives != 0 &&
        state.instructions >= config_.gx_frame_start_instruction &&
        gx_frame_memory_dump_count < config_.gx_frame_dump_limit) {
      try {
        std::filesystem::create_directories(config_.gx_frame_memory_dir);
        std::ostringstream name;
        name << config_.gx_frame_memory_dir << "/frame_" << std::setw(6)
             << std::setfill('0') << gx_frame_memory_dump_count << ".gcmem.bin";
        std::string snapshot_message;
        if (memory_.WriteSnapshot(name.str(), &snapshot_message)) {
          if (gx_frame_memory_dump_count < 8) {
            Log(snapshot_message);
          }
        } else if (gx_frame_memory_dump_count < 8) {
          Log(snapshot_message);
        }
        ++gx_frame_memory_dump_count;
      } catch (const std::exception& exc) {
        if (gx_frame_memory_dump_count == 0) {
          Log(std::string("failed native GX frame memory snapshot directory: ") + exc.what());
        }
        gx_frame_memory_dump_count = config_.gx_frame_dump_limit;
      }
    }
    std::string rendered_frame_path;
    bool rendered_frame_ok = false;
    if (!config_.gx_frames_dir.empty() && last_gx_frame_primitives != 0 &&
        state.instructions >= config_.gx_frame_start_instruction &&
        gx_frame_dump_count < config_.gx_frame_dump_limit) {
      try {
        std::filesystem::create_directories(config_.gx_frames_dir);
        std::ostringstream name;
        name << config_.gx_frames_dir << "/frame_" << std::setw(6) << std::setfill('0')
             << gx_frame_dump_count << ".ppm";
        std::string frame_message;
        const std::vector<std::uint32_t>* background =
            gx_preview_has_pixels ? &gx_preview_argb : &efb_argb;
        if (WriteGxWireframePpm(last_gx_frame_bytes, memory_, background, name.str(),
                                frame_message, &gx_preview_argb,
                                config_.gx_textures_dir)) {
          gx_preview_has_pixels = true;
          rendered_frame_path = name.str();
          rendered_frame_ok = true;
          if (gx_frame_dump_count < 8) {
            Log(frame_message);
          }
        } else if (gx_frame_dump_count < 8) {
          Log("failed native GX frame preview: " + frame_message);
        }
        ++gx_frame_dump_count;
      } catch (const std::exception& exc) {
        if (gx_frame_dump_count == 0) {
          Log(std::string("failed native GX frame preview directory: ") + exc.what());
        }
        gx_frame_dump_count = config_.gx_frame_dump_limit;
      }
    }
    if (should_render_latest_frame && last_gx_frame_primitives != 0) {
      try {
        const auto latest_path = std::filesystem::path(config_.gx_latest_frame_path);
        if (latest_path.has_parent_path()) {
          std::filesystem::create_directories(latest_path.parent_path());
        }
        auto latest_temp_path = latest_path;
        latest_temp_path += ".tmp";
        if (rendered_frame_ok) {
          std::filesystem::copy_file(
              rendered_frame_path, latest_temp_path,
              std::filesystem::copy_options::overwrite_existing);
          std::filesystem::rename(latest_temp_path, latest_path);
        } else {
          std::string frame_message;
          const std::vector<std::uint32_t>* background =
              gx_preview_has_pixels ? &gx_preview_argb : &efb_argb;
          if (WriteGxWireframePpm(last_gx_frame_bytes, memory_, background,
                                  latest_temp_path.string(), frame_message,
                                  &gx_preview_argb, config_.gx_textures_dir,
                                  false, true)) {
            gx_preview_has_pixels = true;
            std::filesystem::rename(latest_temp_path, latest_path);
          } else if (gx_frame_boundary_count < 8) {
            Log("failed native latest GX frame preview: " + frame_message);
          }
        }
      } catch (const std::exception& exc) {
        if (gx_frame_boundary_count < 8) {
          Log(std::string("failed native latest GX frame preview: ") + exc.what());
        }
      }
    }
    UpdateGxStateFromFifo(gx_fifo_state, gx_fifo_bytes.data(), gx_fifo_bytes.size());
    gx_fifo_bytes.clear();
    gx_fifo_truncated = false;
    if (gx_frame_boundary_count < 8) {
      Log("captured native GX frame FIFO boundary bytes=" +
          Hex(static_cast<std::uint32_t>(
              last_gx_frame_bytes.size() - last_gx_frame_preamble_bytes)) +
          " state_preamble=" + Hex(last_gx_frame_preamble_bytes) +
          " primitives=" + Hex(last_gx_frame_primitives));
    }
    if (state.gpr[13] != 0) {
      ServiceViRetrace("GX frame boundary");
      if (!logged_gx_frame_retrace_tick) {
        Log("ticked VI retrace count from GX frame boundary");
        logged_gx_frame_retrace_tick = true;
      }
      const std::uint32_t gx_done_address = state.gpr[13] - 0x4968u;
      if (memory_.ContainsMappedRange(gx_done_address, 1)) {
        memory_.Write8(gx_done_address, 1);
        SignalPeFinishInterrupt();
        ++gx_draw_done_signal_count;
        if (!logged_gx_draw_done_signal) {
          Log("signaled GX draw-done from native GX frame boundary");
          logged_gx_draw_done_signal = true;
        }
      }
    }
    if (strikers_pad0_transition_latch != 0 &&
        (strikers_pad0_transition_latch & Pad0State().buttons) == 0) {
      if (strikers_pad0_transition_latch_log_count < 24u) {
        Log("cleared released Strikers pad0 transition latch at GX frame boundary buttons=" +
            Hex(strikers_pad0_transition_latch) +
            " frame=" + Hex(gx_frame_boundary_count) +
            " instructions=" + std::to_string(state.instructions));
      }
      ++strikers_pad0_transition_latch_log_count;
      strikers_pad0_transition_latch = 0;
    }
    ++gx_frame_boundary_count;
  };
  const auto ServiceGxDrawDone = [&](const char* source) {
    CaptureGxFrameBoundary();
    if (state.gpr[13] == 0) {
      return false;
    }
    const std::uint32_t gx_done_address = state.gpr[13] - 0x4968u;
    if (!memory_.ContainsMappedRange(gx_done_address, 1)) {
      return false;
    }
    memory_.Write8(gx_done_address, 1);
    SignalPeFinishInterrupt();
    ++gx_draw_done_signal_count;
    if (!logged_gx_draw_done_signal) {
      Log(std::string("signaled GX draw-done from ") + source);
      logged_gx_draw_done_signal = true;
    }
    return true;
  };
  const auto UpdateCpFifoState = [&]() {
    const std::uint32_t low_base = mmio_.Read16(0xCC000020u);
    const std::uint32_t high_base = mmio_.Read16(0xCC000022u);
    const std::uint32_t low_end = mmio_.Read16(0xCC000024u);
    const std::uint32_t high_end = mmio_.Read16(0xCC000026u);
    const std::uint32_t base = Mem1PhysicalAddress((high_base << 16) | low_base);
    const std::uint32_t end = Mem1PhysicalAddress((high_end << 16) | low_end);
    const bool valid = base != 0xFFFFFFFFu && end != 0xFFFFFFFFu && end >= base;
    if (valid && (!cp_fifo_valid || base != cp_fifo_base || end != cp_fifo_end)) {
      cp_fifo_valid = true;
      cp_fifo_base = base;
      cp_fifo_end = end;
      Log("configured CP memory FIFO " + Hex(kMem1CachedStart + cp_fifo_base) +
          "-" + Hex(kMem1CachedStart + cp_fifo_end));
    } else if (!valid) {
      cp_fifo_valid = false;
    }
  };
  std::uint32_t strikers_static_watch_count = 0;
  const auto TraceStrikersStaticWrite = [&](std::uint32_t address, std::uint64_t value,
                                            std::uint32_t bits, const char* kind) {
    if (!is_strikers_image || strikers_static_watch_count >= 32) {
      return;
    }
    const std::uint32_t byte_count = bits / 8;
    const std::uint32_t begin = address;
    const std::uint32_t end = address + byte_count;
    constexpr std::uint32_t kWatchBegin = 0x8032B260u;
    constexpr std::uint32_t kWatchEnd = 0x8032B280u;
    if (end <= kWatchBegin || begin >= kWatchEnd) {
      return;
    }
    std::ostringstream out;
    out << "watch Strikers static object " << kind << bits
        << " pc=" << Hex(state.pc)
        << " addr=" << Hex(address)
        << " value=" << Hex(static_cast<std::uint32_t>(value))
        << " obj0-before=" << Hex(memory_.Read32(kWatchBegin));
    Log(out.str());
    ++strikers_static_watch_count;
  };
  const auto CaptureGxFifo = [&](std::uint32_t address, std::uint32_t value, std::uint32_t bits) {
    if (address < 0xCC008000u || address >= 0xCC008100u) {
      return;
    }
    CaptureFifoBytes(value, bits);
  };
  const auto TraceMmioWrite = [&](std::uint32_t address, std::uint32_t value,
                                  std::uint32_t bits) {
    if (!config_.trace_mmio) {
      return;
    }
    const MmioDevice* device = mmio_.Find(address);
    if (device == nullptr) {
      return;
    }
    if (device->name != "VI" && device->name != "GX/FIFO" && device->name != "DVD" &&
        device->name != "CP" && device->name != "PE" && device->name != "DSP" &&
        device->name != "AI" && device->name != "EXI" && device->name != "SI") {
      return;
    }
    const std::uint32_t key = (address & ~3u) ^ (bits << 24);
    if (traced_mmio_writes.size() >= 128 || !traced_mmio_writes.insert(key).second) {
      return;
    }
    std::ostringstream out;
    out << "mmio-write" << bits << " " << device->name << "+"
        << Hex(address - device->base) << "=" << Hex(value);
    Log(out.str());
  };
  bool logged_dsp_aram_dma = false;
  bool logged_dsp_aram_dma_failure = false;
  bool logged_dvd_mmio_completion = false;
  bool logged_si_pad0 = false;
  bool logged_efb_cpu_access = false;
  std::deque<PendingCallback> pending_callbacks;
  std::unordered_map<std::uint32_t, std::uint32_t> watch_write_hits;
  const auto TraceWatchedWrite = [&](std::uint32_t address, std::uint64_t value,
                                     std::uint32_t bits) {
    if (config_.watch_writes.empty()) {
      return;
    }
    const std::uint32_t byte_count = bits / 8;
    for (const std::uint32_t watched : config_.watch_writes) {
      if (watched < address || watched >= address + byte_count) {
        continue;
      }
      const std::uint32_t hit = watch_write_hits[watched]++;
      if (hit >= config_.watch_pc_limit) {
        continue;
      }
      std::ostringstream out;
      out << "watch-write " << Hex(watched)
          << " hit=" << Hex(hit)
          << " pc=" << Hex(state.pc)
          << " write" << bits << " addr=" << Hex(address)
          << " value=" << Hex(static_cast<std::uint32_t>(value))
          << " lr=" << Hex(state.lr)
          << " r0=" << Hex(state.gpr[0])
          << " r1=" << Hex(state.gpr[1])
          << " r3=" << Hex(state.gpr[3])
          << " r4=" << Hex(state.gpr[4])
          << " r5=" << Hex(state.gpr[5]);
      Log(out.str());
    }
  };
  std::string disc_path;
  if (image.source_path != nullptr) {
    disc_path = image.source_path;
    const std::string marker = ":sys/main.dol";
    const auto marker_pos = disc_path.find(marker);
    if (marker_pos != std::string::npos) {
      disc_path.resize(marker_pos);
    }
  }
  const auto ReadDiscToMemory = [&](std::uint32_t destination, std::uint32_t disc_offset,
                                    std::uint32_t size) -> bool {
    if (disc_path.empty() || size == 0) {
      return size == 0;
    }
    std::ifstream input(disc_path, std::ios::binary);
    if (!input) {
      return false;
    }
    input.seekg(static_cast<std::streamoff>(disc_offset), std::ios::beg);
    if (!input) {
      return false;
    }
    std::vector<std::uint8_t> buffer(64u * 1024u);
    std::uint32_t copied = 0;
    while (copied < size) {
      const auto chunk =
          std::min<std::uint32_t>(static_cast<std::uint32_t>(buffer.size()), size - copied);
      input.read(reinterpret_cast<char*>(buffer.data()), chunk);
      const auto got = static_cast<std::uint32_t>(input.gcount());
      if (got == 0) {
        return false;
      }
      memory_.WriteBlock(destination + copied, buffer.data(), got);
      copied += got;
      if (got < chunk) {
        return false;
      }
    }
    return true;
  };
  const auto WriteDvdInquiry = [&](std::uint32_t destination, std::uint32_t length) -> bool {
    if (length == 0) {
      return true;
    }
    if (!memory_.ContainsMappedRange(destination, length)) {
      return false;
    }
    memory_.Fill(destination, 0, length);
    if (length >= 4u) {
      memory_.Write32(destination, 0x00000002u);
    }
    if (length >= 8u) {
      memory_.Write32(destination + 4u, 0x20060526u);
    }
    if (length >= 12u) {
      memory_.Write32(destination + 8u, 0x41000000u);
    }
    return true;
  };
  const auto CompleteDvdMmioCommand =
      [&](std::uint32_t command0, std::uint32_t command1, std::uint32_t destination,
          std::uint32_t length) {
        bool ok = length == 0 || memory_.ContainsMappedRange(destination, length);
        const std::uint32_t command_kind = command0 & 0xFF000000u;
        if (ok && length != 0) {
          if (command_kind == 0xA8000000u) {
            ok = ReadDiscToMemory(destination, command1 << 2, length);
          } else if (command_kind == 0x12000000u) {
            ok = WriteDvdInquiry(destination, length);
          } else {
            memory_.Fill(destination, 0, length);
          }
        }
        const std::uint32_t transfer_size = ok ? length : 0;
        mmio_.Write32(0xCC006014u, (destination + transfer_size) & ~0xFC00001Fu);
        mmio_.Write32(0xCC006018u, ok ? 0u : length);
        mmio_.Write32(0xCC00601Cu,
                      mmio_.Read32(0xCC00601Cu) &
                          ~(kDvdControlStart | kDvdControlDma | kDvdControlMode));
        std::uint32_t status = mmio_.Read32(0xCC006000u) |
                               kDvdStatusDeMask | kDvdStatusTcMask | kDvdStatusBreakMask;
        if (ok) {
          status = (status | kDvdStatusTcInt) & ~kDvdStatusDeInt;
        } else {
          status = (status | kDvdStatusDeInt) & ~kDvdStatusTcInt;
        }
        mmio_.Write32(0xCC006000u, status);
        RaiseProcessorInterrupt(kPiInterruptCauseDi);
        if (state.gpr[13] != 0) {
          const std::uint32_t active_command_address = state.gpr[13] - 0x4A38u;
          if (memory_.ContainsMappedRange(active_command_address, 4)) {
            const std::uint32_t active_command = memory_.Read32(active_command_address);
            if (active_command != 0 &&
                memory_.ContainsMappedRange(active_command + 0x0Cu, 4)) {
              memory_.Write32(active_command + 0x0Cu, ok ? 0u : 0xFFFFFFFFu);
            }
            memory_.Write32(active_command_address, 0);
          }
        }
        if (!logged_dvd_mmio_completion) {
          std::ostringstream out;
          out << "completed DVD MMIO command " << Hex(command0) << " to "
              << Hex(destination) << "+" << Hex(length)
              << " status=" << (ok ? "tcint" : "deint");
          if (command_kind == 0x12000000u) {
            out << " inquiry=1";
          }
          Log(out.str());
          logged_dvd_mmio_completion = true;
        }
        return ok;
      };
  const auto ServiceDspTaskComplete = [&](const char* source,
                                          std::uint16_t interrupt_status_bit = kDspInterruptDsp) {
    if (!is_strikers_image || state.gpr[13] == 0) {
      return false;
    }
    const std::uint32_t task_done_address = state.gpr[13] - 0x45B8u;
    if (!memory_.ContainsMappedRange(task_done_address, 4)) {
      return false;
    }
    memory_.Write32(task_done_address, 1);
    if (interrupt_status_bit != 0) {
      SetDspInterruptStatus(interrupt_status_bit);
    }
    ++dsp_task_signal_count;
    if (!logged_dsp_task_signal) {
      Log(std::string("signaled DSP task completion from ") + source);
      logged_dsp_task_signal = true;
    }
    return true;
  };
  const auto Write8 = [&](std::uint32_t address, std::uint8_t value) {
    TraceWatchedWrite(address, value, 8);
    if (std::uint8_t* memory_data = MappedPointer(address, 1)) {
      TraceStrikersStaticWrite(address, value, 8, "write");
      CaptureCpMemoryFifo(address, value, 8);
      memory_data[0] = value;
      return;
    }
    if (const std::uint32_t offset = LockedCacheOffset(address, 1);
        offset != kInvalidLockedCacheOffset) {
      LogLockedCacheAccess("wrote", address, 1);
      locked_cache[offset] = value;
      return;
    }
    if (IsEfbCpuAccess(address, 1)) {
      if (!logged_efb_cpu_access) {
        Log("ignored CPU EFB access at " + Hex(address));
        logged_efb_cpu_access = true;
      }
      return;
    }
    if (mmio_.Find(address)) {
      CaptureGxFifo(address, value, 8);
      TraceMmioWrite(address, value, 8);
      if (address == kPeControlRegister || address == kPeControlRegister + 1u) {
        const bool high_byte = address == kPeControlRegister;
        const std::uint16_t write_value =
            static_cast<std::uint16_t>(high_byte ? (static_cast<std::uint16_t>(value) << 8u)
                                                 : value);
        const std::uint16_t write_mask = high_byte ? 0xFF00u : 0x00FFu;
        WritePeControlMasked(write_value, write_mask);
        return;
      }
      if (address == kDspControlRegister || address == kDspControlRegister + 1u) {
        const bool high_byte = address == kDspControlRegister;
        const std::uint16_t write_value =
            static_cast<std::uint16_t>(high_byte ? (static_cast<std::uint16_t>(value) << 8u)
                                                 : value);
        const std::uint16_t write_mask = high_byte ? 0xFF00u : 0x00FFu;
        WriteDspControlMasked(write_value, write_mask);
        return;
      }
      mmio_.Write8(address, value);
      return;
    }
    throw std::out_of_range("write8 outside mapped runtime space: address=" + Hex(address));
  };
  const auto Write16 = [&](std::uint32_t address, std::uint16_t value) {
    TraceWatchedWrite(address, value, 16);
    if (std::uint8_t* memory_data = MappedPointer(address, 2)) {
      TraceStrikersStaticWrite(address, value, 16, "write");
      CaptureCpMemoryFifo(address, value, 16);
      WriteBe16Mapped(memory_data, value);
      return;
    }
    if (const std::uint32_t offset = LockedCacheOffset(address, 2);
        offset != kInvalidLockedCacheOffset) {
      LogLockedCacheAccess("wrote", address, 2);
      locked_cache[offset] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
      locked_cache[offset + 1u] = static_cast<std::uint8_t>(value & 0xFFu);
      return;
    }
    if (IsEfbCpuAccess(address, 2)) {
      if (!logged_efb_cpu_access) {
        Log("ignored CPU EFB access at " + Hex(address));
        logged_efb_cpu_access = true;
      }
      return;
    }
    if (mmio_.Find(address)) {
      CaptureGxFifo(address, value, 16);
      TraceMmioWrite(address, value, 16);
      if (address == kPeControlRegister) {
        WritePeControl(value);
        return;
      }
      if (address == kDspControlRegister) {
        WriteDspControl(value);
        return;
      }
      mmio_.Write16(address, value);
      if (IsVideoInterruptHighRegister(address)) {
        UpdateVideoInterruptCause();
      }
      if (address >= 0xCC000020u && address <= 0xCC000026u) {
        UpdateCpFifoState();
      }
      if (address == 0xCC00502Au) {
        const std::uint32_t main_address =
            ((static_cast<std::uint32_t>(mmio_.Read16(0xCC005020u)) << 16) |
             mmio_.Read16(0xCC005022u)) &
            ~31u;
        const std::uint32_t aram_raw_address =
            ((static_cast<std::uint32_t>(mmio_.Read16(0xCC005024u)) << 16) |
             mmio_.Read16(0xCC005026u)) &
            ~31u;
        const std::uint16_t size_high = mmio_.Read16(0xCC005028u);
        const bool read_from_aram = (size_high & 0x8000u) != 0;
        const std::uint32_t size =
            (((static_cast<std::uint32_t>(size_high & 0x7FFFu) << 16) |
              mmio_.Read16(0xCC00502Au)) &
             ~31u);
        const std::uint32_t aram_address = kAramVirtualStart + aram_raw_address;
        bool ok = size == 0;
        try {
          ok = ok || (memory_.ContainsMappedRange(main_address, size) &&
                      memory_.ContainsMappedRange(aram_address, size));
          if (ok && size != 0) {
            std::vector<std::uint8_t> buffer(size);
            if (read_from_aram) {
              for (std::uint32_t index = 0; index < size; ++index) {
                buffer[index] = memory_.Read8(aram_address + index);
              }
              memory_.WriteBlock(main_address, buffer.data(), buffer.size());
            } else {
              for (std::uint32_t index = 0; index < size; ++index) {
                buffer[index] = memory_.Read8(main_address + index);
              }
              memory_.WriteBlock(aram_address, buffer.data(), buffer.size());
            }
            if (!logged_dsp_aram_dma) {
              Log(std::string("completed DSP ARAM DMA ") +
                  (read_from_aram ? "ARAM->MEM " : "MEM->ARAM ") +
                  Hex(aram_raw_address) + "<->" + Hex(main_address) +
                  " size=" + Hex(size));
              logged_dsp_aram_dma = true;
            }
            pending_callbacks.push_back(PendingCallback{0x8023D4F0u, 0, 0,
                                                        state.instructions + 32u});
            ServiceDspTaskComplete("DSP ARAM DMA", kDspInterruptAram);
          }
        } catch (const std::exception&) {
          ok = false;
        }
        if (!ok && !logged_dsp_aram_dma_failure) {
          Log(std::string("failed DSP ARAM DMA ") +
              (read_from_aram ? "ARAM->MEM " : "MEM->ARAM ") +
              Hex(aram_raw_address) + "<->" + Hex(main_address) +
              " size=" + Hex(size));
          logged_dsp_aram_dma_failure = true;
        }
        mmio_.Write16(0xCC005020u, static_cast<std::uint16_t>((main_address + size) >> 16));
        mmio_.Write16(0xCC005022u, static_cast<std::uint16_t>(main_address + size));
        mmio_.Write16(0xCC005024u, static_cast<std::uint16_t>((aram_raw_address + size) >> 16));
        mmio_.Write16(0xCC005026u, static_cast<std::uint16_t>(aram_raw_address + size));
        mmio_.Write16(0xCC005028u, static_cast<std::uint16_t>(read_from_aram ? 0x8000u : 0u));
        mmio_.Write16(0xCC00502Au, 0);
      }
      return;
    }
    throw std::out_of_range("write16 outside mapped runtime space: address=" + Hex(address));
  };
  const auto Write32 = [&](std::uint32_t address, std::uint32_t value) {
    TraceWatchedWrite(address, value, 32);
    if (std::uint8_t* memory_data = MappedPointer(address, 4)) {
      TraceStrikersStaticWrite(address, value, 32, "write");
      CaptureCpMemoryFifo(address, value, 32);
      WriteBe32Mapped(memory_data, value);
      return;
    }
    if (const std::uint32_t offset = LockedCacheOffset(address, 4);
        offset != kInvalidLockedCacheOffset) {
      LogLockedCacheAccess("wrote", address, 4);
      locked_cache[offset] = static_cast<std::uint8_t>((value >> 24u) & 0xFFu);
      locked_cache[offset + 1u] = static_cast<std::uint8_t>((value >> 16u) & 0xFFu);
      locked_cache[offset + 2u] = static_cast<std::uint8_t>((value >> 8u) & 0xFFu);
      locked_cache[offset + 3u] = static_cast<std::uint8_t>(value & 0xFFu);
      return;
    }
    if (IsEfbCpuAccess(address, 4)) {
      std::uint32_t x = 0;
      std::uint32_t y = 0;
      if (EfbPixelAddress(address, x, y) &&
          x < kEfbPreviewWidth && y < kEfbPreviewHeight) {
        efb_argb[static_cast<std::size_t>(y) * kEfbPreviewWidth + x] = value;
      }
      if (!logged_efb_cpu_access) {
        Log("captured CPU EFB access at " + Hex(address));
        logged_efb_cpu_access = true;
      }
      return;
    }
    if (mmio_.Find(address)) {
      CaptureGxFifo(address, value, 32);
      TraceMmioWrite(address, value, 32);
      if (address <= kPeControlRegister && address + 3u >= kPeControlRegister + 1u) {
        Write8(address, static_cast<std::uint8_t>((value >> 24) & 0xFFu));
        Write8(address + 1u, static_cast<std::uint8_t>((value >> 16) & 0xFFu));
        Write8(address + 2u, static_cast<std::uint8_t>((value >> 8) & 0xFFu));
        Write8(address + 3u, static_cast<std::uint8_t>(value & 0xFFu));
        return;
      }
      if (address <= kDspControlRegister && address + 3u >= kDspControlRegister + 1u) {
        Write8(address, static_cast<std::uint8_t>((value >> 24) & 0xFFu));
        Write8(address + 1u, static_cast<std::uint8_t>((value >> 16) & 0xFFu));
        Write8(address + 2u, static_cast<std::uint8_t>((value >> 8) & 0xFFu));
        Write8(address + 3u, static_cast<std::uint8_t>(value & 0xFFu));
        return;
      }
      if (address == kPiInterruptCauseRegister) {
        WritePiRegister(address, ReadPiRegister(address) & ~value);
        return;
      }
      if (address == kPiInterruptMaskRegister) {
        WritePiRegister(address, value);
        return;
      }
      if (address == kPiFifoBaseRegister || address == kPiFifoEndRegister ||
          address == kPiFifoWritePointerRegister) {
        mmio_.Write32(address, value & 0xFFFFFFE0u);
        return;
      }
      if (IsVideoInterruptHighRegister(address)) {
        mmio_.Write32(address, value);
        UpdateVideoInterruptCause();
        return;
      }
      if (address == 0xCC006000u) {
        const std::uint32_t status = mmio_.Read32(address);
        std::uint32_t next =
            (status & ~(kDvdStatusDeMask | kDvdStatusTcMask | kDvdStatusBreakMask)) |
            (value & (kDvdStatusDeMask | kDvdStatusTcMask | kDvdStatusBreakMask));
        if ((value & kDvdStatusDeInt) != 0) {
          next &= ~kDvdStatusDeInt;
        } else {
          next |= status & kDvdStatusDeInt;
        }
        if ((value & kDvdStatusTcInt) != 0) {
          next &= ~kDvdStatusTcInt;
        } else {
          next |= status & kDvdStatusTcInt;
        }
        if ((value & kDvdStatusBreakInt) != 0) {
          next &= ~kDvdStatusBreakInt;
        } else {
          next |= status & kDvdStatusBreakInt;
        }
        if ((value & kDvdStatusBreak) != 0) {
          next |= kDvdStatusBreak;
        } else {
          next |= status & kDvdStatusBreak;
        }
        mmio_.Write32(address, next);
        return;
      }
      if (address == 0xCC006014u) {
        mmio_.Write32(address, value & ~0xFC00001Fu);
        return;
      }
      if (address == 0xCC006018u) {
        mmio_.Write32(address, value & ~0x1Fu);
        return;
      }
      if (address == 0xCC00601Cu) {
        mmio_.Write32(address, value & (kDvdControlStart | kDvdControlDma | kDvdControlMode));
        if ((value & kDvdControlStart) != 0) {
          const std::uint32_t command0 = mmio_.Read32(0xCC006008u);
          const std::uint32_t command1 = mmio_.Read32(0xCC00600Cu);
          const std::uint32_t destination = mmio_.Read32(0xCC006014u);
          const std::uint32_t length = mmio_.Read32(0xCC006018u);
          CompleteDvdMmioCommand(command0, command1, destination, length);
        }
        return;
      }
      std::uint32_t exi_channel = 0;
      std::uint32_t exi_offset = 0;
      if (ExiChannelFromAddress(address, exi_channel, exi_offset)) {
        if (exi_offset == kExiStatusOffset) {
          WriteExiStatus(exi_channel, value);
          return;
        }
        if (exi_offset == kExiDmaAddressOffset) {
          mmio_.Write32(address, value & ~0x1Fu);
          return;
        }
        if (exi_offset == kExiDmaLengthOffset) {
          mmio_.Write32(address, value & ~0x1Fu);
          return;
        }
        if (exi_offset == kExiControlOffset) {
          WriteExiControl(exi_channel, value);
          return;
        }
        if (exi_offset == kExiDataOffset) {
          mmio_.Write32(address, value);
          return;
        }
      }
      mmio_.Write32(address, value);
      if (address >= 0xCC006400u && address < 0xCC006500u) {
        mmio_.Write32(0xCC006404u, Pad0High());
        mmio_.Write32(0xCC006408u, Pad0Low());
        mmio_.Write32(0xCC006438u, 0x20000000u);
        if (address == 0xCC006434u) {
          mmio_.Write32(0xCC006434u, value & ~0x80000001u);
        }
        if (!logged_si_pad0) {
          Log("seeded SI pad0 state buttons=" + Hex(config_.pad0_buttons));
          logged_si_pad0 = true;
        }
      }
      if (address >= 0xCC000020u && address <= 0xCC000026u) {
        UpdateCpFifoState();
      }
      if (address == 0xCC006C00u && (value & 0x20u) != 0) {
        ai_sample_counter = 0;
      }
      return;
    }
    throw std::out_of_range("write32 outside mapped runtime space: address=" + Hex(address));
  };
  const auto Write64 = [&](std::uint32_t address, std::uint64_t value) {
    Write32(address, static_cast<std::uint32_t>((value >> 32) & 0xFFFFFFFFu));
    Write32(address + 4, static_cast<std::uint32_t>(value & 0xFFFFFFFFu));
  };
  const auto SetPs = [&](std::uint32_t reg, double ps0, double ps1) {
    state.fpr[reg] = static_cast<double>(static_cast<float>(ps0));
    state.ps1[reg] = static_cast<double>(static_cast<float>(ps1));
    state.fpr_bits[reg] = BitsFromDouble(state.fpr[reg]);
  };
  const auto SetScalarFp = [&](std::uint32_t reg, double value) {
    state.fpr[reg] = value;
    state.ps1[reg] = 0.0;
    state.fpr_bits[reg] = BitsFromDouble(value);
  };
  const auto SetLoadedDoubleFp = [&](std::uint32_t reg, std::uint64_t bits) {
    state.fpr[reg] = DoubleFromBits(bits);
    state.ps1[reg] = 0.0;
    state.fpr_bits[reg] = bits;
  };
  const auto SetConvertedIntegerFp = [&](std::uint32_t reg, double value, bool truncate) {
    double converted = truncate ? std::trunc(value) : std::nearbyint(value);
    if (std::isnan(converted)) {
      converted = 0.0;
    }
    converted = std::clamp(converted,
                           static_cast<double>(std::numeric_limits<std::int32_t>::min()),
                           static_cast<double>(std::numeric_limits<std::int32_t>::max()));
    const auto as_int = static_cast<std::int32_t>(converted);
    state.fpr[reg] = static_cast<double>(as_int);
    state.ps1[reg] = 0.0;
    state.fpr_bits[reg] = static_cast<std::uint32_t>(as_int);
  };
  const auto Gqr = [&](std::uint32_t index) -> std::uint32_t {
    return index < state.gqr.size() ? state.gqr[index] : 0;
  };
  const auto ReadQuantized = [&](std::uint32_t address, std::uint32_t reg, bool scalar,
                                 std::uint32_t index) {
    const std::uint32_t gqr = Gqr(index);
    const std::uint32_t type = (gqr >> 16) & 0x7u;
    const std::uint32_t scale = (gqr >> 24) & 0x3Fu;
    const double factor = DequantizeScale(scale);
    double ps0 = 0.0;
    double ps1 = scalar ? 1.0 : 0.0;
    switch (type) {
      case 0: // float
        ps0 = static_cast<double>(FloatFromBits(Read32(address)));
        if (!scalar) {
          ps1 = static_cast<double>(FloatFromBits(Read32(address + 4)));
        }
        break;
      case 4: // u8
        ps0 = static_cast<double>(Read8(address)) * factor;
        if (!scalar) {
          ps1 = static_cast<double>(Read8(address + 1)) * factor;
        }
        break;
      case 5: // u16
        ps0 = static_cast<double>(Read16(address)) * factor;
        if (!scalar) {
          ps1 = static_cast<double>(Read16(address + 2)) * factor;
        }
        break;
      case 6: // s8
        ps0 = static_cast<double>(static_cast<std::int8_t>(Read8(address))) * factor;
        if (!scalar) {
          ps1 = static_cast<double>(static_cast<std::int8_t>(Read8(address + 1))) * factor;
        }
        break;
      case 7: // s16
        ps0 = static_cast<double>(static_cast<std::int16_t>(Read16(address))) * factor;
        if (!scalar) {
          ps1 = static_cast<double>(static_cast<std::int16_t>(Read16(address + 2))) * factor;
        }
        break;
      default:
        ps0 = 0.0;
        ps1 = scalar ? 1.0 : 0.0;
        break;
    }
    SetPs(reg, ps0, ps1);
  };
  const auto WriteQuantized = [&](std::uint32_t address, std::uint32_t reg, bool scalar,
                                  std::uint32_t index) {
    const std::uint32_t gqr = Gqr(index);
    const std::uint32_t type = gqr & 0x7u;
    const std::uint32_t scale = (gqr >> 8) & 0x3Fu;
    const double factor = QuantizeScale(scale);
    const double ps0 = state.fpr[reg];
    const double ps1 = state.ps1[reg];
    switch (type) {
      case 0: // float
        Write32(address, BitsFromFloat(static_cast<float>(ps0)));
        if (!scalar) {
          Write32(address + 4, BitsFromFloat(static_cast<float>(ps1)));
        }
        break;
      case 4: { // u8
        Write8(address, ClampIntegral<std::uint8_t>(ps0 * factor, 0.0, 255.0));
        if (!scalar) {
          Write8(address + 1, ClampIntegral<std::uint8_t>(ps1 * factor, 0.0, 255.0));
        }
        break;
      }
      case 5: { // u16
        Write16(address, ClampIntegral<std::uint16_t>(ps0 * factor, 0.0, 65535.0));
        if (!scalar) {
          Write16(address + 2, ClampIntegral<std::uint16_t>(ps1 * factor, 0.0, 65535.0));
        }
        break;
      }
      case 6: { // s8
        const auto first = ClampIntegral<std::int32_t>(ps0 * factor, -128.0, 127.0);
        Write8(address, static_cast<std::uint8_t>(static_cast<std::int8_t>(first)));
        if (!scalar) {
          const auto second = ClampIntegral<std::int32_t>(ps1 * factor, -128.0, 127.0);
          Write8(address + 1, static_cast<std::uint8_t>(static_cast<std::int8_t>(second)));
        }
        break;
      }
      case 7: { // s16
        const auto first = ClampIntegral<std::int32_t>(ps0 * factor, -32768.0, 32767.0);
        Write16(address, static_cast<std::uint16_t>(static_cast<std::int16_t>(first)));
        if (!scalar) {
          const auto second = ClampIntegral<std::int32_t>(ps1 * factor, -32768.0, 32767.0);
          Write16(address + 2, static_cast<std::uint16_t>(static_cast<std::int16_t>(second)));
        }
        break;
      }
      default:
        break;
    }
  };
  std::uint32_t last_executed_pc = 0;
  const bool diagnostic_events = config_.diagnostic_events;
  std::unordered_map<std::uint32_t, std::uint32_t> sampled_pcs;
  std::unordered_map<std::uint32_t, std::uint32_t> watch_pc_hits;
  bool logged_dvd_low_read_failure = false;
  std::uint32_t dvd_read_log_count = 0;
  bool logged_null_callback = false;
  bool logged_reset_button = false;
  bool logged_gx_draw_done_wait = false;
  bool logged_strikers_audio_table_guard = false;
  bool logged_strikers_arq_queue_drain = false;
  bool logged_strikers_dsp_task_wait = false;
  std::uint32_t strikers_text_asset_skip_count = 0;
  std::uint32_t dvd_convert_path_hle_count = 0;
  bool logged_vi_retrace_wait = false;
  bool logged_vi_wait = false;
  std::uint32_t memset_hle_count = 0;
  std::uint32_t memmove_hle_count = 0;
  std::uint32_t strikers_alloc_watch_count = 0;
  constexpr std::uint32_t kStrikersOverflowAllocStart = kAramVirtualStart + 0x00A00000u;
  std::uint32_t strikers_overflow_alloc_cursor = kStrikersOverflowAllocStart;
  std::vector<StrikersOverflowFreeBlock> strikers_overflow_free_blocks;
  std::uint32_t strikers_overflow_alloc_count = 0;
  std::uint32_t strikers_overflow_free_count = 0;
  std::uint32_t strikers_invalid_free_count = 0;
  std::uint32_t strikers_fast_alloc_count = 0;
  std::uint32_t strikers_fast_free_count = 0;
  std::uint32_t strikers_virtual_largest_block_hle_count = 0;
  std::uint32_t strikers_decimal_watch_count = 0;
  std::uint32_t strikers_decimal_hle_count = 0;
  std::uint32_t strikers_decimal_to_double_hle_count = 0;
  std::uint32_t strikers_snprintf_hle_count = 0;
  std::uint32_t strikers_string_hash_hle_count = 0;
  std::uint32_t strikers_transition_log_count = 0;
  std::uint32_t strikers_model_packet_fixup_log_count = 0;
  std::uint32_t strikers_model_packet_convert_log_count = 0;
  std::uint32_t strikers_null_transition_draw_skip_count = 0;
  std::uint32_t strikers_resource_lookup_hle_count = 0;
  std::uint32_t strikers_glyph_width_hle_count = 0;
  std::uint32_t strikers_null_font_draw_skip_count = 0;
  std::uint32_t strikers_packet_modify_hle_count = 0;
  std::uint32_t strikers_ring_add_hle_count = 0;
  std::uint32_t strikers_mesh_writer_hle_count = 0;
  std::uint32_t strikers_frame_alloc_hle_count = 0;
  std::uint32_t strikers_raster_state_hle_count = 0;
  std::uint32_t strikers_render_list_cleanup_hle_count = 0;
  [[maybe_unused]] std::uint32_t strikers_avl_tree_guard_count = 0;
  std::uint32_t strikers_avl_tree_guard_log_count = 0;
  std::uint32_t strikers_avl_callback_guard_count = 0;
  std::uint32_t strikers_avl_cleanup_traversal_skip_count = 0;
  std::uint32_t strikers_avl_free_traversal_skip_count = 0;
  std::uint32_t strikers_avl_table_index_guard_count = 0;
  std::uint32_t strikers_invalid_global_cleanup_count = 0;
  std::uint32_t strikers_scheduler_lookup_hle_count = 0;
  std::uint32_t strikers_scheduler_lookup_guard_count = 0;
  std::uint32_t strikers_rumble_actions_hle_count = 0;
  std::uint32_t strikers_gl_constant_get_hle_count = 0;
  std::uint32_t strikers_gl_constant_get_guard_count = 0;
  std::uint32_t strikers_scene_update_candidate_log_count = 0;
  std::uint32_t strikers_scene_update_dispatch_log_count = 0;
  std::uint32_t strikers_scene_update_skip_log_count = 0;
  std::uint32_t strikers_scene_update_after_menu_log_count = 0;
  std::uint32_t strikers_scene_render_top_log_count = 0;
  std::uint32_t strikers_scene_render_list_log_count = 0;
  std::uint32_t strikers_scene_render_after_menu_log_count = 0;
  std::uint32_t strikers_fe_render_after_menu_log_count = 0;
  std::uint32_t strikers_image_render_after_menu_log_count = 0;
  std::uint32_t strikers_gl_attach_after_menu_log_count = 0;
  std::uint32_t strikers_gl_view_attach_after_menu_log_count = 0;
  std::uint32_t strikers_glx_draw_after_menu_log_count = 0;
  std::uint32_t strikers_gl_frame_after_menu_log_count = 0;
  std::uint32_t strikers_gl_clear_after_menu_log_count = 0;
  std::uint32_t strikers_xfb_clear_hle_count = 0;
  std::uint32_t strikers_fe_resource_queue_log_count = 0;
  std::uint32_t strikers_fe_resource_update_log_count = 0;
  std::uint32_t strikers_fe_resource_pump_log_count = 0;
  std::uint32_t strikers_fe_resource_pump_skip_pc = 0;
  std::uint32_t strikers_fe_texture_cache_log_count = 0;
  std::uint32_t strikers_fe_texture_cache_reroute_count = 0;
  std::uint32_t strikers_fe_texture_complete_log_count = 0;
  std::uint32_t strikers_main_menu_scene_created_count = 0;
  std::uint32_t strikers_scene_queue_log_count = 0;
  std::uint32_t strikers_scene_valid_hle_count = 0;
  std::uint32_t strikers_scene_valid_log_count = 0;
  std::uint32_t strikers_nocard_continue_hle_count = 0;
  std::uint32_t strikers_nocard_menu_activation_hle_count = 0;
  std::uint32_t strikers_fe_input_lock_repair_hle_count = 0;
  std::uint32_t strikers_audio_stream_guard_count = 0;
  std::uint32_t pad_read_hle_count = 0;
  std::uint32_t strikers_pad_status_hle_count = 0;
  std::uint16_t strikers_last_logged_pad0_buttons = 0xFFFFu;
  std::uint32_t div64_hle_count = 0;
  std::uint32_t cache_hle_count = 0;
  std::uint32_t matrix_hle_count = 0;
  std::uint32_t math_hle_count = 0;
  std::uint32_t string_hle_count = 0;
  std::uint32_t strikers_debug_fill_hle_count = 0;
  std::uint32_t strikers_simple_space_hle_count = 0;
  std::uint32_t strikers_simple_space_callback_count = 0;
  std::uint32_t strikers_simple_space_fallback_count = 0;
  std::uint32_t external_interrupt_delivery_count = 0;
  struct StrikersSimpleSpaceContext {
    bool collide2 = false;
    std::uint32_t resume_pc = 0;
    std::uint32_t space = 0;
    std::uint32_t data = 0;
    std::uint32_t callback = 0;
    std::uint32_t g1 = 0;
    std::uint32_t g2 = 0;
    std::uint32_t target_geom = 0;
    std::uint64_t pairs_tested = 0;
  };
  std::vector<StrikersSimpleSpaceContext> strikers_simple_space_stack;
  std::vector<HleReturn> hle_return_stack;
  std::deque<BranchTraceEntry> branch_trace;
  const bool branch_trace_enabled = config_.branch_trace;
  const auto LooksLikeStrikersDataPointer = [&](std::uint32_t address,
                                                std::size_t byte_count) {
    if ((address & 3u) != 0) {
      return false;
    }
    std::uint32_t canonical = address;
    if (canonical >= 0xC0000000u && canonical < 0xC2000000u) {
      canonical -= 0x40000000u;
    }
    const bool plausible_pointer =
        (canonical >= 0x80000000u && canonical < 0x82000000u) ||
        (canonical >= 0x7E000000u && canonical < 0x80000000u);
    return plausible_pointer && memory_.ContainsMappedRange(address, byte_count);
  };
  const auto LooksLikeMappedTreeNode = [&](std::uint32_t root) {
    if (root == 0) {
      return true;
    }
    if (!LooksLikeStrikersDataPointer(root, 0x14u)) {
      return false;
    }
    std::vector<std::uint32_t> pending{root};
    std::set<std::uint32_t> visited;
    std::uint32_t guard = 0;
    while (!pending.empty()) {
      const std::uint32_t node = pending.back();
      pending.pop_back();
      if (node == 0) {
        continue;
      }
      if (!LooksLikeStrikersDataPointer(node, 0x14u)) {
        return false;
      }
      if (!visited.insert(node).second) {
        continue;
      }
      if (++guard > 4096u) {
        return false;
      }
      const std::uint32_t left = Read32(node);
      const std::uint32_t right = Read32(node + 4u);
      if (left != 0) {
        if (!LooksLikeStrikersDataPointer(left, 0x14u)) {
          return false;
        }
        pending.push_back(left);
      }
      if (right != 0) {
        if (!LooksLikeStrikersDataPointer(right, 0x14u)) {
          return false;
        }
        pending.push_back(right);
      }
    }
    return true;
  };
  const auto StrikersTreeRootInvalid = [&](std::uint32_t tree, std::uint32_t* root_out) {
    if (root_out != nullptr) {
      *root_out = 0;
    }
    if (tree == 0 || !LooksLikeStrikersDataPointer(tree + 8u, 4u)) {
      return true;
    }
    const std::uint32_t root = Read32(tree + 8u);
    if (root_out != nullptr) {
      *root_out = root;
    }
    return !LooksLikeMappedTreeNode(root);
  };
  const auto StrikersSchedulerLookup = [&](std::uint32_t key, std::uint32_t& result,
                                           std::uint32_t& root_out,
                                           std::uint32_t& stop_node_out,
                                           std::uint32_t& visited_out,
                                           std::string& stop_reason) {
    result = 0xFFFFFFFFu;
    root_out = 0;
    stop_node_out = 0;
    visited_out = 0;
    stop_reason = "not-found";
    if (key == 0xFFFFFFFFu) {
      stop_reason = "sentinel";
      return true;
    }
    const std::uint32_t root_slot = state.gpr[13] - 0x467Cu;
    if (!memory_.ContainsMappedRange(root_slot, 4u)) {
      stop_reason = "bad-root-slot";
      return false;
    }
    root_out = Read32(root_slot);
    std::uint32_t node = root_out;
    std::set<std::uint32_t> visited;
    while (node != 0) {
      stop_node_out = node;
      if (!LooksLikeStrikersDataPointer(node, 0x10u)) {
        stop_reason = "bad-node";
        return false;
      }
      if (!visited.insert(node).second) {
        visited_out = static_cast<std::uint32_t>(visited.size());
        stop_reason = "cycle";
        return false;
      }
      if (visited.size() > 4096u) {
        visited_out = static_cast<std::uint32_t>(visited.size());
        stop_reason = "too-deep";
        return false;
      }
      const std::uint32_t node_key = Read32(node + 8u);
      if (node_key == key) {
        result = Read32(node + 0x0Cu);
        visited_out = static_cast<std::uint32_t>(visited.size());
        stop_reason = "found";
        return true;
      }
      if (node_key > key) {
        visited_out = static_cast<std::uint32_t>(visited.size());
        stop_reason = "past-key";
        return true;
      }
      node = Read32(node);
    }
    visited_out = static_cast<std::uint32_t>(visited.size());
    return true;
  };
  const auto NoteBranch = [&](std::uint32_t from, std::uint32_t to, const char* kind) {
    if (!branch_trace_enabled) {
      return;
    }
    const BranchTraceEntry entry{kind, from, to, state.lr, state.ctr};
    if (!branch_trace.empty() && SameBranchTraceEntry(branch_trace.back(), entry)) {
      return;
    }
    branch_trace.push_back(entry);
    if (branch_trace.size() > 96) {
      branch_trace.pop_front();
    }
  };
  const auto ReadGuestCString = [&](std::uint32_t address, std::uint32_t max_length,
                                    bool& ok) -> std::string {
    std::string text;
    ok = false;
    if (address == 0) {
      return text;
    }
    for (std::uint32_t index = 0; index < max_length; ++index) {
      if (!memory_.ContainsMappedRange(address + index, 1)) {
        return text;
      }
      const std::uint8_t byte = Read8(address + index);
      if (byte == 0) {
        ok = true;
        return text;
      }
      text.push_back(static_cast<char>(byte));
    }
    ok = true;
    return text;
  };
  const auto WriteGuestCStringBounded = [&](std::uint32_t address, std::uint32_t size,
                                            const std::string& text) -> bool {
    if (size == 0) {
      return true;
    }
    const std::size_t write_count =
        std::min<std::size_t>(text.size(), static_cast<std::size_t>(size - 1u));
    if (!memory_.ContainsMappedRange(address, write_count + 1u)) {
      return false;
    }
    for (std::size_t index = 0; index < write_count; ++index) {
      Write8(address + static_cast<std::uint32_t>(index),
             static_cast<std::uint8_t>(text[index]));
    }
    Write8(address + static_cast<std::uint32_t>(write_count), 0);
    return true;
  };
  const auto ReadGuestFloat = [&](std::uint32_t address) {
    return static_cast<float>(FloatFromBits(Read32(address)));
  };
  const auto WriteGuestFloat = [&](std::uint32_t address, float value) {
    memory_.Write32(address, BitsFromFloat(value));
  };
  const auto ReturnFromNativeHle = [&](std::uint32_t pc, const char* kind) {
    const std::uint32_t target = state.lr & ~3u;
    NoteBranch(pc, target, kind);
    state.pc = target;
  };
  const auto TryHleStrikersSimpleSpaceLoop = [&](std::uint32_t pc) -> bool {
    constexpr std::uint32_t kCollide2LoopPc = 0x80216494u;
    constexpr std::uint32_t kCollideLoopPc = 0x80216618u;
    constexpr std::uint32_t kDefaultAabbTest = 0x80215138u;
    constexpr std::uint32_t kGeomFlags = 0x04u;
    constexpr std::uint32_t kGeomBody = 0x0Cu;
    constexpr std::uint32_t kGeomNext = 0x1Cu;
    constexpr std::uint32_t kGeomAabb = 0x28u;
    constexpr std::uint32_t kGeomCategoryBits = 0x40u;
    constexpr std::uint32_t kGeomCollideBits = 0x44u;
    constexpr std::uint32_t kGeomClass = 0x48u;
    constexpr std::uint32_t kSpaceFirst = 0x50u;
    constexpr std::uint32_t kSpaceLockCount = 0x60u;
    constexpr std::uint32_t kGeomEnabled = 0x08u;
    constexpr std::uint32_t kContinuationMarker = 0x53434F4Cu; // "SCOL"

    if (pc != kCollideLoopPc && pc != kCollide2LoopPc) {
      return false;
    }

    const auto Finish = [&](StrikersSimpleSpaceContext& context,
                            const char* branch_kind) -> bool {
      if (!memory_.ContainsMappedRange(context.space + kSpaceLockCount, 4u) ||
          !memory_.ContainsMappedRange(state.gpr[1], 0x28u)) {
        return false;
      }
      const std::uint32_t lock_count = Read32(context.space + kSpaceLockCount);
      Write32(context.space + kSpaceLockCount, lock_count == 0 ? 0 : lock_count - 1u);
      for (std::uint32_t reg = 26; reg <= 31; ++reg) {
        state.gpr[reg] = Read32(state.gpr[1] + 8u + (reg - 26u) * 4u);
      }
      const std::uint32_t saved_lr = Read32(state.gpr[1] + 0x24u);
      state.gpr[0] = saved_lr;
      state.lr = saved_lr;
      state.gpr[1] += 0x20u;
      const std::uint32_t target = state.lr & ~3u;
      if (strikers_simple_space_hle_count < 12u) {
        Log(std::string("completed Strikers ODE simple-space loop HLE ") +
            (context.collide2 ? "collide2" : "collide") +
            " space=" + Hex(context.space) +
            " pairs=" + std::to_string(context.pairs_tested) +
            " callbacks=" + std::to_string(context.callbacks));
      }
      ++strikers_simple_space_hle_count;
      NoteBranch(context.resume_pc, target, branch_kind);
      state.pc = target;
      strikers_simple_space_stack.pop_back();
      return true;
    };

    const auto GeomLooksMapped = [&](std::uint32_t geom) {
      return LooksLikeStrikersDataPointer(geom, kGeomClass + 4u);
    };
    const auto GeomEnabled = [&](std::uint32_t geom) {
      return (Read32(geom + kGeomFlags) & kGeomEnabled) != 0;
    };
    const auto GeomAabbDefault = [&](std::uint32_t geom, std::string& reason) {
      if (!GeomLooksMapped(geom)) {
        reason = "bad-geom";
        return false;
      }
      const std::uint32_t klass = Read32(geom + kGeomClass);
      if (!LooksLikeStrikersDataPointer(klass + 0x10u, 4u)) {
        reason = "bad-class";
        return false;
      }
      const std::uint32_t aabb_test = Read32(klass + 0x10u);
      if (aabb_test != kDefaultAabbTest) {
        reason = "custom-aabbtest-" + Hex(aabb_test);
        return false;
      }
      return true;
    };
    const auto SpaceUsesDefaultAabbTests =
        [&](std::uint32_t space, std::uint32_t target_geom,
            bool collide2, std::string& reason) {
          if (!LooksLikeStrikersDataPointer(space + kSpaceFirst, 4u) ||
              !memory_.ContainsMappedRange(state.gpr[1], 0x28u)) {
            reason = "bad-space";
            return false;
          }
          if (!memory_.ContainsMem1Range(state.lr & ~3u, 4u)) {
            reason = "bad-return";
            return false;
          }
          if (collide2 && !GeomAabbDefault(target_geom, reason)) {
            reason = "target-" + reason;
            return false;
          }
          std::set<std::uint32_t> visited;
          for (std::uint32_t geom = Read32(space + kSpaceFirst);
               geom != 0;
               geom = Read32(geom + kGeomNext)) {
            if (!GeomLooksMapped(geom)) {
              reason = "bad-list-geom";
              return false;
            }
            if (!visited.insert(geom).second) {
              reason = "cycle";
              return false;
            }
            if (visited.size() > 4096u) {
              reason = "too-many-geoms";
              return false;
            }
            if (GeomEnabled(geom) && !GeomAabbDefault(geom, reason)) {
              return false;
            }
          }
          return true;
        };
    const auto AabbOverlap = [&](std::uint32_t lhs, std::uint32_t rhs) {
      return !(ReadGuestFloat(lhs + kGeomAabb + 0u) >
                   ReadGuestFloat(rhs + kGeomAabb + 4u) ||
               ReadGuestFloat(lhs + kGeomAabb + 4u) <
                   ReadGuestFloat(rhs + kGeomAabb + 0u) ||
               ReadGuestFloat(lhs + kGeomAabb + 8u) >
                   ReadGuestFloat(rhs + kGeomAabb + 12u) ||
               ReadGuestFloat(lhs + kGeomAabb + 12u) <
                   ReadGuestFloat(rhs + kGeomAabb + 8u) ||
               ReadGuestFloat(lhs + kGeomAabb + 16u) >
                   ReadGuestFloat(rhs + kGeomAabb + 20u) ||
               ReadGuestFloat(lhs + kGeomAabb + 20u) <
                   ReadGuestFloat(rhs + kGeomAabb + 16u));
    };
    const auto PairShouldCallback = [&](std::uint32_t lhs, std::uint32_t rhs) {
      if (!GeomLooksMapped(lhs) || !GeomLooksMapped(rhs) ||
          !GeomEnabled(lhs) || !GeomEnabled(rhs)) {
        return false;
      }
      const std::uint32_t lhs_body = Read32(lhs + kGeomBody);
      const std::uint32_t rhs_body = Read32(rhs + kGeomBody);
      if (lhs_body == rhs_body && lhs_body != 0) {
        return false;
      }
      const std::uint32_t lhs_category = Read32(lhs + kGeomCategoryBits);
      const std::uint32_t lhs_collide = Read32(lhs + kGeomCollideBits);
      const std::uint32_t rhs_category = Read32(rhs + kGeomCategoryBits);
      const std::uint32_t rhs_collide = Read32(rhs + kGeomCollideBits);
      if (((lhs_category & rhs_collide) | (rhs_category & lhs_collide)) == 0) {
        return false;
      }
      return AabbOverlap(lhs, rhs);
    };
    const bool continuing =
        !strikers_simple_space_stack.empty() &&
        strikers_simple_space_stack.back().resume_pc == pc &&
        state.gpr[0] == kContinuationMarker;
    if (!continuing) {
      const bool collide2 = pc == kCollide2LoopPc;
      const std::uint32_t space = state.gpr[27];
      const std::uint32_t data = state.gpr[28];
      const std::uint32_t callback = collide2 ? state.gpr[30] : state.gpr[29];
      const std::uint32_t target_geom = collide2 ? state.gpr[29] : 0;
      std::string reason;
      if (callback == 0 || !memory_.ContainsMem1Range(callback, 4u) ||
          !SpaceUsesDefaultAabbTests(space, target_geom, collide2, reason)) {
        if (strikers_simple_space_fallback_count < 8u) {
          Log(std::string("kept guest Strikers ODE simple-space loop ") +
              (collide2 ? "collide2" : "collide") +
              " reason=" +
              (callback == 0 ? "null-callback"
                             : !memory_.ContainsMem1Range(callback, 4u) ? "bad-callback"
                                                                        : reason) +
              " space=" + Hex(space));
        }
        ++strikers_simple_space_fallback_count;
        return false;
      }
      strikers_simple_space_stack.push_back(
          StrikersSimpleSpaceContext{collide2, pc, space, data, callback,
                                     Read32(space + kSpaceFirst), 0,
                                     target_geom, 0, 0});
      if (strikers_simple_space_hle_count < 12u) {
        Log(std::string("starting Strikers ODE simple-space loop HLE ") +
            (collide2 ? "collide2" : "collide") +
            " space=" + Hex(space) +
            " callback=" + Hex(callback));
      }
    }

    StrikersSimpleSpaceContext& context = strikers_simple_space_stack.back();
    if (context.collide2) {
      while (context.g1 != 0) {
        const std::uint32_t lhs = context.g1;
        context.g1 = Read32(lhs + kGeomNext);
        ++context.pairs_tested;
        if (PairShouldCallback(lhs, context.target_geom)) {
          if (strikers_simple_space_callback_count < 12u) {
            Log(std::string("reverted guest Strikers ODE simple-space loop HLE ") +
                "collide2 callback=" + Hex(context.callback) +
                " pair=" + Hex(lhs) + "," + Hex(context.target_geom) +
                " space=" + Hex(context.space));
          }
          ++strikers_simple_space_callback_count;
          strikers_simple_space_stack.pop_back();
          return false;
        }
      }
      return Finish(context, "hle-strikers-simplespace2");
    }

    while (context.g1 != 0) {
      if (!GeomLooksMapped(context.g1)) {
        return Finish(context, "hle-strikers-simplespace-guard");
      }
      if (context.g2 == 0) {
        if (!GeomEnabled(context.g1)) {
          context.g1 = Read32(context.g1 + kGeomNext);
          continue;
        }
        context.g2 = Read32(context.g1 + kGeomNext);
      }
      while (context.g2 != 0) {
        const std::uint32_t rhs = context.g2;
        context.g2 = Read32(rhs + kGeomNext);
        ++context.pairs_tested;
        if (PairShouldCallback(context.g1, rhs)) {
          if (strikers_simple_space_callback_count < 12u) {
            Log(std::string("reverted guest Strikers ODE simple-space loop HLE ") +
                "callback=" + Hex(context.callback) +
                " pair=" + Hex(context.g1) + "," + Hex(rhs) +
                " space=" + Hex(context.space));
          }
          ++strikers_simple_space_callback_count;
          strikers_simple_space_stack.pop_back();
          return false;
        }
      }
      context.g1 = Read32(context.g1 + kGeomNext);
    }
    return Finish(context, "hle-strikers-simplespace");
  };
  const auto LogMatrixHle = [&](std::uint32_t pc, const char* name) {
    if (matrix_hle_count < 16) {
      Log(std::string("completed native matrix HLE ") + name +
          " pc=" + Hex(pc) +
          " r3=" + Hex(state.gpr[3]) +
          " r4=" + Hex(state.gpr[4]) +
          " r5=" + Hex(state.gpr[5]));
    }
    ++matrix_hle_count;
  };
  const auto CopyGuestBytes = [&](std::uint32_t from, std::uint32_t to, std::uint32_t size) {
    std::vector<std::uint8_t> bytes(size);
    for (std::uint32_t i = 0; i < size; ++i) {
      bytes[i] = Read8(from + i);
    }
    memory_.WriteBlock(to, bytes.data(), bytes.size());
  };
  const auto WriteGuestMtx44Product = [&](std::uint32_t out_address,
                                          std::uint32_t lhs_address,
                                          std::uint32_t rhs_address) {
    std::array<float, 16> a{};
    std::array<float, 16> b{};
    std::array<float, 16> out{};
    for (std::uint32_t i = 0; i < 16; ++i) {
      a[i] = ReadGuestFloat(lhs_address + i * 4u);
      b[i] = ReadGuestFloat(rhs_address + i * 4u);
    }
    for (std::uint32_t row = 0; row < 4; ++row) {
      for (std::uint32_t col = 0; col < 4; ++col) {
        float value = 0.0f;
        for (std::uint32_t k = 0; k < 4; ++k) {
          value += a[row * 4u + k] * b[k * 4u + col];
        }
        out[row * 4u + col] = value;
      }
    }
    for (std::uint32_t i = 0; i < 16; ++i) {
      WriteGuestFloat(out_address + i * 4u, out[i]);
    }
  };
  const auto CompleteUnaryMathHle = [&](std::uint32_t pc, const char* name,
                                        double (*fn)(double)) {
    SetScalarFp(1, fn(state.fpr[1]));
    if (math_hle_count < 16) {
      Log(std::string("completed native math HLE ") + name +
          " pc=" + Hex(pc));
    }
    ++math_hle_count;
    ReturnFromNativeHle(pc, "hle-math");
  };
  const auto CompleteBinaryMathHle = [&](std::uint32_t pc, const char* name,
                                         double (*fn)(double, double)) {
    SetScalarFp(1, fn(state.fpr[1], state.fpr[2]));
    if (math_hle_count < 16) {
      Log(std::string("completed native math HLE ") + name +
          " pc=" + Hex(pc));
    }
    ++math_hle_count;
    ReturnFromNativeHle(pc, "hle-math");
  };
  const auto GuestCharUpper = [](std::uint8_t byte) -> std::uint8_t {
    return byte >= static_cast<std::uint8_t>('a') &&
                   byte <= static_cast<std::uint8_t>('z')
               ? static_cast<std::uint8_t>(byte - static_cast<std::uint8_t>('a') +
                                           static_cast<std::uint8_t>('A'))
               : byte;
  };
  const auto GuestCharLower = [](std::uint8_t byte) -> std::uint8_t {
    return byte >= static_cast<std::uint8_t>('A') &&
                   byte <= static_cast<std::uint8_t>('Z')
               ? static_cast<std::uint8_t>(byte | 0x20u)
               : byte;
  };
  const auto ComputeStrikersStringHash = [&](std::uint32_t source, bool lower,
                                             std::uint32_t& hash,
                                             std::string* preview) {
    hash = 0xFFFFFFFFu;
    if (preview != nullptr) {
      preview->clear();
    }
    if (source == 0) {
      return false;
    }
    std::uint32_t cursor = source;
    for (std::uint32_t index = 0; index < 4096u; ++index) {
      if (!memory_.ContainsMappedRange(cursor, 1u)) {
        return false;
      }
      const std::uint8_t byte = Read8(cursor++);
      if (byte == 0) {
        return true;
      }
      const std::uint8_t hashed_byte = lower ? GuestCharLower(byte) : byte;
      hash += (hash << 5) + static_cast<std::uint32_t>(hashed_byte);
      if (preview != nullptr && preview->size() < 32 &&
          hashed_byte >= 0x20 && hashed_byte <= 0x7E) {
        preview->push_back(static_cast<char>(hashed_byte));
      }
    }
    return false;
  };
  const auto LogStringHle = [&](std::uint32_t pc, const char* name) {
    if (string_hle_count < 16) {
      Log(std::string("completed native string HLE ") + name +
          " pc=" + Hex(pc));
    }
    ++string_hle_count;
  };
  const auto LookupGuestFstEntry = [&](const std::string& path, bool& ok) -> std::uint32_t {
    struct FstEntry {
      bool is_dir = false;
      std::uint32_t parent = 0;
      std::uint32_t next = 0;
      std::string name;
    };
    ok = false;
    std::uint32_t fst_base = 0;
    std::uint32_t fst_size = 0;
    try {
      fst_base = Read32(0x80000038u);
      fst_size = Read32(0x8000003Cu);
    } catch (const std::exception&) {
      return 0xFFFFFFFFu;
    }
    if (fst_base == 0 || fst_size < 12 || !memory_.ContainsMappedRange(fst_base, fst_size)) {
      return 0xFFFFFFFFu;
    }
    const auto NamesEqual = [](const std::string& lhs, const std::string& rhs) {
      if (lhs.size() != rhs.size()) {
        return false;
      }
      for (std::size_t index = 0; index < lhs.size(); ++index) {
        const auto lower_ascii = [](char ch) {
          return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
        };
        if (lower_ascii(lhs[index]) != lower_ascii(rhs[index])) {
          return false;
        }
      }
      return true;
    };
    const std::uint32_t entry_count = Read32(fst_base + 8u);
    if (entry_count == 0 || entry_count > fst_size / 12u) {
      return 0xFFFFFFFFu;
    }
    const std::uint32_t string_base = fst_base + entry_count * 12u;
    if (string_base > fst_base + fst_size) {
      return 0xFFFFFFFFu;
    }
    std::vector<FstEntry> entries(entry_count);
    for (std::uint32_t index = 0; index < entry_count; ++index) {
      const std::uint32_t entry = fst_base + index * 12u;
      const std::uint32_t name_word = Read32(entry);
      FstEntry& out = entries[index];
      out.is_dir = (name_word & 0xFF000000u) != 0;
      const std::uint32_t name_offset = name_word & 0x00FFFFFFu;
      if (index != 0 && string_base + name_offset < fst_base + fst_size) {
        bool name_ok = false;
        out.name = ReadGuestCString(string_base + name_offset,
                                    fst_base + fst_size - (string_base + name_offset), name_ok);
        if (!name_ok) {
          return 0xFFFFFFFFu;
        }
      }
      if (out.is_dir) {
        out.parent = Read32(entry + 4u);
        out.next = Read32(entry + 8u);
        if (out.next <= index || out.next > entry_count) {
          return 0xFFFFFFFFu;
        }
      } else {
        out.next = index + 1u;
      }
    }
    entries[0].is_dir = true;
    entries[0].parent = 0;
    entries[0].next = entry_count;

    std::uint32_t current = 0;
    std::size_t cursor = 0;
    if (!path.empty() && path[0] == '/') {
      while (cursor < path.size() && path[cursor] == '/') {
        ++cursor;
      }
    } else {
      try {
        current = Read32(state.gpr[13] - 0x4A48u);
      } catch (const std::exception&) {
        current = 0;
      }
      if (current >= entry_count || !entries[current].is_dir) {
        current = 0;
      }
    }

    while (cursor <= path.size()) {
      std::size_t next_slash = path.find('/', cursor);
      if (next_slash == std::string::npos) {
        next_slash = path.size();
      }
      const std::string component = path.substr(cursor, next_slash - cursor);
      cursor = next_slash + 1u;
      if (component.empty() || component == ".") {
        if (next_slash == path.size()) {
          break;
        }
        continue;
      }
      if (component == "..") {
        current = entries[current].is_dir ? entries[current].parent : 0;
        if (current >= entry_count) {
          current = 0;
        }
        if (next_slash == path.size()) {
          break;
        }
        continue;
      }
      if (!entries[current].is_dir) {
        ok = true;
        return 0xFFFFFFFFu;
      }
      std::uint32_t found = 0xFFFFFFFFu;
      for (std::uint32_t child = current + 1u; child < entries[current].next;) {
        if (NamesEqual(entries[child].name, component)) {
          found = child;
          break;
        }
        if (entries[child].is_dir && entries[child].next > child) {
          child = entries[child].next;
        } else {
          ++child;
        }
      }
      if (found == 0xFFFFFFFFu) {
        ok = true;
        return 0xFFFFFFFFu;
      }
      current = found;
      if (next_slash == path.size()) {
        break;
      }
    }
    ok = true;
    return current;
  };
  const auto FormatGuestSnprintf = [&](const std::string& format, bool& ok) -> std::string {
    std::string output;
    ok = true;
    std::uint32_t arg_index = 0;
    const auto NextArg = [&]() -> std::uint32_t {
      if (arg_index < 5u) {
        return state.gpr[6u + arg_index++];
      }
      const std::uint32_t stack_slot = state.gpr[1] + 0x28u + (arg_index - 5u) * 4u;
      ++arg_index;
      if (memory_.ContainsMappedRange(stack_slot, 4)) {
        return Read32(stack_slot);
      }
      ok = false;
      return 0;
    };
    const auto AppendWithWidth = [&](const std::string& value, bool left_align, bool zero_pad,
                                     int width, bool numeric) {
      const int padding = width - static_cast<int>(value.size());
      if (padding <= 0) {
        output += value;
        return;
      }
      if (left_align) {
        output += value;
        output.append(static_cast<std::size_t>(padding), ' ');
        return;
      }
      if (zero_pad && numeric && !value.empty() &&
          (value[0] == '-' || value[0] == '+')) {
        output.push_back(value[0]);
        output.append(static_cast<std::size_t>(padding), '0');
        output.append(value.begin() + 1, value.end());
        return;
      }
      output.append(static_cast<std::size_t>(padding), zero_pad && numeric ? '0' : ' ');
      output += value;
    };
    for (std::size_t index = 0; index < format.size() && ok; ++index) {
      if (format[index] != '%') {
        output.push_back(format[index]);
        continue;
      }
      ++index;
      if (index >= format.size()) {
        ok = false;
        break;
      }
      if (format[index] == '%') {
        output.push_back('%');
        continue;
      }
      bool left_align = false;
      bool alternate = false;
      bool zero_pad = false;
      bool force_sign = false;
      bool space_sign = false;
      bool parsing_flags = true;
      while (parsing_flags && index < format.size()) {
        switch (format[index]) {
          case '-':
            left_align = true;
            ++index;
            break;
          case '#':
            alternate = true;
            ++index;
            break;
          case '0':
            zero_pad = true;
            ++index;
            break;
          case '+':
            force_sign = true;
            ++index;
            break;
          case ' ':
            space_sign = true;
            ++index;
            break;
          default:
            parsing_flags = false;
            break;
        }
      }
      int width = 0;
      if (index < format.size() && format[index] == '*') {
        width = static_cast<std::int32_t>(NextArg());
        if (width < 0) {
          left_align = true;
          width = -width;
        }
        ++index;
      } else {
        while (index < format.size() && format[index] >= '0' && format[index] <= '9') {
          width = width * 10 + static_cast<int>(format[index] - '0');
          ++index;
        }
      }
      int precision = -1;
      if (index < format.size() && format[index] == '.') {
        ++index;
        precision = 0;
        if (index < format.size() && format[index] == '*') {
          precision = static_cast<std::int32_t>(NextArg());
          ++index;
        } else {
          while (index < format.size() && format[index] >= '0' && format[index] <= '9') {
            precision = precision * 10 + static_cast<int>(format[index] - '0');
            ++index;
          }
        }
      }
      while (index < format.size() &&
             (format[index] == 'h' || format[index] == 'l' || format[index] == 'L' ||
              format[index] == 'z' || format[index] == 't')) {
        ++index;
      }
      if (index >= format.size()) {
        ok = false;
        break;
      }
      const char spec = format[index];
      std::string formatted;
      bool numeric = false;
      switch (spec) {
        case 's': {
          const std::uint32_t pointer = NextArg();
          if (pointer == 0) {
            formatted = "(null)";
          } else {
            bool string_ok = false;
            const std::uint32_t max_length =
                precision >= 0 ? static_cast<std::uint32_t>(precision) + 1u : 4096u;
            formatted = ReadGuestCString(pointer, max_length, string_ok);
            if (!string_ok && precision < 0) {
              ok = false;
            }
            if (precision >= 0 && formatted.size() > static_cast<std::size_t>(precision)) {
              formatted.resize(static_cast<std::size_t>(precision));
            }
          }
          break;
        }
        case 'c':
          formatted.push_back(static_cast<char>(NextArg() & 0xFFu));
          break;
        case 'd':
        case 'i': {
          numeric = true;
          const std::int32_t value = static_cast<std::int32_t>(NextArg());
          formatted = std::to_string(value);
          if (value >= 0 && force_sign) {
            formatted.insert(formatted.begin(), '+');
          } else if (value >= 0 && space_sign) {
            formatted.insert(formatted.begin(), ' ');
          }
          break;
        }
        case 'u':
          numeric = true;
          formatted = std::to_string(NextArg());
          break;
        case 'x':
        case 'X':
        case 'p': {
          numeric = true;
          const std::uint32_t value = NextArg();
          std::ostringstream stream;
          if (alternate || spec == 'p') {
            stream << (spec == 'X' ? "0X" : "0x");
          }
          if (spec == 'X') {
            stream << std::uppercase;
          }
          stream << std::hex << value;
          formatted = stream.str();
          break;
        }
        default:
          ok = false;
          break;
      }
      if (ok) {
        AppendWithWidth(formatted, left_align, zero_pad && precision < 0, width, numeric);
      }
    }
    return output;
  };
  const auto StrikersRemoveFreeBlock = [&](std::uint32_t heap, std::uint32_t block) -> bool {
    if (!memory_.ContainsMappedRange(heap, 4) || !memory_.ContainsMappedRange(block, 12)) {
      return false;
    }
    const std::uint32_t next = Read32(block);
    if (next == block) {
      Write32(heap, 0);
      return true;
    }
    const std::uint32_t previous = Read32(block + 4u);
    if (!memory_.ContainsMappedRange(next, 12) ||
        !memory_.ContainsMappedRange(previous, 12)) {
      return false;
    }
    Write32(previous, next);
    Write32(next + 4u, previous);
    if (Read32(heap) == block) {
      Write32(heap, previous);
    }
    return true;
  };
  const auto StrikersAddFrontFreeBlock = [&](std::uint32_t heap, std::uint32_t block) -> bool {
    if (!memory_.ContainsMappedRange(heap, 4) || !memory_.ContainsMappedRange(block, 12)) {
      return false;
    }
    const std::uint32_t head = Read32(heap);
    if (head == 0) {
      Write32(heap, block);
      Write32(block, block);
      Write32(block + 4u, block);
      return true;
    }
    if (!memory_.ContainsMappedRange(head, 12)) {
      return false;
    }
    const std::uint32_t next = Read32(head);
    if (!memory_.ContainsMappedRange(next, 12)) {
      return false;
    }
    Write32(next + 4u, block);
    Write32(block, next);
    Write32(block + 4u, head);
    Write32(head, block);
    return true;
  };
  const auto StrikersInsertFreeBlockAfter =
      [&](std::uint32_t heap, std::uint32_t after, std::uint32_t block) -> bool {
    if (!memory_.ContainsMappedRange(heap, 4) ||
        !memory_.ContainsMappedRange(after, 12) ||
        !memory_.ContainsMappedRange(block, 12)) {
      return false;
    }
    const std::uint32_t next = Read32(after);
    if (!memory_.ContainsMappedRange(next, 12)) {
      return false;
    }
    Write32(next + 4u, block);
    Write32(block, next);
    Write32(block + 4u, after);
    Write32(after, block);
    if (Read32(heap) == after) {
      Write32(heap, block);
    }
    return true;
  };
  const auto StrikersWriteAllocationHeader =
      [&](std::uint32_t payload, std::uint32_t requested,
          std::uint32_t prefix_header_gap, std::uint32_t suffix_gap) -> bool {
    if (!memory_.ContainsMappedRange(payload - 4u, 4) ||
        !memory_.ContainsMappedRange(payload, requested)) {
      return false;
    }
    std::uint32_t header = requested;
    if (prefix_header_gap != 0) {
      if (!memory_.ContainsMappedRange(payload - 8u, 4)) {
        return false;
      }
      header |= 0x80000000u;
      Write32(payload - 8u, prefix_header_gap);
    }
    if (suffix_gap != 0) {
      const std::uint32_t trailer = (payload + requested + 3u) & ~3u;
      if (!memory_.ContainsMappedRange(trailer, 4)) {
        return false;
      }
      header |= 0x40000000u;
      Write32(trailer, suffix_gap);
    }
    Write32(payload - 4u, header);
    return true;
  };
  const auto StrikersFastAllocate = [&](std::uint32_t heap, std::uint32_t requested,
                                        std::uint32_t alignment,
                                        bool high) -> std::uint32_t {
    if (!memory_.ContainsMappedRange(heap, 4)) {
      return 0;
    }
    requested = std::max<std::uint32_t>(requested, 0x0Cu);
    alignment = std::max<std::uint32_t>(alignment, 4u);
    const std::uint32_t rounded = (requested + 3u) & ~3u;
    const std::uint32_t alignment_mask = ~(alignment - 1u);
    const auto OverlapsLiveStack = [&](std::uint32_t begin, std::uint32_t size) {
      if (size == 0) {
        return false;
      }
      const std::uint64_t stack = state.gpr[1];
      const std::uint64_t stack_low = stack > 0x10000u ? stack - 0x10000u : 0;
      const std::uint64_t stack_high = stack + 0x10000u;
      const std::uint64_t end = static_cast<std::uint64_t>(begin) + size;
      return static_cast<std::uint64_t>(begin) < stack_high && end > stack_low;
    };
    std::uint32_t list_head = 0;
    std::uint32_t start = 0;
    try {
      list_head = Read32(heap);
      if (list_head == 0 || !memory_.ContainsMappedRange(list_head, 12)) {
        return 0;
      }
      start = high ? list_head : Read32(list_head);
      if (start == 0 || !memory_.ContainsMappedRange(start, 12)) {
        return 0;
      }
    } catch (const std::exception&) {
      return 0;
    }

    std::set<std::uint32_t> visited;
    std::uint32_t block = start;
    for (std::uint32_t nodes = 0; nodes < 262144; ++nodes) {
      if (!memory_.ContainsMappedRange(block, 12)) {
        return 0;
      }
      if (!visited.insert(block).second) {
        return 0;
      }
      std::uint32_t size = 0;
      std::uint32_t next = 0;
      std::uint32_t previous = 0;
      try {
        next = Read32(block);
        previous = Read32(block + 4u);
        size = Read32(block + 8u);
        if (next == 0 || previous == 0 ||
            !memory_.ContainsMappedRange(next, 12) ||
            !memory_.ContainsMappedRange(previous, 12) ||
            Read32(next + 4u) != block ||
            Read32(previous) != block) {
          return 0;
        }
      } catch (const std::exception&) {
        return 0;
      }
      if (size < 0x0Cu) {
        return 0;
      }
      if (high) {
        if (size > rounded) {
          const std::uint32_t end = block + size;
          const std::uint32_t payload = (end - rounded) & alignment_mask;
          const std::uint32_t consumed = end - payload + 4u;
          if (consumed <= size) {
            if (OverlapsLiveStack(payload - 4u, consumed)) {
              return 0;
            }
            const std::uint32_t remaining = size - consumed;
            std::uint32_t prefix_header_gap = 0;
            if (remaining > 0x0Cu) {
              Write32(block + 8u, remaining);
            } else {
              prefix_header_gap = remaining;
              if (!StrikersRemoveFreeBlock(heap, block)) {
                return 0;
              }
            }
            const std::uint32_t suffix_gap = consumed - rounded - 4u;
            if (!StrikersWriteAllocationHeader(payload, requested,
                                               prefix_header_gap, suffix_gap)) {
              return 0;
            }
            if (strikers_fast_alloc_count < 24) {
              Log("completed Strikers fast allocator HLE high heap=" + Hex(heap) +
                  " size=" + Hex(requested) + " align=" + Hex(alignment) +
                  " ptr=" + Hex(payload));
            }
            ++strikers_fast_alloc_count;
            return payload;
          }
        }
      } else {
        if (size > rounded) {
          const std::uint32_t payload = (block + alignment + 3u) & alignment_mask;
          const std::uint32_t front_padding = payload - block;
          const std::uint32_t consumed = front_padding + rounded;
          if (consumed <= size) {
            if (OverlapsLiveStack(payload, rounded)) {
              return 0;
            }
            if (!StrikersRemoveFreeBlock(heap, block)) {
              return 0;
            }
            std::uint32_t allocated_span = size;
            const std::uint32_t tail_size = size - consumed;
            if (tail_size > 0x0Cu) {
              const std::uint32_t tail = block + consumed;
              Write32(tail + 8u, tail_size);
              if (Read32(heap) == 0 || block == start) {
                if (!StrikersAddFrontFreeBlock(heap, tail)) {
                  return 0;
                }
              } else if (!StrikersInsertFreeBlockAfter(heap, previous, tail)) {
                return 0;
              }
              allocated_span = consumed;
              Write32(block + 8u, allocated_span);
            }
            const std::uint32_t prefix_header_gap =
                front_padding > 4u ? front_padding - 4u : 0;
            const std::uint32_t suffix_gap = allocated_span - consumed;
            if (!StrikersWriteAllocationHeader(payload, requested,
                                               prefix_header_gap, suffix_gap)) {
              return 0;
            }
            if (strikers_fast_alloc_count < 24) {
              Log("completed Strikers fast allocator HLE low heap=" + Hex(heap) +
                  " size=" + Hex(requested) + " align=" + Hex(alignment) +
                  " ptr=" + Hex(payload));
            }
            ++strikers_fast_alloc_count;
            return payload;
          }
        }
      }
      block = next;
      if (block == start) {
        return 0;
      }
    }
    return 0;
  };
  const auto StrikersFastFree = [&](std::uint32_t heap, std::uint32_t payload) -> bool {
    if (payload == 0) {
      return true;
    }
    if (!memory_.ContainsMappedRange(heap, 4) ||
        !memory_.ContainsMappedRange(payload - 4u, 4)) {
      return false;
    }
    std::uint32_t block = payload - 4u;
    const std::uint32_t header = Read32(block);
    const std::uint32_t requested = header & 0x3FFFFFFFu;
    if (requested < 0x0Cu || requested > 0x10000000u) {
      return false;
    }
    std::uint32_t size = (requested + 3u) & ~3u;
    if ((header & 0x40000000u) != 0) {
      const std::uint32_t trailer = payload + size;
      if (!memory_.ContainsMappedRange(trailer, 4)) {
        return false;
      }
      size += Read32(trailer);
    }
    size += 4u;
    if ((header & 0x80000000u) != 0) {
      if (!memory_.ContainsMappedRange(block - 4u, 4)) {
        return false;
      }
      const std::uint32_t prefix_gap = Read32(block - 4u);
      if (prefix_gap > 0x10000000u || prefix_gap > block) {
        return false;
      }
      block -= prefix_gap;
      size += prefix_gap;
    }
    if (size < 0x0Cu || !memory_.ContainsMappedRange(block, size)) {
      return false;
    }
    Write32(block + 8u, size);
    const std::uint32_t list_head = Read32(heap);
    if (list_head == 0) {
      if (!StrikersAddFrontFreeBlock(heap, block)) {
        return false;
      }
    } else {
      if (!memory_.ContainsMappedRange(list_head, 12)) {
        return false;
      }
      const std::uint32_t first = Read32(list_head);
      if (first == 0 || !memory_.ContainsMappedRange(first, 12)) {
        return false;
      }
      if (first > block) {
        if (!StrikersAddFrontFreeBlock(heap, block)) {
          return false;
        }
      } else {
        std::uint32_t cursor = Read32(first);
        for (std::uint32_t nodes = 0; nodes < 262144 && cursor != first; ++nodes) {
          if (!memory_.ContainsMappedRange(cursor, 12)) {
            return false;
          }
          if (cursor > block) {
            break;
          }
          cursor = Read32(cursor);
        }
        if (!memory_.ContainsMappedRange(cursor, 12)) {
          return false;
        }
        const std::uint32_t previous = Read32(cursor + 4u);
        if (!StrikersInsertFreeBlockAfter(heap, previous, block)) {
          return false;
        }
      }
    }
    std::uint32_t next = Read32(block);
    if (next > block && memory_.ContainsMappedRange(next, 12) &&
        block + Read32(block + 8u) == next) {
      Write32(block + 8u, Read32(block + 8u) + Read32(next + 8u));
      if (!StrikersRemoveFreeBlock(heap, next)) {
        return false;
      }
    }
    std::uint32_t previous = Read32(block + 4u);
    if (previous < block && memory_.ContainsMappedRange(previous, 12) &&
        previous + Read32(previous + 8u) == block) {
      Write32(previous + 8u, Read32(previous + 8u) + Read32(block + 8u));
      if (!StrikersRemoveFreeBlock(heap, block)) {
        return false;
      }
    }
    if (strikers_fast_free_count < 24) {
      Log("completed Strikers fast free HLE heap=" + Hex(heap) +
          " ptr=" + Hex(payload) + " block=" + Hex(block));
    }
    ++strikers_fast_free_count;
    return true;
  };
  const auto StrikersAllocationHeaderLooksValid =
      [&](std::uint32_t payload, std::uint32_t* header_out) {
        if (header_out != nullptr) {
          *header_out = 0;
        }
        if (payload == 0) {
          return true;
        }
        if (payload < 4u || !LooksLikeStrikersDataPointer(payload - 4u, 4u)) {
          return false;
        }
        const std::uint32_t header = Read32(payload - 4u);
        if (header_out != nullptr) {
          *header_out = header;
        }
        const std::uint32_t requested = header & 0x3FFFFFFFu;
        if (requested < 0x0Cu || requested > 0x10000000u) {
          return false;
        }
        std::uint32_t size = (requested + 3u) & ~3u;
        if ((header & 0x40000000u) != 0) {
          if (size > 0x10000000u || payload + size < payload ||
              !LooksLikeStrikersDataPointer(payload + size, 4u)) {
            return false;
          }
          const std::uint32_t suffix_gap = Read32(payload + size);
          if (suffix_gap > 0x10000000u || size + suffix_gap < size) {
            return false;
          }
          size += suffix_gap;
        }
        if ((header & 0x80000000u) != 0) {
          if (payload < 8u || !LooksLikeStrikersDataPointer(payload - 8u, 4u)) {
            return false;
          }
          const std::uint32_t prefix_gap = Read32(payload - 8u);
          if (prefix_gap > 0x10000000u) {
            return false;
          }
        }
        return size <= 0x10000000u && memory_.ContainsMappedRange(payload, size);
      };
  const auto StrikersFreeListLooksCircular = [&](std::uint32_t heap) -> bool {
    if (!memory_.ContainsMappedRange(heap, 4)) {
      return false;
    }
    std::uint32_t head = 0;
    try {
      head = Read32(heap);
    } catch (const std::exception&) {
      return false;
    }
    if (head == 0) {
      return true;
    }
    if (!memory_.ContainsMappedRange(head, 12)) {
      return false;
    }
    std::set<std::uint32_t> visited;
    std::uint32_t block = head;
    for (std::uint32_t nodes = 0; nodes < 4096; ++nodes) {
      if (!memory_.ContainsMappedRange(block, 12) || !visited.insert(block).second) {
        return false;
      }
      std::uint32_t next = 0;
      std::uint32_t previous = 0;
      try {
        next = Read32(block);
        previous = Read32(block + 4u);
      } catch (const std::exception&) {
        return false;
      }
      if (next == 0 || previous == 0 ||
          !memory_.ContainsMappedRange(next, 12) ||
          !memory_.ContainsMappedRange(previous, 12)) {
        return false;
      }
      if (Read32(next + 4u) != block || Read32(previous) != block) {
        return false;
      }
      block = next;
      if (block == head) {
        return true;
      }
    }
    return false;
  };
  const auto ServeStrikersOverflowAllocation = [&](std::uint32_t requested,
                                                   std::uint32_t alignment) -> std::uint32_t {
    requested = std::max<std::uint32_t>(requested, 0x0Cu);
    alignment = std::max<std::uint32_t>(alignment, 4u);
    const std::uint32_t mask = alignment - 1u;
    for (std::size_t i = 0; i < strikers_overflow_free_blocks.size(); ++i) {
      const StrikersOverflowFreeBlock block = strikers_overflow_free_blocks[i];
      if (block.size < requested || (block.payload & mask) != 0 ||
          !memory_.ContainsMappedRange(block.payload, requested) ||
          !memory_.ContainsMappedRange(block.payload - 4u, 4)) {
        continue;
      }
      strikers_overflow_free_blocks[i] = strikers_overflow_free_blocks.back();
      strikers_overflow_free_blocks.pop_back();
      Write32(block.payload - 4u, block.size);
      memory_.Fill(block.payload, 0, requested);
      if (strikers_overflow_alloc_count < 16) {
        Log("reused Strikers overflow allocation size=" + Hex(requested) +
            " block_size=" + Hex(block.size) + " align=" + Hex(alignment) +
            " ptr=" + Hex(block.payload));
      }
      ++strikers_overflow_alloc_count;
      return block.payload;
    }
    std::uint32_t payload = (strikers_overflow_alloc_cursor + 4u + mask) & ~mask;
    if (!memory_.ContainsMappedRange(payload, requested) ||
        !memory_.ContainsMappedRange(payload - 4u, 4)) {
      return 0;
    }
    Write32(payload - 4u, requested);
    memory_.Fill(payload, 0, requested);
    strikers_overflow_alloc_cursor = payload + requested;
    if (strikers_overflow_alloc_count < 16) {
      Log("served Strikers overflow allocation size=" + Hex(requested) +
          " align=" + Hex(alignment) + " ptr=" + Hex(payload));
    }
    ++strikers_overflow_alloc_count;
    return payload;
  };
  const auto LogStrikersSceneUpdateProbe = [&](const char* phase,
                                               std::uint32_t& log_count) {
    if (!diagnostic_events || log_count >= 96u) {
      return;
    }
    const std::uint32_t node = state.gpr[30];
    std::ostringstream out;
    out << "observed Strikers scene update " << phase
        << " pc=" << Hex(state.pc)
        << " node=" << Hex(node)
        << " manager=" << Hex(state.gpr[31])
        << " lr=" << Hex(state.lr)
        << " instructions=" << state.instructions;
    if (memory_.ContainsMappedRange(node + 8u, 4u)) {
      const std::uint32_t scene = Read32(node + 8u);
      out << " scene=" << Hex(scene);
      if (memory_.ContainsMappedRange(scene, 0x1Cu)) {
        const std::uint32_t vtable = Read32(scene);
        const std::uint32_t handler = Read32(scene + 0x18u);
        out << " vtable=" << Hex(vtable)
            << " handler=" << Hex(handler);
        if (memory_.ContainsMappedRange(vtable + 0x0Cu, 4u)) {
          out << " update=" << Hex(Read32(vtable + 0x0Cu));
        }
        if (memory_.ContainsMappedRange(scene + 8u, 1u)) {
          out << " scene_visible=" << Hex(Read8(scene + 8u));
        }
        if (memory_.ContainsMappedRange(handler + 8u, 1u)) {
          out << " handler_enabled=" << Hex(Read8(handler + 8u));
        }
        if (memory_.ContainsMappedRange(handler, 0x18u)) {
          out << " handler_vtable=" << Hex(Read32(handler))
              << " handler_scene=" << Hex(Read32(handler + 0x10u))
              << " handler_name=" << Hex(Read32(handler + 0x14u));
        }
      } else {
        out << " scene_unmapped";
      }
    } else {
      out << " node_unmapped";
    }
    Log(out.str());
	    ++log_count;
	  };
  const auto LogStrikersSceneRenderProbe = [&](const char* phase,
                                               std::uint32_t scene,
                                               std::uint32_t& log_count) {
    if (!diagnostic_events || log_count >= 96u) {
      return;
    }
    std::ostringstream out;
    out << "observed Strikers scene render " << phase
        << " pc=" << Hex(state.pc)
        << " scene=" << Hex(scene)
        << " manager=" << Hex(state.gpr[31])
        << " lr=" << Hex(state.lr)
        << " instructions=" << state.instructions;
    if (memory_.ContainsMappedRange(scene, 0x1Cu)) {
      const std::uint32_t vtable = Read32(scene);
      const std::uint32_t fe_scene = Read32(scene + 0x18u);
      out << " vtable=" << Hex(vtable)
          << " scene_visible=" << Hex(Read8(scene + 8u))
          << " fe_scene=" << Hex(fe_scene);
      if (memory_.ContainsMappedRange(fe_scene + 8u, 1u)) {
        out << " fe_scene_visible=" << Hex(Read8(fe_scene + 8u));
      }
      if (memory_.ContainsMappedRange(fe_scene, 0x10u)) {
        const std::uint32_t package = Read32(fe_scene);
        out << " fe_package=" << Hex(package);
        if (memory_.ContainsMappedRange(package + 4u, 4u)) {
          const std::uint32_t presentation = Read32(package + 4u);
          out << " presentation=" << Hex(presentation);
          if (memory_.ContainsMappedRange(presentation + 8u, 4u)) {
            out << " presentation_word0=" << Hex(Read32(presentation))
                << " presentation_root=" << Hex(Read32(presentation + 4u));
          }
        }
      }
    } else {
      out << " scene_unmapped";
    }
    Log(out.str());
    ++log_count;
  };
  const auto LogStrikersAfterMenuPc = [&](const char* phase,
                                          std::uint32_t& log_count) {
    if (!diagnostic_events || strikers_main_menu_scene_created_count == 0u ||
        log_count >= 96u) {
      return;
    }
    std::ostringstream out;
    out << "observed Strikers after-menu " << phase
        << " pc=" << Hex(state.pc)
        << " lr=" << Hex(state.lr)
        << " instructions=" << state.instructions
        << " r3=" << Hex(state.gpr[3])
        << " r4=" << Hex(state.gpr[4])
        << " r5=" << Hex(state.gpr[5]);
    if (memory_.ContainsMappedRange(state.gpr[3], 0x20u)) {
      out << " r3_word0=" << Hex(Read32(state.gpr[3]))
          << " r3_word4=" << Hex(Read32(state.gpr[3] + 4u))
          << " r3_byte8=" << Hex(Read8(state.gpr[3] + 8u));
      if (memory_.ContainsMappedRange(state.gpr[3] + 0x80u, 4u)) {
        out << " r3_libref=" << Hex(Read32(state.gpr[3] + 0x0Cu))
            << " r3_word6c=" << Hex(Read32(state.gpr[3] + 0x6Cu))
            << " r3_type=" << Hex(Read32(state.gpr[3] + 0x78u))
            << " r3_visible=" << Hex(Read8(state.gpr[3] + 0x7Eu));
      }
    }
    if (memory_.ContainsMappedRange(state.gpr[5], 0x10u)) {
      out << " r5_word0=" << Hex(Read32(state.gpr[5]))
          << " r5_word4=" << Hex(Read32(state.gpr[5] + 4u))
          << " r5_word8=" << Hex(Read32(state.gpr[5] + 8u))
          << " r5_wordc=" << Hex(Read32(state.gpr[5] + 0x0Cu));
    }
    Log(out.str());
    ++log_count;
  };
  const auto LogStrikersImageRenderStep = [&](const char* phase,
                                              std::uint32_t& log_count) {
    if (!diagnostic_events || strikers_main_menu_scene_created_count == 0u ||
        log_count >= 128u) {
      return;
    }
    const std::uint32_t image = state.gpr[26];
    std::ostringstream out;
    out << "observed Strikers after-menu image-render " << phase
        << " pc=" << Hex(state.pc)
        << " lr=" << Hex(state.lr)
        << " instructions=" << state.instructions
        << " image=" << Hex(image)
        << " r3=" << Hex(state.gpr[3])
        << " r6=" << Hex(state.gpr[6])
        << " r29=" << Hex(state.gpr[29])
        << " r30=" << Hex(state.gpr[30])
        << " r31=" << Hex(state.gpr[31]);
    if (memory_.ContainsMappedRange(image, 0x84u)) {
      const std::uint32_t libref = Read32(image + 0x0Cu);
      out << " word0=" << Hex(Read32(image))
          << " word4=" << Hex(Read32(image + 4u))
          << " libref=" << Hex(libref)
          << " word6c=" << Hex(Read32(image + 0x6Cu))
          << " type=" << Hex(Read32(image + 0x78u))
          << " visible=" << Hex(Read8(image + 0x7Eu));
      if (memory_.ContainsMappedRange(libref + 0x6Cu, 4u)) {
        const std::uint32_t resource = Read32(libref + 0x68u);
        out << " lib_word0=" << Hex(Read32(libref))
            << " lib_resource=" << Hex(resource);
        if (memory_.ContainsMappedRange(resource + 0x18u, 4u)) {
          out << " resource_word0=" << Hex(Read32(resource))
              << " resource_word4=" << Hex(Read32(resource + 4u))
              << " resource_type=" << Hex(Read32(resource + 8u))
              << " resource_hash=" << Hex(Read32(resource + 0x0Cu))
              << " resource_ready=" << Hex(Read8(resource + 0x10u))
              << " resource_handle=" << Hex(Read32(resource + 0x14u));
        }
      }
    }
    if (memory_.ContainsMappedRange(state.gpr[6] + 0x18u, 4u)) {
      out << " r6_word0=" << Hex(Read32(state.gpr[6]))
          << " r6_word4=" << Hex(Read32(state.gpr[6] + 4u))
          << " r6_type=" << Hex(Read32(state.gpr[6] + 8u))
          << " r6_hash=" << Hex(Read32(state.gpr[6] + 0x0Cu))
          << " r6_ready=" << Hex(Read8(state.gpr[6] + 0x10u))
          << " r6_handle=" << Hex(Read32(state.gpr[6] + 0x14u));
    }
    Log(out.str());
    ++log_count;
  };
  const auto AppendStrikersFeResource = [&](std::ostringstream& out,
                                            const char* label,
                                            std::uint32_t resource) {
    out << " " << label << "=" << Hex(resource);
    if (!memory_.ContainsMappedRange(resource + 0x18u, 4u)) {
      out << "_unmapped";
      return;
    }
    out << " " << label << "_word0=" << Hex(Read32(resource))
        << " " << label << "_word4=" << Hex(Read32(resource + 4u))
        << " " << label << "_type=" << Hex(Read32(resource + 8u))
        << " " << label << "_hash=" << Hex(Read32(resource + 0x0Cu))
        << " " << label << "_ready=" << Hex(Read8(resource + 0x10u))
        << " " << label << "_handle=" << Hex(Read32(resource + 0x14u))
        << " " << label << "_word18=" << Hex(Read32(resource + 0x18u));
  };
  const auto StrikersFeResourceQueueNeedsPump = [&]() {
    constexpr std::uint32_t kQueueHead = 0x80343610u;
    constexpr std::uint32_t kPendingResource = 0x80374434u;
    if (memory_.ContainsMappedRange(kQueueHead, 4u) && Read32(kQueueHead) != 0) {
      return true;
    }
    if (!memory_.ContainsMappedRange(kPendingResource, 4u)) {
      return false;
    }
    const std::uint32_t pending = Read32(kPendingResource);
    return pending != 0 && memory_.ContainsMappedRange(pending + 0x10u, 1u) &&
           Read8(pending + 0x10u) != 0;
  };
  const auto LogStrikersSceneQueueProbe = [&](const char* phase,
                                              std::uint32_t entry,
                                              std::uint32_t handler) {
    if (!diagnostic_events || strikers_scene_queue_log_count >= 128u) {
      return;
    }
    std::ostringstream out;
    out << "observed Strikers scene queue " << phase
        << " pc=" << Hex(state.pc)
        << " entry=" << Hex(entry)
        << " handler=" << Hex(handler)
        << " lr=" << Hex(state.lr)
        << " instructions=" << state.instructions;
    if (memory_.ContainsMappedRange(entry, 0x0Cu)) {
      out << " op=" << Hex(Read8(entry))
          << " entry_handler=" << Hex(Read32(entry + 4u));
      bool name_ok = false;
      const std::string name = ReadGuestCString(entry + 8u, 0x40u, name_ok);
      if (name_ok && !name.empty()) {
        out << " name=\"" << name.substr(0, 64) << "\"";
      }
    }
    if (memory_.ContainsMappedRange(handler, 0x1Cu)) {
      out << " handler_type=" << Hex(Read32(handler + 4u))
          << " handler_enabled=" << Hex(Read8(handler + 8u))
          << " scene=" << Hex(Read32(handler + 0x18u));
      const std::uint32_t scene = Read32(handler + 0x18u);
      if (memory_.ContainsMappedRange(scene, 4u)) {
        out << " scene_vtable=" << Hex(Read32(scene));
      }
    }
    Log(out.str());
    ++strikers_scene_queue_log_count;
  };
  const auto RepairStrikersFeInputLockAfterNoCard =
      [&](std::uint32_t main_menu_handler, std::uint32_t save_load_handler) -> bool {
    if (state.gpr[13] == 0 ||
        !memory_.ContainsMappedRange(state.gpr[13] - 0x4BE8u, 4u)) {
      return false;
    }
    const std::uint32_t fe_input = Read32(state.gpr[13] - 0x4BE8u);
    if (!memory_.ContainsMappedRange(fe_input, 0x2Cu)) {
      return false;
    }

    const std::uint32_t raw_lock_count = Read32(fe_input + 0x20u);
    const std::uint32_t lock_count = std::min<std::uint32_t>(raw_lock_count, 4u);
    std::array<std::pair<std::uint32_t, std::uint32_t>, 4> kept_locks{};
    std::uint32_t kept_count = 0;
    bool removed_save_lock = false;
    for (std::uint32_t index = 0; index < lock_count; ++index) {
      const std::uint32_t slot = fe_input + index * 8u;
      const std::uint32_t handler = Read32(slot);
      const std::uint32_t priority = Read32(slot + 4u);
      if (handler == save_load_handler) {
        removed_save_lock = true;
        continue;
      }
      if (kept_count < kept_locks.size()) {
        kept_locks[kept_count++] = {handler, priority};
      }
    }

    const std::uint32_t top_handler =
        lock_count != 0 ? Read32(fe_input + (lock_count - 1u) * 8u) : 0;
    const bool stale_modal_lock =
        lock_count != 0 && top_handler != 0 && top_handler != main_menu_handler;
    if (!removed_save_lock && !stale_modal_lock && raw_lock_count <= 4u) {
      Write8(fe_input + 0x24u, 1);
      Write8(fe_input + 0x25u, 1);
      Write8(fe_input + 0x26u, 1);
      Write8(fe_input + 0x27u, 1);
      if (lock_count == 0 ||
          (lock_count != 0 && top_handler == main_menu_handler)) {
        Write8(fe_input + 0x28u, 1);
      }
      return false;
    }
    if (stale_modal_lock || raw_lock_count > 4u) {
      removed_save_lock = true;
      kept_count = 0;
    }

    for (std::uint32_t index = 0; index < 4u; ++index) {
      const std::uint32_t slot = fe_input + index * 8u;
      if (index < kept_count) {
        Write32(slot, kept_locks[index].first);
        Write32(slot + 4u, kept_locks[index].second);
      } else {
        Write32(slot, 0);
        Write32(slot + 4u, 0xFFFFFFFFu);
      }
    }
    Write32(fe_input + 0x20u, kept_count);
    Write8(fe_input + 0x24u, 1);
    Write8(fe_input + 0x25u, 1);
    Write8(fe_input + 0x26u, 1);
    Write8(fe_input + 0x27u, 1);
    if (kept_count == 0 || kept_locks[kept_count - 1u].first == main_menu_handler) {
      Write8(fe_input + 0x28u, 1);
    }

    if (strikers_fe_input_lock_repair_hle_count < 8u) {
      Log("repaired Strikers no-card FEInput lock"
          " object=" + Hex(fe_input) +
          " old_count=" + Hex(raw_lock_count) +
          " new_count=" + Hex(kept_count) +
          " old_top=" + Hex(top_handler) +
          " main_handler=" + Hex(main_menu_handler) +
          " save_handler=" + Hex(save_load_handler) +
          " active=" + Hex(Read8(fe_input + 0x28u)));
    }
    ++strikers_fe_input_lock_repair_hle_count;
    return true;
  };
  const auto ActivateStrikersMainMenuAfterNoCard = [&]() -> bool {
    if (strikers_nocard_continue_hle_count == 0 ||
        strikers_nocard_menu_activation_hle_count >= 8u) {
      return false;
    }
    try {
      const std::uint32_t manager_slot = state.gpr[13] - 0x4BF0u;
      if (!memory_.ContainsMappedRange(manager_slot, 4u)) {
        return false;
      }
      const std::uint32_t manager = Read32(manager_slot);
      if (!memory_.ContainsMappedRange(manager + 0x1Cu, 4u)) {
        return false;
      }
      const std::uint32_t start = Read32(manager + 0x18u);
      if (!memory_.ContainsMappedRange(start, 0x0Cu)) {
        return false;
      }

      std::uint32_t main_menu_handler = 0;
      std::uint32_t main_menu_scene = 0;
      std::uint32_t background_handler = 0;
      std::uint32_t background_scene = 0;
      std::uint32_t save_load_handler = 0;
      std::uint32_t save_load_scene = 0;

      std::set<std::uint32_t> visited;
      std::uint32_t node = start;
      for (std::uint32_t count = 0; count < 64u; ++count) {
        if (!memory_.ContainsMappedRange(node, 0x0Cu) || !visited.insert(node).second) {
          break;
        }
        const std::uint32_t scene = Read32(node + 8u);
        if (memory_.ContainsMappedRange(scene, 0x1Cu)) {
          const std::uint32_t vtable = Read32(scene);
          const std::uint32_t handler = Read32(scene + 0x18u);
          if (memory_.ContainsMappedRange(handler + 8u, 1u)) {
            if (vtable == 0x802AA230u) {
              main_menu_handler = handler;
              main_menu_scene = scene;
            } else if (vtable == 0x802AA140u && background_handler == 0) {
              background_handler = handler;
              background_scene = scene;
            } else if (vtable == 0x802AA630u && Read8(handler + 8u) != 0) {
              save_load_handler = handler;
              save_load_scene = scene;
            }
          }
        }
        const std::uint32_t next = Read32(node);
        if (next == start || next == 0) {
          break;
        }
        node = next;
      }

      if (main_menu_handler == 0 || save_load_handler == 0 ||
          !memory_.ContainsMappedRange(main_menu_handler + 8u, 1u) ||
          !memory_.ContainsMappedRange(save_load_handler + 8u, 1u) ||
          !memory_.ContainsMappedRange(main_menu_scene + 8u, 1u) ||
          !memory_.ContainsMappedRange(save_load_scene + 8u, 1u)) {
        return false;
      }

      const std::uint8_t main_menu_enabled = Read8(main_menu_handler + 8u);
      const std::uint8_t save_load_enabled = Read8(save_load_handler + 8u);
      if (main_menu_enabled != 0 && save_load_enabled == 0) {
        return false;
      }

      Write8(save_load_handler + 8u, 0);
      Write8(save_load_scene + 8u, 0);
      Write8(main_menu_handler + 8u, 1);
      Write8(main_menu_scene + 8u, 1);
      if (background_handler != 0 && memory_.ContainsMappedRange(background_handler + 8u, 1u)) {
        Write8(background_handler + 8u, 1);
      }
      if (background_scene != 0 && memory_.ContainsMappedRange(background_scene + 8u, 1u)) {
        Write8(background_scene + 8u, 1);
      }
      const bool repaired_input_lock =
          RepairStrikersFeInputLockAfterNoCard(main_menu_handler, save_load_handler);

      if (strikers_nocard_menu_activation_hle_count < 8u) {
        std::ostringstream out;
        out << "completed headless Strikers no-card menu activation HLE"
            << " manager=" << Hex(manager)
            << " main_scene=" << Hex(main_menu_scene)
            << " main_handler=" << Hex(main_menu_handler)
            << " save_scene=" << Hex(save_load_scene)
            << " save_handler=" << Hex(save_load_handler)
            << " input_lock_repaired=" << Hex(repaired_input_lock ? 1u : 0u);
        if (background_handler != 0) {
          out << " background_scene=" << Hex(background_scene)
              << " background_handler=" << Hex(background_handler);
        }
        Log(out.str());
      }
      ++strikers_nocard_menu_activation_hle_count;
      return true;
    } catch (const std::exception&) {
      return false;
    }
  };
  const auto TryHleStrikersAreAllScenesValidAfterNoCard = [&]() -> bool {
    if (!is_strikers_image || state.pc != 0x8020DEB4u ||
        strikers_nocard_menu_activation_hle_count == 0) {
      return false;
    }
    const std::uint32_t manager = state.gpr[3];
    if (!memory_.ContainsMappedRange(manager + 0x1Cu, 4u)) {
      return false;
    }
    const std::uint32_t list = Read32(manager + 0x18u);
    if (!memory_.ContainsMappedRange(list, 0x0Cu)) {
      return false;
    }

    const std::uint32_t queue_head_address = 0x80343660u;
    const std::uint32_t queue_head =
        memory_.ContainsMappedRange(queue_head_address, 4u) ? Read32(queue_head_address) : 0u;
    std::uint32_t node = Read32(list);
    bool saw_enabled_scene = false;
    bool enabled_scenes_ready = true;
    bool saw_disabled_blocker = false;
    bool saw_main_menu = false;
    bool saw_background = false;
    bool malformed_list = false;
    std::ostringstream detail;

    std::set<std::uint32_t> visited;
    for (std::uint32_t count = 0; node != 0 && count < 64u; ++count) {
      if (!memory_.ContainsMappedRange(node, 0x0Cu) || !visited.insert(node).second) {
        malformed_list = true;
        break;
      }
      const std::uint32_t scene = Read32(node + 8u);
      if (!memory_.ContainsMappedRange(scene + 0x1Cu, 4u)) {
        malformed_list = true;
        break;
      }
      const std::uint32_t vtable = Read32(scene);
      const std::uint32_t fe_scene = Read32(scene + 0x18u);
      if (!memory_.ContainsMappedRange(scene + 8u, 1u) ||
          !memory_.ContainsMappedRange(fe_scene + 8u, 1u)) {
        malformed_list = true;
        break;
      }
      const std::uint8_t scene_visible = Read8(scene + 8u);
      const std::uint8_t fe_scene_visible = Read8(fe_scene + 8u);
      const bool scene_enabled = scene_visible != 0;
      if (scene_enabled) {
        saw_enabled_scene = true;
        if (fe_scene_visible == 0) {
          enabled_scenes_ready = false;
        }
        saw_main_menu = saw_main_menu || (vtable == 0x802AA230u && fe_scene_visible != 0);
        saw_background = saw_background || (vtable == 0x802AA140u && fe_scene_visible != 0);
      } else if (fe_scene_visible == 0) {
        saw_disabled_blocker = true;
      }
      if (strikers_scene_valid_log_count < 16u && count < 8u) {
        detail << " node" << count << "=" << Hex(node)
               << "/scene=" << Hex(scene)
               << "/vt=" << Hex(vtable)
               << "/scene_visible=" << Hex(scene_visible)
               << "/fe=" << Hex(fe_scene)
               << "/fe_visible=" << Hex(fe_scene_visible);
      }
      if (node == list) {
        break;
      }
      node = Read32(node);
    }

    const bool can_override = !malformed_list && queue_head == 0 && saw_main_menu &&
                              saw_enabled_scene && enabled_scenes_ready &&
                              saw_disabled_blocker;
    if (strikers_scene_valid_log_count < 16u) {
      std::ostringstream out;
      out << "observed Strikers scene readiness"
          << " manager=" << Hex(manager)
          << " list=" << Hex(list)
          << " queue_head=" << Hex(queue_head)
          << " saw_main=" << (saw_main_menu ? 1 : 0)
          << " saw_background=" << (saw_background ? 1 : 0)
          << " enabled_ready=" << (enabled_scenes_ready ? 1 : 0)
          << " disabled_blocker=" << (saw_disabled_blocker ? 1 : 0)
          << " malformed=" << (malformed_list ? 1 : 0)
          << " override=" << (can_override ? 1 : 0)
          << detail.str();
      Log(out.str());
      ++strikers_scene_valid_log_count;
    }
    if (!can_override) {
      return false;
    }

    state.gpr[3] = 1;
    NoteBranch(state.pc, state.lr & ~3u, "hle-strikers-scene-valid-after-nocard");
    state.pc = state.lr & ~3u;
    ++strikers_scene_valid_hle_count;
    return true;
  };

  ExecutionResult result;
  for (; state.instructions < max_instructions; ++state.instructions) {
    if (state.pc == kHleCallbackReturnPc) {
      if (hle_return_stack.empty()) {
        result.ok = false;
        result.stopped = true;
        result.reason = "HLE callback returned without a saved guest continuation" +
                        RegisterSummary(state) + BranchSummary(branch_trace);
        break;
      }
      const HleReturn hle_return = hle_return_stack.back();
      hle_return_stack.pop_back();
      NoteBranch(state.pc, hle_return.pc, "hle-callback-return");
      if (hle_return.restore_state) {
        const std::uint64_t instructions = state.instructions;
        const std::uint32_t opcode = state.opcode;
        state = hle_return.state;
        state.instructions = instructions;
        state.opcode = opcode;
      } else {
        state.gpr[3] = hle_return.r3;
        state.gpr[4] = hle_return.r4;
        state.pc = hle_return.pc;
      }
      continue;
    }
    const bool callback_safe_point =
        state.pc == 0x802593A0u || state.pc == 0x80259148u || state.pc == 0x8025DF30u ||
        state.pc == 0x8028204Cu || state.pc == 0x80281DB0u || state.pc == 0x80259294u ||
        state.pc == 0x80259A48u;
    if (!pending_callbacks.empty() && callback_safe_point &&
        state.instructions >= pending_callbacks.front().fire_at) {
      const PendingCallback callback = pending_callbacks.front();
      pending_callbacks.pop_front();
      if (callback.target != 0 && memory_.ContainsMem1Range(callback.target, 4)) {
        PPCState resume_state = state;
        hle_return_stack.push_back(HleReturn{state.pc, 0, 0, true, resume_state});
        state.gpr[3] = callback.r3;
        state.gpr[4] = callback.r4;
        state.lr = kHleCallbackReturnPc;
        Log("dispatching native async callback " + Hex(callback.target) +
            " result=" + Hex(callback.r3) + " block=" + Hex(callback.r4));
        NoteBranch(state.pc, callback.target, "hle-async-callback");
        state.pc = callback.target;
        continue;
      }
    }
    if (kDeliverProcessorExternalInterrupts &&
        (state.msr & kPpcMsrExternalInterruptEnable) != 0 &&
        pi_interrupt_device != nullptr) {
      const std::uint32_t pending_interrupts =
          ReadPiRegister(kPiInterruptCauseRegister) &
          ReadPiRegister(kPiInterruptMaskRegister) &
          kPiExternallyDeliveredInterrupts;
      if (pending_interrupts != 0) {
        const std::uint32_t return_pc = state.pc;
        state.srr0 = return_pc;
        state.srr1 = state.msr & kPpcExceptionSavedMsrMask;
        state.msr &= ~kPpcExceptionClearMsrMask;
        state.pc = kPpcExternalInterruptVector;
        if (external_interrupt_delivery_count < 16) {
          Log("delivered native external interrupt pending=" + Hex(pending_interrupts) +
              " return=" + Hex(return_pc) +
              " vector=" + Hex(kPpcExternalInterruptVector));
        }
        ++external_interrupt_delivery_count;
        NoteBranch(return_pc, state.pc, "external-interrupt");
        continue;
      }
    }
    if (state.pc == 0) {
      result.ok = true;
      result.stopped = true;
      result.reason = "guest returned to address zero after " + Hex(last_executed_pc) +
                      RegisterSummary(state) + BranchSummary(branch_trace);
      break;
    }
    const std::uint32_t pc = state.pc;
    std::uint32_t word = 0;
    bool instruction_is_mem1 = false;
    if (const std::uint8_t* instruction_data = MappedPointer(pc, 4, &instruction_is_mem1);
        instruction_data == nullptr || !instruction_is_mem1) {
      result.ok = false;
      result.stopped = true;
      result.reason = "program counter left MEM1 at " + Hex(state.pc) + RegisterSummary(state);
      break;
    } else {
      word = ReadBe32Mapped(instruction_data);
    }

    last_executed_pc = pc;
    if (is_strikers_image && pc == 0x801B57ACu && state.gpr[13] != 0) {
      const std::uint32_t frame_buffer_size_address = state.gpr[13] - 0x50ACu;
      const std::uint32_t destination = state.gpr[3];
      if (memory_.ContainsMappedRange(frame_buffer_size_address, 4u)) {
        const std::uint32_t size = Read32(frame_buffer_size_address);
        if (size != 0 && (size & 3u) == 0 &&
            memory_.ContainsMappedRange(destination, size)) {
          for (std::uint32_t offset = 0; offset < size; offset += 4u) {
            Write32(destination + offset, 0x10801080u);
          }
          if (strikers_xfb_clear_hle_count < 12u) {
            Log("completed Strikers XFB clear HLE dest=" + Hex(destination) +
                " size=" + Hex(size));
          }
          ++strikers_xfb_clear_hle_count;
          NoteBranch(pc, state.lr & ~3u, "hle-strikers-xfb-clear");
          state.pc = state.lr & ~3u;
          continue;
        }
      }
    }
    const bool strikers_fe_resource_pump_site =
        is_strikers_image && (pc == 0x8020D86Cu || pc == 0x8020A2B8u);
    if (strikers_fe_resource_pump_site && strikers_fe_resource_pump_skip_pc == pc) {
      strikers_fe_resource_pump_skip_pc = 0;
    } else if (strikers_fe_resource_pump_site && StrikersFeResourceQueueNeedsPump()) {
      constexpr std::uint32_t kStrikersFeResourceQueueHead = 0x80343610u;
      constexpr std::uint32_t kStrikersFeResourcePending = 0x80374434u;
      PPCState resume_state = state;
      hle_return_stack.push_back(HleReturn{pc, 0, 0, true, resume_state});
      strikers_fe_resource_pump_skip_pc = pc;
      if (strikers_fe_resource_pump_log_count < 64u) {
        const std::uint32_t queue_head =
            memory_.ContainsMappedRange(kStrikersFeResourceQueueHead, 4u)
                ? Read32(kStrikersFeResourceQueueHead)
                : 0;
        const std::uint32_t pending =
            memory_.ContainsMappedRange(kStrikersFeResourcePending, 4u)
                ? Read32(kStrikersFeResourcePending)
                : 0;
        std::ostringstream out;
        out << "pumping Strikers FE resource manager"
            << " from=" << Hex(pc)
            << " queue_head=" << Hex(queue_head)
            << " pending=" << Hex(pending)
            << " instructions=" << state.instructions;
        if (pending != 0 && memory_.ContainsMappedRange(pending + 0x18u, 4u)) {
          AppendStrikersFeResource(out, "pending", pending);
        }
        Log(out.str());
      }
      ++strikers_fe_resource_pump_log_count;
      state.lr = kHleCallbackReturnPc;
      NoteBranch(pc, 0x8020BB40u, "hle-strikers-fe-resource-pump");
      state.pc = 0x8020BB40u;
      continue;
    }
    if (is_strikers_image && pc == 0x8020F058u &&
        strikers_nocard_menu_activation_hle_count != 0 &&
        memory_.ContainsMappedRange(state.gpr[3], 0x2Cu)) {
      const std::uint32_t raw_lock_count = Read32(state.gpr[3] + 0x20u);
      if (raw_lock_count == 0 || raw_lock_count > 4u) {
        for (std::uint32_t index = 0; index < 4u; ++index) {
          const std::uint32_t slot = state.gpr[3] + index * 8u;
          Write32(slot, 0);
          Write32(slot + 4u, 0xFFFFFFFFu);
        }
        Write32(state.gpr[3] + 0x20u, 0);
        Write8(state.gpr[3] + 0x24u, 1);
        Write8(state.gpr[3] + 0x25u, 1);
        Write8(state.gpr[3] + 0x26u, 1);
        Write8(state.gpr[3] + 0x27u, 1);
        Write8(state.gpr[3] + 0x28u, 1);
        if (strikers_fe_input_pop_guard_hle_count < 8u) {
          Log("guarded Strikers post-no-card FEInput pop"
              " object=" + Hex(state.gpr[3]) +
              " handler=" + Hex(state.gpr[4]) +
              " old_count=" + Hex(raw_lock_count) +
              " instructions=" + std::to_string(state.instructions));
        }
        ++strikers_fe_input_pop_guard_hle_count;
        NoteBranch(pc, state.lr & ~3u, "hle-strikers-feinput-pop-after-nocard");
        state.pc = state.lr & ~3u;
        continue;
      }
    }
    if (is_strikers_image && pc == 0x8020DEB4u && TryHleStrikersAreAllScenesValidAfterNoCard()) {
      continue;
    }
    if (!config_.watch_pcs.empty() &&
        std::find(config_.watch_pcs.begin(), config_.watch_pcs.end(), pc) != config_.watch_pcs.end()) {
      const std::uint32_t hit = watch_pc_hits[pc]++;
      if (hit < config_.watch_pc_limit) {
        std::ostringstream out;
        out << "watch-pc " << Hex(pc)
            << " hit=" << Hex(hit)
            << " lr=" << Hex(state.lr)
            << " ctr=" << Hex(state.ctr)
            << " r0=" << Hex(state.gpr[0])
            << " r1=" << Hex(state.gpr[1])
            << " r3=" << Hex(state.gpr[3])
            << " r4=" << Hex(state.gpr[4])
            << " r5=" << Hex(state.gpr[5])
            << " r6=" << Hex(state.gpr[6])
            << " r7=" << Hex(state.gpr[7])
            << " r8=" << Hex(state.gpr[8])
            << " r9=" << Hex(state.gpr[9])
            << " r10=" << Hex(state.gpr[10])
            << " r11=" << Hex(state.gpr[11])
            << " r12=" << Hex(state.gpr[12])
            << " r14=" << Hex(state.gpr[14])
            << " r15=" << Hex(state.gpr[15])
            << " r16=" << Hex(state.gpr[16])
            << " r17=" << Hex(state.gpr[17])
            << " r18=" << Hex(state.gpr[18])
            << " r19=" << Hex(state.gpr[19])
            << " r20=" << Hex(state.gpr[20])
            << " r21=" << Hex(state.gpr[21])
            << " r22=" << Hex(state.gpr[22])
            << " r23=" << Hex(state.gpr[23])
            << " r24=" << Hex(state.gpr[24])
            << " r25=" << Hex(state.gpr[25])
            << " r26=" << Hex(state.gpr[26])
            << " r27=" << Hex(state.gpr[27])
            << " r28=" << Hex(state.gpr[28])
            << " r29=" << Hex(state.gpr[29])
            << " r30=" << Hex(state.gpr[30])
            << " r31=" << Hex(state.gpr[31]);
        if (memory_.ContainsMappedRange(state.gpr[1], 0x18)) {
          out << " stack[0]=" << Hex(Read32(state.gpr[1]))
              << " stack[4]=" << Hex(Read32(state.gpr[1] + 4u))
              << " stack[14]=" << Hex(Read32(state.gpr[1] + 0x14u));
        }
        if (memory_.ContainsMappedRange(state.gpr[3], 8)) {
          out << " mem[r3]=" << Hex(Read32(state.gpr[3]))
              << "," << Hex(Read32(state.gpr[3] + 4u));
        }
        if (memory_.ContainsMappedRange(state.gpr[19], 8)) {
          out << " mem[r19]=" << Hex(Read32(state.gpr[19]))
              << "," << Hex(Read32(state.gpr[19] + 4u));
        }
        Log(out.str());
      }
    }
    if (is_strikers_image && TryHleStrikersSimpleSpaceLoop(pc)) {
      continue;
    }
    if (diagnostic_events && (state.instructions & 0x3FFu) == 0) {
      ++sampled_pcs[pc];
    }
    if (diagnostic_events && is_strikers_image && pc == 0x8020D8D0u) {
      LogStrikersSceneQueueProbe("queue-pop-call", 0, 0);
    }
    if (diagnostic_events && is_strikers_image && pc == 0x8020DA78u) {
      LogStrikersSceneQueueProbe("queue-push-call", 0, state.gpr[4]);
    }
    if (diagnostic_events && is_strikers_image && pc == 0x8020DBE0u &&
        memory_.ContainsMappedRange(state.gpr[4], 0x0Cu)) {
      LogStrikersSceneQueueProbe("process-entry", state.gpr[4], Read32(state.gpr[4] + 4u));
    }
    if (diagnostic_events && is_strikers_image && pc == 0x8020DCB8u &&
        memory_.ContainsMappedRange(state.gpr[26], 0x1Cu)) {
      LogStrikersSceneQueueProbe("push-attached", 0, state.gpr[26]);
    }
    if (diagnostic_events && is_strikers_image && pc == 0x8020DD30u &&
        memory_.ContainsMappedRange(state.gpr[27], 8u)) {
      LogStrikersSceneQueueProbe("pop-match", state.gpr[27], Read32(state.gpr[27] + 4u));
    }
    if (diagnostic_events && is_strikers_image && pc == 0x8020DD88u &&
        memory_.ContainsMappedRange(state.gpr[27], 8u)) {
      LogStrikersSceneQueueProbe("pop-finished", state.gpr[27], Read32(state.gpr[27] + 4u));
    }
    if (is_strikers_image && pc == 0x800AA498u) {
      if (diagnostic_events && strikers_main_menu_scene_created_count < 8u) {
        Log("observed Strikers main-menu scene creation object=" + Hex(state.gpr[3]) +
            " scene_arg=" + Hex(state.gpr[4]) +
            " lr=" + Hex(state.lr) +
            " instructions=" + std::to_string(state.instructions));
      }
      ++strikers_main_menu_scene_created_count;
    }
    if (is_strikers_image && pc == 0x8020D68Cu) {
      ActivateStrikersMainMenuAfterNoCard();
      if (diagnostic_events) {
        LogStrikersSceneUpdateProbe("candidate", strikers_scene_update_candidate_log_count);
      }
      if (diagnostic_events && strikers_main_menu_scene_created_count != 0u) {
        LogStrikersSceneUpdateProbe("post-mainmenu-candidate",
                                    strikers_scene_update_after_menu_log_count);
      }
    }
    if (diagnostic_events && is_strikers_image && pc == 0x8020D69Cu) {
      LogStrikersSceneUpdateProbe("skip-check", strikers_scene_update_skip_log_count);
    }
    if (diagnostic_events && is_strikers_image && (pc == 0x8020D6A8u || pc == 0x8020D6B4u)) {
      LogStrikersSceneUpdateProbe("dispatch", strikers_scene_update_dispatch_log_count);
      if (strikers_main_menu_scene_created_count != 0u) {
        LogStrikersSceneUpdateProbe("post-mainmenu-dispatch",
                                    strikers_scene_update_after_menu_log_count);
      }
    }
    if (diagnostic_events && is_strikers_image && pc == 0x8020D7A8u &&
        memory_.ContainsMappedRange(state.gpr[31] + 0x1Cu, 4u)) {
      const std::uint32_t scene = Read32(state.gpr[31] + 0x1Cu);
      LogStrikersSceneRenderProbe("topmost-candidate", scene, strikers_scene_render_top_log_count);
      if (strikers_main_menu_scene_created_count != 0u) {
        LogStrikersSceneRenderProbe("post-mainmenu-topmost-candidate", scene,
                                    strikers_scene_render_after_menu_log_count);
      }
    }
    if (diagnostic_events && is_strikers_image && pc == 0x8020D86Cu) {
      LogStrikersSceneRenderProbe("list-candidate", state.gpr[25],
                                  strikers_scene_render_list_log_count);
      if (strikers_main_menu_scene_created_count != 0u) {
        LogStrikersSceneRenderProbe("post-mainmenu-list-candidate", state.gpr[25],
                                    strikers_scene_render_after_menu_log_count);
      }
    }
    if (diagnostic_events && is_strikers_image && (pc == 0x8020A7B0u || pc == 0x8020AC00u || pc == 0x8020A288u ||
         pc == 0x8020A644u)) {
      LogStrikersAfterMenuPc("frontend-render", strikers_fe_render_after_menu_log_count);
    }
    if (diagnostic_events && is_strikers_image && (pc == 0x8020A2B8u || pc == 0x8020A334u || pc == 0x8020A504u ||
         pc == 0x8020A590u)) {
      LogStrikersImageRenderStep("image-path", strikers_image_render_after_menu_log_count);
    }
    if (diagnostic_events && is_strikers_image && (pc == 0x801D793Cu || pc == 0x801D8300u)) {
      LogStrikersAfterMenuPc("gl-attach", strikers_gl_attach_after_menu_log_count);
    }
    if (diagnostic_events && is_strikers_image && pc == 0x801DEB20u) {
      LogStrikersAfterMenuPc("gl-view-attach", strikers_gl_view_attach_after_menu_log_count);
    }
    if (diagnostic_events && is_strikers_image && pc == 0x801BA038u) {
      LogStrikersAfterMenuPc("glx-draw-packet", strikers_glx_draw_after_menu_log_count);
    }
    if (diagnostic_events && is_strikers_image && (pc == 0x801D7448u || pc == 0x801D74A0u || pc == 0x801B4754u ||
         pc == 0x801BA038u || pc == 0x801BF42Cu)) {
      LogStrikersAfterMenuPc("gl-frame", strikers_gl_frame_after_menu_log_count);
    }
    if (diagnostic_events && is_strikers_image && pc == 0x801D9E28u) {
      LogStrikersAfterMenuPc("gl-clear", strikers_gl_clear_after_menu_log_count);
    }
    if (diagnostic_events && is_strikers_image && pc == 0x8020C26Cu &&
        strikers_fe_resource_queue_log_count < 96u) {
      std::ostringstream out;
      out << "observed Strikers FE resource queue"
          << " manager=" << Hex(state.gpr[3])
          << " arg=" << Hex(state.gpr[4])
          << " lr=" << Hex(state.lr)
          << " instructions=" << state.instructions;
      AppendStrikersFeResource(out, "arg", state.gpr[4]);
      if (memory_.ContainsMappedRange(state.gpr[4], 4u)) {
        AppendStrikersFeResource(out, "arg_word0_ptr", Read32(state.gpr[4]));
      }
      if (memory_.ContainsMappedRange(state.gpr[4] + 8u, 4u)) {
        AppendStrikersFeResource(out, "arg_plus8", state.gpr[4] + 8u);
      }
      Log(out.str());
      ++strikers_fe_resource_queue_log_count;
    }
    if (diagnostic_events && is_strikers_image && pc == 0x8020BBE4u &&
        strikers_fe_resource_update_log_count < 128u &&
        memory_.ContainsMappedRange(state.gpr[3] + 0x0Cu, 4u)) {
      const std::uint32_t pending = Read32(state.gpr[3] + 8u);
      std::ostringstream out;
      out << "observed Strikers FE resource manager pop"
          << " queue_entry=" << Hex(state.gpr[3])
          << " pending=" << Hex(pending)
          << " lr=" << Hex(state.lr)
          << " instructions=" << state.instructions;
      AppendStrikersFeResource(out, "pending", pending);
      if (memory_.ContainsMappedRange(pending + 8u, 4u)) {
        AppendStrikersFeResource(out, "pending_plus8", pending + 8u);
      }
      Log(out.str());
      ++strikers_fe_resource_update_log_count;
    }
    if (is_strikers_image && pc == 0x8020BCC0u) {
      const std::uint32_t cached_resource = state.gpr[3];
      const std::uint32_t pending_resource = state.gpr[29];
      if (memory_.ContainsMappedRange(cached_resource + 0x18u, 4u) &&
          memory_.ContainsMappedRange(pending_resource + 0x18u, 4u)) {
        const std::uint32_t cached_type = Read32(cached_resource + 0x08u);
        const std::uint32_t cached_hash = Read32(cached_resource + 0x0Cu);
        const std::uint8_t cached_ready = Read8(cached_resource + 0x10u);
        const std::uint32_t cached_handle = Read32(cached_resource + 0x14u);
        const std::uint32_t pending_type = Read32(pending_resource + 0x08u);
        const std::uint32_t pending_hash = Read32(pending_resource + 0x0Cu);
        const std::uint8_t pending_ready = Read8(pending_resource + 0x10u);
        const std::uint32_t pending_handle = Read32(pending_resource + 0x14u);
        if (diagnostic_events && strikers_fe_texture_cache_log_count < 48u) {
          std::ostringstream out;
          out << "observed Strikers FE texture cache copy"
              << " cached=" << Hex(cached_resource)
              << " cached_type=" << Hex(cached_type)
              << " cached_hash=" << Hex(cached_hash)
              << " cached_ready=" << Hex(cached_ready)
              << " cached_handle=" << Hex(cached_handle)
              << " pending=" << Hex(pending_resource)
              << " pending_type=" << Hex(pending_type)
              << " pending_hash=" << Hex(pending_hash)
              << " pending_ready=" << Hex(pending_ready)
              << " pending_handle=" << Hex(pending_handle)
              << " instructions=" << state.instructions;
          Log(out.str());
        }
        ++strikers_fe_texture_cache_log_count;
        if (cached_type == 0 && pending_type == 0 && cached_hash == pending_hash &&
            cached_ready == 0 && cached_handle == 0) {
          if (strikers_fe_texture_cache_reroute_count < 48u) {
            Log("rerouted Strikers empty FE texture cache copy to async load hash=" +
                Hex(pending_hash) + " pending=" + Hex(pending_resource) +
                " cached=" + Hex(cached_resource));
          }
          ++strikers_fe_texture_cache_reroute_count;
          NoteBranch(pc, 0x8020BCD8u, "hle-strikers-fe-texture-cache-empty");
          state.pc = 0x8020BCD8u;
          continue;
        }
      }
    }
    if (diagnostic_events && is_strikers_image && pc == 0x8020BDDCu) {
      const std::uint32_t resource = state.gpr[5];
      std::ostringstream out;
      out << "observed Strikers FE texture load-complete"
          << " r3=" << Hex(state.gpr[3])
          << " r4=" << Hex(state.gpr[4])
          << " r5=" << Hex(state.gpr[5])
          << " r6=" << Hex(state.gpr[6])
          << " lr=" << Hex(state.lr)
          << " instructions=" << state.instructions;
      if (memory_.ContainsMappedRange(resource + 0x18u, 4u)) {
        out << " resource_type=" << Hex(Read32(resource + 0x08u))
            << " resource_hash=" << Hex(Read32(resource + 0x0Cu))
            << " resource_ready=" << Hex(Read8(resource + 0x10u))
            << " resource_handle=" << Hex(Read32(resource + 0x14u));
      }
      if (strikers_fe_texture_complete_log_count < 48u) {
        Log(out.str());
      }
      ++strikers_fe_texture_complete_log_count;
    }
    if (is_strikers_image && pc == 0x801D2224u && state.ctr != 0) {
      const std::uint64_t byte_count64 = static_cast<std::uint64_t>(state.ctr) * 8u;
      if (byte_count64 <= std::numeric_limits<std::uint32_t>::max() &&
          memory_.ContainsMappedRange(state.gpr[6], static_cast<std::size_t>(byte_count64))) {
        const auto byte_count = static_cast<std::uint32_t>(byte_count64);
        memory_.Fill(state.gpr[6], 0xCDu, byte_count);
        state.gpr[6] += byte_count;
        state.gpr[7] += byte_count;
        state.ctr = 0;
        if (strikers_debug_fill_hle_count < 8) {
          Log("completed Strikers nlInitMemory debug fill HLE dest=" +
              Hex(state.gpr[6] - byte_count) + " size=" + Hex(byte_count));
        }
        ++strikers_debug_fill_hle_count;
        NoteBranch(pc, 0x801D2250u, "hle-strikers-debug-fill");
        state.pc = 0x801D2250u;
        continue;
      }
    }
    if (is_strikers_image && pc == 0x801D226Cu && state.ctr != 0) {
      const std::uint32_t byte_count = state.ctr;
      if (memory_.ContainsMappedRange(state.gpr[6], byte_count)) {
        memory_.Fill(state.gpr[6], 0xCDu, byte_count);
        state.gpr[6] += byte_count;
        state.ctr = 0;
        if (strikers_debug_fill_hle_count < 8) {
          Log("completed Strikers nlInitMemory debug tail-fill HLE dest=" +
              Hex(state.gpr[6] - byte_count) + " size=" + Hex(byte_count));
        }
        ++strikers_debug_fill_hle_count;
        NoteBranch(pc, 0x801D2278u, "hle-strikers-debug-fill");
        state.pc = 0x801D2278u;
        continue;
      }
    }
    if (is_strikers_image && pc == 0x801D1A00u &&
        memory_.ContainsMappedRange(state.gpr[3], 4) &&
        memory_.ContainsMappedRange(state.gpr[4], 4)) {
      constexpr double kU16AngleToRadians =
          6.283185307179586476925286766559 / 65536.0;
      const double radians =
          static_cast<double>(state.gpr[5] & 0xFFFFu) * kU16AngleToRadians;
      WriteGuestFloat(state.gpr[3], static_cast<float>(std::sin(radians)));
      WriteGuestFloat(state.gpr[4], static_cast<float>(std::cos(radians)));
      if (math_hle_count < 16) {
        Log("completed native math HLE nlSinCos pc=" + Hex(pc) +
            " angle=" + Hex(state.gpr[5] & 0xFFFFu));
      }
      ++math_hle_count;
      NoteBranch(pc, state.lr, "hle-math");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && pc == 0x8022C2D8u) {
      const std::uint32_t decimal = state.gpr[3];
      const bool negative = static_cast<std::int8_t>(Read8(decimal)) != 0;
      const std::uint32_t length = Read8(decimal + 4u);
      double value = 0.0;
      if (length != 0) {
        const std::uint8_t first = Read8(decimal + 5u);
        if (first == static_cast<std::uint8_t>('I')) {
          value = std::numeric_limits<double>::infinity();
        } else if (first == static_cast<std::uint8_t>('N')) {
          value = std::numeric_limits<double>::quiet_NaN();
        } else if (first != static_cast<std::uint8_t>('0')) {
          const std::uint32_t digit_count = std::min<std::uint32_t>(length, 36u);
          for (std::uint32_t index = 0; index < digit_count; ++index) {
            const std::uint8_t raw = Read8(decimal + 5u + index);
            const std::uint8_t digit = raw >= static_cast<std::uint8_t>('0') &&
                                               raw <= static_cast<std::uint8_t>('9')
                                           ? raw - static_cast<std::uint8_t>('0')
                                           : std::min<std::uint8_t>(raw, 9u);
            value = value * 10.0 + static_cast<double>(digit);
          }
          value *= std::pow(10.0, static_cast<double>(
                                      static_cast<std::int16_t>(Read16(decimal + 2u))));
        }
      }
      if (negative) {
        value = -value;
      }
      SetScalarFp(1, value);
      if (strikers_decimal_to_double_hle_count < 8) {
        Log("completed Strikers decimal-to-double HLE decimal=" + Hex(decimal) +
            " len=" + Hex(length));
      }
      ++strikers_decimal_to_double_hle_count;
      NoteBranch(pc, state.lr, "hle-strikers-decimal-to-double");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && pc == 0x801D2340u &&
        memory_.ContainsMappedRange(state.gpr[5], 1)) {
      bool format_ok = false;
      const std::string format = ReadGuestCString(state.gpr[5], 1024u, format_ok);
      if (format_ok) {
        bool output_ok = false;
        const std::string output = FormatGuestSnprintf(format, output_ok);
        if (output_ok &&
            WriteGuestCStringBounded(state.gpr[3], state.gpr[4], output)) {
          state.gpr[3] = static_cast<std::uint32_t>(output.size());
          if (strikers_snprintf_hle_count < 16) {
            Log("completed Strikers snprintf HLE fmt=\"" +
                format.substr(0, 96) + "\" out=\"" + output.substr(0, 128) + "\"");
          }
          ++strikers_snprintf_hle_count;
          NoteBranch(pc, state.lr, "hle-strikers-snprintf");
          state.pc = state.lr & ~3u;
          continue;
        }
      }
    }
    if (is_strikers_image && pc == 0x801DF220u &&
        memory_.ContainsMappedRange(state.gpr[3], 0x10u) &&
        memory_.ContainsMappedRange(state.gpr[4], 1u)) {
      std::uint32_t hash = 0;
      std::string name_preview;
      const bool hash_ok =
          ComputeStrikersStringHash(state.gpr[4], false, hash, &name_preview);
      const std::uint32_t default_constant = 0x803020B8u;
      std::uint32_t constant = default_constant;
      bool lookup_guarded = !hash_ok;
      std::string guard_reason = hash_ok ? "default" : "bad-name";
      if (hash_ok) {
        const std::uint32_t count_addr = state.gpr[13] - 0x4D10u;
        if (!memory_.ContainsMappedRange(count_addr, 4u)) {
          lookup_guarded = true;
          guard_reason = "bad-count-slot";
        } else {
          const std::int32_t count =
              static_cast<std::int32_t>(Read32(count_addr));
          if (count < 0 || count > 0x1000) {
            lookup_guarded = true;
            guard_reason = "bad-count";
          } else {
            for (std::int32_t index = count; index >= 0; --index) {
              const std::uint32_t slot =
                  0x80302078u + static_cast<std::uint32_t>(index) * 4u;
              if (!memory_.ContainsMappedRange(slot, 4u)) {
                lookup_guarded = true;
                guard_reason = "bad-table-slot";
                break;
              }
              const std::uint32_t tree = Read32(slot);
              if (tree == 0 || !LooksLikeStrikersDataPointer(tree + 8u, 4u)) {
                continue;
              }
              std::uint32_t node = Read32(tree + 8u);
              std::set<std::uint32_t> visited;
              while (node != 0) {
                if (!LooksLikeStrikersDataPointer(node, 0x20u)) {
                  lookup_guarded = true;
                  guard_reason = "bad-node";
                  node = 0;
                  break;
                }
                if (!visited.insert(node).second) {
                  lookup_guarded = true;
                  guard_reason = "cycle";
                  node = 0;
                  break;
                }
                if (visited.size() > 4096u) {
                  lookup_guarded = true;
                  guard_reason = "too-deep";
                  node = 0;
                  break;
                }
                const std::uint32_t node_hash = Read32(node + 0x0Cu);
                if (hash == node_hash) {
                  constant = node + 0x10u;
                  guard_reason = "found";
                  node = 0;
                  break;
                }
                node = Read32(node + (hash < node_hash ? 0u : 4u));
              }
              if (constant != default_constant || lookup_guarded) {
                break;
              }
            }
          }
        }
      }
      if (memory_.ContainsMappedRange(constant, 0x10u)) {
        for (std::uint32_t offset = 0; offset < 0x10u; offset += 4u) {
          Write32(state.gpr[3] + offset, Read32(constant + offset));
        }
        state.gpr[3] = Read32(constant + 8u);
        if (lookup_guarded) {
          ++strikers_gl_constant_get_guard_count;
        }
        if ((!lookup_guarded && strikers_gl_constant_get_hle_count < 12) ||
            (lookup_guarded && strikers_gl_constant_get_guard_count <= 12)) {
          Log("completed Strikers glConstantGet HLE name=\"" +
              name_preview + "\" hash=" + Hex(hash) +
              " constant=" + Hex(constant) +
              " reason=" + guard_reason +
              " lr=" + Hex(state.lr));
        }
        ++strikers_gl_constant_get_hle_count;
        NoteBranch(pc, state.lr & ~3u,
                   lookup_guarded ? "hle-strikers-glconstant-guard"
                                  : "hle-strikers-glconstant");
        state.pc = state.lr & ~3u;
        continue;
      }
    }
    if (is_strikers_image && (pc == 0x801D27C0u || pc == 0x801D2824u) &&
        memory_.ContainsMappedRange(state.gpr[3], 1)) {
      const std::uint32_t source = state.gpr[3];
      std::uint32_t cursor = source;
      std::uint32_t hash = 0xFFFFFFFFu;
      std::string preview;
      bool ok = true;
      for (std::uint32_t index = 0; index < 4096u; ++index) {
        if (!memory_.ContainsMappedRange(cursor, 1)) {
          ok = false;
          break;
        }
        const std::uint8_t byte = Read8(cursor++);
        if (byte == 0) {
          break;
        }
        const std::uint8_t hashed_byte =
            pc == 0x801D27C0u ? GuestCharLower(byte) : byte;
        hash += (hash << 5) + static_cast<std::uint32_t>(hashed_byte);
        if (preview.size() < 32 && hashed_byte >= 0x20 && hashed_byte <= 0x7E) {
          preview.push_back(static_cast<char>(hashed_byte));
        }
      }
      if (ok) {
        state.gpr[3] = hash;
        if (strikers_string_hash_hle_count < 12) {
          Log(std::string("completed Strikers ") +
              (pc == 0x801D27C0u ? "lower-string-hash" : "string-hash") +
              " HLE src=" + Hex(source) +
              " hash=" + Hex(hash) + " text=\"" + preview + "\"");
        }
        ++strikers_string_hash_hle_count;
        NoteBranch(pc, state.lr, "hle-strikers-string-hash");
        state.pc = state.lr & ~3u;
        continue;
      }
    }
    if (is_strikers_image && pc == 0x802058E4u && strikers_transition_log_count < 96 &&
        memory_.ContainsMappedRange(state.gpr[3], 0x30u)) {
      const std::uint32_t manager = state.gpr[3];
      const std::uint32_t active = Read32(manager + 4u);
      const std::uint32_t callback = Read32(manager + 0x20u);
      std::ostringstream out;
      out << "observed Strikers transition manager=" << Hex(manager)
          << " active=" << Hex(active)
          << " callback=" << Hex(callback)
          << " manager_time=" << ReadGuestFloat(manager + 0x28u)
          << " cut_time=" << ReadGuestFloat(manager + 0x2Cu)
          << " instructions=" << state.instructions;
      if (active != 0 && memory_.ContainsMappedRange(active, 0x30u)) {
        const std::uint32_t vtable = Read32(active);
        out << " vtable=" << Hex(vtable);
        if (vtable == 0x803033A8u) {
          out << " type=Scripted"
              << " duration=" << ReadGuestFloat(active + 0x0Cu)
              << " time=" << ReadGuestFloat(active + 0x10u);
        } else if (vtable == 0x80303588u) {
          const std::uint32_t count = Read16(active + 8u);
          const std::uint32_t state_bytes = Read32(active + 0x0Cu);
          out << " type=Sequence"
              << " count=" << count
              << " seq_time=" << ReadGuestFloat(active + 0x18u)
              << " finish_fraction=" << ReadGuestFloat(active + 0x1Cu)
              << " states_ptr=" << Hex(state_bytes);
          if (state_bytes != 0 && count <= 16 &&
              memory_.ContainsMappedRange(state_bytes, count)) {
            out << " states=";
            for (std::uint32_t index = 0; index < count; ++index) {
              if (index != 0) {
                out << ",";
              }
              out << static_cast<unsigned>(Read8(state_bytes + index));
            }
          }
        } else if (vtable == 0x803031E0u) {
          const std::uint32_t model = Read32(active + 0x24u);
          out << " type=Modeled"
              << " model=" << Hex(model);
          if (model != 0 && memory_.ContainsMappedRange(model, 0x2Cu)) {
            out << " model_time=" << ReadGuestFloat(model + 0x18u)
                << " model_state=" << Hex(Read32(model + 0x28u));
          }
        } else if (vtable == 0x803032F8u) {
          out << " type=ColourBlend"
              << " duration=" << ReadGuestFloat(active + 4u)
              << " time=" << ReadGuestFloat(active + 8u);
        }
      }
      Log(out.str());
      ++strikers_transition_log_count;
    }
    if (is_strikers_image && pc == 0x801C05B0u &&
        memory_.ContainsMappedRange(state.gpr[15], 0x4Au)) {
      if (strikers_model_packet_fixup_log_count < 32) {
        const std::uint32_t packet = state.gpr[15];
        std::ostringstream out;
        out << "observed Strikers model packet fixup packet=" << Hex(packet)
            << " index=" << Hex(state.gpr[14])
            << " packet_count=" << Hex(memory_.ContainsMappedRange(state.gpr[1] + 0x30u, 4)
                                           ? Read32(state.gpr[1] + 0x30u)
                                           : 0)
            << " raw_data_before=" << Hex(Read32(packet + 4u))
            << " fixed_data=" << Hex(state.gpr[0])
            << " vertex_ptr=" << Hex(Read32(packet + 0x0Cu))
            << " vertex_base=" << Hex(state.gpr[22])
            << " display_base=" << Hex(state.gpr[20])
            << " texture_key=" << Hex(Read32(packet + 0x28u))
            << " flags=" << Hex(Read32(packet + 0x20u))
            << " skin_table=" << Hex(Read32(packet + 0x24u))
            << " group_bits=" << Hex(Read8(packet + 0x40u));
        Log(out.str());
      }
      ++strikers_model_packet_fixup_log_count;
    }
    if (is_strikers_image && pc == 0x801C0710u &&
        memory_.ContainsMappedRange(state.gpr[17], 0x4Au)) {
      if (strikers_model_packet_convert_log_count < 32) {
        const std::uint32_t packet = state.gpr[17];
        Log("observed Strikers model packet display-list conversion packet=" +
            Hex(packet) + " data=" + Hex(Read32(packet + 4u)) +
            " vertices=" + Hex(Read32(packet + 0x0Cu)) +
            " flags=" + Hex(Read32(packet + 0x20u)) +
            " texture_key=" + Hex(Read32(packet + 0x28u)));
      }
      ++strikers_model_packet_convert_log_count;
    }
    if (is_strikers_image && pc == 0x801C071Cu &&
        memory_.ContainsMappedRange(state.gpr[17], 0x4Au)) {
      if (strikers_model_packet_convert_log_count < 32) {
        const std::uint32_t packet = state.gpr[17];
        Log("completed Strikers model packet display-list conversion packet=" +
            Hex(packet) + " converted_data=" + Hex(state.gpr[3]));
      }
      ++strikers_model_packet_convert_log_count;
    }
    if (is_strikers_image && pc == 0x801BA640u && state.gpr[3] == 0 &&
        memory_.ContainsMappedRange(state.gpr[30], 0x0Cu)) {
      if (strikers_null_transition_draw_skip_count < 16) {
        Log("observed Strikers immediate transition draw object=" + Hex(state.gpr[30]) +
            " word0=" + Hex(Read32(state.gpr[30])) +
            " data=" + Hex(Read32(state.gpr[30] + 4u)) +
            " height=" + Hex(Read16(state.gpr[30] + 8u)) +
            " palette=" + Hex(Read8(state.gpr[30] + 0x0Au)) +
            (memory_.ContainsMappedRange(state.gpr[30], 0x4Au)
                 ? " vertices=" + Hex(Read32(state.gpr[30] + 0x0Cu)) +
                       " flags=" + Hex(Read32(state.gpr[30] + 0x20u)) +
                       " skin=" + Hex(Read32(state.gpr[30] + 0x24u)) +
                       " texture=" + Hex(Read32(state.gpr[30] + 0x28u)) +
                       " group_bits=" + Hex(Read8(state.gpr[30] + 0x40u))
                 : ""));
      }
      ++strikers_null_transition_draw_skip_count;
    }
    if (is_strikers_image && pc == 0x801B94E8u &&
        memory_.ContainsMappedRange(state.gpr[5], 0x0Cu) &&
        static_cast<std::int32_t>(Read32(state.gpr[5] + 4u)) < 0 &&
        Read32(state.gpr[5] + 8u) == 0x801B8C38u) {
      if (strikers_avl_cleanup_traversal_skip_count < 16) {
        Log("skipped Strikers AVL cleanup traversal tree=" + Hex(state.gpr[3]) +
            " callback=" + Hex(Read32(state.gpr[5] + 8u)) +
            " lr=" + Hex(state.lr));
      }
      ++strikers_avl_cleanup_traversal_skip_count;
      NoteBranch(pc, state.lr & ~3u, "hle-strikers-avl-cleanup-traversal");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && pc == 0x801B8D88u &&
        memory_.ContainsMappedRange(state.gpr[5], 0x0Cu) &&
        static_cast<std::int32_t>(Read32(state.gpr[5] + 4u)) < 0 &&
        Read32(state.gpr[5] + 8u) == 0x801B8CA8u) {
      if (strikers_avl_free_traversal_skip_count < 16) {
        Log("skipped Strikers AVL free traversal tree=" + Hex(state.gpr[3]) +
            " root_ref=" + Hex(state.gpr[4]) +
            " callback=" + Hex(Read32(state.gpr[5] + 8u)) +
            " lr=" + Hex(state.lr));
      }
      ++strikers_avl_free_traversal_skip_count;
      NoteBranch(pc, state.lr & ~3u, "hle-strikers-avl-free-traversal");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && pc == 0x801B6B28u &&
        (state.gpr[4] == 0xCDCDCDCDu || state.gpr[4] > 0x1000u)) {
      if (strikers_invalid_global_cleanup_count < 16) {
        Log("skipped Strikers invalid global cleanup target_count=" +
            Hex(state.gpr[4]) +
            " owner=" + Hex(state.gpr[3]) +
            " lr=" + Hex(state.lr));
      }
      ++strikers_invalid_global_cleanup_count;
      NoteBranch(pc, state.lr & ~3u, "hle-strikers-invalid-global-cleanup");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && (pc == 0x801B8BE4u || pc == 0x801B8BFCu)) {
      const std::uint32_t table_address = state.gpr[31] + state.gpr[0];
      if (state.gpr[0] > 0x1000u ||
          !memory_.ContainsMappedRange(table_address, 4u)) {
        const std::uint32_t count_address = state.gpr[13] - 0x503Cu;
        const std::uint32_t safe_target_count =
            state.gpr[29] <= 0x1000u ? state.gpr[29] : 0u;
        if (memory_.ContainsMappedRange(count_address, 4u)) {
          Write32(count_address, safe_target_count);
        }
        if (strikers_avl_table_index_guard_count < 16) {
          Log("completed Strikers AVL global cleanup after invalid table index pc=" +
              Hex(pc) +
              " table=" + Hex(state.gpr[31]) +
              " offset=" + Hex(state.gpr[0]) +
              " target_count=" + Hex(state.gpr[29]) +
              " written_count=" + Hex(safe_target_count) +
              " lr=" + Hex(state.lr));
        }
        ++strikers_avl_table_index_guard_count;
        NoteBranch(pc, 0x801B8C1Cu, "hle-strikers-avl-table-index");
        state.pc = 0x801B8C1Cu;
        continue;
      }
    }
    if (is_strikers_image &&
        (pc == 0x801B94E8u || pc == 0x801B8CCCu || pc == 0x801B8D24u)) {
      std::uint32_t root = 0;
      if (StrikersTreeRootInvalid(state.gpr[3], &root)) {
        if ((state.gpr[3] != 0 || root != 0) &&
            strikers_avl_tree_guard_log_count < 16) {
          Log("skipped Strikers invalid AVL tree walk pc=" + Hex(pc) +
              " tree=" + Hex(state.gpr[3]) +
              " root=" + Hex(root) +
              " lr=" + Hex(state.lr));
          ++strikers_avl_tree_guard_log_count;
        }
        ++strikers_avl_tree_guard_count;
        NoteBranch(pc, state.lr & ~3u, "hle-strikers-invalid-avl-tree");
        state.pc = state.lr & ~3u;
        continue;
      }
    }
    if (is_strikers_image && pc == 0x801B952Cu &&
        !LooksLikeMappedTreeNode(state.gpr[4])) {
      if (strikers_avl_tree_guard_log_count < 16) {
        Log("skipped Strikers invalid AVL node walk node=" + Hex(state.gpr[4]) +
            " tree=" + Hex(state.gpr[3]) +
            " lr=" + Hex(state.lr));
        ++strikers_avl_tree_guard_log_count;
      }
      ++strikers_avl_tree_guard_count;
      NoteBranch(pc, state.lr & ~3u, "hle-strikers-invalid-avl-node");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && pc == 0x801B8C38u) {
      bool invalid_cleanup_target = !LooksLikeStrikersDataPointer(state.gpr[5], 4u);
      std::uint32_t cleanup_target = 0;
      std::uint32_t cleanup_payload = 0;
      if (!invalid_cleanup_target) {
        cleanup_target = Read32(state.gpr[5]);
        invalid_cleanup_target =
            cleanup_target != 0 && !LooksLikeStrikersDataPointer(cleanup_target, 0x1Cu);
        if (!invalid_cleanup_target && cleanup_target != 0) {
          cleanup_payload = Read32(cleanup_target + 0x18u);
          std::uint32_t cleanup_header = 0;
          invalid_cleanup_target =
              cleanup_payload != 0 &&
              (!LooksLikeStrikersDataPointer(cleanup_payload, 4u) ||
               !StrikersAllocationHeaderLooksValid(cleanup_payload, &cleanup_header));
        }
      }
      if (invalid_cleanup_target) {
        if (strikers_avl_callback_guard_count < 16) {
          Log("skipped Strikers invalid AVL cleanup callback r4=" + Hex(state.gpr[4]) +
              " r5=" + Hex(state.gpr[5]) +
              " target=" + Hex(cleanup_target) +
              " payload=" + Hex(cleanup_payload) +
              " lr=" + Hex(state.lr));
        }
        ++strikers_avl_callback_guard_count;
        if (cleanup_target != 0 && memory_.ContainsMappedRange(cleanup_target + 0x18u, 4u)) {
          Write32(cleanup_target + 0x18u, 0);
        }
        NoteBranch(pc, state.lr & ~3u, "hle-strikers-invalid-avl-cleanup");
        state.pc = state.lr & ~3u;
        continue;
      }
    }
    if (is_strikers_image && pc == 0x802743E8u) {
      std::uint32_t lookup_result = 0xFFFFFFFFu;
      std::uint32_t lookup_root = 0;
      std::uint32_t lookup_stop_node = 0;
      std::uint32_t lookup_visited = 0;
      std::string lookup_reason;
      const bool lookup_ok =
          StrikersSchedulerLookup(state.gpr[3], lookup_result, lookup_root,
                                  lookup_stop_node, lookup_visited, lookup_reason);
      if (!lookup_ok) {
        ++strikers_scheduler_lookup_guard_count;
      }
      if ((!lookup_ok && strikers_scheduler_lookup_guard_count <= 16) ||
          (lookup_ok && strikers_scheduler_lookup_hle_count < 8)) {
        Log("completed Strikers scheduler lookup HLE key=" + Hex(state.gpr[3]) +
            " root=" + Hex(lookup_root) +
            " stop_node=" + Hex(lookup_stop_node) +
            " visited=" + Hex(lookup_visited) +
            " result=" + Hex(lookup_result) +
            " reason=" + lookup_reason +
            " lr=" + Hex(state.lr));
      }
      ++strikers_scheduler_lookup_hle_count;
      state.gpr[3] = lookup_result;
      NoteBranch(pc, state.lr & ~3u,
                 lookup_ok ? "hle-strikers-scheduler-lookup"
                           : "hle-strikers-scheduler-lookup-guard");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && pc == 0x801945C8u) {
      if (strikers_rumble_actions_hle_count < 8) {
        Log("completed headless Strikers rumble-actions update HLE lr=" +
            Hex(state.lr));
      }
      ++strikers_rumble_actions_hle_count;
      NoteBranch(pc, state.lr & ~3u, "hle-strikers-rumble-actions");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && pc == 0x801B8250u) {
      const std::uint32_t key_or_pointer = state.gpr[3];
      if ((key_or_pointer & 0xFF000000u) == 0x80000000u) {
        if (memory_.ContainsMappedRange(key_or_pointer, 4) &&
            Read32(key_or_pointer) == 0x50544558u) {
          if (strikers_resource_lookup_hle_count < 12) {
            Log("completed Strikers resource lookup HLE direct pointer=" +
                Hex(key_or_pointer));
          }
          ++strikers_resource_lookup_hle_count;
          state.gpr[3] = key_or_pointer;
          NoteBranch(pc, state.lr, "hle-strikers-resource-direct");
          state.pc = state.lr & ~3u;
          continue;
        }
      } else {
        bool handled = false;
        std::uint32_t result_pointer = 0;
        try {
          const std::int32_t table_count =
              static_cast<std::int32_t>(Read32(state.gpr[13] - 0x503Cu));
          constexpr std::uint32_t kStrikersResourceTableArray = 0x8032BEE8u;
          for (std::int32_t index = table_count; index >= 0; --index) {
            const std::uint32_t table_slot =
                kStrikersResourceTableArray + static_cast<std::uint32_t>(index) * 4u;
            if (!memory_.ContainsMappedRange(table_slot, 4)) {
              continue;
            }
            const std::uint32_t table = Read32(table_slot);
            if (!memory_.ContainsMappedRange(table + 8u, 4)) {
              continue;
            }
            std::uint32_t node = Read32(table + 8u);
            std::uint32_t guard = 0;
            while (node != 0 && memory_.ContainsMappedRange(node, 0x14u) && guard++ < 4096u) {
              const std::uint32_t node_key = Read32(node + 0x0Cu);
              if (key_or_pointer == node_key) {
                result_pointer = Read32(node + 0x10u);
                handled = true;
                break;
              }
              node = key_or_pointer < node_key ? Read32(node) : Read32(node + 4u);
            }
            if (handled) {
              break;
            }
          }
          if (!handled) {
            handled = true;
            result_pointer = 0;
          }
        } catch (const std::exception&) {
          handled = false;
        }
        if (handled) {
          if (strikers_resource_lookup_hle_count < 12) {
            Log("completed Strikers resource lookup HLE key=" + Hex(key_or_pointer) +
                " result=" + Hex(result_pointer));
          }
          ++strikers_resource_lookup_hle_count;
          state.gpr[3] = result_pointer;
          NoteBranch(pc, state.lr, "hle-strikers-resource-lookup");
          state.pc = state.lr & ~3u;
          continue;
        }
      }
    }
    if (is_strikers_image && pc == 0x8021093Cu) {
      const std::uint32_t font = state.gpr[3];
      const std::uint32_t current = state.gpr[4] & 0xFFFFu;
      const std::uint32_t previous = state.gpr[5] & 0xFFFFu;
      bool handled = false;
      std::uint32_t result = 0;
      try {
        const auto GlyphForCode = [&](std::uint32_t code) -> std::uint32_t {
          if (code > 0x7Fu) {
            const std::uint32_t extended = Read32(font + 0x6CCu);
            return extended + (code - 0x80u) * 16u;
          }
          return font + 0xDCu + (code - 0x20u) * 16u;
        };
        const auto LookupPairAdjustment = [&](std::uint32_t pair_key, std::uint32_t table,
                                              std::uint32_t count) -> std::uint32_t {
          if (count == 0 || !memory_.ContainsMappedRange(table, count * 8u)) {
            return 0;
          }
          std::int32_t high = static_cast<std::int32_t>(count) - 1;
          std::int32_t low = -1;
          while (high - low > 1) {
            const std::int32_t mid = (high + low) / 2;
            const std::uint32_t key = Read32(table + static_cast<std::uint32_t>(mid) * 8u);
            if (key > pair_key) {
              high = mid;
            } else {
              low = mid;
            }
          }
          if (high >= 0) {
            const std::uint32_t entry = table + static_cast<std::uint32_t>(high) * 8u;
            if (Read32(entry) == pair_key) {
              return entry;
            }
          }
          if (low >= 0) {
            const std::uint32_t entry = table + static_cast<std::uint32_t>(low) * 8u;
            if (Read32(entry) == pair_key) {
              return entry;
            }
          }
          return 0;
        };

        const std::uint32_t glyph = GlyphForCode(current);
        if (memory_.ContainsMappedRange(glyph, 0x10u)) {
          std::int32_t advance = static_cast<std::int32_t>(Read8(glyph + 8u)) +
                                 static_cast<std::int32_t>(
                                     static_cast<std::int8_t>(Read8(glyph + 0x0Au)));
          if (previous != 0) {
            const std::uint32_t previous_glyph = GlyphForCode(previous);
            if (memory_.ContainsMappedRange(previous_glyph, 0x10u) &&
                (Read8(previous_glyph + 0x0Bu) & 0x08u) != 0) {
              const std::uint32_t pair_key = (previous << 16u) | current;
              const std::uint32_t table = Read32(font + 0x6D4u);
              const std::uint32_t count = Read32(font + 0x6D8u);
              const std::uint32_t entry = LookupPairAdjustment(pair_key, table, count);
              if (entry != 0) {
                advance += static_cast<std::int32_t>(Read32(entry + 4u));
              }
            }
          }
          const float scale = FloatFromBits(Read32(font + 0xD0u));
          const double scaled = static_cast<double>(advance) * static_cast<double>(scale);
          if (scaled <= 0.0) {
            result = 0;
          } else if (scaled >= static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
            result = std::numeric_limits<std::uint32_t>::max();
          } else {
            result = static_cast<std::uint32_t>(std::trunc(scaled));
          }
          handled = true;
        }
      } catch (const std::exception&) {
        handled = false;
      }
      if (handled) {
        state.gpr[3] = result;
        if (strikers_glyph_width_hle_count < 12) {
          Log("completed Strikers glyph-width HLE font=" + Hex(font) +
              " current=" + Hex(current) + " previous=" + Hex(previous) +
              " width=" + Hex(result));
        }
        ++strikers_glyph_width_hle_count;
        NoteBranch(pc, state.lr, "hle-strikers-glyph-width");
        state.pc = state.lr & ~3u;
        continue;
      }
    }
    if (is_strikers_image && pc == 0x80210AB8u) {
      const bool valid_font_draw =
          memory_.ContainsMappedRange(state.gpr[3], 0x6DCu) &&
          memory_.ContainsMappedRange(state.gpr[5], 8u);
      if (valid_font_draw) {
        // Let real font drawing run now that the frontend frame path is presenting.
      } else {
        if (strikers_null_font_draw_skip_count < 12) {
          Log("skipped invalid Strikers text draw font=" + Hex(state.gpr[3]) +
              " text_state=" + Hex(state.gpr[5]) +
              " layout=" + Hex(state.gpr[7]) + " mode=" + Hex(state.gpr[10]));
        }
        ++strikers_null_font_draw_skip_count;
        NoteBranch(pc, state.lr & ~3u, "hle-strikers-invalid-font-draw");
        state.pc = state.lr & ~3u;
        continue;
      }
    }
    if (is_strikers_image && pc == 0x801D9E28u &&
        memory_.ContainsMappedRange(state.gpr[3], 0x30u)) {
      const std::uint32_t render_list = state.gpr[3];
      for (std::uint32_t index = 0; index < 7u; ++index) {
        const std::uint32_t tree = Read32(render_list + 0x0Cu + index * 4u);
        if (memory_.ContainsMappedRange(tree, 0x28u)) {
          Write32(tree + 0x1Cu, 0);
          Write32(tree + 0x24u, 0);
        }
      }
      const std::uint32_t sorted_tree = Read32(render_list + 0x28u);
      if (memory_.ContainsMappedRange(sorted_tree, 0x28u)) {
        Write32(sorted_tree + 0x1Cu, 0);
        Write32(sorted_tree + 0x24u, 0);
      }
      const std::uint32_t drawable_list = Read32(render_list + 0x2Cu);
      if (memory_.ContainsMappedRange(drawable_list, 0x1Cu)) {
        Write32(drawable_list + 0x18u, 0);
      }
      Write32(render_list + 8u, 0);
      if (strikers_render_list_cleanup_hle_count < 12) {
        Log("cleared Strikers GLRenderList HLE target=" + Hex(render_list));
      }
      ++strikers_render_list_cleanup_hle_count;
      NoteBranch(pc, state.lr & ~3u, "hle-strikers-gl-render-list-clear");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && pc == 0x801DAF10u &&
        memory_.ContainsMappedRange(state.gpr[3], 0x28u)) {
      if (strikers_render_list_cleanup_hle_count < 12) {
        Log("cleared Strikers render-list cleanup target=" + Hex(state.gpr[3]) +
            " list=" + Hex(Read32(state.gpr[3] + 0x1Cu)));
      }
      ++strikers_render_list_cleanup_hle_count;
      Write32(state.gpr[3] + 0x1Cu, 0);
      Write32(state.gpr[3] + 0x24u, 0);
      NoteBranch(pc, state.lr & ~3u, "hle-strikers-render-list-cleanup");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && !memory_card_slot_a.present &&
        (pc == 0x800B0EF4u || pc == 0x800B11B4u) &&
        memory_.ContainsMappedRange(state.gpr[13] - 0x57C0u, 0x60u)) {
      // Headless runs cannot answer the no-memory-card UI yet; emulate the
      // game's "continue without saving/loading" callback and let
      // SaveLoadScene consume the normal finished-state path.
      Write8(state.gpr[13] - 0x57C0u, 0); // mLastSaveLoadSuccess
      Write8(state.gpr[13] - 0x57B0u, 1); // gSaveLoadStarted
      Write8(state.gpr[13] - 0x57AFu, 1); // gSaveLoadFinished
      Write8(state.gpr[13] - 0x57ADu, 1); // gIgnoreMinWait
      Write8(state.gpr[13] - 0x57ACu, 1); // gContinueWithoutOperation
      const std::uint32_t scene_stack_depth_addr = state.gpr[13] - 0x57B8u;
      const std::uint32_t scene_stack_depth = Read32(scene_stack_depth_addr);
      const std::uint32_t scene_stack_base = 0x80310F94u;
      std::uint32_t scene_next = 0;
      bool skipped_boot_legal = false;
      if (memory_.ContainsMappedRange(state.gpr[30] + 0x24u, 1)) {
        scene_next = Read32(state.gpr[30] + 0x20u);
        if (scene_next == 0x27u) {
          Write32(state.gpr[30] + 0x20u, 0x03u);
          scene_next = 0x03u;
          skipped_boot_legal = true;
        }
      }
      if (scene_stack_depth == 0) {
        Write32(scene_stack_depth_addr, 1);
      }
      Write32(state.gpr[13] - 0x7A54u, 0); // gResult
      const std::uint32_t instance = Read32(state.gpr[13] - 0x57BCu);
      if (memory_.ContainsMappedRange(instance + 0x1Cu, 4)) {
        const std::uint32_t presentation = Read32(instance + 0x1Cu);
        if (memory_.ContainsMappedRange(presentation + 0x7Eu, 1)) {
          Write8(presentation + 0x7Eu, 0);
        }
      }
      if (strikers_nocard_continue_hle_count < 8) {
        std::ostringstream out;
        out << "completed headless Strikers no-card continue at " << Hex(pc)
            << " stack_depth=" << scene_stack_depth;
        if (memory_.ContainsMappedRange(state.gpr[30] + 0x24u, 1)) {
          out << " scene_next=" << Hex(scene_next)
              << " scene_mode=" << static_cast<std::uint32_t>(Read8(state.gpr[30] + 0x24u));
          if (skipped_boot_legal) {
            out << " skipped_boot_legal=1";
          }
        }
        const std::uint32_t capped_depth = std::min<std::uint32_t>(scene_stack_depth, 4);
        for (std::uint32_t i = 0; i < capped_depth; ++i) {
          const std::uint32_t entry_addr = scene_stack_base + i * 4u;
          if (memory_.ContainsMappedRange(entry_addr, 4)) {
            out << " stack" << i << "=" << Read32(entry_addr);
          }
        }
        Log(out.str());
      }
      ++strikers_nocard_continue_hle_count;
      NoteBranch(pc, 0x800B1458u, "hle-strikers-nocard-continue");
      state.pc = 0x800B1458u;
      continue;
    }
    if (is_strikers_image && pc == 0x80282C44u &&
        Read32(state.gpr[13] - 0x45B8u) == 0) {
      ServiceDspTaskComplete("Strikers DSP task wait", 0);
      if (!logged_strikers_dsp_task_wait) {
        Log("completed Strikers DSP task wait through DSP completion service at 0x80282C44");
        logged_strikers_dsp_task_wait = true;
      }
    }
    if (is_strikers_image && pc == 0x8027758Cu && state.gpr[31] == state.gpr[27] &&
        memory_.ContainsMappedRange(state.gpr[31], 8) && Read32(state.gpr[31]) == 0 &&
        Read16(state.gpr[31] + 4u) != (state.gpr[28] & 0xFFFFu)) {
      if (!logged_strikers_audio_table_guard) {
        Log("skipped malformed Strikers audio table self-loop at 0x8027758C");
        logged_strikers_audio_table_guard = true;
      }
      state.gpr[3] = 0;
      NoteBranch(pc, 0x802775A8u, "hle-strikers-audio-table-miss");
      state.pc = 0x802775A8u;
      continue;
    }
    if (is_strikers_image &&
        (pc == 0x801BFDF0u || pc == 0x801E9F54u || pc == 0x801EE340u) &&
        memory_.ContainsMappedRange(state.gpr[3], 1) &&
        Read8(state.gpr[3]) == static_cast<std::uint8_t>('#')) {
      if (strikers_text_asset_skip_count < 8) {
        Log("rejected Strikers text asset in binary parser at " + Hex(pc));
      }
      ++strikers_text_asset_skip_count;
      state.gpr[3] = 0;
      NoteBranch(pc, state.lr, "hle-strikers-text-asset-binary-parser-reject");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && (pc == 0x802823D0u || pc == 0x80281DB0u)) {
      const std::uint32_t queue_count =
          pc == 0x802823D0u ? state.gpr[22] + 0x281u : state.gpr[3] + 0x281u;
      if (memory_.ContainsMappedRange(queue_count, 1) && Read8(queue_count) != 0) {
        Write8(queue_count, 0);
        if (!logged_strikers_arq_queue_drain) {
          Log("completed Strikers ARQ queue drain at " + Hex(pc));
          logged_strikers_arq_queue_drain = true;
        }
      }
    }
    if (pc == 0x8023A744u || pc == 0x8023A968u) {
      const std::uint64_t lhs = (static_cast<std::uint64_t>(state.gpr[3]) << 32) | state.gpr[4];
      const std::uint64_t rhs = (static_cast<std::uint64_t>(state.gpr[5]) << 32) | state.gpr[6];
      const std::uint64_t result64 =
          rhs == 0 ? 0 : (pc == 0x8023A744u ? lhs / rhs : lhs % rhs);
      state.gpr[3] = static_cast<std::uint32_t>(result64 >> 32);
      state.gpr[4] = static_cast<std::uint32_t>(result64 & 0xFFFFFFFFu);
      if (div64_hle_count < 8) {
        Log(std::string(pc == 0x8023A744u ? "completed unsigned div64 HLE " :
                                            "completed unsigned mod64 HLE ") +
            "lhs_hi=" + Hex(static_cast<std::uint32_t>(lhs >> 32)) +
            " lhs_lo=" + Hex(static_cast<std::uint32_t>(lhs & 0xFFFFFFFFu)) +
            " rhs_hi=" + Hex(static_cast<std::uint32_t>(rhs >> 32)) +
            " rhs_lo=" + Hex(static_cast<std::uint32_t>(rhs & 0xFFFFFFFFu)));
      }
      ++div64_hle_count;
      NoteBranch(pc, state.lr, pc == 0x8023A744u ? "hle-div64u" : "hle-mod64u");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && pc == 0x801CD924u) {
      const std::uint32_t requested = std::max<std::uint32_t>(state.gpr[4], 0x0Cu);
      const std::uint32_t alignment = std::max<std::uint32_t>(state.gpr[5], 4u);
      const bool high = (state.gpr[6] & 0xFFu) != 0;
      std::uint32_t payload = 0;
      try {
        payload = StrikersFastAllocate(state.gpr[3], requested, alignment, high);
      } catch (const std::exception&) {
        payload = 0;
      }
      const bool overflow = payload == 0;
      if (overflow) {
        payload = ServeStrikersOverflowAllocation(requested, alignment);
      }
      if (payload == 0) {
        result.ok = false;
        result.stopped = true;
        result.reason = "Strikers overflow allocator exhausted for request " + Hex(requested) +
                        RegisterSummary(state) + BranchSummary(branch_trace);
        break;
      }
      state.gpr[3] = payload;
      NoteBranch(pc, state.lr,
                 overflow ? "hle-strikers-overflow-alloc" : "hle-strikers-fast-alloc");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && pc == 0x801CDC80u && state.gpr[4] >= kStrikersOverflowAllocStart &&
        state.gpr[4] < strikers_overflow_alloc_cursor) {
      std::uint32_t size = 0;
      if (memory_.ContainsMappedRange(state.gpr[4] - 4u, 4)) {
        size = Read32(state.gpr[4] - 4u);
      }
      if (size != 0 && memory_.ContainsMappedRange(state.gpr[4], size)) {
        bool duplicate = false;
        for (const StrikersOverflowFreeBlock& block : strikers_overflow_free_blocks) {
          if (block.payload == state.gpr[4]) {
            duplicate = true;
            break;
          }
        }
        if (!duplicate) {
          strikers_overflow_free_blocks.push_back(
              StrikersOverflowFreeBlock{state.gpr[4], size});
        }
      }
      if (strikers_overflow_free_count < 16) {
        Log("recycled Strikers overflow free ptr=" + Hex(state.gpr[4]) +
            " size=" + Hex(size));
      }
      ++strikers_overflow_free_count;
      state.gpr[3] = 0;
      NoteBranch(pc, state.lr, "hle-strikers-overflow-free");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && pc == 0x801CDC80u) {
      std::uint32_t header = 0;
      if (state.gpr[4] != 0 &&
          !StrikersAllocationHeaderLooksValid(state.gpr[4], &header)) {
        if (strikers_invalid_free_count < 16) {
          Log("ignored Strikers invalid heap free ptr=" + Hex(state.gpr[4]) +
              " heap=" + Hex(state.gpr[3]) +
              " header=" + Hex(header));
        }
        ++strikers_invalid_free_count;
        state.gpr[3] = 0;
        NoteBranch(pc, state.lr, "hle-strikers-invalid-free");
        state.pc = state.lr & ~3u;
        continue;
      }
    }
    if (is_strikers_image && pc == 0x801CDC80u) {
      bool freed = false;
      try {
        freed = StrikersFastFree(state.gpr[3], state.gpr[4]);
      } catch (const std::exception&) {
        freed = false;
      }
      if (freed) {
        state.gpr[3] = 0;
        NoteBranch(pc, state.lr, "hle-strikers-fast-free");
        state.pc = state.lr & ~3u;
        continue;
      }
    }
    if (is_strikers_image && pc == 0x801CDC80u &&
        (state.gpr[4] == 0 || !StrikersFreeListLooksCircular(state.gpr[3]))) {
      if (strikers_overflow_free_count < 16) {
        Log("ignored Strikers heap free ptr=" + Hex(state.gpr[4]) +
            " heap=" + Hex(state.gpr[3]) + " because the free list is not circular");
      }
      ++strikers_overflow_free_count;
      state.gpr[3] = 0;
      NoteBranch(pc, state.lr, "hle-strikers-heap-free");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && pc == 0x801D20C4u) {
      const std::uint32_t aram_end = kAramVirtualStart + config_.aram_size;
      std::uint32_t remaining =
          strikers_overflow_alloc_cursor < aram_end ? aram_end - strikers_overflow_alloc_cursor : 0;
      for (const StrikersOverflowFreeBlock& block : strikers_overflow_free_blocks) {
        remaining = std::max(remaining, block.size);
      }
      state.gpr[3] = remaining & ~0x1Fu;
      if (strikers_virtual_largest_block_hle_count < 12) {
        Log("completed Strikers virtual largest-block HLE remaining=" +
            Hex(state.gpr[3]) + " cursor=" + Hex(strikers_overflow_alloc_cursor));
      }
      ++strikers_virtual_largest_block_hle_count;
      NoteBranch(pc, state.lr, "hle-strikers-virtual-largest-block");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && pc == 0x8022F63Cu) {
      struct DecimalValue {
        std::int32_t exponent = 0;
        std::vector<std::uint8_t> digits;
      };
      const auto ReadDecimal = [&](std::uint32_t address) {
        DecimalValue value;
        value.exponent = static_cast<std::int16_t>(Read16(address + 2u));
        const std::uint32_t length = std::min<std::uint32_t>(Read8(address + 4u), 64u);
        value.digits.reserve(length);
        for (std::uint32_t index = 0; index < length; ++index) {
          value.digits.push_back(static_cast<std::uint8_t>(
              std::min<std::uint32_t>(Read8(address + 5u + index), 9u)));
        }
        return value;
      };
      const DecimalValue lhs = ReadDecimal(state.gpr[4]);
      const DecimalValue rhs = ReadDecimal(state.gpr[5]);
      std::vector<std::uint8_t> digits;
      std::int32_t exponent = lhs.exponent + rhs.exponent;
      if (!lhs.digits.empty() && !rhs.digits.empty()) {
        std::vector<std::uint32_t> product(lhs.digits.size() + rhs.digits.size(), 0);
        for (std::int32_t i = static_cast<std::int32_t>(lhs.digits.size()) - 1; i >= 0; --i) {
          for (std::int32_t j = static_cast<std::int32_t>(rhs.digits.size()) - 1; j >= 0; --j) {
            product[static_cast<std::size_t>(i + j + 1)] +=
                lhs.digits[static_cast<std::size_t>(i)] *
                rhs.digits[static_cast<std::size_t>(j)];
          }
        }
        for (std::int32_t i = static_cast<std::int32_t>(product.size()) - 1; i > 0; --i) {
          product[static_cast<std::size_t>(i - 1)] += product[static_cast<std::size_t>(i)] / 10u;
          product[static_cast<std::size_t>(i)] %= 10u;
        }
        std::size_t first = 0;
        while (first < product.size() && product[first] == 0) {
          ++first;
        }
        for (std::size_t index = first; index < product.size(); ++index) {
          digits.push_back(static_cast<std::uint8_t>(product[index]));
        }
        if (digits.size() > 36u) {
          bool round_up = digits[36] > 5u;
          if (digits[36] == 5u) {
            round_up = (digits[35] & 1u) != 0u;
            for (std::size_t index = 37u; index < digits.size(); ++index) {
              round_up = round_up || digits[index] != 0u;
            }
          }
          digits.resize(36u);
          if (round_up) {
            std::int32_t carry_index = 35;
            while (carry_index >= 0 && digits[static_cast<std::size_t>(carry_index)] == 9u) {
              digits[static_cast<std::size_t>(carry_index)] = 0u;
              --carry_index;
            }
            if (carry_index < 0) {
              digits.insert(digits.begin(), 1u);
              digits.resize(36u);
              ++exponent;
            } else {
              ++digits[static_cast<std::size_t>(carry_index)];
            }
          }
        }
      }
      Write8(state.gpr[3], 0);
      Write8(state.gpr[3] + 1u, 0);
      Write16(state.gpr[3] + 2u, static_cast<std::uint16_t>(exponent));
      Write8(state.gpr[3] + 4u, static_cast<std::uint8_t>(std::min<std::size_t>(digits.size(), 36u)));
      for (std::uint32_t index = 0; index < 36u; ++index) {
        const std::uint8_t digit = index < digits.size() ? digits[index] : 0;
        Write8(state.gpr[3] + 5u + index, digit);
      }
      if (strikers_decimal_hle_count < 8) {
        Log("completed Strikers decimal multiply HLE out=" + Hex(state.gpr[3]) +
            " lhs=" + Hex(state.gpr[4]) + " rhs=" + Hex(state.gpr[5]) +
            " len=" + Hex(static_cast<std::uint32_t>(std::min<std::size_t>(digits.size(), 36u))));
      }
      ++strikers_decimal_hle_count;
      NoteBranch(pc, state.lr, "hle-strikers-decimal-multiply");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (is_strikers_image && pc == 0x8022F63Cu && strikers_decimal_watch_count < 16) {
      const auto DescribeDecimal = [&](std::uint32_t address) {
        std::ostringstream out;
        try {
          out << "addr=" << Hex(address)
              << " sign=" << Hex(Read8(address))
              << " exp=" << static_cast<std::int16_t>(Read16(address + 2u))
              << " len=" << static_cast<std::uint32_t>(Read8(address + 4u))
              << " digits=";
          const std::uint32_t length = std::min<std::uint32_t>(Read8(address + 4u), 12u);
          for (std::uint32_t index = 0; index < length; ++index) {
            out << static_cast<char>('0' + std::min<std::uint32_t>(Read8(address + 5u + index), 9u));
          }
        } catch (const std::exception&) {
          out << "addr=" << Hex(address) << " <unmapped>";
        }
        return out.str();
      };
      Log("watch Strikers decimal multiply out{" + DescribeDecimal(state.gpr[3]) +
          "} lhs{" + DescribeDecimal(state.gpr[4]) +
          "} rhs{" + DescribeDecimal(state.gpr[5]) + "}");
      ++strikers_decimal_watch_count;
    }
    if (is_strikers_image && pc == 0x801CD984u && strikers_alloc_watch_count < 24) {
      std::ostringstream out;
      out << "watch Strikers allocator scan r29=" << Hex(state.gpr[29])
          << " r30=" << Hex(state.gpr[30])
          << " next=";
      try {
        out << Hex(Read32(state.gpr[30]));
      } catch (const std::exception&) {
        out << "<unmapped>";
      }
      out << " free_size=";
      try {
        out << Hex(Read32(state.gpr[30] + 8));
      } catch (const std::exception&) {
        out << "<unmapped>";
      }
      out << " requested=" << Hex(state.gpr[28])
          << " align_mask=" << Hex(state.gpr[27]);
      Log(out.str());
      ++strikers_alloc_watch_count;
    }
    if (is_strikers_image && pc == 0x80245C0Cu &&
        memory_.ContainsMappedRange(state.gpr[3], 1)) {
      bool path_ok = false;
      const std::string path = ReadGuestCString(state.gpr[3], 2048u, path_ok);
      if (path_ok) {
        bool lookup_ok = false;
        const std::uint32_t entry = LookupGuestFstEntry(path, lookup_ok);
        if (lookup_ok) {
          state.gpr[3] = entry;
          if (dvd_convert_path_hle_count < 32) {
            Log("completed DVDConvertPathToEntrynum HLE path=\"" +
                path.substr(0, 160) + "\" entry=" + Hex(entry));
          }
          ++dvd_convert_path_hle_count;
          NoteBranch(pc, state.lr, "hle-dvd-convert-path");
          state.pc = state.lr & ~3u;
          continue;
        }
      }
    }
    if (is_strikers_image && pc == 0x801C397Cu && strikers_pad0_transition_latch != 0 &&
        state.gpr[13] != 0 && memory_.ContainsMappedRange(state.gpr[13] - 0x6048u, 4u)) {
      const std::uint32_t pad_categories = Read32(state.gpr[13] - 0x6048u);
      if (state.gpr[29] == pad_categories &&
          memory_.ContainsMappedRange(pad_categories + 0x380u, 2u)) {
        const std::uint16_t before = static_cast<std::uint16_t>(state.gpr[4] & 0xFFFFu);
        const std::uint16_t after =
            static_cast<std::uint16_t>(before | strikers_pad0_transition_latch);
        state.gpr[4] = (state.gpr[4] & 0xFFFF0000u) | after;
        if (strikers_pad0_transition_latch_log_count < 24u && after != before) {
          Log("preserved Strikers pad0 transition latch buttons=" +
              Hex(strikers_pad0_transition_latch) +
              " transition_before=" + Hex(before) +
              " transition_after=" + Hex(after) +
              " instructions=" + std::to_string(state.instructions));
        }
      }
    }
    if (is_strikers_image && pc == 0x801C3794u && strikers_pad0_transition_latch != 0 &&
        (state.gpr[3] & state.gpr[4] & strikers_pad0_transition_latch) != 0) {
      if (strikers_pad0_transition_latch_log_count < 24u) {
        Log("consumed Strikers pad0 transition latch buttons=" +
            Hex(strikers_pad0_transition_latch) +
            " mask=" + Hex(state.gpr[4]) +
            " matched=" + Hex(state.gpr[3]) +
            " instructions=" + std::to_string(state.instructions));
      }
      ++strikers_pad0_transition_latch_log_count;
      strikers_pad0_transition_latch = 0;
    }
    if (is_strikers_image && pc == 0x801C3808u) {
      const Pad0LiveState pad = Pad0State();
      if (strikers_pad0_transition_latch != 0 &&
          (strikers_pad0_transition_latch & pad.buttons) == 0) {
        if (strikers_pad0_transition_latch_log_count < 24u) {
          Log("cleared released Strikers pad0 transition latch buttons=" +
              Hex(strikers_pad0_transition_latch) +
              " instructions=" + std::to_string(state.instructions));
        }
        ++strikers_pad0_transition_latch_log_count;
        strikers_pad0_transition_latch = 0;
      }
      const std::uint16_t host_pressed =
          static_cast<std::uint16_t>(pad.buttons & ~strikers_pad0_host_previous_buttons);
      if (host_pressed != 0) {
        strikers_pad0_transition_latch |= host_pressed;
        if (strikers_pad0_transition_latch_log_count < 24u) {
          Log("latched Strikers pad0 host press buttons=" + Hex(host_pressed) +
              " active=" + Hex(strikers_pad0_transition_latch) +
              " instructions=" + std::to_string(state.instructions));
        }
      }
      strikers_pad0_host_previous_buttons = pad.buttons;
      std::uint32_t raw_status = 0x8032C348u;
      if (state.gpr[13] != 0 &&
          memory_.ContainsMappedRange(state.gpr[13] - 0x6050u, 4)) {
        const std::uint32_t candidate = Read32(state.gpr[13] - 0x6050u);
        if (memory_.ContainsMappedRange(candidate, 0x30)) {
          raw_status = candidate;
        }
      }
      const auto WritePadStatus = [&](std::uint32_t address, const Pad0LiveState& status,
                                      std::int8_t err) {
        constexpr std::uint16_t kPadTriggerR = 0x0020u;
        constexpr std::uint16_t kPadTriggerL = 0x0040u;
        constexpr std::uint16_t kPadButtonA = 0x0100u;
        constexpr std::uint16_t kPadButtonB = 0x0200u;
        Write16(address, status.buttons);
        Write8(address + 2, static_cast<std::uint8_t>(status.stick_x));
        Write8(address + 3, static_cast<std::uint8_t>(status.stick_y));
        Write8(address + 4, static_cast<std::uint8_t>(status.substick_x));
        Write8(address + 5, static_cast<std::uint8_t>(status.substick_y));
        Write8(address + 6, (status.buttons & kPadTriggerL) != 0 ? 0xFF : 0x00);
        Write8(address + 7, (status.buttons & kPadTriggerR) != 0 ? 0xFF : 0x00);
        Write8(address + 8, (status.buttons & kPadButtonA) != 0 ? 0xFF : 0x00);
        Write8(address + 9, (status.buttons & kPadButtonB) != 0 ? 0xFF : 0x00);
        Write8(address + 10, static_cast<std::uint8_t>(err));
        Write8(address + 11, 0x00);
      };
      WritePadStatus(raw_status, pad, 0);
      const Pad0LiveState disconnected;
      for (std::uint32_t channel = 1; channel < 4; ++channel) {
        WritePadStatus(raw_status + channel * 12u, disconnected, -1);
      }
      if (strikers_pad_status_hle_count < 32 ||
          pad.buttons != strikers_last_logged_pad0_buttons) {
        Log("seeded Strikers PadStatus raw buffer=" + Hex(raw_status) +
            " buttons=" + Hex(pad.buttons) +
            " stick=(" + std::to_string(static_cast<int>(pad.stick_x)) + "," +
            std::to_string(static_cast<int>(pad.stick_y)) + ")" +
            " instructions=" + std::to_string(state.instructions));
        strikers_last_logged_pad0_buttons = pad.buttons;
      }
      ++strikers_pad_status_hle_count;
    }
    if (pc == 0x8025AF84u && memory_.ContainsMappedRange(state.gpr[3], 48)) {
      const std::uint32_t status = state.gpr[3];
      const Pad0LiveState pad = Pad0State();
      const auto WritePadStatus = [&](std::uint32_t address, const Pad0LiveState& status,
                                      std::int8_t err) {
        constexpr std::uint16_t kPadTriggerR = 0x0020u;
        constexpr std::uint16_t kPadTriggerL = 0x0040u;
        constexpr std::uint16_t kPadButtonA = 0x0100u;
        constexpr std::uint16_t kPadButtonB = 0x0200u;
        Write16(address, status.buttons);
        Write8(address + 2, static_cast<std::uint8_t>(status.stick_x)); // stickX
        Write8(address + 3, static_cast<std::uint8_t>(status.stick_y)); // stickY
        Write8(address + 4, static_cast<std::uint8_t>(status.substick_x)); // substickX
        Write8(address + 5, static_cast<std::uint8_t>(status.substick_y)); // substickY
        Write8(address + 6, (status.buttons & kPadTriggerL) != 0 ? 0xFF : 0x00); // triggerL
        Write8(address + 7, (status.buttons & kPadTriggerR) != 0 ? 0xFF : 0x00); // triggerR
        Write8(address + 8, (status.buttons & kPadButtonA) != 0 ? 0xFF : 0x00); // analogA
        Write8(address + 9, (status.buttons & kPadButtonB) != 0 ? 0xFF : 0x00); // analogB
        Write8(address + 10, static_cast<std::uint8_t>(err));
        Write8(address + 11, 0x00);
      };
      WritePadStatus(status, pad, 0);
      const Pad0LiveState disconnected;
      for (std::uint32_t channel = 1; channel < 4; ++channel) {
        WritePadStatus(status + channel * 12u, disconnected, -1);
      }
      state.gpr[3] = 0x80000000u;
      if (pad_read_hle_count < 24) {
        Log("completed PADRead HLE status=" + Hex(status) +
            " buttons=" + Hex(pad.buttons) +
            " instructions=" + std::to_string(state.instructions));
      }
      ++pad_read_hle_count;
      NoteBranch(pc, state.lr, "hle-pad-read");
      state.pc = state.lr & ~3u;
      continue;
    }
    if (pc == 0x8024516Cu) {
      const std::uint32_t destination = state.gpr[3];
      const std::uint32_t size = state.gpr[4];
      const std::uint32_t disc_offset = state.gpr[5];
      const std::uint32_t callback = state.gpr[6] & ~3u;
      const std::uint32_t caller_return = state.lr & ~3u;
      bool ok = false;
      try {
        ok = memory_.ContainsMappedRange(destination, size) &&
             ReadDiscToMemory(destination, disc_offset, size);
      } catch (const std::exception&) {
        ok = false;
      }
      if (!ok) {
        if (!logged_dvd_low_read_failure) {
          Log("failed native DVDLowRead HLE from " + Hex(disc_offset) + " to " +
              Hex(destination) + "+" + Hex(size));
          logged_dvd_low_read_failure = true;
        }
        state.gpr[3] = 0;
        NoteBranch(pc, caller_return, "hle-dvd-read-fail");
        state.pc = caller_return;
        continue;
      }
      if (dvd_read_log_count < 128) {
        Log("completed native DVDLowRead HLE from " + Hex(disc_offset) + " to " +
            Hex(destination) + "+" + Hex(size) + " callback=" + Hex(callback));
        ++dvd_read_log_count;
      }
      state.gpr[3] = 1;
      if (callback != 0 && memory_.ContainsMem1Range(callback, 4)) {
        pending_callbacks.push_back(
            PendingCallback{callback, 1, size, state.instructions + 4096u});
        if (dvd_read_log_count < 128) {
          Log("scheduled native DVDLowRead callback " + Hex(callback) +
              " result=0x00000001 size=" + Hex(size));
        }
      }
      NoteBranch(pc, caller_return, "hle-dvd-read");
      state.pc = caller_return;
      continue;
    }
    if (pc == 0x80247CC8u) {
      const std::uint32_t command_block = state.gpr[3];
      const std::uint32_t destination = state.gpr[4];
      const std::uint32_t size = state.gpr[5];
      const std::uint32_t disc_offset = state.gpr[6];
      const std::uint32_t callback = state.gpr[7] & ~3u;
      const std::uint32_t caller_return = state.lr & ~3u;
      bool ok = false;
      try {
        ok = memory_.ContainsMappedRange(command_block, 0x2Cu) &&
             memory_.ContainsMappedRange(destination, size) &&
             ReadDiscToMemory(destination, disc_offset, size);
      } catch (const std::exception&) {
        ok = false;
      }
      if (!ok) {
        if (!logged_dvd_low_read_failure) {
          Log("failed native DVDReadAsyncPrio HLE from " + Hex(disc_offset) + " to " +
              Hex(destination) + "+" + Hex(size));
          logged_dvd_low_read_failure = true;
        }
        if (memory_.ContainsMappedRange(command_block + 0x0Cu, 4)) {
          Write32(command_block + 0x0Cu, 0xFFFFFFFFu);
        }
        state.gpr[3] = 0;
        NoteBranch(pc, caller_return, "hle-dvd-async-read-fail");
        state.pc = caller_return;
        continue;
      }
      Write32(command_block + 0x08u, 1);
      Write32(command_block + 0x0Cu, 0);
      Write32(command_block + 0x10u, disc_offset);
      Write32(command_block + 0x14u, size);
      Write32(command_block + 0x18u, destination);
      Write32(command_block + 0x20u, size);
      Write32(command_block + 0x28u, callback);
      if (dvd_read_log_count < 128) {
        Log("completed native DVDReadAsyncPrio HLE from " + Hex(disc_offset) + " to " +
            Hex(destination) + "+" + Hex(size) + " callback=" + Hex(callback));
        ++dvd_read_log_count;
      }
      if (callback != 0 && memory_.ContainsMem1Range(callback, 4)) {
        pending_callbacks.push_back(
            PendingCallback{callback, size, command_block, state.instructions + 4096u});
        if (dvd_read_log_count < 128) {
          Log("scheduled native DVDReadAsyncPrio callback " + Hex(callback) +
              " result=" + Hex(size) + " block=" + Hex(command_block));
        }
      }
      state.gpr[3] = 1;
      NoteBranch(pc, caller_return, "hle-dvd-async-read");
      state.pc = caller_return;
      continue;
    }
    if (pc == 0x800050B4u) {
      const std::uint64_t dest = state.gpr[3];
      const std::uint64_t length = state.gpr[5];
      const std::uint64_t stack = state.gpr[1];
      if ((state.gpr[4] & 0xFFu) == 0 && length != 0 && dest <= stack && stack < dest + length) {
        if (memset_hle_count < 8) {
          Log("skipped stack-spanning zero-fill " + Hex(state.gpr[3]) + "+" + Hex(state.gpr[5]));
        }
        ++memset_hle_count;
        NoteBranch(pc, state.lr, "hle-zero-fill");
        state.pc = state.lr;
        continue;
      }
      if (length == 0 || (dest <= 0xFFFFFFFFu &&
                          memory_.ContainsMappedRange(static_cast<std::uint32_t>(dest),
                                                      static_cast<std::size_t>(length)))) {
        if (length != 0) {
          memory_.Fill(static_cast<std::uint32_t>(dest),
                       static_cast<std::uint8_t>(state.gpr[4] & 0xFFu),
                       static_cast<std::size_t>(length));
        }
        if (memset_hle_count < 8) {
          Log("completed native memset HLE dest=" + Hex(state.gpr[3]) +
              " value=" + Hex(state.gpr[4] & 0xFFu) +
              " size=" + Hex(state.gpr[5]));
        }
        ++memset_hle_count;
        NoteBranch(pc, state.lr, "hle-memset");
        state.pc = state.lr;
        continue;
      }
    }
    if (pc == 0x8000519Cu) {
      const std::uint32_t destination = state.gpr[3];
      const std::uint32_t source = state.gpr[4];
      const std::uint32_t length = state.gpr[5];
      if (length == 0 || (memory_.ContainsMappedRange(destination, length) &&
                          memory_.ContainsMappedRange(source, length))) {
        if (length != 0) {
          std::vector<std::uint8_t> buffer(length);
          for (std::uint32_t index = 0; index < length; ++index) {
            buffer[index] = memory_.Read8(source + index);
          }
          memory_.WriteBlock(destination, buffer.data(), buffer.size());
        }
        if (memmove_hle_count < 8) {
          Log("completed native memmove HLE src=" + Hex(source) +
              " dest=" + Hex(destination) + " size=" + Hex(length));
        }
        ++memmove_hle_count;
        NoteBranch(pc, state.lr, "hle-memmove");
        state.pc = state.lr;
        continue;
      }
    }
    if (pc == 0x8025DF30u) {
      ServiceViRetrace("VIWaitForRetrace");
      if (!logged_vi_wait) {
        Log("completed VIWaitForRetrace through VI retrace service at 0x8025DF30");
        logged_vi_wait = true;
      }
      NoteBranch(pc, state.lr, "hle-vi-wait");
      state.pc = state.lr;
      continue;
    }
    if (pc == 0x80257CC0u) {
      state.gpr[3] = 0;
      if (!logged_reset_button) {
        Log("returned headless reset-button state at 0x80257CC0");
        logged_reset_button = true;
      }
      NoteBranch(pc, state.lr, "hle-reset-button");
      state.pc = state.lr;
      continue;
    }
    if ((pc == 0x8024D860u || pc == 0x8024D8E0u) && state.gpr[13] != 0 &&
        Read8(state.gpr[13] - 0x4968u) == 0) {
      ServiceGxDrawDone("GXWaitDrawDone");
      if (!logged_gx_draw_done_wait) {
        Log("completed GX draw-done wait through GX finish service at " + Hex(pc));
        logged_gx_draw_done_wait = true;
      }
      const std::uint32_t resume_pc = pc == 0x8024D860u ? 0x8024D874u : 0x8024D8F4u;
      NoteBranch(pc, resume_pc, "hle-gx-draw-done");
      state.pc = resume_pc;
      continue;
    }
    if (pc == 0x8025DF58u && Read32(state.gpr[13] - 0x4834u) == state.gpr[30]) {
      ServiceViRetrace("VI retrace spin");
      if (!logged_vi_retrace_wait) {
        Log("completed VI retrace spin through VI retrace service at 0x8025DF58");
        logged_vi_retrace_wait = true;
      }
    }
    if (pc == 0x80231DE8u) {
      state.gpr[3] = 0;
      NoteBranch(pc, state.lr, "stub-format");
      state.pc = state.lr;
      continue;
    }
	    if (pc == 0x80254A1Cu || pc == 0x80254A4Cu || pc == 0x80254A78u ||
	        pc == 0x80254AA4u || pc == 0x80254AD0u) {
      if (pc == 0x80254AA4u && state.gpr[4] != 0 &&
          memory_.ContainsMappedRange(state.gpr[3], state.gpr[4])) {
        memory_.Fill(state.gpr[3], 0, state.gpr[4]);
      }
      if (cache_hle_count < 8) {
        Log("completed native cache HLE pc=" + Hex(pc) +
            " addr=" + Hex(state.gpr[3]) + " size=" + Hex(state.gpr[4]));
      }
      ++cache_hle_count;
      NoteBranch(pc, state.lr & ~3u, "hle-cache");
	      state.pc = state.lr & ~3u;
	      continue;
	    }
	    if (is_strikers_image &&
	        (pc == 0x801D8B14u || pc == 0x801B6948u || pc == 0x801D8BD0u) &&
	        memory_.ContainsMappedRange(state.gpr[3], 64) &&
	        memory_.ContainsMappedRange(state.gpr[4], 64)) {
	      std::array<std::uint8_t, 64> matrix_bytes{};
	      for (std::uint32_t i = 0; i < matrix_bytes.size(); ++i) {
	        matrix_bytes[i] = Read8(state.gpr[3] + i);
	      }
	      memory_.WriteBlock(state.gpr[4], matrix_bytes.data(), matrix_bytes.size());
	      LogMatrixHle(pc, "StrikersGLMatrixGet");
	      ReturnFromNativeHle(pc, "hle-strikers-gl-matrix-get");
	      continue;
	    }
    if (is_strikers_image && pc == 0x801D8C00u &&
        memory_.ContainsMappedRange(state.gpr[3], 64) &&
        memory_.ContainsMappedRange(state.gpr[4], 64)) {
      CopyGuestBytes(state.gpr[3], state.gpr[4], 64u);
      LogMatrixHle(pc, "GLMatrixStackGetTop");
      ReturnFromNativeHle(pc, "hle-strikers-matrix-stack-get-top");
      continue;
    }
    if (is_strikers_image && pc == 0x801D8C84u &&
        memory_.ContainsMappedRange(state.gpr[3], 0x90u)) {
      const std::uint32_t depth = Read32(state.gpr[3] + 0x8Cu);
      const std::uint32_t buffer = Read32(state.gpr[3] + 0x80u);
      if (depth != 0) {
        const std::uint32_t new_depth = depth - 1u;
        const std::uint32_t source = buffer + new_depth * 64u;
        if (memory_.ContainsMappedRange(source, 64u)) {
          Write32(state.gpr[3] + 0x8Cu, new_depth);
          CopyGuestBytes(source, state.gpr[3], 64u);
          Write8(state.gpr[3] + 0x84u, 1u);
          LogMatrixHle(pc, "GLMatrixStackPop");
          ReturnFromNativeHle(pc, "hle-strikers-matrix-stack-pop");
          continue;
        }
      }
    }
    if (is_strikers_image && pc == 0x801D8D28u &&
        memory_.ContainsMappedRange(state.gpr[3], 0x90u)) {
      const std::uint32_t depth = Read32(state.gpr[3] + 0x8Cu);
      const std::uint32_t buffer = Read32(state.gpr[3] + 0x80u);
      const std::uint32_t target = buffer + depth * 64u;
      if (memory_.ContainsMappedRange(target, 64u)) {
        Write32(state.gpr[3] + 0x8Cu, depth + 1u);
        CopyGuestBytes(state.gpr[3], target, 64u);
        Write8(state.gpr[3] + 0x84u, 1u);
        LogMatrixHle(pc, "GLMatrixStackPush");
        ReturnFromNativeHle(pc, "hle-strikers-matrix-stack-push");
        continue;
      }
    }
    if (is_strikers_image && pc == 0x801D8DCCu &&
        memory_.ContainsMappedRange(state.gpr[3], 0x88u) &&
        memory_.ContainsMappedRange(state.gpr[4], 64u)) {
      std::array<float, 16> current{};
      std::array<float, 16> incoming{};
      std::array<float, 16> out{};
      for (std::uint32_t i = 0; i < 16; ++i) {
        current[i] = ReadGuestFloat(state.gpr[3] + i * 4u);
        incoming[i] = ReadGuestFloat(state.gpr[4] + i * 4u);
      }
      for (std::uint32_t row = 0; row < 4; ++row) {
        for (std::uint32_t col = 0; col < 4; ++col) {
          float value = 0.0f;
          for (std::uint32_t k = 0; k < 4; ++k) {
            value += incoming[row * 4u + k] * current[k * 4u + col];
          }
          out[row * 4u + col] = value;
        }
      }
      for (std::uint32_t i = 0; i < 16; ++i) {
        WriteGuestFloat(state.gpr[3] + i * 4u, out[i]);
      }
      Write8(state.gpr[3] + 0x84u, 1u);
      LogMatrixHle(pc, "GLMatrixStackMult");
      ReturnFromNativeHle(pc, "hle-strikers-matrix-stack-mult");
      continue;
    }
    if (is_strikers_image && pc == 0x80191D64u &&
        memory_.ContainsMappedRange(state.gpr[4], 0x4Au)) {
      state.gpr[3] = state.gpr[4];
      if (strikers_packet_modify_hle_count < 12u) {
        Log("completed Strikers model packet modifier HLE view=" + Hex(state.gpr[3]) +
            " packet=" + Hex(state.gpr[4]));
      }
      ++strikers_packet_modify_hle_count;
      ReturnFromNativeHle(pc, "hle-strikers-model-packet-modify");
      continue;
    }
    if (is_strikers_image && (pc == 0x801DBB48u || pc == 0x801DBB0Cu) &&
        memory_.ContainsMappedRange(state.gpr[3], 4u) &&
        memory_.ContainsMappedRange(state.gpr[4], 8u)) {
      const std::uint32_t list_slot = state.gpr[3];
      const std::uint32_t node = state.gpr[4];
      const std::uint32_t head = Read32(list_slot);
      if (head == 0) {
        Write32(list_slot, node);
        Write32(node, node);
        Write32(node + 4u, node);
      } else if (memory_.ContainsMappedRange(head, 8u)) {
        const std::uint32_t previous = Read32(head);
        if (memory_.ContainsMappedRange(previous, 8u)) {
          Write32(previous + 4u, node);
          Write32(node, previous);
          Write32(node + 4u, head);
          Write32(head, node);
        }
      }
      if (pc == 0x801DBB0Cu) {
        Write32(list_slot, node);
      }
      if (strikers_ring_add_hle_count < 12u) {
        Log("completed Strikers render-list ring add HLE slot=" + Hex(list_slot) +
            " node=" + Hex(node) + " pc=" + Hex(pc));
      }
      ++strikers_ring_add_hle_count;
      ReturnFromNativeHle(pc, pc == 0x801DBB0Cu ? "hle-strikers-ring-add-end"
                                                : "hle-strikers-ring-add-start");
      continue;
    }
    if (is_strikers_image && pc == 0x801B5918u &&
        memory_.ContainsMappedRange(state.gpr[3], 0x70u)) {
      const std::uint32_t index = Read32(state.gpr[3] + 0x64u);
      const std::uint32_t destination = Read32(state.gpr[3] + 0x1Au) + index * 4u;
      if (memory_.ContainsMappedRange(destination, 4u)) {
        Write16(destination, static_cast<std::uint16_t>(state.gpr[4]));
        Write16(destination + 2u, static_cast<std::uint16_t>(state.gpr[5]));
        Write32(state.gpr[3] + 0x6Cu, Read32(state.gpr[3] + 0x6Cu) + 1u);
        if (strikers_mesh_writer_hle_count < 12u) {
          Log("completed Strikers mesh texcoord-short HLE writer=" + Hex(state.gpr[3]));
        }
        ++strikers_mesh_writer_hle_count;
        ReturnFromNativeHle(pc, "hle-strikers-mesh-texcoord-short");
        continue;
      }
    }
    if (is_strikers_image && pc == 0x801B5940u &&
        memory_.ContainsMappedRange(state.gpr[3], 0x70u) &&
        memory_.ContainsMappedRange(state.gpr[4], 8u) &&
        state.gpr[2] != 0 && memory_.ContainsMappedRange(state.gpr[2] - 0x5DB0u, 4u)) {
      const std::uint32_t index = Read32(state.gpr[3] + 0x64u);
      const std::uint32_t destination = Read32(state.gpr[3] + 0x1Au) + index * 4u;
      if (memory_.ContainsMappedRange(destination, 4u)) {
        const float scale = ReadGuestFloat(state.gpr[2] - 0x5DB0u);
        const auto to_s16 = [](float value) {
          return static_cast<std::uint16_t>(
              static_cast<std::int32_t>(std::trunc(value)));
        };
        Write16(destination, to_s16(ReadGuestFloat(state.gpr[4]) * scale));
        Write16(destination + 2u, to_s16(ReadGuestFloat(state.gpr[4] + 4u) * scale));
        Write32(state.gpr[3] + 0x6Cu, Read32(state.gpr[3] + 0x6Cu) + 1u);
        if (strikers_mesh_writer_hle_count < 12u) {
          Log("completed Strikers mesh texcoord HLE writer=" + Hex(state.gpr[3]));
        }
        ++strikers_mesh_writer_hle_count;
        ReturnFromNativeHle(pc, "hle-strikers-mesh-texcoord");
        continue;
      }
    }
    if (is_strikers_image && pc == 0x801B599Cu &&
        memory_.ContainsMappedRange(state.gpr[3], 0x70u) &&
        memory_.ContainsMappedRange(state.gpr[4], 12u)) {
      const std::uint32_t writer = state.gpr[3];
      const std::uint32_t source = state.gpr[4];
      const std::uint32_t index = Read32(writer + 0x64u);
      const std::uint32_t mode_address = 0x802A042Cu;
      const bool packed_normals =
          memory_.ContainsMappedRange(mode_address, 4u) && Read32(mode_address) == 3u;
      bool wrote_normal = false;
      if (packed_normals) {
        const std::uint32_t destination = Read32(writer + 0x0Eu) + index * 3u;
        if (memory_.ContainsMappedRange(destination, 3u) &&
            state.gpr[2] != 0 && memory_.ContainsMappedRange(state.gpr[2] - 0x5DACu, 4u)) {
          const float x = ReadGuestFloat(source);
          const float y = ReadGuestFloat(source + 4u);
          const float z = ReadGuestFloat(source + 8u);
          const float length2 = x * x + y * y + z * z;
          const float scale = ReadGuestFloat(state.gpr[2] - 0x5DACu);
          const float inv_length = length2 > 0.0f ? 1.0f / std::sqrt(length2) : 0.0f;
          const auto to_s8 = [](float value) {
            return static_cast<std::uint8_t>(
                static_cast<std::int32_t>(std::trunc(value)));
          };
          Write8(destination, to_s8(x * inv_length * scale));
          Write8(destination + 1u, to_s8(y * inv_length * scale));
          Write8(destination + 2u, to_s8(z * inv_length * scale));
          wrote_normal = true;
        }
      } else {
        const std::uint32_t destination = Read32(writer + 0x0Eu) + index * 12u;
        if (memory_.ContainsMappedRange(destination, 12u)) {
          CopyGuestBytes(source, destination, 12u);
          wrote_normal = true;
        }
      }
      if (!wrote_normal) {
        // Let the guest helper handle unusual mesh-writer state.
      } else {
        Write32(writer + 0x6Cu, Read32(writer + 0x6Cu) + 1u);
        if (strikers_mesh_writer_hle_count < 12u) {
          Log("completed Strikers mesh normal HLE writer=" + Hex(writer));
        }
        ++strikers_mesh_writer_hle_count;
        ReturnFromNativeHle(pc, "hle-strikers-mesh-normal");
        continue;
      }
    }
    if (is_strikers_image && pc == 0x801B5AB4u &&
        memory_.ContainsMappedRange(state.gpr[3], 0x6Cu)) {
      state.gpr[3] = Read32(state.gpr[3] + 0x64u) == Read32(state.gpr[3] + 0x68u) ? 1u : 0u;
      if (strikers_mesh_writer_hle_count < 12u) {
        Log("completed Strikers mesh writer end HLE result=" + Hex(state.gpr[3]));
      }
      ++strikers_mesh_writer_hle_count;
      ReturnFromNativeHle(pc, "hle-strikers-mesh-writer-end");
      continue;
    }
    if (is_strikers_image && pc == 0x801B6A68u && state.gpr[13] != 0) {
      const std::uint32_t kind = state.gpr[4] < 3u ? 1u : 0u;
      const std::uint32_t slot_offset = kind * 4u;
      const std::uint32_t frame_index_address = state.gpr[13] - 0x5050u;
      const std::uint32_t limit_address = state.gpr[13] - 0x60F0u + slot_offset;
      if (memory_.ContainsMappedRange(frame_index_address, 4u) &&
          memory_.ContainsMappedRange(limit_address, 4u)) {
        const std::uint32_t frame_index = Read32(frame_index_address);
        const std::uint32_t frame_slot_offset = frame_index * 8u + slot_offset;
        const std::uint32_t cursor_slot = 0x8032BD18u + frame_slot_offset;
        const std::uint32_t base_slot = 0x8032BD08u + frame_slot_offset;
        if (memory_.ContainsMappedRange(cursor_slot, 4u) &&
            memory_.ContainsMappedRange(base_slot, 4u)) {
          const std::uint32_t cursor = Read32(cursor_slot);
          const std::uint32_t base = Read32(base_slot);
          const std::uint32_t aligned = (base + cursor + 0x1Fu) & ~0x1Fu;
          const std::uint32_t padding = aligned - base;
          const std::uint32_t new_cursor = state.gpr[3] + padding;
          if (new_cursor <= Read32(limit_address)) {
            Write32(cursor_slot, new_cursor);
            state.gpr[3] = aligned;
          } else {
            state.gpr[3] = 0;
          }
          if (strikers_frame_alloc_hle_count < 16u) {
            Log("completed Strikers frame alloc HLE result=" + Hex(state.gpr[3]) +
                " size=" + Hex(new_cursor) + " kind=" + Hex(state.gpr[4]));
          }
          ++strikers_frame_alloc_hle_count;
          ReturnFromNativeHle(pc, "hle-strikers-frame-alloc");
          continue;
        }
      }
    }
    if (is_strikers_image && pc == 0x801DC248u && state.gpr[13] != 0) {
      const std::uint32_t table_entry = 0x80301F50u + state.gpr[3] * 8u;
      const std::uint32_t state_word_address = state.gpr[13] - 0x4D38u;
      if (memory_.ContainsMappedRange(table_entry, 8u) &&
          memory_.ContainsMappedRange(state_word_address, 4u)) {
        const std::uint32_t first_bit = Read32(table_entry);
        const std::uint32_t bit_count = Read32(table_entry + 4u);
        std::uint32_t current = Read32(state_word_address);
        std::uint32_t previous = 0;
        for (std::uint32_t bit = 0; bit < bit_count && bit < 32u; ++bit) {
          const std::uint32_t bit_mask = 1u << bit;
          const std::uint32_t state_mask = 1u << (first_bit + bit);
          if ((current & state_mask) != 0) {
            previous |= bit_mask;
          }
          if ((state.gpr[4] & bit_mask) != 0) {
            current |= state_mask;
          } else {
            current &= ~state_mask;
          }
        }
        Write32(state_word_address, current);
        state.gpr[3] = previous;
        if (strikers_raster_state_hle_count < 16u) {
          Log("completed Strikers raster state HLE state=" + Hex(state.gpr[3]) +
              " bits=" + Hex(bit_count));
        }
        ++strikers_raster_state_hle_count;
        ReturnFromNativeHle(pc, "hle-strikers-raster-state");
        continue;
      }
    }
    if (is_strikers_image && pc == 0x801C42A0u &&
        memory_.ContainsMappedRange(state.gpr[3], 64u) &&
        memory_.ContainsMappedRange(state.gpr[4], 64u) &&
        memory_.ContainsMappedRange(state.gpr[5], 64u)) {
      WriteGuestMtx44Product(state.gpr[3], state.gpr[4], state.gpr[5]);
      LogMatrixHle(pc, "nlMultMatrices");
      ReturnFromNativeHle(pc, "hle-strikers-nl-mult-matrices");
      continue;
    }
	    if (pc == 0x802529D8u && memory_.ContainsMappedRange(state.gpr[3], 64)) {
      for (std::uint32_t row = 0; row < 4; ++row) {
        for (std::uint32_t col = 0; col < 4; ++col) {
          WriteGuestFloat(state.gpr[3] + (row * 4u + col) * 4u,
                          row == col ? 1.0f : 0.0f);
        }
      }
      LogMatrixHle(pc, "PSMTX44Identity");
      ReturnFromNativeHle(pc, "hle-mtx44-identity");
      continue;
    }
    if (pc == 0x80252A0Cu &&
        memory_.ContainsMappedRange(state.gpr[3], 64) &&
        memory_.ContainsMappedRange(state.gpr[4], 64)) {
      std::array<float, 16> values{};
      for (std::uint32_t i = 0; i < 16; ++i) {
        values[i] = ReadGuestFloat(state.gpr[3] + i * 4u);
      }
      for (std::uint32_t i = 0; i < 16; ++i) {
        WriteGuestFloat(state.gpr[4] + i * 4u, values[i]);
      }
      LogMatrixHle(pc, "PSMTX44Copy");
      ReturnFromNativeHle(pc, "hle-mtx44-copy");
      continue;
    }
    if (pc == 0x80252A50u &&
        memory_.ContainsMappedRange(state.gpr[3], 64) &&
        memory_.ContainsMappedRange(state.gpr[4], 64) &&
        memory_.ContainsMappedRange(state.gpr[5], 64)) {
      WriteGuestMtx44Product(state.gpr[5], state.gpr[3], state.gpr[4]);
      LogMatrixHle(pc, "PSMTX44Concat");
      ReturnFromNativeHle(pc, "hle-mtx44-concat");
      continue;
    }
    if (pc == 0x80252B54u &&
        memory_.ContainsMappedRange(state.gpr[3], 64) &&
        memory_.ContainsMappedRange(state.gpr[4], 64)) {
      std::array<float, 16> in{};
      for (std::uint32_t i = 0; i < 16; ++i) {
        in[i] = ReadGuestFloat(state.gpr[3] + i * 4u);
      }
      for (std::uint32_t row = 0; row < 4; ++row) {
        for (std::uint32_t col = 0; col < 4; ++col) {
          WriteGuestFloat(state.gpr[4] + (row * 4u + col) * 4u, in[col * 4u + row]);
        }
      }
      LogMatrixHle(pc, "PSMTX44Transpose");
      ReturnFromNativeHle(pc, "hle-mtx44-transpose");
      continue;
    }
    if (pc == 0x80252FA8u && memory_.ContainsMappedRange(state.gpr[3], 64)) {
      const float sx = static_cast<float>(state.fpr[1]);
      const float sy = static_cast<float>(state.fpr[2]);
      const float sz = static_cast<float>(state.fpr[3]);
      const std::array<float, 16> values{
          sx, 0.0f, 0.0f, 0.0f,
          0.0f, sy, 0.0f, 0.0f,
          0.0f, 0.0f, sz, 0.0f,
          0.0f, 0.0f, 0.0f, 1.0f};
      for (std::uint32_t i = 0; i < 16; ++i) {
        WriteGuestFloat(state.gpr[3] + i * 4u, values[i]);
      }
      LogMatrixHle(pc, "PSMTX44Scale");
      ReturnFromNativeHle(pc, "hle-mtx44-scale");
      continue;
    }
    if (pc == 0x80252654u && memory_.ContainsMappedRange(state.gpr[3], 48)) {
      const std::array<float, 12> values{
          1.0f, 0.0f, 0.0f, 0.0f,
          0.0f, 1.0f, 0.0f, 0.0f,
          0.0f, 0.0f, 1.0f, 0.0f};
      for (std::uint32_t i = 0; i < 12; ++i) {
        WriteGuestFloat(state.gpr[3] + i * 4u, values[i]);
      }
      LogMatrixHle(pc, "PSMTXIdentity");
      ReturnFromNativeHle(pc, "hle-mtx-identity");
      continue;
    }
    if (pc == 0x80252680u &&
        memory_.ContainsMappedRange(state.gpr[3], 48) &&
        memory_.ContainsMappedRange(state.gpr[4], 48) &&
        memory_.ContainsMappedRange(state.gpr[5], 48)) {
      std::array<float, 12> a{};
      std::array<float, 12> b{};
      std::array<float, 12> out{};
      for (std::uint32_t i = 0; i < 12; ++i) {
        a[i] = ReadGuestFloat(state.gpr[3] + i * 4u);
        b[i] = ReadGuestFloat(state.gpr[4] + i * 4u);
      }
      for (std::uint32_t row = 0; row < 3; ++row) {
        for (std::uint32_t col = 0; col < 3; ++col) {
          float value = 0.0f;
          for (std::uint32_t k = 0; k < 3; ++k) {
            value += a[row * 4u + k] * b[k * 4u + col];
          }
          out[row * 4u + col] = value;
        }
        out[row * 4u + 3u] = a[row * 4u + 0u] * b[3u] +
                             a[row * 4u + 1u] * b[7u] +
                             a[row * 4u + 2u] * b[11u] +
                             a[row * 4u + 3u];
      }
      for (std::uint32_t i = 0; i < 12; ++i) {
        WriteGuestFloat(state.gpr[5] + i * 4u, out[i]);
      }
      LogMatrixHle(pc, "PSMTXConcat");
      ReturnFromNativeHle(pc, "hle-mtx-concat");
      continue;
    }
    if (pc == 0x80252814u && memory_.ContainsMappedRange(state.gpr[3], 48)) {
      const float tx = static_cast<float>(state.fpr[1]);
      const float ty = static_cast<float>(state.fpr[2]);
      const float tz = static_cast<float>(state.fpr[3]);
      const std::array<float, 12> values{
          1.0f, 0.0f, 0.0f, tx,
          0.0f, 1.0f, 0.0f, ty,
          0.0f, 0.0f, 1.0f, tz};
      for (std::uint32_t i = 0; i < 12; ++i) {
        WriteGuestFloat(state.gpr[3] + i * 4u, values[i]);
      }
      LogMatrixHle(pc, "PSMTXTrans");
      ReturnFromNativeHle(pc, "hle-mtx-trans");
      continue;
    }
    if (pc == 0x80252848u && memory_.ContainsMappedRange(state.gpr[3], 48)) {
      const float sx = static_cast<float>(state.fpr[1]);
      const float sy = static_cast<float>(state.fpr[2]);
      const float sz = static_cast<float>(state.fpr[3]);
      const std::array<float, 12> values{
          sx, 0.0f, 0.0f, 0.0f,
          0.0f, sy, 0.0f, 0.0f,
          0.0f, 0.0f, sz, 0.0f};
      for (std::uint32_t i = 0; i < 12; ++i) {
        WriteGuestFloat(state.gpr[3] + i * 4u, values[i]);
      }
      LogMatrixHle(pc, "PSMTXScale");
      ReturnFromNativeHle(pc, "hle-mtx-scale");
      continue;
    }
    if (pc == 0x80239388u) {
      CompleteUnaryMathHle(pc, "atan", std::atan);
      continue;
    }
    if (pc == 0x802395A0u) {
      CompleteUnaryMathHle(pc, "ceil", std::ceil);
      continue;
    }
    if (pc == 0x8023970Cu) {
      CompleteUnaryMathHle(pc, "floor", std::floor);
      continue;
    }
    if (pc == 0x80239BA0u) {
      CompleteUnaryMathHle(pc, "sin", std::sin);
      continue;
    }
    if (pc == 0x80239C78u) {
      CompleteUnaryMathHle(pc, "tan", std::tan);
      continue;
    }
    if (pc == 0x80239CF0u) {
      CompleteUnaryMathHle(pc, "acos", std::acos);
      continue;
    }
    if (pc == 0x80239D10u) {
      CompleteBinaryMathHle(pc, "fmod", std::fmod);
      continue;
    }
    if (pc == 0x80239D30u || pc == 0x802375BCu) {
      CompleteBinaryMathHle(pc, "pow", std::pow);
      continue;
    }
    if (pc == 0x80239D50u) {
      CompleteUnaryMathHle(pc, "sqrt", std::sqrt);
      continue;
    }
    if (pc == 0x8009FC38u) {
      state.gpr[3] = GuestCharUpper(static_cast<std::uint8_t>(state.gpr[3] & 0xFFu));
      LogStringHle(pc, "nlToUpper");
      ReturnFromNativeHle(pc, "hle-nl-to-upper");
      continue;
    }
    if ((pc == 0x8009FB74u || pc == 0x8009FBF8u) &&
        memory_.ContainsMappedRange(state.gpr[3], 1) &&
        memory_.ContainsMappedRange(state.gpr[4], 1)) {
      const bool insensitive = pc == 0x8009FB74u;
      std::uint32_t lhs = state.gpr[3];
      std::uint32_t rhs = state.gpr[4];
      std::int32_t result_value = 0;
      for (std::uint32_t index = 0; index < 4096u; ++index) {
        if (!memory_.ContainsMappedRange(lhs + index, 1) ||
            !memory_.ContainsMappedRange(rhs + index, 1)) {
          result_value = 0;
          break;
        }
        std::uint8_t a = Read8(lhs + index);
        std::uint8_t b = Read8(rhs + index);
        if (insensitive) {
          a = GuestCharUpper(a);
          b = GuestCharUpper(b);
        }
        if (a != b || a == 0 || b == 0) {
          result_value = static_cast<std::int32_t>(a) - static_cast<std::int32_t>(b);
          break;
        }
      }
      state.gpr[3] = static_cast<std::uint32_t>(result_value);
      LogStringHle(pc, insensitive ? "nlStrICmp" : "nlStrCmp");
      ReturnFromNativeHle(pc, insensitive ? "hle-nl-stricmp" : "hle-nl-strcmp");
      continue;
    }
    const std::uint32_t opcode = word >> 26;
    state.pc = pc + 4;
    state.opcode = word;

    const auto rt = static_cast<std::uint32_t>((word >> 21) & 0x1F);
    const auto ra = static_cast<std::uint32_t>((word >> 16) & 0x1F);
    const auto rb = static_cast<std::uint32_t>((word >> 11) & 0x1F);
    const std::uint32_t uimm = word & 0xFFFF;
    const auto simm = static_cast<std::int32_t>(static_cast<std::int16_t>(uimm));
    const auto ra_value = [&]() { return ra == 0 ? 0u : state.gpr[ra]; };
    const auto branch_condition = [&]() {
      const std::uint32_t bo = (word >> 21) & 0x1F;
      const std::uint32_t bi = (word >> 16) & 0x1F;
      bool ctr_ok = true;
      if ((bo & 0x4) == 0) {
        --state.ctr;
        ctr_ok = ((state.ctr != 0) != ((bo & 0x2) != 0));
      }
      const bool cond_ok = (bo & 0x10) || (GetCrBit(state, bi) == ((bo & 0x8) != 0));
      return ctr_ok && cond_ok;
    };

    try {
      switch (opcode) {
        case 4: {
          const bool rc = (word & 1) != 0;
          const std::uint32_t frd = rt;
          const std::uint32_t fra = ra;
          const std::uint32_t frb = rb;
          const std::uint32_t frc = (word >> 6) & 0x1F;
          const std::uint32_t xo10 = (word >> 1) & 0x3FF;
          const std::uint32_t xo6 = (word >> 1) & 0x3F;
          const std::uint32_t xo5 = (word >> 1) & 0x1F;
          const auto finish_ps = [&]() {
            if (rc) {
              SetCrFieldFloat(state, 1, state.fpr[frd], 0.0);
            }
          };
          switch (xo10) {
            case 0: { // ps_cmpu0
              SetCrFieldFloat(state, (word >> 23) & 0x7, state.fpr[fra], state.fpr[frb]);
              break;
            }
            case 32: { // ps_cmpo0
              SetCrFieldFloat(state, (word >> 23) & 0x7, state.fpr[fra], state.fpr[frb]);
              break;
            }
            case 40: { // ps_neg
              SetPs(frd, -state.fpr[frb], -state.ps1[frb]);
              finish_ps();
              break;
            }
            case 64: { // ps_cmpu1
              SetCrFieldFloat(state, (word >> 23) & 0x7, state.ps1[fra], state.ps1[frb]);
              break;
            }
            case 72: { // ps_mr
              SetPs(frd, state.fpr[frb], state.ps1[frb]);
              finish_ps();
              break;
            }
            case 96: { // ps_cmpo1
              SetCrFieldFloat(state, (word >> 23) & 0x7, state.ps1[fra], state.ps1[frb]);
              break;
            }
            case 136: { // ps_nabs
              SetPs(frd, -std::fabs(state.fpr[frb]), -std::fabs(state.ps1[frb]));
              finish_ps();
              break;
            }
            case 264: { // ps_abs
              SetPs(frd, std::fabs(state.fpr[frb]), std::fabs(state.ps1[frb]));
              finish_ps();
              break;
            }
            case 528: { // ps_merge00
              SetPs(frd, state.fpr[fra], state.fpr[frb]);
              finish_ps();
              break;
            }
            case 560: { // ps_merge01
              SetPs(frd, state.fpr[fra], state.ps1[frb]);
              finish_ps();
              break;
            }
            case 592: { // ps_merge10
              SetPs(frd, state.ps1[fra], state.fpr[frb]);
              finish_ps();
              break;
            }
            case 624: { // ps_merge11
              SetPs(frd, state.ps1[fra], state.ps1[frb]);
              finish_ps();
              break;
            }
            case 1014: { // dcbz_l, approximated as a 32-byte zero fill
              const std::uint32_t address = (ra_value() + state.gpr[rb]) & ~31u;
              TraceStrikersStaticWrite(address, 0, 256, "fill");
              if (const std::uint32_t offset = LockedCacheOffset(address, 32);
                  offset != kInvalidLockedCacheOffset) {
                LogLockedCacheAccess("zeroed", address, 32);
                std::fill(locked_cache.begin() + offset, locked_cache.begin() + offset + 32u, 0);
              } else {
                memory_.Fill(address, 0, 32);
              }
              break;
            }
            default: {
              bool handled = true;
              if (xo6 == 6 || xo6 == 38) { // psq_lx / psq_lux
                const bool update = xo6 == 38;
                const bool scalar = ((word >> 10) & 1u) != 0;
                const std::uint32_t index = (word >> 7) & 0x7u;
                const std::uint32_t address = update ? state.gpr[ra] + state.gpr[rb] : ra_value() + state.gpr[rb];
                ReadQuantized(address, rt, scalar, index);
                if (update) {
                  state.gpr[ra] = address;
                }
              } else if (xo6 == 7 || xo6 == 39) { // psq_stx / psq_stux
                const bool update = xo6 == 39;
                const bool scalar = ((word >> 10) & 1u) != 0;
                const std::uint32_t index = (word >> 7) & 0x7u;
                const std::uint32_t address = update ? state.gpr[ra] + state.gpr[rb] : ra_value() + state.gpr[rb];
                WriteQuantized(address, rt, scalar, index);
                if (update) {
                  state.gpr[ra] = address;
                }
              } else {
                switch (xo5) {
                  case 10: // ps_sum0
                    SetPs(frd, state.fpr[fra] + state.ps1[frb], state.ps1[frc]);
                    break;
                  case 11: // ps_sum1
                    SetPs(frd, state.fpr[frc], state.fpr[fra] + state.ps1[frb]);
                    break;
                  case 12: // ps_muls0
                    SetPs(frd, state.fpr[fra] * state.fpr[frc], state.ps1[fra] * state.fpr[frc]);
                    break;
                  case 13: // ps_muls1
                    SetPs(frd, state.fpr[fra] * state.ps1[frc], state.ps1[fra] * state.ps1[frc]);
                    break;
                  case 14: // ps_madds0
                    SetPs(frd, state.fpr[fra] * state.fpr[frc] + state.fpr[frb],
                          state.ps1[fra] * state.fpr[frc] + state.ps1[frb]);
                    break;
                  case 15: // ps_madds1
                    SetPs(frd, state.fpr[fra] * state.ps1[frc] + state.fpr[frb],
                          state.ps1[fra] * state.ps1[frc] + state.ps1[frb]);
                    break;
                  case 18: // ps_div
                    SetPs(frd, state.fpr[fra] / state.fpr[frb], state.ps1[fra] / state.ps1[frb]);
                    break;
                  case 20: // ps_sub
                    SetPs(frd, state.fpr[fra] - state.fpr[frb], state.ps1[fra] - state.ps1[frb]);
                    break;
                  case 21: // ps_add
                    SetPs(frd, state.fpr[fra] + state.fpr[frb], state.ps1[fra] + state.ps1[frb]);
                    break;
                  case 23: // ps_sel
                    SetPs(frd, state.fpr[fra] >= -0.0 ? state.fpr[frc] : state.fpr[frb],
                          state.ps1[fra] >= -0.0 ? state.ps1[frc] : state.ps1[frb]);
                    break;
                  case 24: // ps_res
                    SetPs(frd, 1.0 / state.fpr[frb], 1.0 / state.ps1[frb]);
                    break;
                  case 25: // ps_mul
                    SetPs(frd, state.fpr[fra] * state.fpr[frc], state.ps1[fra] * state.ps1[frc]);
                    break;
                  case 26: // ps_rsqrte
                    SetPs(frd, 1.0 / std::sqrt(state.fpr[frb]), 1.0 / std::sqrt(state.ps1[frb]));
                    break;
                  case 28: // ps_msub
                    SetPs(frd, state.fpr[fra] * state.fpr[frc] - state.fpr[frb],
                          state.ps1[fra] * state.ps1[frc] - state.ps1[frb]);
                    break;
                  case 29: // ps_madd
                    SetPs(frd, state.fpr[fra] * state.fpr[frc] + state.fpr[frb],
                          state.ps1[fra] * state.ps1[frc] + state.ps1[frb]);
                    break;
                  case 30: // ps_nmsub
                    SetPs(frd, -(state.fpr[fra] * state.fpr[frc] - state.fpr[frb]),
                          -(state.ps1[fra] * state.ps1[frc] - state.ps1[frb]));
                    break;
                  case 31: // ps_nmadd
                    SetPs(frd, -(state.fpr[fra] * state.fpr[frc] + state.fpr[frb]),
                          -(state.ps1[fra] * state.ps1[frc] + state.ps1[frb]));
                    break;
                  default:
                    handled = false;
                    break;
                }
                if (handled) {
                  finish_ps();
                }
              }
              if (!handled) {
                result.reason = Unsupported(pc, word, "paired-single opcode");
                result.pc = pc;
                result.opcode = word;
                result.instructions = state.instructions;
                return result;
              }
              break;
            }
          }
          break;
        }
        case 7: { // mulli
          state.gpr[rt] = static_cast<std::uint32_t>(
              static_cast<std::int32_t>(state.gpr[ra]) * static_cast<std::int32_t>(simm));
          break;
        }
        case 8: { // subfic
          const std::uint64_t lhs = static_cast<std::uint32_t>(simm);
          const std::uint64_t rhs = state.gpr[ra];
          state.gpr[rt] = static_cast<std::uint32_t>(lhs - rhs);
          SetCarry(state, lhs >= rhs);
          break;
        }
        case 10: { // cmpli
          const std::uint32_t field = (word >> 23) & 0x7;
          SetCrFieldUnsigned(state, field, state.gpr[ra], uimm);
          break;
        }
        case 11: { // cmpi
          const std::uint32_t field = (word >> 23) & 0x7;
          SetCrField(state, field, static_cast<std::int32_t>(state.gpr[ra]), simm);
          break;
        }
        case 12: { // addic
          const std::uint64_t result =
              static_cast<std::uint64_t>(state.gpr[ra]) + static_cast<std::uint32_t>(simm);
          state.gpr[rt] = static_cast<std::uint32_t>(result);
          SetCarry(state, result > 0xFFFFFFFFull);
          break;
        }
        case 13: { // addic.
          const std::uint64_t result =
              static_cast<std::uint64_t>(state.gpr[ra]) + static_cast<std::uint32_t>(simm);
          state.gpr[rt] = static_cast<std::uint32_t>(result);
          SetCarry(state, result > 0xFFFFFFFFull);
          SetCrField(state, 0, static_cast<std::int32_t>(state.gpr[rt]), 0);
          break;
        }
        case 14: { // addi
          state.gpr[rt] = ra_value() + static_cast<std::uint32_t>(simm);
          break;
        }
        case 15: { // addis
          state.gpr[rt] = ra_value() + (uimm << 16);
          break;
        }
        case 16: { // bc
          const std::uint32_t bo = (word >> 21) & 0x1F;
          const std::uint32_t bi = (word >> 16) & 0x1F;
          const std::int32_t bd = SignExtend(word & 0xFFFC, 16);
          const bool aa = (word & 0x2) != 0;
          const bool lk = (word & 0x1) != 0;
          bool ctr_ok = true;
          if ((bo & 0x4) == 0) {
            --state.ctr;
            ctr_ok = ((state.ctr != 0) != ((bo & 0x2) != 0));
          }
          const bool cond_ok = (bo & 0x10) || (GetCrBit(state, bi) == ((bo & 0x8) != 0));
          if (lk) {
            state.lr = pc + 4;
          }
          if (ctr_ok && cond_ok) {
            const std::uint32_t target = aa ? static_cast<std::uint32_t>(bd) : pc + static_cast<std::uint32_t>(bd);
            if (target < pc && pc == 0x80257768u && state.gpr[5] == state.gpr[3]) {
              state.gpr[5] = 0;
              state.pc = pc + 4;
              break;
            }
            state.pc = target;
            NoteBranch(pc, target, "bc");
          }
          break;
        }
        case 17: { // sc, ignored in the headless runtime
          break;
        }
        case 18: { // b
          const std::int32_t li = SignExtend(word & 0x03FFFFFC, 26);
          const bool aa = (word & 0x2) != 0;
          const bool lk = (word & 0x1) != 0;
          if (lk) {
            state.lr = pc + 4;
          }
          state.pc = aa ? static_cast<std::uint32_t>(li) : pc + static_cast<std::uint32_t>(li);
          NoteBranch(pc, state.pc, lk ? "bl" : "b");
          break;
        }
        case 19: {
          const std::uint32_t xo = (word >> 1) & 0x3FF;
          const std::uint32_t bt = (word >> 21) & 0x1F;
          const std::uint32_t ba = (word >> 16) & 0x1F;
          const std::uint32_t bb = (word >> 11) & 0x1F;
          if (xo == 16) { // bclr
            const bool lk = (word & 0x1) != 0;
            const std::uint32_t target = state.lr & ~3u;
            if (lk) {
              state.lr = pc + 4;
            }
            if (branch_condition()) {
              state.pc = target;
              NoteBranch(pc, state.pc, lk ? "bclrl" : "bclr");
            }
            break;
          }
          if (xo == 33) { // crnor
            SetCrBit(state, bt, !(GetCrBit(state, ba) || GetCrBit(state, bb)));
            break;
          }
          if (xo == 50) { // rfi
            state.pc = state.srr0;
            state.msr = state.srr1;
            NoteBranch(pc, state.pc, "rfi");
            break;
          }
          if (xo == 129) { // crandc
            SetCrBit(state, bt, GetCrBit(state, ba) && !GetCrBit(state, bb));
            break;
          }
          if (xo == 150) { // isync
            break;
          }
          if (xo == 193) { // crxor
            SetCrBit(state, bt, GetCrBit(state, ba) ^ GetCrBit(state, bb));
            break;
          }
          if (xo == 225) { // crnand
            SetCrBit(state, bt, !(GetCrBit(state, ba) && GetCrBit(state, bb)));
            break;
          }
          if (xo == 257) { // crand
            SetCrBit(state, bt, GetCrBit(state, ba) && GetCrBit(state, bb));
            break;
          }
          if (xo == 289) { // creqv
            SetCrBit(state, bt, GetCrBit(state, ba) == GetCrBit(state, bb));
            break;
          }
          if (xo == 417) { // crorc
            SetCrBit(state, bt, GetCrBit(state, ba) || !GetCrBit(state, bb));
            break;
          }
          if (xo == 449) { // cror
            SetCrBit(state, bt, GetCrBit(state, ba) || GetCrBit(state, bb));
            break;
          }
          if (xo == 528) { // bcctr
            const bool lk = (word & 0x1) != 0;
            if (lk) {
              state.lr = pc + 4;
            }
            if (branch_condition()) {
              const std::uint32_t target = state.ctr & ~3u;
              if (is_strikers_image && lk &&
                  (pc == 0x801C80F0u || pc == 0x801C8118u || pc == 0x801C81E0u) &&
                  (target < 0x80000000u || !memory_.ContainsMem1Range(target, 4))) {
                const std::uint32_t call_object = state.gpr[3];
                state.gpr[3] = 0;
                if (strikers_audio_stream_guard_count < 8) {
                  std::ostringstream out;
                  out << "guarded Strikers audio stream virtual call at " << Hex(pc)
                      << " target=" << Hex(target)
                      << " obj=" << Hex(call_object)
                      << " r31=" << Hex(state.gpr[31])
                      << " lr=" << Hex(state.lr);
                  if (memory_.ContainsMappedRange(state.gpr[31], 0x18u)) {
                    out << " stream[0]=" << Hex(Read32(state.gpr[31]))
                        << " stream[0x14]=" << Hex(Read32(state.gpr[31] + 0x14u));
                  }
                  Log(out.str());
                }
                ++strikers_audio_stream_guard_count;
                NoteBranch(pc, 0x801C81E4u, "hle-strikers-audio-stream-guard");
                state.pc = 0x801C81E4u;
                break;
              }
              if (target == 0 && lk) {
                if (!logged_null_callback) {
                  std::ostringstream out;
                  out << "skipped null bctrl at " << Hex(pc)
                      << " r3=" << Hex(state.gpr[3]);
                  if (memory_.ContainsMappedRange(state.gpr[3], 16)) {
                    out << " obj[0]=" << Hex(Read32(state.gpr[3]))
                        << " obj[4]=" << Hex(Read32(state.gpr[3] + 4))
                        << " obj[8]=" << Hex(Read32(state.gpr[3] + 8))
                        << " obj[12]=" << Hex(Read32(state.gpr[3] + 12));
                  }
                  Log(out.str());
                  logged_null_callback = true;
                }
                NoteBranch(pc, state.lr, "hle-null-bctrl");
                state.pc = state.lr;
                break;
              }
              state.pc = target;
              NoteBranch(pc, state.pc, lk ? "bcctrl" : "bcctr");
            }
            break;
          }
          result.reason = Unsupported(pc, word, "opcode 19");
          result.pc = pc;
          result.opcode = word;
          result.instructions = state.instructions;
          return result;
        }
        case 20: // rlwimi
        case 21: { // rlwinm
          const std::uint32_t sh = (word >> 11) & 0x1F;
          const std::uint32_t mb = (word >> 6) & 0x1F;
          const std::uint32_t me = (word >> 1) & 0x1F;
          const std::uint32_t rotated = Rotl32(state.gpr[rt], sh);
          const std::uint32_t mask = MaskMbMe(mb, me);
          if (opcode == 20) {
            state.gpr[ra] = (state.gpr[ra] & ~mask) | (rotated & mask);
          } else {
            state.gpr[ra] = rotated & mask;
          }
          MaybeSetRc(state, state.gpr[ra], (word & 1) != 0);
          break;
        }
        case 23: { // rlwnm
          const std::uint32_t mb = (word >> 6) & 0x1F;
          const std::uint32_t me = (word >> 1) & 0x1F;
          state.gpr[ra] = Rotl32(state.gpr[rt], state.gpr[rb]) & MaskMbMe(mb, me);
          MaybeSetRc(state, state.gpr[ra], (word & 1) != 0);
          break;
        }
        case 24: { // ori
          state.gpr[ra] = state.gpr[rt] | uimm;
          break;
        }
        case 25: { // oris
          state.gpr[ra] = state.gpr[rt] | (uimm << 16);
          break;
        }
        case 26: { // xori
          state.gpr[ra] = state.gpr[rt] ^ uimm;
          break;
        }
        case 27: { // xoris
          state.gpr[ra] = state.gpr[rt] ^ (uimm << 16);
          break;
        }
        case 28: { // andi.
          state.gpr[ra] = state.gpr[rt] & uimm;
          SetCrField(state, 0, static_cast<std::int32_t>(state.gpr[ra]), 0);
          break;
        }
        case 29: { // andis.
          state.gpr[ra] = state.gpr[rt] & (uimm << 16);
          SetCrField(state, 0, static_cast<std::int32_t>(state.gpr[ra]), 0);
          break;
        }
        case 31: {
          const std::uint32_t xo = (word >> 1) & 0x3FF;
          const bool rc = (word & 1) != 0;
          switch (xo) {
            case 0: { // cmp
              const std::uint32_t field = (word >> 23) & 0x7;
              SetCrField(state, field, static_cast<std::int32_t>(state.gpr[ra]),
                         static_cast<std::int32_t>(state.gpr[rb]));
              break;
            }
            case 4: { // tw
              result.ok = true;
              result.stopped = true;
              result.reason = "trap instruction reached";
              result.pc = pc;
              result.opcode = word;
              result.instructions = state.instructions;
              return result;
            }
            case 8: { // subfc
              const std::uint64_t lhs = state.gpr[rb];
              const std::uint64_t rhs = state.gpr[ra];
              state.gpr[rt] = static_cast<std::uint32_t>(lhs - rhs);
              SetCarry(state, lhs >= rhs);
              MaybeSetRc(state, state.gpr[rt], rc);
              break;
            }
            case 10: { // addc
              const std::uint64_t result =
                  static_cast<std::uint64_t>(state.gpr[ra]) + state.gpr[rb];
              state.gpr[rt] = static_cast<std::uint32_t>(result);
              SetCarry(state, result > 0xFFFFFFFFull);
              MaybeSetRc(state, state.gpr[rt], rc);
              break;
            }
            case 11: { // mulhwu
              const std::uint64_t result =
                  static_cast<std::uint64_t>(state.gpr[ra]) * state.gpr[rb];
              state.gpr[rt] = static_cast<std::uint32_t>(result >> 32);
              MaybeSetRc(state, state.gpr[rt], rc);
              break;
            }
            case 19: { // mfcr
              state.gpr[rt] = state.cr;
              break;
            }
            case 20: { // lwarx, approximated as lwzx
              state.gpr[rt] = Read32(ra_value() + state.gpr[rb]);
              break;
            }
            case 23: { // lwzx
              const std::uint32_t address = ra_value() + state.gpr[rb];
              state.gpr[rt] = Read32(address);
              break;
            }
            case 24: { // slw
              const std::uint32_t amount = state.gpr[rb] & 0x3F;
              state.gpr[ra] = amount >= 32 ? 0 : state.gpr[rt] << amount;
              MaybeSetRc(state, state.gpr[ra], rc);
              break;
            }
            case 26: { // cntlzw
              state.gpr[ra] = state.gpr[rt] == 0 ? 32 : static_cast<std::uint32_t>(__builtin_clz(state.gpr[rt]));
              MaybeSetRc(state, state.gpr[ra], rc);
              break;
            }
            case 28: { // and
              state.gpr[ra] = state.gpr[rt] & state.gpr[rb];
              MaybeSetRc(state, state.gpr[ra], rc);
              break;
            }
            case 60: { // andc
              state.gpr[ra] = state.gpr[rt] & ~state.gpr[rb];
              MaybeSetRc(state, state.gpr[ra], rc);
              break;
            }
            case 75: { // mulhw
              const std::int64_t result =
                  static_cast<std::int64_t>(static_cast<std::int32_t>(state.gpr[ra])) *
                  static_cast<std::int64_t>(static_cast<std::int32_t>(state.gpr[rb]));
              state.gpr[rt] = static_cast<std::uint32_t>(result >> 32);
              MaybeSetRc(state, state.gpr[rt], rc);
              break;
            }
            case 32: { // cmpl
              const std::uint32_t field = (word >> 23) & 0x7;
              SetCrFieldUnsigned(state, field, state.gpr[ra], state.gpr[rb]);
              break;
            }
            case 40: { // subf
              state.gpr[rt] = state.gpr[rb] - state.gpr[ra];
              MaybeSetRc(state, state.gpr[rt], rc);
              break;
            }
            case 54:  // dcbst
            case 86:  // dcbf
            case 278: // dcbt
            case 470: // dcbi
            case 598: // sync
            case 982: // icbi
              break;
            case 150: { // stwcx., single-threaded runtime treats the reservation as valid
              Write32(ra_value() + state.gpr[rb], state.gpr[rt]);
              SetCrFieldUnsigned(state, 0, 0, 0);
              break;
            }
            case 1014: { // dcbz
              const std::uint32_t address = (ra_value() + state.gpr[rb]) & ~31u;
              TraceStrikersStaticWrite(address, 0, 256, "fill");
              if (const std::uint32_t offset = LockedCacheOffset(address, 32);
                  offset != kInvalidLockedCacheOffset) {
                LogLockedCacheAccess("zeroed", address, 32);
                std::fill(locked_cache.begin() + offset, locked_cache.begin() + offset + 32u, 0);
              } else {
                memory_.Fill(address, 0, 32);
              }
              break;
            }
            case 83: { // mfmsr
              state.gpr[rt] = state.msr;
              break;
            }
            case 87: { // lbzx
              state.gpr[rt] = Read8(ra_value() + state.gpr[rb]);
              break;
            }
            case 104: { // neg
              state.gpr[rt] = 0u - state.gpr[ra];
              MaybeSetRc(state, state.gpr[rt], rc);
              break;
            }
            case 136: { // subfe
              const std::uint64_t result = static_cast<std::uint64_t>(state.gpr[rb]) +
                                           (~state.gpr[ra] & 0xFFFFFFFFull) +
                                           (CarrySet(state) ? 1u : 0u);
              state.gpr[rt] = static_cast<std::uint32_t>(result);
              SetCarry(state, result > 0xFFFFFFFFull);
              MaybeSetRc(state, state.gpr[rt], rc);
              break;
            }
            case 138: { // adde
              const std::uint64_t result = static_cast<std::uint64_t>(state.gpr[ra]) +
                                           state.gpr[rb] + (CarrySet(state) ? 1u : 0u);
              state.gpr[rt] = static_cast<std::uint32_t>(result);
              SetCarry(state, result > 0xFFFFFFFFull);
              MaybeSetRc(state, state.gpr[rt], rc);
              break;
            }
            case 144: { // mtcrf
              const std::uint32_t crm = (word >> 12) & 0xFFu;
              for (std::uint32_t field = 0; field < 8; ++field) {
                if ((crm & (0x80u >> field)) != 0) {
                  const std::uint32_t mask = 0xF0000000u >> (field * 4);
                  state.cr = (state.cr & ~mask) | (state.gpr[rt] & mask);
                }
              }
              break;
            }
            case 119: { // lbzux
              const std::uint32_t address = state.gpr[ra] + state.gpr[rb];
              state.gpr[rt] = Read8(address);
              state.gpr[ra] = address;
              break;
            }
            case 124: { // nor
              state.gpr[ra] = ~(state.gpr[rt] | state.gpr[rb]);
              MaybeSetRc(state, state.gpr[ra], rc);
              break;
            }
            case 146: { // mtmsr
              state.msr = state.gpr[rt];
              break;
            }
            case 210: { // mtsr, no-op in the flat MEM1 runtime
              break;
            }
            case 242: { // mtsrin, no-op in the flat MEM1 runtime
              break;
            }
            case 151: { // stwx
              Write32(ra_value() + state.gpr[rb], state.gpr[rt]);
              break;
            }
            case 183: { // stwux
              const std::uint32_t address = state.gpr[ra] + state.gpr[rb];
              Write32(address, state.gpr[rt]);
              state.gpr[ra] = address;
              break;
            }
            case 202: { // addze
              const std::uint64_t value =
                  static_cast<std::uint64_t>(state.gpr[ra]) + (CarrySet(state) ? 1u : 0u);
              state.gpr[rt] = static_cast<std::uint32_t>(value);
              SetCarry(state, value > 0xFFFFFFFFull);
              MaybeSetRc(state, state.gpr[rt], rc);
              break;
            }
            case 215: { // stbx
              Write8(ra_value() + state.gpr[rb], static_cast<std::uint8_t>(state.gpr[rt]));
              break;
            }
            case 235: { // mullw
              state.gpr[rt] = static_cast<std::uint32_t>(
                  static_cast<std::int32_t>(state.gpr[ra]) * static_cast<std::int32_t>(state.gpr[rb]));
              MaybeSetRc(state, state.gpr[rt], rc);
              break;
            }
            case 266: { // add
              state.gpr[rt] = state.gpr[ra] + state.gpr[rb];
              MaybeSetRc(state, state.gpr[rt], rc);
              break;
            }
            case 279: { // lhzx
              state.gpr[rt] = Read16(ra_value() + state.gpr[rb]);
              break;
            }
            case 316: { // xor
              state.gpr[ra] = state.gpr[rt] ^ state.gpr[rb];
              MaybeSetRc(state, state.gpr[ra], rc);
              break;
            }
            case 339: { // mfspr
              const std::uint32_t spr = SprIndex(word);
              if (spr == 8) {
                state.gpr[rt] = state.lr;
              } else if (spr == 9) {
                state.gpr[rt] = state.ctr;
              } else if (spr == 1) {
                state.gpr[rt] = state.xer;
              } else if (spr == 26) {
                state.gpr[rt] = state.srr0;
              } else if (spr == 27) {
                state.gpr[rt] = state.srr1;
              } else if (spr >= 912 && spr < 920) {
                state.gpr[rt] = state.gqr[spr - 912];
              } else {
                state.gpr[rt] = 0;
              }
              break;
            }
            case 343: { // lhax
              state.gpr[rt] = static_cast<std::uint32_t>(
                  static_cast<std::int32_t>(static_cast<std::int16_t>(Read16(ra_value() + state.gpr[rb]))));
              break;
            }
            case 371: { // mftb
              const std::uint32_t tbr = SprIndex(word);
              const std::uint64_t ticks = state.instructions * 12u;
              if (tbr == 268) {
                state.gpr[rt] = static_cast<std::uint32_t>(ticks & 0xFFFFFFFFu);
              } else if (tbr == 269) {
                state.gpr[rt] = static_cast<std::uint32_t>(ticks >> 32);
              } else {
                state.gpr[rt] = static_cast<std::uint32_t>(ticks);
              }
              break;
            }
            case 407: { // sthx
              Write16(ra_value() + state.gpr[rb], static_cast<std::uint16_t>(state.gpr[rt]));
              break;
            }
            case 412: { // orc
              state.gpr[ra] = state.gpr[rt] | ~state.gpr[rb];
              MaybeSetRc(state, state.gpr[ra], rc);
              break;
            }
            case 438: { // ecowx, ignored for now
              break;
            }
            case 444: { // or
              state.gpr[ra] = state.gpr[rt] | state.gpr[rb];
              MaybeSetRc(state, state.gpr[ra], rc);
              break;
            }
            case 459: { // divwu
              state.gpr[rt] = state.gpr[rb] == 0 ? 0 : state.gpr[ra] / state.gpr[rb];
              MaybeSetRc(state, state.gpr[rt], rc);
              break;
            }
            case 467: { // mtspr
              const std::uint32_t spr = SprIndex(word);
              if (spr == 8) {
                state.lr = state.gpr[rt];
              } else if (spr == 9) {
                state.ctr = state.gpr[rt];
              } else if (spr == 1) {
                state.xer = state.gpr[rt];
              } else if (spr == 26) {
                state.srr0 = state.gpr[rt];
              } else if (spr == 27) {
                state.srr1 = state.gpr[rt];
              } else if (spr >= 912 && spr < 920) {
                state.gqr[spr - 912] = state.gpr[rt];
              }
              break;
            }
            case 476: { // nand
              state.gpr[ra] = ~(state.gpr[rt] & state.gpr[rb]);
              MaybeSetRc(state, state.gpr[ra], rc);
              break;
            }
            case 491: { // divw
              const auto divisor = static_cast<std::int32_t>(state.gpr[rb]);
              state.gpr[rt] = divisor == 0 ? 0 : static_cast<std::uint32_t>(
                  static_cast<std::int32_t>(state.gpr[ra]) / divisor);
              MaybeSetRc(state, state.gpr[rt], rc);
              break;
            }
            case 533: { // lswx, unsupported string load
              result.reason = Unsupported(pc, word, "lswx");
              result.pc = pc;
              result.opcode = word;
              result.instructions = state.instructions;
              return result;
            }
            case 536: { // srw
              const std::uint32_t amount = state.gpr[rb] & 0x3F;
              state.gpr[ra] = amount >= 32 ? 0 : state.gpr[rt] >> amount;
              MaybeSetRc(state, state.gpr[ra], rc);
              break;
            }
            case 566: { // tlbsync, no-op
              break;
            }
            case 306: { // tlbie, no-op in the flat MEM1 runtime
              break;
            }
            case 595: { // mfsr, segment registers are flattened away here
              state.gpr[rt] = 0;
              break;
            }
            case 535: { // lfsx
              SetScalarFp(rt, static_cast<double>(FloatFromBits(Read32(ra_value() + state.gpr[rb]))));
              break;
            }
            case 567: { // lfsux
              const std::uint32_t address = state.gpr[ra] + state.gpr[rb];
              SetScalarFp(rt, static_cast<double>(FloatFromBits(Read32(address))));
              state.gpr[ra] = address;
              break;
            }
            case 599: { // lfdx
              SetLoadedDoubleFp(rt, Read64(ra_value() + state.gpr[rb]));
              break;
            }
            case 631: { // lfdux
              const std::uint32_t address = state.gpr[ra] + state.gpr[rb];
              SetLoadedDoubleFp(rt, Read64(address));
              state.gpr[ra] = address;
              break;
            }
            case 659: { // mfspr variant seen in some docs; keep as unsupported detail
              result.reason = Unsupported(pc, word, "unknown mfspr variant");
              result.pc = pc;
              result.opcode = word;
              result.instructions = state.instructions;
              return result;
            }
            case 661: { // stswx
              result.reason = Unsupported(pc, word, "stswx");
              result.pc = pc;
              result.opcode = word;
              result.instructions = state.instructions;
              return result;
            }
            case 663: { // stfsx
              Write32(ra_value() + state.gpr[rb], BitsFromFloat(static_cast<float>(state.fpr[rt])));
              break;
            }
            case 695: { // stfsux
              const std::uint32_t address = state.gpr[ra] + state.gpr[rb];
              Write32(address, BitsFromFloat(static_cast<float>(state.fpr[rt])));
              state.gpr[ra] = address;
              break;
            }
            case 727: { // stfdx
              Write64(ra_value() + state.gpr[rb], state.fpr_bits[rt]);
              break;
            }
            case 759: { // stfdux
              const std::uint32_t address = state.gpr[ra] + state.gpr[rb];
              Write64(address, state.fpr_bits[rt]);
              state.gpr[ra] = address;
              break;
            }
            case 824: { // srawi
              const std::uint32_t sh = rb;
              state.gpr[ra] = static_cast<std::uint32_t>(static_cast<std::int32_t>(state.gpr[rt]) >> sh);
              MaybeSetRc(state, state.gpr[ra], rc);
              break;
            }
            case 792: { // sraw
              const std::uint32_t amount = state.gpr[rb] & 0x3F;
              state.gpr[ra] = amount >= 32
                                  ? (static_cast<std::int32_t>(state.gpr[rt]) < 0 ? 0xFFFFFFFFu : 0u)
                                  : static_cast<std::uint32_t>(static_cast<std::int32_t>(state.gpr[rt]) >> amount);
              MaybeSetRc(state, state.gpr[ra], rc);
              break;
            }
            case 922: { // extsh
              state.gpr[ra] = static_cast<std::uint32_t>(
                  static_cast<std::int32_t>(static_cast<std::int16_t>(state.gpr[rt])));
              MaybeSetRc(state, state.gpr[ra], rc);
              break;
            }
            case 954: { // extsb
              state.gpr[ra] = static_cast<std::uint32_t>(
                  static_cast<std::int32_t>(static_cast<std::int8_t>(state.gpr[rt])));
              MaybeSetRc(state, state.gpr[ra], rc);
              break;
            }
            default:
              result.reason = Unsupported(pc, word, "opcode 31");
              result.pc = pc;
              result.opcode = word;
              result.instructions = state.instructions;
              return result;
          }
          break;
        }
        case 32: { // lwz
          const std::uint32_t address = ra_value() + static_cast<std::uint32_t>(simm);
          state.gpr[rt] = Read32(address);
          break;
        }
        case 33: { // lwzu
          const std::uint32_t address = state.gpr[ra] + static_cast<std::uint32_t>(simm);
          state.gpr[rt] = Read32(address);
          state.gpr[ra] = address;
          break;
        }
        case 34: { // lbz
          state.gpr[rt] = Read8(ra_value() + static_cast<std::uint32_t>(simm));
          break;
        }
        case 35: { // lbzu
          const std::uint32_t address = state.gpr[ra] + static_cast<std::uint32_t>(simm);
          state.gpr[rt] = Read8(address);
          state.gpr[ra] = address;
          break;
        }
        case 36: { // stw
          Write32(ra_value() + static_cast<std::uint32_t>(simm), state.gpr[rt]);
          break;
        }
        case 37: { // stwu
          const std::uint32_t address = state.gpr[ra] + static_cast<std::uint32_t>(simm);
          Write32(address, state.gpr[rt]);
          state.gpr[ra] = address;
          break;
        }
        case 38: { // stb
          Write8(ra_value() + static_cast<std::uint32_t>(simm),
                         static_cast<std::uint8_t>(state.gpr[rt]));
          break;
        }
        case 39: { // stbu
          const std::uint32_t address = state.gpr[ra] + static_cast<std::uint32_t>(simm);
          Write8(address, static_cast<std::uint8_t>(state.gpr[rt]));
          state.gpr[ra] = address;
          break;
        }
        case 40: { // lhz
          state.gpr[rt] = Read16(ra_value() + static_cast<std::uint32_t>(simm));
          break;
        }
        case 41: { // lhzu
          const std::uint32_t address = state.gpr[ra] + static_cast<std::uint32_t>(simm);
          state.gpr[rt] = Read16(address);
          state.gpr[ra] = address;
          break;
        }
        case 42: { // lha
          state.gpr[rt] = static_cast<std::uint32_t>(
              static_cast<std::int32_t>(static_cast<std::int16_t>(
                  Read16(ra_value() + static_cast<std::uint32_t>(simm)))));
          break;
        }
        case 43: { // lhau
          const std::uint32_t address = state.gpr[ra] + static_cast<std::uint32_t>(simm);
          state.gpr[rt] = static_cast<std::uint32_t>(
              static_cast<std::int32_t>(static_cast<std::int16_t>(Read16(address))));
          state.gpr[ra] = address;
          break;
        }
        case 44: { // sth
          Write16(ra_value() + static_cast<std::uint32_t>(simm),
                          static_cast<std::uint16_t>(state.gpr[rt]));
          break;
        }
        case 45: { // sthu
          const std::uint32_t address = state.gpr[ra] + static_cast<std::uint32_t>(simm);
          Write16(address, static_cast<std::uint16_t>(state.gpr[rt]));
          state.gpr[ra] = address;
          break;
        }
        case 46: { // lmw
          std::uint32_t address = ra_value() + static_cast<std::uint32_t>(simm);
          for (std::uint32_t reg = rt; reg < 32; ++reg, address += 4) {
            state.gpr[reg] = Read32(address);
          }
          break;
        }
        case 47: { // stmw
          std::uint32_t address = ra_value() + static_cast<std::uint32_t>(simm);
          for (std::uint32_t reg = rt; reg < 32; ++reg, address += 4) {
            Write32(address, state.gpr[reg]);
          }
          break;
        }
        case 48: { // lfs
          SetScalarFp(rt, static_cast<double>(
              FloatFromBits(Read32(ra_value() + static_cast<std::uint32_t>(simm)))));
          break;
        }
        case 49: { // lfsu
          const std::uint32_t address = state.gpr[ra] + static_cast<std::uint32_t>(simm);
          SetScalarFp(rt, static_cast<double>(FloatFromBits(Read32(address))));
          state.gpr[ra] = address;
          break;
        }
        case 50: { // lfd
          SetLoadedDoubleFp(rt, Read64(ra_value() + static_cast<std::uint32_t>(simm)));
          break;
        }
        case 51: { // lfdu
          const std::uint32_t address = state.gpr[ra] + static_cast<std::uint32_t>(simm);
          SetLoadedDoubleFp(rt, Read64(address));
          state.gpr[ra] = address;
          break;
        }
        case 52: { // stfs
          Write32(ra_value() + static_cast<std::uint32_t>(simm),
                          BitsFromFloat(static_cast<float>(state.fpr[rt])));
          break;
        }
        case 53: { // stfsu
          const std::uint32_t address = state.gpr[ra] + static_cast<std::uint32_t>(simm);
          Write32(address, BitsFromFloat(static_cast<float>(state.fpr[rt])));
          state.gpr[ra] = address;
          break;
        }
        case 54: { // stfd
          Write64(ra_value() + static_cast<std::uint32_t>(simm), state.fpr_bits[rt]);
          break;
        }
        case 55: { // stfdu
          const std::uint32_t address = state.gpr[ra] + static_cast<std::uint32_t>(simm);
          Write64(address, state.fpr_bits[rt]);
          state.gpr[ra] = address;
          break;
        }
        case 56:
        case 57: { // psq_l / psq_lu
          const bool update = opcode == 57;
          const auto displacement = static_cast<std::uint32_t>(SignExtend(word & 0xFFFu, 12));
          const bool scalar = ((word >> 15) & 1u) != 0;
          const std::uint32_t index = (word >> 12) & 0x7u;
          const std::uint32_t address = update ? state.gpr[ra] + displacement : ra_value() + displacement;
          ReadQuantized(address, rt, scalar, index);
          if (update) {
            state.gpr[ra] = address;
          }
          break;
        }
        case 60:
        case 61: { // psq_st / psq_stu
          const bool update = opcode == 61;
          const auto displacement = static_cast<std::uint32_t>(SignExtend(word & 0xFFFu, 12));
          const bool scalar = ((word >> 15) & 1u) != 0;
          const std::uint32_t index = (word >> 12) & 0x7u;
          const std::uint32_t address = update ? state.gpr[ra] + displacement : ra_value() + displacement;
          WriteQuantized(address, rt, scalar, index);
          if (update) {
            state.gpr[ra] = address;
          }
          break;
        }
        case 59:
        case 63: {
          const std::uint32_t xo = (word >> 1) & 0x3FF;
          const bool rc = (word & 1) != 0;
          const std::uint32_t frd = rt;
          const std::uint32_t fra = ra;
          const std::uint32_t frb = rb;
          const std::uint32_t frc = (word >> 6) & 0x1F;
          const auto finish_fp = [&]() {
            if (rc) {
              SetCrField(state, 1, state.fpr[frd] < 0.0 ? -1 : state.fpr[frd] > 0.0 ? 1 : 0, 0);
            }
          };
          if (opcode == 59) {
            switch (xo & 0x1F) {
              case 18: // fdivs
                SetScalarFp(frd, static_cast<double>(static_cast<float>(state.fpr[fra] / state.fpr[frb])));
                break;
              case 20: // fsubs
                SetScalarFp(frd, static_cast<double>(static_cast<float>(state.fpr[fra] - state.fpr[frb])));
                break;
              case 21: // fadds
                SetScalarFp(frd, static_cast<double>(static_cast<float>(state.fpr[fra] + state.fpr[frb])));
                break;
              case 24: // fres
                SetScalarFp(frd, static_cast<double>(static_cast<float>(1.0 / state.fpr[frb])));
                break;
              case 25: // fmuls
                SetScalarFp(frd, static_cast<double>(static_cast<float>(state.fpr[fra] * state.fpr[frc])));
                break;
              case 28: // fmsubs
                SetScalarFp(frd, static_cast<double>(static_cast<float>((state.fpr[fra] * state.fpr[frc]) - state.fpr[frb])));
                break;
              case 29: // fmadds
                SetScalarFp(frd, static_cast<double>(static_cast<float>((state.fpr[fra] * state.fpr[frc]) + state.fpr[frb])));
                break;
              case 30: // fnmsubs
                SetScalarFp(frd, static_cast<double>(static_cast<float>(-((state.fpr[fra] * state.fpr[frc]) - state.fpr[frb]))));
                break;
              case 31: // fnmadds
                SetScalarFp(frd, static_cast<double>(static_cast<float>(-((state.fpr[fra] * state.fpr[frc]) + state.fpr[frb]))));
                break;
              default:
                result.reason = Unsupported(pc, word, "single-precision floating-point opcode");
                result.pc = pc;
                result.opcode = word;
                result.instructions = state.instructions;
                return result;
            }
            finish_fp();
            break;
          }
          switch (xo & 0x1F) {
            case 18: { // fdiv
              SetScalarFp(frd, state.fpr[fra] / state.fpr[frb]);
              finish_fp();
              break;
            }
            case 20: { // fsub
              SetScalarFp(frd, state.fpr[fra] - state.fpr[frb]);
              finish_fp();
              break;
            }
            case 21: { // fadd
              SetScalarFp(frd, state.fpr[fra] + state.fpr[frb]);
              finish_fp();
              break;
            }
            case 23: { // fsel
              SetScalarFp(frd, state.fpr[fra] >= -0.0 ? state.fpr[frc] : state.fpr[frb]);
              finish_fp();
              break;
            }
            case 25: { // fmul
              SetScalarFp(frd, state.fpr[fra] * state.fpr[frc]);
              finish_fp();
              break;
            }
            case 26: { // frsqrte
              SetScalarFp(frd, 1.0 / std::sqrt(state.fpr[frb]));
              finish_fp();
              break;
            }
            case 28: { // fmsub
              SetScalarFp(frd, (state.fpr[fra] * state.fpr[frc]) - state.fpr[frb]);
              finish_fp();
              break;
            }
            case 29: { // fmadd
              SetScalarFp(frd, (state.fpr[fra] * state.fpr[frc]) + state.fpr[frb]);
              finish_fp();
              break;
            }
            case 30: { // fnmsub
              SetScalarFp(frd, -((state.fpr[fra] * state.fpr[frc]) - state.fpr[frb]));
              finish_fp();
              break;
            }
            case 31: { // fnmadd
              SetScalarFp(frd, -((state.fpr[fra] * state.fpr[frc]) + state.fpr[frb]));
              finish_fp();
              break;
            }
            default:
              goto decode_non_arithmetic_fp;
          }
          break;

decode_non_arithmetic_fp:
          switch (xo) {
            case 0: { // fcmpu
              const std::uint32_t field = (word >> 23) & 0x7;
              SetCrFieldFloat(state, field, state.fpr[fra], state.fpr[frb]);
              break;
            }
            case 32: { // fcmpo
              const std::uint32_t field = (word >> 23) & 0x7;
              SetCrFieldFloat(state, field, state.fpr[fra], state.fpr[frb]);
              break;
            }
            case 12: { // frsp
              SetScalarFp(frd, static_cast<double>(static_cast<float>(state.fpr[frb])));
              finish_fp();
              break;
            }
            case 14:  // fctiw
            case 15: { // fctiwz
              SetConvertedIntegerFp(frd, state.fpr[frb], xo == 15);
              finish_fp();
              break;
            }
            case 38:  // mtfsb1
            case 64:  // mcrfs
            case 70:  // mtfsb0
            case 134: // mtfsfi
              break;
            case 40: { // fneg
              SetScalarFp(frd, -state.fpr[frb]);
              finish_fp();
              break;
            }
            case 72: { // fmr
              state.fpr[frd] = state.fpr[frb];
              state.ps1[frd] = state.ps1[frb];
              state.fpr_bits[frd] = state.fpr_bits[frb];
              finish_fp();
              break;
            }
            case 136: { // fnabs
              SetScalarFp(frd, -std::fabs(state.fpr[frb]));
              finish_fp();
              break;
            }
            case 264: { // fabs
              SetScalarFp(frd, std::fabs(state.fpr[frb]));
              finish_fp();
              break;
            }
            case 711: { // mtfsf
              break;
            }
            default:
              result.reason = Unsupported(pc, word, "floating-point or paired-single opcode");
              result.pc = pc;
              result.opcode = word;
              result.instructions = state.instructions;
              return result;
          }
          break;
        }
        default:
          result.reason = Unsupported(pc, word, "primary opcode");
          result.pc = pc;
          result.opcode = word;
          result.instructions = state.instructions;
          return result;
      }
    } catch (const std::exception& exc) {
      result.ok = false;
      result.stopped = true;
      result.pc = pc;
      result.opcode = word;
      result.instructions = state.instructions;
      std::ostringstream detail;
      detail << "runtime exception: " << exc.what() << RegisterSummary(state)
             << BranchSummary(branch_trace);
      result.reason = detail.str();
      return result;
    }

    state.gpr[0] = state.gpr[0];
  }

  if (result.reason.empty()) {
    result.ok = true;
    result.stopped = true;
    result.reason = "max instruction budget reached" + RegisterSummary(state) +
                    BranchSummary(branch_trace);
  }
  if (!gx_fifo_bytes.empty() &&
      ((!config_.gx_frames_dir.empty() &&
        gx_frame_dump_count < config_.gx_frame_dump_limit) ||
       (!config_.gx_frame_fifos_dir.empty() &&
        gx_frame_fifo_dump_count < config_.gx_frame_dump_limit) ||
       (!config_.gx_frame_memory_dir.empty() &&
        gx_frame_memory_dump_count < config_.gx_frame_dump_limit))) {
    Log("capturing pending GX frame at execution stop");
    CaptureGxFrameBoundary();
  }
  std::vector<std::uint8_t> gx_dump_bytes;
  bool gx_dump_truncated = false;
  std::uint32_t gx_dump_preamble_bytes = 0;
  if (config_.gx_fifo_dump_all && !all_gx_fifo_bytes.empty()) {
    gx_dump_bytes = all_gx_fifo_bytes;
    gx_dump_truncated = all_gx_fifo_truncated;
  } else if (!gx_fifo_bytes.empty()) {
    gx_dump_bytes = GxFifoWithPreamble(gx_fifo_state, gx_fifo_bytes, gx_dump_preamble_bytes);
    gx_dump_truncated = gx_fifo_truncated;
    if (CountGxPrimitives(gx_dump_bytes) == 0 && best_gx_frame_primitives != 0) {
      gx_dump_bytes = best_gx_frame_bytes;
      gx_dump_truncated = best_gx_frame_truncated;
      gx_dump_preamble_bytes = best_gx_frame_preamble_bytes;
    }
  } else {
    gx_dump_bytes = last_gx_frame_bytes;
    gx_dump_truncated = last_gx_frame_truncated;
    gx_dump_preamble_bytes = last_gx_frame_preamble_bytes;
    if (last_gx_frame_primitives == 0 && best_gx_frame_primitives != 0) {
      gx_dump_bytes = best_gx_frame_bytes;
      gx_dump_truncated = best_gx_frame_truncated;
      gx_dump_preamble_bytes = best_gx_frame_preamble_bytes;
    }
  }
  if (!gx_dump_bytes.empty()) {
    std::ostringstream fifo;
    fifo << "captured GX FIFO bytes=" << gx_dump_bytes.size();
    if (gx_dump_truncated) {
      fifo << "+";
    }
    if (gx_dump_preamble_bytes != 0) {
      fifo << " state_preamble=" << gx_dump_preamble_bytes;
    }
    fifo << " first=";
    const std::size_t preview = std::min<std::size_t>(gx_dump_bytes.size(), 64);
    for (std::size_t i = 0; i < preview; ++i) {
      if (i != 0) {
        fifo << ' ';
      }
      fifo << std::uppercase << std::hex << std::setw(2) << std::setfill('0')
           << static_cast<std::uint32_t>(gx_dump_bytes[i]);
    }
    Log(fifo.str());
    if (!config_.gx_fifo_dump_path.empty()) {
      std::ofstream dump(config_.gx_fifo_dump_path, std::ios::binary);
      if (dump) {
        dump.write(reinterpret_cast<const char*>(gx_dump_bytes.data()),
                   static_cast<std::streamsize>(gx_dump_bytes.size()));
        Log("wrote GX FIFO dump " + config_.gx_fifo_dump_path);
      } else {
        Log("failed to write GX FIFO dump " + config_.gx_fifo_dump_path);
      }
    }
    if (!config_.gx_wireframe_dump_path.empty()) {
      std::string wireframe_message;
      if (WriteGxWireframePpm(gx_dump_bytes, memory_, &efb_argb, config_.gx_wireframe_dump_path,
                              wireframe_message, nullptr, config_.gx_textures_dir)) {
        Log(wireframe_message);
      } else {
        Log("failed native GX wireframe dump: " + wireframe_message);
      }
    }
  }
  if (!sampled_pcs.empty()) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> hot(sampled_pcs.begin(), sampled_pcs.end());
    std::sort(hot.begin(), hot.end(), [](const auto& lhs, const auto& rhs) {
      return lhs.second > rhs.second;
    });
    std::ostringstream out;
    out << "sampled hot PCs";
    const std::size_t count = std::min<std::size_t>(hot.size(), 8);
    for (std::size_t i = 0; i < count; ++i) {
      out << (i == 0 ? " " : ", ") << Hex(hot[i].first) << "=" << hot[i].second;
    }
    Log(out.str());
  }
  result.pc = state.pc;
  result.opcode = state.opcode;
  result.instructions = state.instructions;
  return result;
}

} // namespace gcglue
