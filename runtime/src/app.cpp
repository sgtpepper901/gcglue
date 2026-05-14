#include "gcglue/app.hpp"

#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>

namespace gcglue {

namespace {

std::int8_t ClampS8(long value) {
  if (value < -128) {
    return -128;
  }
  if (value > 127) {
    return 127;
  }
  return static_cast<std::int8_t>(value);
}

bool ParseNumber(const std::string& token, long long& value) {
  char* end = nullptr;
  value = std::strtoll(token.c_str(), &end, 0);
  return end != token.c_str();
}

std::uint64_t NormalizeMaxSteps(std::uint64_t max_steps) {
  if (max_steps == 0) {
    return std::numeric_limits<std::uint64_t>::max();
  }
  return max_steps;
}

bool LoadPpmArgb(const std::string& path, std::vector<std::uint32_t>& out, std::string& message) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    message = "failed to open replay background PPM " + path;
    return false;
  }
  std::string magic;
  int width = 0;
  int height = 0;
  int maximum = 0;
  input >> magic >> width >> height >> maximum;
  input.get();
  if (!input || magic != "P6" || width != 640 || height != 480 || maximum != 255) {
    message = "unsupported replay background PPM " + path;
    return false;
  }
  std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 3u);
  input.read(reinterpret_cast<char*>(pixels.data()), static_cast<std::streamsize>(pixels.size()));
  if (!input) {
    message = "truncated replay background PPM " + path;
    return false;
  }
  out.assign(static_cast<std::size_t>(width) * height, 0);
  for (std::size_t i = 0; i < out.size(); ++i) {
    const std::size_t offset = i * 3u;
    out[i] = 0xFF000000u |
             (static_cast<std::uint32_t>(pixels[offset + 0]) << 16) |
             (static_cast<std::uint32_t>(pixels[offset + 1]) << 8) |
             static_cast<std::uint32_t>(pixels[offset + 2]);
  }
  message = "loaded replay background PPM " + path;
  return true;
}

void ParsePadScript(RuntimeConfig& config, std::string spec) {
  std::stringstream entries(spec);
  std::string entry;
  while (std::getline(entries, entry, ',')) {
    if (entry.empty()) {
      continue;
    }
    std::vector<std::string> parts;
    std::stringstream fields(entry);
    std::string field;
    while (std::getline(fields, field, ':')) {
      parts.push_back(field);
    }
    if (parts.size() != 3 && parts.size() != 5 && parts.size() != 7) {
      continue;
    }
    long long parsed_start = 0;
    long long parsed_end = 0;
    long long parsed_buttons = 0;
    if (!ParseNumber(parts[0], parsed_start) || !ParseNumber(parts[1], parsed_end) ||
        !ParseNumber(parts[2], parsed_buttons) || parsed_start < 0 || parsed_end < 0) {
      continue;
    }
    PadButtonWindow window;
    window.start_instruction = static_cast<std::uint64_t>(parsed_start);
    window.end_instruction = static_cast<std::uint64_t>(parsed_end);
    window.buttons = static_cast<std::uint16_t>(parsed_buttons & 0xFFFFu);
    if (parts.size() >= 5) {
      long long stick_x = 0;
      long long stick_y = 0;
      if (!ParseNumber(parts[3], stick_x) || !ParseNumber(parts[4], stick_y)) {
        continue;
      }
      window.has_stick = true;
      window.stick_x = ClampS8(stick_x);
      window.stick_y = ClampS8(stick_y);
    }
    if (parts.size() >= 7) {
      long long substick_x = 0;
      long long substick_y = 0;
      if (!ParseNumber(parts[5], substick_x) || !ParseNumber(parts[6], substick_y)) {
        continue;
      }
      window.has_substick = true;
      window.substick_x = ClampS8(substick_x);
      window.substick_y = ClampS8(substick_y);
    }
    if (window.end_instruction > window.start_instruction) {
      config.pad0_script.push_back(window);
    }
  }
}

} // namespace

GCApp::GCApp(std::string name, const ImageDefinition& image, RuntimeConfig config)
    : name_(std::move(name)), image_(image), config_(config) {}

