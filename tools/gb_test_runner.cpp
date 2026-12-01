// gb_test_runner — deterministic headless ROM runner with framebuffer capture.
//
// Runs a ROM without a window, stops at a well-defined point and writes the
// PPU framebuffer to a PNG file plus a machine-readable JSON report. It links
// only against gb_core (no SDL), so it can run anywhere.
//
// Stop conditions (the first one reached wins):
//   --until-ldbb        stop after the CPU executes the `LD B,B` software
//                       breakpoint (opcode 0x40). dmg-acid2, the Mealybug
//                       Tearoom tests and the Mooneye tests use it to mark the
//                       point at which the result is final.
//   --frames N          stop after N complete frames (VBlank entries).
//   --serial-pass TEXT  stop with "serial_pass" once the serial output
//   --serial-fail TEXT  contains TEXT (Blargg-style ROMs print "Passed" or
//                       "Failed").
//   --blargg-memory     stop when a Blargg test reports through cartridge RAM:
//                       signature DE B0 61 at $A001-$A003 and a status other
//                       than $80 (running) at $A000; status 0 is a pass.
//   --blargg-text-length N
//                       with --blargg-memory: also stop ("memory_text") once
//                       the $A004 text holds N characters. For a ROM whose
//                       output is compared with a reference prefix instead of
//                       its own verdict (oam_bug single 7, see
//                       tools/ppu_test_suite.py).
//   --dump-memory ADDR:LEN
//                       at the stop point, report LEN bytes from ADDR (hex)
//                       as "memory" (hex string) in the JSON report. Used to
//                       check individual results of Mealybug ROMs that store
//                       them in WRAM (hdma_timing-C, see ppu_test_suite.py).
//   --max-cycles N      hard T-cycle budget (default 200,000,000). Reaching it
//                       is reported as "timeout".
//
// --boot PATH runs a boot ROM image (bootroms/, see tools/fetch_test_assets.sh)
// from address 0 instead of starting in the post-boot state. The report then
// records "boot_exit_cycles" (the T-cycle at which the boot ROM unmapped
// itself, or null) and the CPU registers at that point as "boot_handoff".
// LD B,B executed while the boot ROM is mapped is not a breakpoint.
//
// The captured image is the last *completed* frame, i.e. the frame the LCD is
// showing at the stop point. Pixel shades are mapped to the 8-bit grey levels
// prescribed by dmg-acid2 and the Mealybug Tearoom tests:
//   shade 0 -> 0xFF, 1 -> 0xAA, 2 -> 0x55, 3 -> 0x00.
//
// Exit status: 0 = stop condition reached, 3 = timeout, 2 = usage error,
// 1 = runtime error. For --until-ldbb runs the JSON report also records the
// Mooneye register signature found at the breakpoint (pass/fail/none).

#include "bit_util.h"
#include "byte_io.h"
#include "emulator.h"

#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <iterator>
#include <memory>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {
// Exit statuses (see the header comment).
constexpr int exit_stopped = 0;
constexpr int exit_runtime_error = 1;
constexpr int exit_usage_error = 2;
constexpr int exit_timeout = 3;

constexpr std::uint64_t default_max_cycles = 200'000'000;
// How often (in T-cycles) the serial output and the Blargg cartridge RAM
// report are polled.
constexpr std::uint64_t serial_poll_interval = 0x400;
constexpr std::uint64_t blargg_poll_interval = 0x10000;

// Blargg cartridge RAM report: status at $A000 ($80 while running, 0 on a
// pass), signature DE B0 61 at $A001-$A003, then the text from $A004 up to a
// terminating zero; the whole 8 KiB cartridge RAM bank can hold it.
constexpr std::size_t blargg_status_offset = 0;
constexpr std::uint8_t blargg_running = 0x80;
constexpr std::size_t blargg_signature_offset = 1;
constexpr std::array<std::uint8_t, 3> blargg_signature{0xDE, 0xB0, 0x61};
constexpr std::size_t blargg_text_offset = blargg_signature_offset + blargg_signature.size();
constexpr std::size_t blargg_text_end = 0x2000;

