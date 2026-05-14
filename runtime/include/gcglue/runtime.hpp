#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "gcglue/image.hpp"
#include "gcglue/memory.hpp"
#include "gcglue/mmio.hpp"
#include "gcglue/ppc.hpp"

namespace gcglue {

struct PadButtonWindow {
  std::uint64_t start_instruction = 0;
  std::uint64_t end_instruction = 0;
  std::uint16_t buttons = 0;
  bool has_stick = false;
  std::int8_t stick_x = 0;
  std::int8_t stick_y = 0;
  bool has_substick = false;
  std::int8_t substick_x = 0;
  std::int8_t substick_y = 0;
};

struct RuntimeConfig {
  std::uint32_t mem1_size = kDefaultMem1Size;
  std::uint32_t aram_size = kDefaultAramSize;
  bool headless = true;
  bool memory_card_slot_a = false;
  bool trace_mmio = false;
  bool branch_trace = false;
  bool collect_events = true;
  bool diagnostic_events = false;
  std::string gx_fifo_dump_path;
  std::string gx_wireframe_dump_path;
  std::string gx_frames_dir;
  std::string gx_frame_fifos_dir;
  std::string gx_frame_memory_dir;
  std::string gx_textures_dir;
  std::string gx_latest_frame_path;
  std::string memory_snapshot_load_path;
  std::string pad0_state_path;
  std::uint32_t gx_fifo_capture_limit = 8u * 1024u * 1024u;
  std::uint32_t gx_latest_frame_stride = 1;
  std::uint32_t gx_frame_dump_limit = 16;
  std::uint64_t gx_frame_start_instruction = 0;
  bool gx_fifo_dump_all = false;
  std::uint16_t pad0_buttons = 0;
  std::vector<PadButtonWindow> pad0_script;
  std::vector<std::uint32_t> watch_pcs;
  std::vector<std::uint32_t> watch_writes;
  std::uint32_t watch_pc_limit = 16;
};

struct RuntimeProbeResult {
  bool ok = false;
  std::string message;
};

class Runtime {
 public:
  explicit Runtime(RuntimeConfig config = {});

  Memory& memory() { return memory_; }
  const Memory& memory() const { return memory_; }
  MmioRegistry& mmio() { return mmio_; }
  const MmioRegistry& mmio() const { return mmio_; }

  void RegisterDefaultDevices();
  void LoadImage(const ImageDefinition& image);
  RuntimeProbeResult LaunchProbe(const ImageDefinition& image) const;
  ExecutionResult ExecuteEntrypoint(const ImageDefinition& image, std::uint64_t max_instructions);
  bool RenderGxFifoPreview(const std::vector<std::uint8_t>& fifo,
                           const std::string& output_path,
                           const std::vector<std::uint32_t>* background_argb = nullptr,
                           bool force_wire_overlay = false,
                           bool fast_preview = false,
                           const std::string& texture_dump_dir = "");
  const std::vector<std::string>& events() const { return events_; }

 private:
  void Log(std::string event);

  RuntimeConfig config_;
  Memory memory_;
  MmioRegistry mmio_;
  std::vector<std::string> events_;
};

} // namespace gcglue
