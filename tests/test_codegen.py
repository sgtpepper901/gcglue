import inspect
import shutil
import shlex
import struct
import tempfile
import unittest
from pathlib import Path

from gcglue.build import build_with_clang, run_binary
from gcglue.codegen import generate
from gcglue.cli import PLAY_HTML
from gcglue.config import load_config
from gcglue.project import create_project
from gcglue.validate import validate_config


def _branch_probe_dol() -> bytes:
    text_words = [
        0x38600000,  # li r3, 0
        0x38800003,  # li r4, 3
        0x7C8903A6,  # mtctr r4
        0x38630001,  # addi r3, r3, 1
        0x4200FFFC,  # bdnz -4
        0x3A200001,  # li r17, 1
        0x38000000,  # li r0, 0
        0x7C110040,  # cmplw r17, r0
        0x4182000C,  # beq fail
        0x48000008,  # b done
        0x38600BAD,  # fail: li r3, 0xBAD
        0x7C0803A6,  # done: mtlr r0
        0x4E800020,  # blr
    ]
    text = bytearray(0x40)
    for index, word in enumerate(text_words):
        struct.pack_into(">I", text, index * 4, word)

    text_offset = 0x100
    text_addr = 0x80003100
    bss_addr = 0x80003140
    header = bytearray(0x100)
    struct.pack_into(">I", header, 0x00, text_offset)
    struct.pack_into(">I", header, 0x48, text_addr)
    struct.pack_into(">I", header, 0x90, len(text))
    struct.pack_into(">I", header, 0xD8, bss_addr)
    struct.pack_into(">I", header, 0xDC, 0x20)
    struct.pack_into(">I", header, 0xE0, text_addr)
    return bytes(header) + bytes(text)