// `LD B,B`, the software breakpoint of --until-ldbb.
constexpr std::uint8_t ld_b_b_opcode = 0x40;
// Mooneye test results in B, C, D, E, H, L: Fibonacci numbers on a pass, all
// 0x42 on a failure.
constexpr std::array<std::uint8_t, 6> mooneye_pass{3, 5, 8, 13, 21, 34};
constexpr std::uint8_t mooneye_fail = 0x42;

constexpr std::uint32_t address_space_size = 0x10000;
constexpr int decimal = 10;
constexpr int hexadecimal = 16;
using gb::bits_per_byte;

[[nodiscard]] bool has_blargg_signature(const gb::memory_bus_t& bus) {
    for (std::size_t i = 0; i < blargg_signature.size(); ++i) {
        if (bus.debug_read_cartridge_ram(blargg_signature_offset + i) != blargg_signature.at(i)) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Minimal PNG encoder: 8-bit greyscale, zlib "stored" (uncompressed) deflate
// blocks. No external dependency is required and the output is a valid PNG
// that every decoder accepts.
// ---------------------------------------------------------------------------
// CRC-32 as PNG uses it (ISO 3309): reflected polynomial 0x04C11DB7, with
// the register inverted before and after.
class crc32_table {
  public:
    constexpr crc32_table() {
        for (std::uint32_t n = 0; n < table_.size(); ++n) {
            std::uint32_t c = n;
            for (unsigned k = 0; k < bits_per_byte; ++k) {
                c = (c & 1u) != 0 ? polynomial ^ (c >> 1u) : c >> 1u;
            }
            table_.at(n) = c;
        }
    }
    [[nodiscard]] std::uint32_t update(std::uint32_t crc, const std::vector<std::uint8_t>& data,
                                       std::size_t begin) const {
        crc ^= inversion;
        for (std::size_t i = begin; i < data.size(); ++i) {
            crc = table_.at(static_cast<std::uint8_t>(crc ^ data.at(i))) ^ (crc >> bits_per_byte);
        }
        return crc ^ inversion;
    }

  private:
    static constexpr std::uint32_t polynomial = 0xEDB88320;
    static constexpr std::uint32_t inversion = std::numeric_limits<std::uint32_t>::max();
    // One entry per byte value.
    std::array<std::uint32_t, std::size_t{1} << bits_per_byte> table_{};
};

void put_u32_be(std::vector<std::uint8_t>& out, const std::uint32_t value) {
    constexpr auto value_bits = static_cast<unsigned>(std::numeric_limits<std::uint32_t>::digits);
    for (unsigned shift = value_bits; shift != 0;) {
        shift -= bits_per_byte;
        out.push_back(static_cast<std::uint8_t>(value >> shift));
    }
}

void put_chunk(std::vector<std::uint8_t>& png, const std::string_view type,
               const std::vector<std::uint8_t>& payload) {
    static constexpr crc32_table crc{};
    put_u32_be(png, static_cast<std::uint32_t>(payload.size()));
    const std::size_t type_offset = png.size();
    png.insert(png.end(), type.begin(), type.end());
    png.insert(png.end(), payload.begin(), payload.end());
    put_u32_be(png, crc.update(0, png, type_offset));
}

// `channels` is 1 (8-bit greyscale) or 3 (8-bit RGB); `pixels` holds
// width * height * channels bytes.
std::vector<std::uint8_t> encode_png(const std::vector<std::uint8_t>& pixels, const unsigned width,
                                     const unsigned height, const unsigned channels) {
    std::vector<std::uint8_t> raw;
    const std::size_t stride = static_cast<std::size_t>(width) * channels;
    raw.reserve(static_cast<std::size_t>(height) * (stride + 1u));
    for (unsigned y = 0; y < height; ++y) {
        raw.push_back(0); // filter type: none
        const auto row = static_cast<std::size_t>(y) * stride;
        raw.insert(raw.end(), pixels.begin() + static_cast<std::ptrdiff_t>(row),
                   pixels.begin() + static_cast<std::ptrdiff_t>(row + stride));
    }

    // zlib header: deflate with a 32 KiB window, no preset dictionary, the
    // lowest compression level, check bits.
    constexpr std::array<std::uint8_t, 2> zlib_header{0x78, 0x01};
    // A stored deflate block holds at most 65535 bytes (16-bit LEN).
    constexpr std::size_t max_stored_block = std::numeric_limits<std::uint16_t>::max();
    std::vector<std::uint8_t> zlib(zlib_header.begin(), zlib_header.end());
    std::size_t offset = 0;
    // At least one block, also for empty image data.
    while (true) {
        const std::size_t length = std::min(max_stored_block, raw.size() - offset);
        const bool last = offset + length == raw.size();
        zlib.push_back(last ? 1 : 0);
        zlib.push_back(static_cast<std::uint8_t>(length));
        zlib.push_back(static_cast<std::uint8_t>(length >> bits_per_byte));
        zlib.push_back(static_cast<std::uint8_t>(~length));
        zlib.push_back(static_cast<std::uint8_t>(~length >> bits_per_byte));
        zlib.insert(zlib.end(), raw.begin() + static_cast<std::ptrdiff_t>(offset),
                    raw.begin() + static_cast<std::ptrdiff_t>(offset + length));
        offset += length;
        if (offset >= raw.size()) {
            break;
        }
    }
    // Adler-32 of the uncompressed data: two sums modulo the largest prime
    // below 2^16, the second one in the high half.
    constexpr std::uint32_t adler32_modulus = 65521;
    constexpr unsigned adler32_high_shift = 16;
    std::uint32_t a = 1;
    std::uint32_t b = 0;
    for (const auto byte : raw) {
        a = (a + byte) % adler32_modulus;
        b = (b + a) % adler32_modulus;
    }
    put_u32_be(zlib, (b << adler32_high_shift) | a);

    constexpr std::array<std::uint8_t, 8> png_signature{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    constexpr std::uint8_t bit_depth = 8;
    std::vector<std::uint8_t> png(png_signature.begin(), png_signature.end());
    std::vector<std::uint8_t> ihdr;
    put_u32_be(ihdr, width);
    put_u32_be(ihdr, height);
    // 8-bit, greyscale (0) or truecolour (2), deflate, no filter, no interlace
    ihdr.insert(ihdr.end(), {bit_depth, static_cast<std::uint8_t>(channels == 3 ? 2 : 0), 0, 0, 0});
    put_chunk(png, "IHDR", ihdr);
    put_chunk(png, "IDAT", zlib);
    put_chunk(png, "IEND", {});
    return png;
}

std::uint64_t parse_u64(std::string_view text) {
    int base = decimal;
    if (text.starts_with("0x") || text.starts_with("0X")) {
        base = hexadecimal;
        text.remove_prefix(2);
    }
    std::uint64_t value = 0;
    const auto* const end = std::to_address(text.end());
    const auto [ptr, ec] = std::from_chars(std::to_address(text.begin()), end, value, base);
    if (ec != std::errc{} || ptr != end) {
        throw std::invalid_argument("invalid number: " + std::string(text));
    }
    return value;
}

std::string json_escape(const std::string_view text) {
    std::string out;
    for (const char c : text) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        default:
            // JSON strings must escape the control characters below U+0020.
            if (static_cast<unsigned char>(c) < ' ') {
                out += std::format("\\u{:04x}", static_cast<unsigned>(c));
            } else {
                out += c;
            }
        }
    }
    return out;
}

void usage() {
    std::println(stderr,
                 "usage: gb_test_runner ROM [--out IMAGE.png] [--json REPORT.json]\n"
                 "                      [--until-ldbb] [--frames N] [--max-cycles N]\n"
                 "                      [--model auto|dmg|cgb] [--dmg-shades] [--boot BOOT.bin]\n"
                 "  --dmg-shades  on a CGB in DMG compatibility mode, save the DMG shades\n"
                 "                (greyscale, as on a DMG) instead of the RGB colours");
}

} // namespace

