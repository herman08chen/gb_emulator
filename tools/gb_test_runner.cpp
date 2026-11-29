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
// The captured image is the last *completed* frame, i.e. the frame the LCD is
// showing at the stop point. Pixel shades are mapped to the 8-bit grey levels
// prescribed by dmg-acid2 and the Mealybug Tearoom tests:
//   shade 0 -> 0xFF, 1 -> 0xAA, 2 -> 0x55, 3 -> 0x00.
//
// Exit status: 0 = stop condition reached, 3 = timeout, 2 = usage error,
// 1 = runtime error. For --until-ldbb runs the JSON report also records the
// Mooneye register signature found at the breakpoint (pass/fail/none).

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
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {
// Blargg tests write their text from $A004 up to a terminating zero; the
// whole 8 KiB cartridge RAM bank can hold it.
constexpr std::size_t blargg_text_end = 0x2000;

// ---------------------------------------------------------------------------
// Minimal PNG encoder: 8-bit greyscale, zlib "stored" (uncompressed) deflate
// blocks. No external dependency is required and the output is a valid PNG
// that every decoder accepts.
// ---------------------------------------------------------------------------
class crc32_table {
  public:
    constexpr crc32_table() {
        for (std::uint32_t n = 0; n < 256; ++n) {
            std::uint32_t c = n;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) != 0 ? 0xEDB88320u ^ (c >> 1u) : c >> 1u;
            }
            table_.at(n) = c;
        }
    }
    [[nodiscard]] std::uint32_t update(std::uint32_t crc, const std::vector<std::uint8_t>& data,
                                       std::size_t begin) const {
        crc ^= 0xFFFFFFFFu;
        for (std::size_t i = begin; i < data.size(); ++i) {
            crc = table_.at((crc ^ data.at(i)) & 0xFFu) ^ (crc >> 8u);
        }
        return crc ^ 0xFFFFFFFFu;
    }

  private:
    std::array<std::uint32_t, 256> table_{};
};

void put_u32_be(std::vector<std::uint8_t>& out, const std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 24u));
    out.push_back(static_cast<std::uint8_t>(value >> 16u));
    out.push_back(static_cast<std::uint8_t>(value >> 8u));
    out.push_back(static_cast<std::uint8_t>(value));
}

void put_chunk(std::vector<std::uint8_t>& png, const char* type,
               const std::vector<std::uint8_t>& payload) {
    static constexpr crc32_table crc{};
    put_u32_be(png, static_cast<std::uint32_t>(payload.size()));
    const std::size_t type_offset = png.size();
    png.insert(png.end(), type, type + 4);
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

    std::vector<std::uint8_t> zlib{0x78, 0x01};
    std::size_t offset = 0;
    // At least one block, also for empty image data.
    while (true) {
        const std::size_t length = std::min<std::size_t>(65535, raw.size() - offset);
        const bool last = offset + length == raw.size();
        zlib.push_back(last ? 1 : 0);
        zlib.push_back(static_cast<std::uint8_t>(length));
        zlib.push_back(static_cast<std::uint8_t>(length >> 8u));
        zlib.push_back(static_cast<std::uint8_t>(~length));
        zlib.push_back(static_cast<std::uint8_t>(~length >> 8u));
        zlib.insert(zlib.end(), raw.begin() + static_cast<std::ptrdiff_t>(offset),
                    raw.begin() + static_cast<std::ptrdiff_t>(offset + length));
        offset += length;
        if (offset >= raw.size()) {
            break;
        }
    }
    std::uint32_t a = 1;
    std::uint32_t b = 0;
    for (const auto byte : raw) {
        a = (a + byte) % 65521u;
        b = (b + a) % 65521u;
    }
    put_u32_be(zlib, (b << 16u) | a);

    std::vector<std::uint8_t> png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    std::vector<std::uint8_t> ihdr;
    put_u32_be(ihdr, width);
    put_u32_be(ihdr, height);
    // 8-bit, greyscale (0) or truecolour (2), deflate, no filter, no interlace
    ihdr.insert(ihdr.end(), {8, static_cast<std::uint8_t>(channels == 3 ? 2 : 0), 0, 0, 0});
    put_chunk(png, "IHDR", ihdr);
    put_chunk(png, "IDAT", zlib);
    put_chunk(png, "IEND", {});
    return png;
}