def _probe_dol(text_words) -> bytes:
    text_size = max(0x40, ((len(text_words) * 4 + 31) // 32) * 32)
    text = bytearray(text_size)
    for index, word in enumerate(text_words):
        struct.pack_into(">I", text, index * 4, word)

    text_offset = 0x100
    text_addr = 0x80003100
    bss_addr = text_addr + len(text)
    header = bytearray(0x100)
    struct.pack_into(">I", header, 0x00, text_offset)
    struct.pack_into(">I", header, 0x48, text_addr)
    struct.pack_into(">I", header, 0x90, len(text))
    struct.pack_into(">I", header, 0xD8, bss_addr)
    struct.pack_into(">I", header, 0xDC, 0x20)
    struct.pack_into(">I", header, 0xE0, text_addr)
    return bytes(header) + bytes(text)


def _addi(rt, ra, imm):
    return 0x38000000 | (rt << 21) | (ra << 16) | (imm & 0xFFFF)


def _addis(rt, ra, imm):
    return 0x3C000000 | (rt << 21) | (ra << 16) | (imm & 0xFFFF)


def _ori(ra, rt, imm):
    return 0x60000000 | (rt << 21) | (ra << 16) | (imm & 0xFFFF)


def _lwz(rt, displacement, ra):
    return 0x80000000 | (rt << 21) | (ra << 16) | (displacement & 0xFFFF)


def _stw(rt, displacement, ra):
    return 0x90000000 | (rt << 21) | (ra << 16) | (displacement & 0xFFFF)


def _rlwinm(ra, rs, sh, mb, me):
    return (21 << 26) | (rs << 21) | (ra << 16) | (sh << 11) | (mb << 6) | (me << 1)


def _or(ra, rs, rb):
    return (31 << 26) | (rs << 21) | (ra << 16) | (rb << 11) | (444 << 1)


def _dcbz_l(ra, rb):
    return (4 << 26) | (ra << 16) | (rb << 11) | (1014 << 1)


def _exi_memcard_id_probe_dol() -> bytes:
    text_words = [
        _addis(4, 0, 0xCC00),  # r4 = EXI channel 0 status
        _ori(4, 4, 0x6800),
        _addis(5, 0, 0xCC00),  # r5 = EXI channel 0 data
        _ori(5, 5, 0x6810),
        _addis(6, 0, 0xCC00),  # r6 = EXI channel 0 control
        _ori(6, 6, 0x680C),
        _addi(7, 0, 0x80),  # select Slot A device 0
        _stw(7, 0, 4),
        _addi(0, 0, 0),  # Nintendo ID command byte
        _stw(0, 0, 5),
        _addi(7, 0, 0x05),  # one-byte immediate write
        _stw(7, 0, 6),
        _addi(7, 0, 0x01),  # discard command acknowledge byte
        _stw(7, 0, 6),
        _addi(7, 0, 0x31),  # four-byte immediate read
        _stw(7, 0, 6),
        _lwz(3, 0, 5),
        0x7C0803A6,  # mtlr r0
        0x4E800020,  # blr
    ]
    return _probe_dol(text_words)


def _exi_memcard_page_program_probe_dol() -> bytes:
    text_words = [
        _addis(4, 0, 0xCC00),  # r4 = EXI channel 0 status
        _ori(4, 4, 0x6800),
        _addis(5, 0, 0xCC00),  # r5 = EXI channel 0 data
        _ori(5, 5, 0x6810),
        _addis(6, 0, 0xCC00),  # r6 = EXI channel 0 control
        _ori(6, 6, 0x680C),
        _addi(7, 0, 0x80),  # select Slot A device 0
        _stw(7, 0, 4),
        _addis(8, 0, 0xF200),  # PageProgram, address bytes 0/0/0
        _stw(8, 0, 5),
        _addi(7, 0, 0x35),  # four-byte immediate write
        _stw(7, 0, 6),
        _addis(8, 0, 0x00AB),  # BA=0, data byte=0xAB
        _stw(8, 0, 5),
        _addi(7, 0, 0x15),  # two-byte immediate write
        _stw(7, 0, 6),
        _addi(7, 0, 0),  # deselect to commit PageProgram
        _stw(7, 0, 4),
        _addi(7, 0, 0x80),  # reselect for ReadArray
        _stw(7, 0, 4),
        _addis(8, 0, 0x5200),  # ReadArray, address bytes 0/0/0
        _stw(8, 0, 5),
        _addi(7, 0, 0x35),  # four-byte immediate write
        _stw(7, 0, 6),
        _addi(0, 0, 0),  # BA=0
        _stw(0, 0, 5),
        _addi(7, 0, 0x05),  # one-byte immediate write
        _stw(7, 0, 6),
        _addi(7, 0, 0x01),  # one-byte immediate read
        _stw(7, 0, 6),
        _lwz(3, 0, 5),
        0x7C0803A6,  # mtlr r0
        0x4E800020,  # blr
    ]
    return _probe_dol(text_words)


def _exi_memcard_clear_status_probe_dol() -> bytes:
    text_words = [
        _addis(4, 0, 0xCC00),  # r4 = EXI channel 0 status
        _ori(4, 4, 0x6800),
        _addis(5, 0, 0xCC00),  # r5 = EXI channel 0 data
        _ori(5, 5, 0x6810),
        _addis(6, 0, 0xCC00),  # r6 = EXI channel 0 control
        _ori(6, 6, 0x680C),
        _addi(7, 0, 0x80),  # select Slot A device 0
        _stw(7, 0, 4),
        _addis(8, 0, 0x8900),  # ClearStatus
        _stw(8, 0, 5),
        _addi(7, 0, 0x05),  # one-byte immediate write
        _stw(7, 0, 6),
        _addis(8, 0, 0x8300),  # ReadStatus
        _stw(8, 0, 5),
        _addi(7, 0, 0x05),  # one-byte immediate write
        _stw(7, 0, 6),
        _addi(7, 0, 0x01),  # one-byte immediate read
        _stw(7, 0, 6),
        _lwz(3, 0, 5),
        0x7C0803A6,  # mtlr r0
        0x4E800020,  # blr
    ]
    return _probe_dol(text_words)


def _exi_memcard_read_id_probe_dol() -> bytes:
    text_words = [
        _addis(4, 0, 0xCC00),  # r4 = EXI channel 0 status
        _ori(4, 4, 0x6800),
        _addis(5, 0, 0xCC00),  # r5 = EXI channel 0 data
        _ori(5, 5, 0x6810),
        _addis(6, 0, 0xCC00),  # r6 = EXI channel 0 control
        _ori(6, 6, 0x680C),
        _addi(7, 0, 0x80),  # select Slot A device 0
        _stw(7, 0, 4),
        _addis(8, 0, 0x8500),  # ReadID
        _stw(8, 0, 5),
        _addi(7, 0, 0x15),  # two-byte immediate write, matching SDK CARD probes
        _stw(7, 0, 6),
        _addi(7, 0, 0x11),  # two-byte immediate read
        _stw(7, 0, 6),
        _lwz(3, 0, 5),
        0x7C0803A6,  # mtlr r0
        0x4E800020,  # blr
    ]
    return _probe_dol(text_words)


def _exi_ipl_sram_probe_dol() -> bytes:
    text_words = [
        _addis(4, 0, 0xCC00),  # r4 = EXI channel 0 status
        _ori(4, 4, 0x6800),
        _addis(5, 0, 0xCC00),  # r5 = EXI channel 0 data
        _ori(5, 5, 0x6810),
        _addis(6, 0, 0xCC00),  # r6 = EXI channel 0 control
        _ori(6, 6, 0x680C),
        _addi(7, 0, 0x200),  # select IPL device 2
        _stw(7, 0, 4),
        _addis(8, 0, 0x2000),  # read SRAM address 0x80003e
        _ori(8, 8, 0x0F80),
        _stw(8, 0, 5),
        _addi(7, 0, 0x35),  # four-byte immediate write
        _stw(7, 0, 6),
        _addi(7, 0, 0x11),  # two-byte immediate read
        _stw(7, 0, 6),
        _lwz(3, 0, 5),
        0x7C0803A6,  # mtlr r0
        0x4E800020,  # blr
    ]
    return _probe_dol(text_words)


def _locked_cache_probe_dol() -> bytes:
    text_words = [
        _addis(4, 0, 0xE000),  # r4 = GameCube locked-cache base
        _addis(5, 0, 0x1234),
        _ori(5, 5, 0x5678),
        _stw(5, 0, 4),
        _dcbz_l(0, 4),
        _lwz(3, 0, 4),
        0x7C0803A6,  # mtlr r0
        0x4E800020,  # blr
    ]
    return _probe_dol(text_words)


def _rotate_mask_probe_dol() -> bytes:
    text_words = [
        _addis(4, 0, 0x1234),
        _ori(4, 4, 0x5678),
        _rlwinm(3, 4, 0, 8, 15),  # 0x00340000
        _rlwinm(5, 4, 0, 24, 7),  # 0x12000078, wraparound mask
        _or(3, 3, 5),
        0x7C0803A6,  # mtlr r0
        0x4E800020,  # blr
    ]
    return _probe_dol(text_words)


class CodegenTests(unittest.TestCase):
    def test_clang_fallback_uses_release_optimization(self):
        source = inspect.getsource(build_with_clang)
        self.assertIn('"-O3"', source)
        self.assertIn('"-DNDEBUG"', source)

    def test_generated_sample_builds_and_runs_probe(self):
        if shutil.which("clang++") is None:
            self.skipTest("clang++ not available")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "sample-app"
            config_path = create_project(root, "Sample App", input_file=None, sample=True)
            config = load_config(config_path)
            report = generate(config)
            self.assertTrue(report.ok, report.to_dict())
            binary, _ = build_with_clang(config)
            code, output = run_binary(binary)

            self.assertEqual(code, 0, output)
            self.assertIn("GCGlue runtime probe succeeded", output)

            execute_code, execute_output = run_binary(binary, ["--execute", "--max-steps=16"])
            self.assertEqual(execute_code, 0, execute_output)
            self.assertIn("GCGlue native execution stopped", execute_output)

    def test_rotate_mask_wraparound_semantics(self):
        if shutil.which("clang++") is None:
            self.skipTest("clang++ not available")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve() / "rotate-mask"
            dol_path = root / "assets" / "rotate-mask.dol"
            dol_path.parent.mkdir(parents=True)
            dol_path.write_bytes(_rotate_mask_probe_dol())
            config_path = create_project(root, "Rotate Mask", input_file=dol_path)
            config = load_config(config_path)
            report = generate(config)
            self.assertTrue(report.ok, report.to_dict())
            binary, _ = build_with_clang(config)
            code, output = run_binary(binary, ["--execute", "--max-steps=16"])

            self.assertEqual(code, 0, output)
            self.assertIn("r3=0x12340078", output)

    def test_runtime_config_is_generated_from_toml(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "runtime-config"
            config_path = create_project(root, "Runtime Config", input_file=None, sample=True)
            config_path.write_text(
                config_path.read_text()
                .replace("mem1_size = 25165824", "mem1_size = 12582912")
                .replace("aram_size = 16777216", "aram_size = 67108864")
                .replace("headless = true", "headless = false")
                .replace("memory_card_slot_a = false", "memory_card_slot_a = true")
                .replace("gx_fifo_capture_limit = 8388608", "gx_fifo_capture_limit = 67108864")
                .replace("gx_latest_frame_stride = 1", "gx_latest_frame_stride = 3")
            )
            config = load_config(config_path)

            report = generate(config)

            self.assertTrue(report.ok, report.to_dict())
            imports = (root / "generated" / "imports.hpp").read_text()
            manifest = (root / "generated" / "manifest.json").read_text()
            main = (root / "src" / "main.cpp").read_text()
            self.assertIn("config.mem1_size = 12582912u;", imports)
            self.assertIn("config.aram_size = 67108864u;", imports)
            self.assertIn("config.headless = false;", imports)
            self.assertIn("config.memory_card_slot_a = true;", imports)
            self.assertIn("config.gx_fifo_capture_limit = 67108864u;", imports)
            self.assertIn("config.gx_latest_frame_stride = 3u;", imports)
            self.assertIn('"aram_size": 67108864', manifest)
            self.assertIn('"gx_fifo_capture_limit": 67108864', manifest)
            self.assertIn('"gx_latest_frame_stride": 3', manifest)
            self.assertIn("DefaultRuntimeConfig()", main)

    def test_runtime_config_is_validated(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "invalid-runtime-config"
            config_path = create_project(root, "Invalid Runtime Config", input_file=None, sample=True)
            original = config_path.read_text()
            config_path.write_text(original.replace("mem1_size = 25165824", "mem1_size = 0"))

            report = validate_config(load_config(config_path))

            self.assertFalse(report.ok, report.to_dict())
            codes = {issue.code for issue in report.issues}
            self.assertIn("runtime.mem1_size", codes)

            config_path.write_text(original.replace("aram_size = 16777216", "aram_size = -1"))
            report = validate_config(load_config(config_path))
            codes = {issue.code for issue in report.issues}
            self.assertFalse(report.ok, report.to_dict())
            self.assertIn("runtime.config", codes)

            config_path.write_text(original.replace("gx_latest_frame_stride = 1", "gx_latest_frame_stride = 0"))
            report = validate_config(load_config(config_path))
            codes = {issue.code for issue in report.issues}
            self.assertFalse(report.ok, report.to_dict())
            self.assertIn("runtime.gx_latest_frame_stride", codes)

    def test_project_readme_documents_native_iteration_surface(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "readme app with spaces"
            config_path = create_project(root, "Readme App", input_file=None, sample=True)
            readme = (root / "README.md").read_text()
            config_arg = shlex.quote(str(config_path))

            self.assertIn(f"python3 -m gcglue validate {config_arg}", readme)
            self.assertIn(f"python3 -m gcglue play {config_arg} --no-codegen", readme)
            self.assertIn(f"python3 -m gcglue execute {config_arg} --no-codegen", readme)
            self.assertIn("python3 -m gcglue replay-gx", readme)
            self.assertIn("--branch-trace", readme)
            self.assertIn("DefaultRuntimeConfig()", readme)
            self.assertIn("memory_card_slot_a", readme)
            self.assertIn("gx_fifo_capture_limit", readme)
            self.assertIn("gx_latest_frame_stride", readme)
            self.assertIn("http://127.0.0.1:8765", readme)
            self.assertIn("I`/`J`/`K`/`L`", readme)
            self.assertIn("/status.json", readme)
            self.assertIn("latest-frame size, age, and SHA-256", readme)
            self.assertIn("observed frame count and fresh-frame rate", readme)
            self.assertIn("write count/rate", readme)

    def test_play_html_maps_fuller_gamecube_controls(self):
        self.assertIn("KeyQ') return 'L'", PLAY_HTML)
        self.assertIn("KeyE') return 'R'", PLAY_HTML)
        self.assertIn("KeyC') return 'Z'", PLAY_HTML)
        self.assertIn("KeyI') return 'CUp'", PLAY_HTML)
        self.assertIn("buttons |= 0x0040", PLAY_HTML)
        self.assertIn("substickX", PLAY_HTML)
        self.assertIn("setInterval(refresh, 33)", PLAY_HTML)
        self.assertIn("setInterval(refreshStatus, 1000)", PLAY_HTML)
        self.assertIn("native frame age", PLAY_HTML)
        self.assertIn("status.title = 'native frame age '", PLAY_HTML)
        self.assertIn("observed_frame_rate", PLAY_HTML)

    def test_play_uses_generated_runtime_fifo_limit_unless_overridden(self):
        cli_source = (Path(__file__).resolve().parents[1] / "gcglue" / "cli.py").read_text()

        self.assertIn('play.add_argument("--gx-fifo-limit")', cli_source)
        self.assertNotIn('play.add_argument("--gx-fifo-limit", default="8388608")', cli_source)
        self.assertIn('if args.gx_fifo_limit:', cli_source)
        self.assertIn('play.add_argument("--gx-latest-frame-stride"', cli_source)

    def test_latest_preview_can_skip_intermediate_frames(self):
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()

        self.assertIn("gx_latest_frame_seen_count", ppc_source)
        self.assertIn("config_.gx_latest_frame_stride", ppc_source)
        self.assertIn("should_render_latest_frame", ppc_source)
        self.assertIn("needs_full_frame_packet", ppc_source)
        self.assertIn("skipped_preview=1", ppc_source)
        self.assertIn("should_render_latest_frame && last_gx_frame_primitives != 0", ppc_source)

    def test_tev_output_uses_final_stage_destination_registers(self):
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()

        self.assertIn("final_color_dest = (final_stage.color_env >> 22) & 0x3u", ppc_source)
        self.assertIn("final_alpha_dest = (final_stage.alpha_env >> 22) & 0x3u", ppc_source)
        self.assertIn("regs[final_color_dest].r", ppc_source)
        self.assertIn("regs[final_alpha_dest].a", ppc_source)

    def test_live_latest_preview_skips_diagnostic_probe_collection(self):
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()
        app_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "app.cpp").read_text()
        cli_source = (Path(__file__).resolve().parents[1] / "gcglue" / "cli.py").read_text()
        runtime_header = (
            Path(__file__).resolve().parents[1] / "runtime" / "include" / "gcglue" / "runtime.hpp"
        ).read_text()

        self.assertIn("bool fast_preview = false", ppc_source)
        self.assertIn("const bool collect_diagnostics = !fast_preview", ppc_source)
        self.assertIn("const bool capture_wire_segments = force_wire_overlay || !fast_preview", ppc_source)
        self.assertIn("triangles.reserve(estimated_triangles)", ppc_source)
        self.assertIn("render_events.reserve(estimated_triangles + 256u)", ppc_source)
        self.assertIn("segments.reserve(std::min<std::size_t>(300000u, estimated_triangles * 3u))", ppc_source)
        self.assertIn("GxWireTriangle& triangle = triangles.emplace_back()", ppc_source)
        self.assertNotIn("triangles.push_back(triangle)", ppc_source)
        self.assertIn("const auto& triangle = triangles[event.triangle_index]", ppc_source)
        self.assertNotIn("event.triangle = triangle", ppc_source)
        self.assertIn("struct GxScissorRangeList", ppc_source)
        self.assertIn("std::array<GxScissorRange, 9>", ppc_source)
        self.assertNotIn("std::vector<GxScissorRange> ComputeGxScissorRanges", ppc_source)
        self.assertIn("tlut_slots, capture_wire_segments", ppc_source)
        self.assertIn("force_wire_overlay || (!fast_preview && triangles.empty())", ppc_source)
        self.assertIn("if (!fast_preview && !needs_fallback_projection)", ppc_source)
        self.assertIn("if (needs_fallback_projection)", ppc_source)
        self.assertIn("force_wire_overlay || (!fast_preview && filled_triangles < 8)", ppc_source)
        self.assertIn("if (fast_preview)", ppc_source)
        self.assertIn("message.clear()", ppc_source)
        self.assertIn("false, true))", ppc_source)
        self.assertIn("latest_temp_path += \".tmp\"", ppc_source)
        self.assertIn("std::filesystem::rename(latest_temp_path, latest_path)", ppc_source)
        self.assertIn("bool fast_preview = false", runtime_header)
        self.assertIn("replay_gx_fast_preview", app_source)
        self.assertIn("--replay-gx-fast-preview", app_source)
        self.assertIn('replay_gx.add_argument("--fast-preview"', cli_source)

    def test_live_pad0_state_poll_reuses_unchanged_file_mtime(self):
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()

        self.assertIn("std::filesystem::file_time_type pad0_state_file_last_mtime{}", ppc_source)
        self.assertIn("bool pad0_state_file_has_mtime = false", ppc_source)
        self.assertIn("std::error_code mtime_error", ppc_source)
        self.assertIn("std::filesystem::last_write_time(config_.pad0_state_path, mtime_error)", ppc_source)
        self.assertIn(
            "if (pad0_state_file_has_mtime && pad0_state_file_mtime == pad0_state_file_last_mtime)",
            ppc_source,
        )

    def test_live_preview_uses_direct_ppm_writer(self):
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()

        self.assertIn("bool WriteRgbPpmFile", ppc_source)
        self.assertIn("std::fwrite(pixels.data(), 1u, pixels.size(), out)", ppc_source)
        self.assertIn("WriteRgbPpmFile(path, kWidth, kHeight, pixels, &message)", ppc_source)
        self.assertNotIn("std::ofstream out(path, std::ios::binary)", ppc_source)

    def test_gx_texture_clamp_avoids_per_texel_nextafter(self):
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()

        self.assertIn("constexpr float kGxTexCoordClampMax = 0.9999999403953552f", ppc_source)
        self.assertIn("std::clamp(value, 0.0f, kGxTexCoordClampMax)", ppc_source)
        self.assertNotIn("std::nextafter(1.0f, 0.0f)", ppc_source)

    def test_linear_texture_filtering_samples_integer_texels_directly(self):
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()

        self.assertIn("bool SampleGxTexturePixel", ppc_source)
        self.assertIn("std::uint32_t WrapGxTexturePixel", ppc_source)
        self.assertIn("WrapGxTexturePixel(x, level_width, wrap_s & 3u)", ppc_source)
        self.assertIn("SampleGxTexturePixelCached(\n              memory, level_base, level_width, level_height", ppc_source)
        self.assertIn("return SampleGxTexturePixel(memory, base, width, height, format, x, y", ppc_source)

    def test_live_gx_texture_samples_are_cached_per_frame(self):
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()

        self.assertIn("class GxTextureSampleCache", ppc_source)
        self.assertIn("GxTextureSampleCache texture_sample_cache", ppc_source)
        self.assertIn("SampleGxTexturePixelCached", ppc_source)
        self.assertIn("std::size_t slot = 0;", ppc_source)
        self.assertIn("cache->Lookup(key, sample, &slot)", ppc_source)
        self.assertIn("cache->StoreAtIndex(slot, key, sample)", ppc_source)
        self.assertIn("GxTextureMipCacheEntry", ppc_source)
        self.assertIn("cache->ResolveMip(memory, base_address, base_width, base_height", ppc_source)
        self.assertIn("PowerOfTwoMask(entries_.size())", ppc_source)
        self.assertIn("&texture_sample_cache", ppc_source)

    def test_fast_preview_defers_tev_fallback_texture_samples(self):
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()

        self.assertIn("const auto sample_fallback_texture = [&]()", ppc_source)
        self.assertIn("const auto sample_legacy_texture = [&]()", ppc_source)
        self.assertIn("if (!tev_configured || collect_diagnostics)", ppc_source)
        self.assertIn("if (allow_texture_fallback)", ppc_source)
        self.assertIn("(void)sample_legacy_texture();", ppc_source)
        self.assertIn("(void)sample_fallback_texture();", ppc_source)

    def test_memory_multibyte_accesses_use_direct_mapped_ranges(self):
        memory_header = (
            Path(__file__).resolve().parents[1] / "runtime" / "include" / "gcglue" / "memory.hpp"
        ).read_text()
        memory_source = (
            Path(__file__).resolve().parents[1] / "runtime" / "src" / "memory.cpp"
        ).read_text()
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()

        self.assertIn("mutable_mem1_data()", memory_header)
        self.assertIn("mutable_aram_data()", memory_header)
        self.assertIn("Mem1Offset(address, 4)", memory_source)
        self.assertIn("AramOffset(address, 4)", memory_source)
        self.assertIn("Mem1Offset(address, 8)", memory_source)
        self.assertIn("bool Memory::TryRead32", memory_source)
        self.assertIn("std::uint8_t* const mem1_data = memory_.mutable_mem1_data()", ppc_source)
        self.assertIn("const auto MappedPointer", ppc_source)
        self.assertIn("ReadBe32Mapped(memory_data)", ppc_source)
        self.assertIn("WriteBe32Mapped(memory_data, value)", ppc_source)
        self.assertIn("memory.TryRead16(block_address, c0)", ppc_source)
        self.assertIn("memory.TryRead8(offset, value)", ppc_source)
        self.assertIn("memory.TryRead16(ar, ar_pair)", ppc_source)
        self.assertIn("memory.TryRead32(address, yuyv)", ppc_source)
        self.assertIn("std::out_of_range(RangeMessage(\"memory read32\", address, 4))", memory_source)

    def test_mmio_multibyte_accesses_use_direct_device_ranges(self):
        mmio_source = (
            Path(__file__).resolve().parents[1] / "runtime" / "src" / "mmio.cpp"
        ).read_text()

        self.assertIn("ReadDevice8(*device, offset + 3u)", mmio_source)
        self.assertIn("ContainsDeviceRange(*device, offset, 4)", mmio_source)
        self.assertIn("device->registers[offset + 3u]", mmio_source)
        self.assertIn("switch (device.kind)", mmio_source)
        self.assertIn("KindForName(name)", mmio_source)
        self.assertNotIn("static_cast<std::uint32_t>(Read8(address)) << 24", mmio_source)

    def test_branch_trace_defers_hex_formatting_until_summary(self):
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()
        runtime_header = (
            Path(__file__).resolve().parents[1] / "runtime" / "include" / "gcglue" / "runtime.hpp"
        ).read_text()
        app_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "app.cpp").read_text()
        cli_source = (Path(__file__).resolve().parents[1] / "gcglue" / "cli.py").read_text()

        self.assertIn("struct BranchTraceEntry", ppc_source)
        self.assertIn("std::deque<BranchTraceEntry> branch_trace", ppc_source)
        self.assertIn("const bool branch_trace_enabled = config_.branch_trace", ppc_source)
        self.assertIn("if (!branch_trace_enabled)", ppc_source)
        self.assertIn("const BranchTraceEntry entry{kind, from, to, state.lr, state.ctr}", ppc_source)
        self.assertIn("SameBranchTraceEntry(branch_trace.back(), entry)", ppc_source)
        self.assertIn("bool branch_trace = false", runtime_header)
        self.assertIn('arg == "--branch-trace"', app_source)
        self.assertIn('execute.add_argument("--branch-trace"', cli_source)
        self.assertIn('play.add_argument("--branch-trace"', cli_source)

    def test_runtime_diagnostic_events_are_event_log_only(self):
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()
        runtime_header = (
            Path(__file__).resolve().parents[1] / "runtime" / "include" / "gcglue" / "runtime.hpp"
        ).read_text()
        app_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "app.cpp").read_text()
        runtime_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "runtime.cpp").read_text()

        self.assertIn("bool collect_events = true", runtime_header)
        self.assertIn("bool diagnostic_events = false", runtime_header)
        self.assertIn("config_.collect_events = event_log", app_source)
        self.assertIn("config_.diagnostic_events = event_log", app_source)
        self.assertIn("if (!config_.collect_events)", runtime_source)
        self.assertIn("const bool diagnostic_events = config_.diagnostic_events", ppc_source)
        self.assertIn("if (!diagnostic_events || log_count >= 96u)", ppc_source)
        self.assertIn("if (!diagnostic_events || strikers_scene_queue_log_count >= 128u)", ppc_source)
        self.assertIn("if (diagnostic_events && (state.instructions & 0x3FFu) == 0)", ppc_source)

        scene_update_block = ppc_source.split(
            "if (is_strikers_image && pc == 0x8020D68Cu)", 1
        )[1].split("if (diagnostic_events && is_strikers_image && pc == 0x8020D69Cu)", 1)[0]
        self.assertIn("ActivateStrikersMainMenuAfterNoCard();", scene_update_block)
        self.assertIn("if (diagnostic_events)", scene_update_block)
        self.assertLess(
            scene_update_block.index("ActivateStrikersMainMenuAfterNoCard();"),
            scene_update_block.index("if (diagnostic_events)"),
        )

        texture_cache_block = ppc_source.split(
            "if (is_strikers_image && pc == 0x8020BCC0u)", 1
        )[1].split("if (diagnostic_events && is_strikers_image && pc == 0x8020BDDCu)", 1)[0]
        self.assertIn(
            "if (diagnostic_events && strikers_fe_texture_cache_log_count < 48u)",
            texture_cache_block,
        )
        self.assertIn("hle-strikers-fe-texture-cache-empty", texture_cache_block)
        self.assertIn("state.pc = 0x8020BCD8u;", texture_cache_block)

    def test_rotate_mask_helper_is_constant_time(self):
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()
        helper = ppc_source.split("std::uint32_t MaskMbMe", 1)[1].split("void SetCrBit", 1)[0]

        self.assertIn("begin_mask", helper)
        self.assertIn("end_mask", helper)
        self.assertNotIn("for (", helper)

    def test_strikers_overflow_allocator_reuses_freed_blocks(self):
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()

        self.assertIn("struct StrikersOverflowFreeBlock", ppc_source)
        self.assertIn("std::vector<StrikersOverflowFreeBlock> strikers_overflow_free_blocks", ppc_source)
        self.assertIn("reused Strikers overflow allocation", ppc_source)
        self.assertIn("recycled Strikers overflow free ptr", ppc_source)
        self.assertIn("StrikersOverflowFreeBlock{state.gpr[4], size}", ppc_source)
        self.assertIn("remaining = std::max(remaining, block.size)", ppc_source)

    def test_instruction_fetch_uses_single_mem1_read_guard(self):
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()
        execute_loop = ppc_source.split("ExecutionResult result;", 1)[1].split(
            "const std::uint32_t opcode = word >> 26;", 1
        )[0]

        self.assertIn("std::uint32_t word = 0", execute_loop)
        self.assertIn("bool instruction_is_mem1 = false", execute_loop)
        self.assertIn("MappedPointer(pc, 4, &instruction_is_mem1)", execute_loop)
        self.assertIn("word = ReadBe32Mapped(instruction_data)", execute_loop)
        self.assertNotIn("memory_.ContainsMem1Range(state.pc, 4)", execute_loop)
        self.assertNotIn("Read32(pc)", execute_loop)

    def test_dvd_mmio_and_scheduler_use_runtime_services(self):
        ppc_source = (Path(__file__).resolve().parents[1] / "runtime" / "src" / "ppc.cpp").read_text()

        self.assertIn("kDvdStatusTcInt", ppc_source)
        self.assertIn("kPiInterruptCauseDi = 0x00000004u", ppc_source)
        self.assertIn("kPiInterruptCauseExi = 0x00000010u", ppc_source)
        self.assertIn("kPiInterruptCauseDsp = 0x00000040u", ppc_source)
        self.assertIn("kPiInterruptCauseVi = 0x00000100u", ppc_source)
        self.assertIn("kPiInterruptCausePeFinish = 0x00000400u", ppc_source)
        self.assertIn("kPiInterruptCauseExi | kPiInterruptCauseDsp", ppc_source)
        self.assertIn("RaiseProcessorInterrupt(kPiInterruptCauseDi)", ppc_source)
        self.assertIn("kPiInterruptCauseRegister = 0xCC003000u", ppc_source)
        self.assertIn("MmioDevice* pi_interrupt_device", ppc_source)
        self.assertIn("ReadPiRegister(kPiInterruptCauseRegister)", ppc_source)
        self.assertIn("WritePiRegister(address, ReadPiRegister(address) & ~value)", ppc_source)
        self.assertIn("kPiFifoBaseRegister", ppc_source)
        self.assertIn("value & 0xFFFFFFE0u", ppc_source)
        self.assertIn("kPeControlRegister = 0xCC00100Au", ppc_source)
        self.assertIn("kPeFinishAck = 0x0008u", ppc_source)
        self.assertIn("WritePeControlMasked", ppc_source)
        self.assertIn("SignalPeFinishInterrupt", ppc_source)
        self.assertIn("kExiBase = 0xCC006800u", ppc_source)
        self.assertIn("kLockedCacheStart = 0xE0000000u", ppc_source)
        self.assertIn("kLockedCacheSize = 0x4000u", ppc_source)
        self.assertIn("LockedCacheOffset", ppc_source)
        self.assertIn("GameCube locked cache", ppc_source)
        self.assertIn("kExiStatusExternalDevice = 0x00001000u", ppc_source)
        self.assertIn("MakeFormattedMemoryCard251", ppc_source)
        self.assertIn("TransferMemoryCardByte", ppc_source)
        self.assertIn("completed EXI memory card transfer", ppc_source)
        self.assertIn("exi-card transfer", ppc_source)
        self.assertIn("logged_exi_memory_card_transfer_completion", ppc_source)
        self.assertIn("MakeDefaultIplSram", ppc_source)
        self.assertIn("SeedLibogcSramCache", ppc_source)
        self.assertIn("kStrikersOsSramCacheAddress = 0x80347DC0u", ppc_source)
        self.assertIn("seeded Strikers libogc SRAM cache for Slot A flash ID", ppc_source)
        self.assertIn("TransferIplByte", ppc_source)
        self.assertIn("completed EXI IPL transfer", ppc_source)
        self.assertIn("exi-ipl transfer", ppc_source)
        self.assertIn("WriteBe16(data, base + 0x1FFAu, 0)", ppc_source)
        self.assertIn("WriteBe16(data, base + 0x04u, 0)", ppc_source)
        self.assertIn("is_strikers_image && !memory_card_slot_a.present &&", ppc_source)
        self.assertIn("WriteExiStatus", ppc_source)
        self.assertIn("WriteExiControl", ppc_source)
        self.assertIn("CompleteExiTransfer", ppc_source)
        self.assertIn("SetProcessorInterrupt(kPiInterruptCauseExi, pending)", ppc_source)
        self.assertIn("kViPreretraceRegister = 0xCC002030u", ppc_source)
        self.assertIn("kViInterruptStatusBit = 0x8000u", ppc_source)
        self.assertIn("UpdateVideoInterruptCause", ppc_source)
        self.assertIn("SignalVideoInterrupt", ppc_source)
        self.assertIn("high | kViInterruptStatusBit", ppc_source)
        self.assertIn("kDspControlRegister = 0xCC00500Au", ppc_source)
        self.assertIn("kDspInterruptDsp = 0x0080u", ppc_source)
        self.assertIn("ReadMmioRaw16", ppc_source)
        self.assertIn("WriteDspControlMasked", ppc_source)
        self.assertIn("WriteDspControl", ppc_source)
        self.assertIn("address == kDspControlRegister + 1u", ppc_source)
        self.assertIn("address <= kDspControlRegister && address + 3u >= kDspControlRegister + 1u", ppc_source)
        self.assertIn("UpdateDspInterruptCause", ppc_source)
        self.assertIn("kPpcExternalInterruptVector = 0x00000500u", ppc_source)
        self.assertIn("kDeliverProcessorExternalInterrupts = true", ppc_source)
        self.assertIn(
            "kPiInterruptCauseExi | kPiInterruptCauseDsp | kPiInterruptCauseVi",
            ppc_source,
        )
        self.assertIn("state.srr0 = return_pc", ppc_source)
        self.assertIn("state.srr1 = state.msr & kPpcExceptionSavedMsrMask", ppc_source)
        self.assertIn("external-interrupt", ppc_source)
        external_check = ppc_source.split("if (kDeliverProcessorExternalInterrupts", 1)[1].split(
            "if (state.pc == 0)", 1
        )[0]
        self.assertNotIn("mmio_.Find(kPiInterruptCauseRegister)", external_check)
        self.assertNotIn("mmio_.Read32(kPiInterruptCauseRegister)", external_check)
        self.assertIn("0x20060526u", ppc_source)
        self.assertIn("CompleteDvdMmioCommand", ppc_source)
        self.assertIn("pending_callbacks.front().fire_at", ppc_source)
        self.assertIn("hle-async-callback", ppc_source)
        self.assertNotIn("ServiceDvdSchedulerReady", ppc_source)
        self.assertNotIn("service-dvd-idle", ppc_source)

    def test_play_status_reports_native_frame_evidence(self):
        cli_source = (Path(__file__).resolve().parents[1] / "gcglue" / "cli.py").read_text()

        self.assertIn("\"latest_frame\"", cli_source)
        self.assertIn("\"runner_pid\"", cli_source)
        self.assertIn("\"returncode\"", cli_source)
        self.assertIn("\"pad_state\"", cli_source)
        self.assertIn("\"runtime_log_size\"", cli_source)
        self.assertIn("\"sha256\": digest", cli_source)
        self.assertIn("\"age_seconds\": max(0.0, now - stat.st_mtime)", cli_source)
        self.assertIn("\"observed_frame_count\": observed_frame_count", cli_source)
        self.assertIn("\"observed_frame_rate\": observed_frame_rate", cli_source)
        self.assertIn("\"observed_write_count\": observed_write_count", cli_source)
        self.assertIn("\"observed_write_rate\": observed_write_rate", cli_source)
        self.assertIn("\"last_observed_interval_seconds\"", cli_source)
        self.assertIn("\"last_write_interval_seconds\"", cli_source)
        self.assertIn("def update_frame_observer", cli_source)
        self.assertIn("update_frame_observer(stat, hashlib.sha256(data).hexdigest(), now)", cli_source)

    def test_conditional_branch_ctr_and_cr_semantics(self):
        if shutil.which("clang++") is None:
            self.skipTest("clang++ not available")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "branch-probe"
            config_path = create_project(root, "Branch Probe", input_file=None, sample=True)
            (root / "assets" / "sample.dol").write_bytes(_branch_probe_dol())
            config = load_config(config_path)
            report = generate(config)
            self.assertTrue(report.ok, report.to_dict())
            binary, _ = build_with_clang(config)
            code, output = run_binary(binary, ["--execute", "--max-steps=32"])

            self.assertEqual(code, 0, output)
            self.assertIn("r3=0x00000003", output)
            self.assertNotIn("r3=0x00000BAD", output)

    def test_exi_memory_card_slot_a_returns_card_id(self):
        if shutil.which("clang++") is None:
            self.skipTest("clang++ not available")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "exi-card-probe"
            config_path = create_project(root, "EXI Card Probe", input_file=None, sample=True)
            (root / "assets" / "sample.dol").write_bytes(_exi_memcard_id_probe_dol())
            config = load_config(config_path)
            report = generate(config)
            self.assertTrue(report.ok, report.to_dict())
            binary, _ = build_with_clang(config)

            code, output = run_binary(binary, ["--execute", "--max-steps=64"])
            self.assertEqual(code, 0, output)
            self.assertIn("r3=0x00000000", output)

            code, output = run_binary(
                binary,
                ["--execute", "--max-steps=64", "--memory-card-slot-a", "--event-log"],
            )
            self.assertEqual(code, 0, output)
            self.assertIn("mounted formatted in-memory Memory Card 251 in Slot A", output)
            self.assertIn("completed EXI memory card transfer", output)
            self.assertIn("r3=0x00000010", output)

    def test_exi_memory_card_page_program_commits_on_deselect(self):
        if shutil.which("clang++") is None:
            self.skipTest("clang++ not available")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "exi-card-write-probe"
            config_path = create_project(root, "EXI Card Write Probe", input_file=None, sample=True)
            (root / "assets" / "sample.dol").write_bytes(_exi_memcard_page_program_probe_dol())
            config = load_config(config_path)
            report = generate(config)
            self.assertTrue(report.ok, report.to_dict())
            binary, _ = build_with_clang(config)

            code, output = run_binary(
                binary,
                ["--execute", "--max-steps=128", "--memory-card-slot-a", "--event-log"],
            )
            self.assertEqual(code, 0, output)
            self.assertIn("completed EXI memory card transfer", output)
            self.assertIn("r3=0xAB000000", output)

    def test_exi_memory_card_clear_status_preserves_busy_status(self):
        if shutil.which("clang++") is None:
            self.skipTest("clang++ not available")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "exi-card-status-probe"
            config_path = create_project(root, "EXI Card Status Probe", input_file=None, sample=True)
            (root / "assets" / "sample.dol").write_bytes(_exi_memcard_clear_status_probe_dol())
            config = load_config(config_path)
            report = generate(config)
            self.assertTrue(report.ok, report.to_dict())
            binary, _ = build_with_clang(config)

            code, output = run_binary(
                binary,
                ["--execute", "--max-steps=128", "--memory-card-slot-a", "--event-log"],
            )
            self.assertEqual(code, 0, output)
            self.assertIn("completed EXI memory card transfer", output)
            self.assertIn("r3=0xC1000000", output)

    def test_exi_memory_card_read_id_returns_high_byte_first(self):
        if shutil.which("clang++") is None:
            self.skipTest("clang++ not available")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "exi-card-read-id-probe"
            config_path = create_project(root, "EXI Card ReadID Probe", input_file=None, sample=True)
            (root / "assets" / "sample.dol").write_bytes(_exi_memcard_read_id_probe_dol())
            config = load_config(config_path)
            report = generate(config)
            self.assertTrue(report.ok, report.to_dict())
            binary, _ = build_with_clang(config)

            code, output = run_binary(
                binary,
                ["--execute", "--max-steps=128", "--memory-card-slot-a", "--event-log"],
            )
            self.assertEqual(code, 0, output)
            self.assertIn("completed EXI memory card transfer", output)
            self.assertIn("r3=0xC2210000", output)

    def test_exi_ipl_sram_exposes_flash_id_checksum(self):
        if shutil.which("clang++") is None:
            self.skipTest("clang++ not available")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "exi-ipl-sram-probe"
            config_path = create_project(root, "EXI IPL SRAM Probe", input_file=None, sample=True)
            (root / "assets" / "sample.dol").write_bytes(_exi_ipl_sram_probe_dol())
            config = load_config(config_path)
            report = generate(config)
            self.assertTrue(report.ok, report.to_dict())
            binary, _ = build_with_clang(config)

            code, output = run_binary(binary, ["--execute", "--max-steps=128", "--event-log"])
            self.assertEqual(code, 0, output)
            self.assertIn("completed EXI IPL transfer", output)
            self.assertIn("r3=0x6E6D0000", output)

    def test_locked_cache_window_supports_zero_fill_and_cpu_access(self):
        if shutil.which("clang++") is None:
            self.skipTest("clang++ not available")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "locked-cache-probe"
            config_path = create_project(root, "Locked Cache Probe", input_file=None, sample=True)
            (root / "assets" / "sample.dol").write_bytes(_locked_cache_probe_dol())
            config = load_config(config_path)
            report = generate(config)
            self.assertTrue(report.ok, report.to_dict())
            binary, _ = build_with_clang(config)

            code, output = run_binary(binary, ["--execute", "--max-steps=64", "--event-log"])
            self.assertEqual(code, 0, output)
            self.assertIn("GameCube locked cache", output)
            self.assertIn("r3=0x00000000", output)


if __name__ == "__main__":
    unittest.main()