int GCApp::Run(int argc, char** argv) {
  bool execute = false;
  bool event_log = false;
  bool trace_mmio = false;
  std::string replay_gx_fifo_path;
  std::string replay_gx_background_path;
  bool replay_gx_force_wire = false;
  bool replay_gx_fast_preview = false;
  std::uint64_t max_steps = 250000;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--execute") {
      execute = true;
    } else if (arg == "--event-log") {
      event_log = true;
    } else if (arg == "--trace-mmio") {
      trace_mmio = true;
    } else if (arg == "--branch-trace") {
      config_.branch_trace = true;
    } else if (arg.rfind("--dump-gx-fifo=", 0) == 0) {
      config_.gx_fifo_dump_path = std::string(arg.substr(15));
    } else if (arg.rfind("--replay-gx-fifo=", 0) == 0) {
      replay_gx_fifo_path = std::string(arg.substr(17));
    } else if (arg.rfind("--replay-gx-background=", 0) == 0) {
      replay_gx_background_path = std::string(arg.substr(23));
    } else if (arg == "--replay-gx-wire") {
      replay_gx_force_wire = true;
    } else if (arg == "--replay-gx-fast-preview") {
      replay_gx_fast_preview = true;
    } else if (arg.rfind("--dump-gx-wireframe=", 0) == 0) {
      config_.gx_wireframe_dump_path = std::string(arg.substr(20));
    } else if (arg.rfind("--dump-gx-frames=", 0) == 0) {
      config_.gx_frames_dir = std::string(arg.substr(17));
    } else if (arg.rfind("--dump-gx-frame-fifos=", 0) == 0) {
      config_.gx_frame_fifos_dir = std::string(arg.substr(22));
    } else if (arg.rfind("--dump-gx-frame-memory=", 0) == 0) {
      config_.gx_frame_memory_dir = std::string(arg.substr(23));
    } else if (arg.rfind("--dump-gx-textures=", 0) == 0) {
      config_.gx_textures_dir = std::string(arg.substr(19));
    } else if (arg.rfind("--dump-gx-latest=", 0) == 0) {
      config_.gx_latest_frame_path = std::string(arg.substr(17));
    } else if (arg.rfind("--load-memory-snapshot=", 0) == 0) {
      config_.memory_snapshot_load_path = std::string(arg.substr(23));
    } else if (arg.rfind("--gx-frame-limit=", 0) == 0) {
      config_.gx_frame_dump_limit = static_cast<std::uint32_t>(
          std::strtoul(std::string(arg.substr(17)).c_str(), nullptr, 0));
    } else if (arg.rfind("--gx-frame-start=", 0) == 0) {
      config_.gx_frame_start_instruction =
          std::strtoull(std::string(arg.substr(17)).c_str(), nullptr, 0);
    } else if (arg.rfind("--gx-fifo-limit=", 0) == 0) {
      config_.gx_fifo_capture_limit = static_cast<std::uint32_t>(
          std::strtoul(std::string(arg.substr(16)).c_str(), nullptr, 0));
    } else if (arg.rfind("--gx-latest-frame-stride=", 0) == 0) {
      config_.gx_latest_frame_stride = static_cast<std::uint32_t>(
          std::strtoul(std::string(arg.substr(25)).c_str(), nullptr, 0));
    } else if (arg == "--gx-dump-all") {
      config_.gx_fifo_dump_all = true;
    } else if (arg.rfind("--pad0-buttons=", 0) == 0) {
      config_.pad0_buttons = static_cast<std::uint16_t>(
          std::strtoul(std::string(arg.substr(15)).c_str(), nullptr, 0));
    } else if (arg.rfind("--pad0-state-file=", 0) == 0) {
      config_.pad0_state_path = std::string(arg.substr(18));
    } else if (arg.rfind("--pad0-script=", 0) == 0) {
      ParsePadScript(config_, std::string(arg.substr(14)));
    } else if (arg.rfind("--watch-pc=", 0) == 0) {
      config_.watch_pcs.push_back(static_cast<std::uint32_t>(
          std::strtoul(std::string(arg.substr(11)).c_str(), nullptr, 0)));
    } else if (arg.rfind("--watch-write=", 0) == 0) {
      config_.watch_writes.push_back(static_cast<std::uint32_t>(
          std::strtoul(std::string(arg.substr(14)).c_str(), nullptr, 0)));
    } else if (arg.rfind("--watch-pc-limit=", 0) == 0) {
      config_.watch_pc_limit = static_cast<std::uint32_t>(
          std::strtoul(std::string(arg.substr(17)).c_str(), nullptr, 0));
    } else if (arg.rfind("--mem1-size=", 0) == 0) {
      config_.mem1_size = static_cast<std::uint32_t>(
          std::strtoul(std::string(arg.substr(12)).c_str(), nullptr, 0));
    } else if (arg.rfind("--aram-size=", 0) == 0) {
      config_.aram_size = static_cast<std::uint32_t>(
          std::strtoul(std::string(arg.substr(12)).c_str(), nullptr, 0));
    } else if (arg == "--memory-card-slot-a") {
      config_.memory_card_slot_a = true;
    } else if (arg == "--no-memory-card-slot-a") {
      config_.memory_card_slot_a = false;
    } else if (arg.rfind("--max-steps=", 0) == 0) {
      max_steps = std::strtoull(std::string(arg.substr(12)).c_str(), nullptr, 0);
    }
  }
  const auto print_events = [&](const Runtime& runtime) {
    if (runtime.events().empty()) {
      return;
    }
    std::cout << "Runtime events: " << runtime.events().size() << '\n';
    if (event_log) {
      for (const auto& event : runtime.events()) {
        std::cout << "  - " << event << '\n';
      }
    }
  };
  try {
    OnPreSetup(config_);
    config_.trace_mmio = config_.trace_mmio || trace_mmio;
    config_.collect_events = event_log;
    config_.diagnostic_events = event_log;
    Runtime runtime(config_);
    runtime.RegisterDefaultDevices();
    OnPostSetup(runtime);
    runtime.LoadImage(image_);
    OnPreLaunch(runtime);
    if (!config_.memory_snapshot_load_path.empty()) {
      std::string snapshot_message;
      if (!runtime.memory().ReadSnapshot(config_.memory_snapshot_load_path, &snapshot_message)) {
        std::cerr << snapshot_message << '\n';
        return 1;
      }
      if (event_log) {
        std::cout << snapshot_message << '\n';
      }
    }
    if (!replay_gx_fifo_path.empty()) {
      if (config_.gx_wireframe_dump_path.empty()) {
        std::cerr << "--replay-gx-fifo requires --dump-gx-wireframe=PATH\n";
        return 1;
      }
      std::ifstream input(replay_gx_fifo_path, std::ios::binary);
      if (!input) {
        std::cerr << "failed to open GX FIFO replay input " << replay_gx_fifo_path << '\n';
        return 1;
      }
      std::vector<std::uint8_t> fifo((std::istreambuf_iterator<char>(input)),
                                     std::istreambuf_iterator<char>());
      std::vector<std::uint32_t> replay_background;
      const std::vector<std::uint32_t>* replay_background_argb = nullptr;
      if (!replay_gx_background_path.empty()) {
        std::string background_message;
        if (!LoadPpmArgb(replay_gx_background_path, replay_background, background_message)) {
          std::cerr << background_message << '\n';
          return 1;
        }
        replay_background_argb = &replay_background;
        if (event_log) {
          std::cout << background_message << '\n';
        }
      }
      const bool ok = runtime.RenderGxFifoPreview(
          fifo, config_.gx_wireframe_dump_path, replay_background_argb,
          replay_gx_force_wire, replay_gx_fast_preview, config_.gx_textures_dir);
      print_events(runtime);
      std::cout << "GCGlue GX FIFO replay " << (ok ? "succeeded" : "failed")
                << ": input=" << replay_gx_fifo_path
                << "; output=" << config_.gx_wireframe_dump_path << '\n';
      return ok ? 0 : 4;
    }
    if (execute) {
      ExecutionResult exec = runtime.ExecuteEntrypoint(image_, NormalizeMaxSteps(max_steps));
      OnPostLaunch(runtime, RuntimeProbeResult{exec.ok, exec.reason});
      std::cout << "GCGlue native execution "
                << (exec.ok ? "stopped" : "blocked") << ": " << exec.reason
                << "; pc=0x" << std::hex << std::uppercase << exec.pc
                << "; opcode=0x" << exec.opcode << std::dec
                << "; instructions=" << exec.instructions << '\n';
      print_events(runtime);
      return exec.ok ? 0 : 3;
    }
    RuntimeProbeResult result = runtime.LaunchProbe(image_);
    OnPostLaunch(runtime, result);
    std::cout << result.message << '\n';
    print_events(runtime);
    return result.ok ? 0 : 2;
  } catch (const std::exception& exc) {
    std::cerr << "GCGlue app '" << name_ << "' failed: " << exc.what() << '\n';
    return 1;
  }
}

void GCApp::OnPreSetup(RuntimeConfig& config) {
  (void)config;
}

void GCApp::OnPostSetup(Runtime& runtime) {
  (void)runtime;
}

void GCApp::OnPreLaunch(Runtime& runtime) {
  (void)runtime;
}

void GCApp::OnPostLaunch(Runtime& runtime, const RuntimeProbeResult& result) {
  (void)runtime;
  (void)result;
}

} // namespace gcglue
