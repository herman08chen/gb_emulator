#ifndef GB_EMULATOR_BOOT_TIMING_H
#define GB_EMULATOR_BOOT_TIMING_H

// When the boot ROM hands control to the cartridge at $0100.
//
// Without a boot ROM image the emulator starts at $0100 with the machine in
// the state the boot ROM would have left. Most of that state depends on how
// long the boot ROM ran: the internal divider (DIV and its phase, the serial
// clock), the PPU's position in the frame (it was switched on part way
// through the boot) and the sound unit (powered on early, the start-up chime
// on channel 1). This header gives the times of those events, in T-cycles
// from power-on, so that the state can be derived from them.
//
// The DMG boot ROM (DMG A/B/C, and the MGB, whose boot ROM differs only in
// one byte) runs for a fixed time. The CGB boot ROM's time depends on the
// cartridge header: for a Nintendo licensee it searches the title checksum in
// its compatibility palette table (cgb_compat_palettes.h), which takes longer
// the further the entry is, and in DMG compatibility mode the fade to the
// chosen palettes takes a palette-dependent time after the LCD is on. The
// values were measured by running the real boot ROMs (DMG, CGB) in this
// emulator on cartridge headers that reach every entry of the table, every
// near-miss of its fourth-letter entries and every licensee code path; the
// boot ROMs themselves are not part of the emulator. Running a real boot ROM
// (--boot) and starting without one give the same machine state at $0100,
// apart from the RAM the boot ROM used as scratch space.

#include "cgb_compat_palettes.h"
#include "hardware.h"

#include <array>
#include <cstdint>