int main(int argc, char** argv) {
    // The one place argv is treated as a raw pointer array.
    const std::vector<std::string_view> args(
        argv, argv + argc); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    if (args.size() < 2) {
        usage();
        return exit_usage_error;
    }
    try {
        std::filesystem::path rom = args.at(1);
        std::filesystem::path out_image;
        std::filesystem::path out_json;
        bool until_ldbb = false;
        std::uint64_t frames = 0;
        std::uint64_t max_cycles = default_max_cycles;
        std::string serial_pass;
        std::string serial_fail;
        bool blargg_memory = false;
        std::size_t blargg_text_length = 0;
        unsigned dump_address = 0;
        unsigned dump_length = 0;
        bool dmg_shades = false;
        std::filesystem::path boot_rom;
        auto model = gb::emulator_t::model_preference::automatic;
        for (std::size_t i = 2; i < args.size(); ++i) {
            const std::string_view arg = args.at(i);
            auto value = [&] -> std::string_view {
                if (i + 1 >= args.size()) {
                    throw std::invalid_argument(std::string(arg) + " requires a value");
                }
                return args.at(++i);
            };
            if (arg == "--out") {
                out_image = value();
            } else if (arg == "--json") {
                out_json = value();
            } else if (arg == "--until-ldbb") {
                until_ldbb = true;
            } else if (arg == "--frames") {
                frames = parse_u64(value());
            } else if (arg == "--serial-pass") {
                serial_pass = value();
            } else if (arg == "--serial-fail") {
                serial_fail = value();
            } else if (arg == "--blargg-memory") {
                blargg_memory = true;
            } else if (arg == "--blargg-text-length") {
                blargg_text_length = static_cast<std::size_t>(parse_u64(value()));
            } else if (arg == "--dump-memory") {
                const auto spec = value();
                const auto colon = spec.find(':');
                if (colon == std::string_view::npos) {
                    throw std::invalid_argument("--dump-memory needs ADDR:LEN");
                }
                dump_address = static_cast<unsigned>(std::stoul(std::string(spec.substr(0, colon)), nullptr, hexadecimal));
                dump_length = static_cast<unsigned>(parse_u64(spec.substr(colon + 1)));
                if (dump_address + dump_length > address_space_size) {
                    throw std::invalid_argument("--dump-memory range exceeds the address space");
                }
            } else if (arg == "--dmg-shades") {
                dmg_shades = true;
            } else if (arg == "--model") {
                const auto name = value();
                if (name == "auto") {
                    model = gb::emulator_t::model_preference::automatic;
                } else if (name == "dmg") {
                    model = gb::emulator_t::model_preference::dmg;
                } else if (name == "cgb") {
                    model = gb::emulator_t::model_preference::cgb;
                } else {
                    throw std::invalid_argument("--model must be auto, dmg or cgb");
                }
            } else if (arg == "--boot") {
                boot_rom = value();
            } else if (arg == "--max-cycles") {
                max_cycles = parse_u64(value());
            } else {
                usage();
                return exit_usage_error;
            }
        }
        if (!until_ldbb && frames == 0 && serial_pass.empty() && serial_fail.empty() && !blargg_memory) {
            std::println(stderr, "gb_test_runner: need a stop condition (--until-ldbb, --frames, --serial-*)");
            return exit_usage_error;
        }

        gb::emulator_t emulator;
        emulator.set_model_preference(model);
        emulator.load_rom(rom);
        if (!boot_rom.empty()) {
            std::ifstream input(boot_rom, std::ios::binary);
            if (!input) {
                throw std::runtime_error("unable to open boot ROM " + boot_rom.string());
            }
            std::vector<std::uint8_t> image((std::istreambuf_iterator<char>(input)), {});
            if (image.size() != gb::memory_map::boot_rom_dmg_size && image.size() != gb::memory_map::boot_rom_cgb_size) {
                throw std::runtime_error(std::format("boot ROM {} has {} bytes; expected {} (DMG) or {} (CGB)",
                                                     boot_rom.string(), image.size(), gb::memory_map::boot_rom_dmg_size,
                                                     gb::memory_map::boot_rom_cgb_size));
            }
            emulator.set_boot_rom(std::move(image));
            emulator.reset(true);
        }
        std::optional<std::uint64_t> boot_exit_cycles;
        std::string boot_handoff = "null";

        std::uint64_t cycles = 0;
        std::uint64_t frames_seen = 0;
        std::string stop_reason = "timeout";
        std::string mooneye = "none";
        std::string serial;
        while (cycles < max_cycles) {
            const std::uint16_t pc = emulator.cpu().program_counter();
            const std::uint8_t opcode = emulator.bus().read_unrestricted(pc);
            const auto retired = emulator.cpu().instructions_retired();
            // Advance one T-cycle at a time so that frame boundaries are exact.
            const bool boot_mapped = emulator.bus().boot_rom_enabled();
            emulator.run_cycles(1);
            ++cycles;
            if (boot_mapped && !emulator.bus().boot_rom_enabled() && !boot_exit_cycles) {
                boot_exit_cycles = cycles;
                const auto s = emulator.cpu().snapshot();
                boot_handoff = std::format(
                    "{{\"a\": {}, \"f\": {}, \"b\": {}, \"c\": {}, \"d\": {}, \"e\": {}, \"h\": {}, "
                    "\"l\": {}, \"sp\": {}, \"pc\": {}}}",
                    s.a, s.f, s.b, s.c, s.d, s.e, s.h, s.l, s.sp, s.pc);
            }
            if (emulator.ppu().frame_ready()) {
                emulator.ppu_frame_consumed();
                ++frames_seen;
                if (frames != 0 && frames_seen >= frames) {
                    stop_reason = "frames";
                    break;
                }
            }
            if (cycles % serial_poll_interval == 0 && (!serial_pass.empty() || !serial_fail.empty())) {
                serial += emulator.take_serial_output();
                if (!serial_pass.empty() && serial.contains(serial_pass)) {
                    stop_reason = "serial_pass";
                    break;
                }
                if (!serial_fail.empty() && serial.contains(serial_fail)) {
                    stop_reason = "serial_fail";
                    break;
                }
            }
            if (blargg_memory && cycles % blargg_poll_interval == 0) {
                const auto& bus = emulator.bus();
                if (has_blargg_signature(bus) && bus.debug_read_cartridge_ram(blargg_status_offset) != blargg_running) {
                    stop_reason = bus.debug_read_cartridge_ram(blargg_status_offset) == 0 ? "memory_pass" : "memory_fail";
                    for (std::size_t i = blargg_text_offset; i < blargg_text_end; ++i) {
                        const auto c = bus.debug_read_cartridge_ram(i);
                        if (c == 0) {
                            break;
                        }
                        serial += static_cast<char>(c);
                    }
                    break;
                }
                if (blargg_text_length != 0 && has_blargg_signature(bus)) {
                    std::string text;
                    for (std::size_t i = blargg_text_offset; i < blargg_text_end && text.size() < blargg_text_length; ++i) {
                        const auto c = bus.debug_read_cartridge_ram(i);
                        if (c == 0) {
                            break;
                        }
                        text += static_cast<char>(c);
                    }
                    if (text.size() >= blargg_text_length) {
                        stop_reason = "memory_text";
                        serial += text;
                        break;
                    }
                }
            }
            if (until_ldbb && !boot_mapped && emulator.cpu().instructions_retired() != retired && opcode == ld_b_b_opcode &&
                emulator.cpu().program_counter() == static_cast<std::uint16_t>(pc + 1)) {
                stop_reason = "ldbb";
                const auto s = emulator.cpu().snapshot();
                const std::array<std::uint8_t, mooneye_pass.size()> registers{s.b, s.c, s.d, s.e, s.h, s.l};
                if (registers == mooneye_pass) {
                    mooneye = "pass";
                } else if (std::ranges::all_of(registers, [](const std::uint8_t r) { return r == mooneye_fail; })) {
                    mooneye = "fail";
                }
                break;
            }
        }

        if (stop_reason == "timeout" && blargg_memory) {
            // Report what a still-running Blargg test has printed so far.
            const auto& bus = emulator.bus();
            if (has_blargg_signature(bus)) {
                for (std::size_t i = blargg_text_offset; i < blargg_text_end; ++i) {
                    const auto c = bus.debug_read_cartridge_ram(i);
                    if (c == 0) {
                        break;
                    }
                    serial += static_cast<char>(c);
                }
            }
        }

        if (!out_image.empty()) {
            std::vector<std::uint8_t> png;
            const bool compat_shades = dmg_shades && !emulator.bus().cgb_mode();
            if (emulator.model() == gb::hardware_model::cgb && !compat_shades) {
                // CGB: RGB555 expanded to 8 bits per channel with
                // (c << 3) | (c >> 2), the conversion prescribed by cgb-acid2
                // and matching the Mealybug Tearoom CGB reference images.
                const auto& frame = emulator.ppu().color_frame();
                std::vector<std::uint8_t> pixels;
                pixels.reserve(frame.size() * 3);
                for (const auto color : frame) {
                    for (const unsigned shift : {0u, 5u, 10u}) {
                        const unsigned c = (static_cast<unsigned>(color) >> shift) & 0x1Fu;
                        pixels.push_back(static_cast<std::uint8_t>((c << 3u) | (c >> 2u)));
                    }
                }
                png = encode_png(pixels, gb::ppu_t::width, gb::ppu_t::height, 3);
            } else {
                const auto& frame = emulator.frame();
                constexpr std::array<std::uint8_t, 4> grey{0xFF, 0xAA, 0x55, 0x00};
                std::vector<std::uint8_t> pixels(frame.size());
                for (std::size_t i = 0; i < frame.size(); ++i) {
                    pixels.at(i) = grey.at(frame.at(i) & 3u);
                }
                png = encode_png(pixels, gb::ppu_t::width, gb::ppu_t::height, 1);
            }
            if (out_image.has_parent_path()) {
                std::filesystem::create_directories(out_image.parent_path());
            }
            std::ofstream file(out_image, std::ios::binary);
            gb::write_bytes(file, png);
            if (!file) {
                throw std::runtime_error("unable to write " + out_image.string());
            }
        }

        serial += emulator.take_serial_output();
        std::string memory;
        for (unsigned i = 0; i < dump_length; ++i) {
            memory += std::format("{:02X}", emulator.bus().read(static_cast<std::uint16_t>(dump_address + i)));
        }
        const std::string report = std::format(
            "{{\n  \"rom\": \"{}\",\n  \"stop_reason\": \"{}\",\n  \"t_cycles\": {},\n"
            "  \"frames\": {},\n  \"model\": \"{}\",\n  \"mooneye_signature\": \"{}\",\n  \"image\": \"{}\",\n"
            "  \"serial\": \"{}\",\n  \"memory\": \"{}\",\n  \"boot_rom\": \"{}\",\n"
            "  \"boot_exit_cycles\": {},\n  \"boot_handoff\": {}\n}}\n",
            json_escape(rom.generic_string()), stop_reason, cycles, frames_seen,
            emulator.model() == gb::hardware_model::cgb ? "cgb" : "dmg", mooneye,
            json_escape(out_image.generic_string()), json_escape(serial), memory,
            json_escape(boot_rom.generic_string()),
            boot_exit_cycles ? std::to_string(*boot_exit_cycles) : std::string("null"), boot_handoff);
        if (!out_json.empty()) {
            if (out_json.has_parent_path()) {
                std::filesystem::create_directories(out_json.parent_path());
            }
            std::ofstream file(out_json);
            file << report;
        } else {
            std::print("{}", report);
        }
        return stop_reason == "timeout" ? exit_timeout : exit_stopped;
    } catch (const std::exception& error) {
        std::println(stderr, "gb_test_runner: {}", error.what());
        return exit_runtime_error;
    }
}