std::uint64_t parse_u64(std::string_view text) {
    int base = 10;
    if (text.starts_with("0x") || text.starts_with("0X")) {
        base = 16;
        text.remove_prefix(2);
    }
    std::uint64_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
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
            if (static_cast<unsigned char>(c) < 0x20) {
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
                 "                      [--model auto|dmg|cgb] [--dmg-shades]\n"
                 "  --dmg-shades  on a CGB in DMG compatibility mode, save the DMG shades\n"
                 "                (greyscale, as on a DMG) instead of the RGB colours");
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage();
        return 2;
    }
    try {
        std::filesystem::path rom = argv[1];
        std::filesystem::path out_image;
        std::filesystem::path out_json;
        bool until_ldbb = false;
        std::uint64_t frames = 0;
        std::uint64_t max_cycles = 200'000'000;
        std::string serial_pass;
        std::string serial_fail;
        bool blargg_memory = false;
        std::size_t blargg_text_length = 0;
        unsigned dump_address = 0;
        unsigned dump_length = 0;
        bool dmg_shades = false;
        auto model = gb::emulator_t::model_preference::automatic;
        for (int i = 2; i < argc; ++i) {
            const std::string_view arg = argv[i];
            auto value = [&] -> std::string_view {
                if (i + 1 >= argc) {
                    throw std::invalid_argument(std::string(arg) + " requires a value");
                }
                return argv[++i];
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
                dump_address = static_cast<unsigned>(std::stoul(std::string(spec.substr(0, colon)), nullptr, 16));
                dump_length = static_cast<unsigned>(parse_u64(spec.substr(colon + 1)));
                if (dump_address + dump_length > 0x10000u) {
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
            } else if (arg == "--max-cycles") {
                max_cycles = parse_u64(value());
            } else {
                usage();
                return 2;
            }
        }
        if (!until_ldbb && frames == 0 && serial_pass.empty() && serial_fail.empty() && !blargg_memory) {
            std::println(stderr, "gb_test_runner: need a stop condition (--until-ldbb, --frames, --serial-*)");
            return 2;
        }

        gb::emulator_t emulator;
        emulator.set_model_preference(model);
        emulator.load_rom(rom);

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
            emulator.run_cycles(1);
            ++cycles;
            if (emulator.ppu().frame_ready()) {
                emulator.ppu_frame_consumed();
                ++frames_seen;
                if (frames != 0 && frames_seen >= frames) {
                    stop_reason = "frames";
                    break;
                }
            }
            if ((cycles & 0x3FFu) == 0 && (!serial_pass.empty() || !serial_fail.empty())) {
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
            if (blargg_memory && (cycles & 0xFFFFu) == 0) {
                const auto& bus = emulator.bus();
                if (bus.debug_read_cartridge_ram(1) == 0xDE && bus.debug_read_cartridge_ram(2) == 0xB0 &&
                    bus.debug_read_cartridge_ram(3) == 0x61 && bus.debug_read_cartridge_ram(0) != 0x80) {
                    stop_reason = bus.debug_read_cartridge_ram(0) == 0 ? "memory_pass" : "memory_fail";
                    for (std::size_t i = 4; i < blargg_text_end; ++i) {
                        const auto c = bus.debug_read_cartridge_ram(i);
                        if (c == 0) {
                            break;
                        }
                        serial += static_cast<char>(c);
                    }
                    break;
                }
                if (blargg_text_length != 0 && bus.debug_read_cartridge_ram(1) == 0xDE &&
                    bus.debug_read_cartridge_ram(2) == 0xB0 && bus.debug_read_cartridge_ram(3) == 0x61) {
                    std::string text;
                    for (std::size_t i = 4; i < blargg_text_end && text.size() < blargg_text_length; ++i) {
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
            if (until_ldbb && emulator.cpu().instructions_retired() != retired && opcode == 0x40 &&
                emulator.cpu().program_counter() == static_cast<std::uint16_t>(pc + 1)) {
                stop_reason = "ldbb";
                const auto s = emulator.cpu().snapshot();
                if (s.b == 3 && s.c == 5 && s.d == 8 && s.e == 13 && s.h == 21 && s.l == 34) {
                    mooneye = "pass";
                } else if (s.b == 0x42 && s.c == 0x42 && s.d == 0x42 && s.e == 0x42 &&
                           s.h == 0x42 && s.l == 0x42) {
                    mooneye = "fail";
                }
                break;
            }
        }

        if (stop_reason == "timeout" && blargg_memory) {
            // Report what a still-running Blargg test has printed so far.
            const auto& bus = emulator.bus();
            if (bus.debug_read_cartridge_ram(1) == 0xDE && bus.debug_read_cartridge_ram(2) == 0xB0 &&
                bus.debug_read_cartridge_ram(3) == 0x61) {
                for (std::size_t i = 4; i < blargg_text_end; ++i) {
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
            file.write(reinterpret_cast<const char*>(png.data()),
                       static_cast<std::streamsize>(png.size()));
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
            "  \"serial\": \"{}\",\n  \"memory\": \"{}\"\n}}\n",
            json_escape(rom.generic_string()), stop_reason, cycles, frames_seen,
            emulator.model() == gb::hardware_model::cgb ? "cgb" : "dmg", mooneye,
            json_escape(out_image.generic_string()), json_escape(serial), memory);
        if (!out_json.empty()) {
            if (out_json.has_parent_path()) {
                std::filesystem::create_directories(out_json.parent_path());
            }
            std::ofstream file(out_json);
            file << report;
        } else {
            std::print("{}", report);
        }
        return stop_reason == "timeout" ? 3 : 0;
    } catch (const std::exception& error) {
        std::println(stderr, "gb_test_runner: {}", error.what());
        return 1;
    }
}