namespace gb::boot_timing {

struct handoff {
    // T-cycles from power-on to the first instruction at $0100.
    std::uint32_t cycles;
    // T-cycle from which the PPU's position in the frame counts: the boot ROM
    // switches the LCD on with LDH [LCDC],A ending at frame_origin + 4.
    std::uint32_t frame_origin;
    // End of the instruction that powers the sound unit on (NR52 = $80).
    std::uint32_t apu_on;
    // End of the instruction that triggers the last note of the start-up chime
    // (NR14 = $87, after NR13 = $C1). It has died away by the hand-off; the
    // channel stays on at volume 0.
    std::uint32_t chime;
};

namespace detail {
inline constexpr unsigned m_cycle = 4; // the tables below are in M-cycles

inline constexpr handoff dmg{
    .cycles = 23'440'324,
    .frame_origin = 266'464,
    .apu_on = 229'436,
    .chime = 17'818'480,
};

// CGB boot ROM, cartridge without a Nintendo licensee: the base times.
inline constexpr std::uint32_t cgb_lcd_on = 694'472;      // end of the LDH [LCDC],A
inline constexpr std::uint32_t cgb_apu_on = 112;
inline constexpr std::uint32_t cgb_lcd_to_handoff = 12'355'024;    // CGB mode
inline constexpr std::uint32_t compat_lcd_to_handoff = 12'357'036; // compatibility mode, before the fade time
inline constexpr std::uint32_t cgb_chime_to_handoff = 6'317'492;
inline constexpr std::uint32_t compat_chime_to_handoff = 6'319'496;

// Header check before the LCD is switched on (M-cycles, relative to the base):
// old licensee $33 with a new licensee code not starting with '0' saves one
// M-cycle, a code starting with '0' costs eight more (checking its second
// character), and a Nintendo licensee also searches the checksum table.
inline constexpr int licensee_33_not_0 = -1;
inline constexpr int licensee_33_0x = 8;
// Search time when the title checksum is not in the table.
inline constexpr int search_no_match = 1090;
// Search time when the checksum equals one of the fourth-letter entries
// (title_checksums from first_checksum_with_duplicate on) but no fourth
// letter matches, by the index of its first occurrence minus
// first_checksum_with_duplicate.
inline constexpr std::array<std::int16_t, 14> search_letter_miss{
    1007, 996, 1008, 1020, 1032, 1044, 1056, 1068, 1080, 1092, 1104, 1116, 1128, 1140,
};
// Search time by matching entry of cgb_compat::title_checksums.
inline constexpr std::array<std::int16_t, cgb_compat::title_checksums.size()> search_match{
    150,  522,  534,  636,  648,  570,  852,  414,  426,  618,  270,  732,  654,  756,  948,  780,  342,  804,  996,
    378,  750,  852,  594,  606,  798,  1080, 822,  474,  846,  858,  870,  522,  534,  546,  1008, 1020, 582,  1044,
    1056, 1068, 1080, 1092, 654,  1116, 1308, 1140, 1152, 1164, 1086, 1188, 1110, 1122, 1224, 786,  1248, 1260, 1272,
    1194, 1026, 858,  1320, 1332, 1254, 906,  1368, 1398, 960,  972,  1344, 1446, 1188, 1470, 1212, 1494, 1056, 1518,
    1080, 1722, 1554, 971,  1433, 1355, 1007, 1019, 1481, 1493, 1505, 1067, 1079, 1091, 1553, 1115, 1127, 1624,
};
// Compatibility mode: change of the time from the LCD switching on to the
// hand-off (the palette fade) by matching entry; 0 without a match.
inline constexpr std::array<std::int16_t, cgb_compat::title_checksums.size()> compat_fade{
    0,    -160, -80,  -200, -208, -168, -168, -136, -224, -80,  -184, -160, 302,  -152, -176, -88,  -160, -224, -168,
    -176, -80,  -216, -96,  0,    -80,  -184, -80,  -192, -8,   -168, -176, -104, -112, -112, -112, -104, -104, -80,
    -104, -80,  -160, -136, 256,  -104, -176, -112, -208, -208, -80,  -104, -72,  -80,  -216, -112, -104, -104, -120,
    -176, -128, -112, -104, -104, -80,  0,    -128, -160, -144, -112, -72,  -224, -120, -160, -136, -128, -192, -128,
    -120, -168, 0,    -224, -64,  -72,  -80,  0,    -56,  -112, -112, 0,    0,    -184, -208, -128, -192, -184,
};

[[nodiscard]] constexpr int header_check_time(const cgb_compat::header& info) noexcept {
    int time = 0;
    if (info.old_licensee == cart_header::old_licensee_use_new) {
        time = info.new_licensee_high == '0' ? licensee_33_0x : licensee_33_not_0;
    }
    if (!cgb_compat::nintendo_licensee(info)) {
        return time;
    }
    if (const int entry = cgb_compat::checksum_entry(info); entry >= 0) {
        return time + search_match.at(static_cast<std::size_t>(entry));
    }
    const auto sum = cgb_compat::title_checksum(info);
    for (std::size_t i = 0; i < search_letter_miss.size(); ++i) {
        if (cgb_compat::title_checksums.at(cgb_compat::first_checksum_with_duplicate + i) == sum) {
            return time + search_letter_miss.at(i);
        }
    }
    return time + search_no_match;
}
} // namespace detail

[[nodiscard]] constexpr handoff dmg() noexcept {
    return detail::dmg;
}

// The CGB boot ROM's times for a cartridge with header `info`, run in CGB
// mode or in DMG compatibility mode.
[[nodiscard]] constexpr handoff cgb(const cgb_compat::header& info, const bool cgb_mode) noexcept {
    using namespace detail;
    const auto lcd_on =
        static_cast<std::uint32_t>(static_cast<int>(cgb_lcd_on) + (header_check_time(info) * static_cast<int>(m_cycle)));
    int fade = 0;
    if (const int entry = cgb_compat::checksum_entry(info); !cgb_mode && entry >= 0) {
        fade = compat_fade.at(static_cast<std::size_t>(entry)) * static_cast<int>(m_cycle);
    }
    const auto lcd_to_handoff =
        static_cast<std::uint32_t>(static_cast<int>(cgb_mode ? cgb_lcd_to_handoff : compat_lcd_to_handoff) + fade);
    const auto chime_to_handoff =
        static_cast<std::uint32_t>(static_cast<int>(cgb_mode ? cgb_chime_to_handoff : compat_chime_to_handoff) + fade);
    const std::uint32_t cycles = lcd_on + lcd_to_handoff;
    return {.cycles = cycles, .frame_origin = lcd_on - 4u, .apu_on = cgb_apu_on, .chime = cycles - chime_to_handoff};
}

// The PPU's position in the frame at the hand-off, in dots from line 0 dot 0.
[[nodiscard]] constexpr std::uint32_t frame_position(const handoff& h) noexcept {
    return (h.cycles - h.frame_origin) % timing::dots_per_frame;
}

// Spot checks against measurements: hand-off cycles and LY:dot at $0100.
static_assert(dmg().cycles == 23'440'324 && frame_position(dmg()) == (153u * timing::dots_per_line) + 396u);
static_assert(cgb({}, true).cycles == 13'049'496 && frame_position(cgb({}, true)) == (144u * timing::dots_per_line) + 164u);
static_assert(cgb({}, false).cycles == 13'051'508 && frame_position(cgb({}, false)) == (148u * timing::dots_per_line) + 352u);
} // namespace gb::boot_timing

#endif
