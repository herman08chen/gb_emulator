#ifndef GB_EMULATOR_CGB_COMPAT_PALETTES_H
#define GB_EMULATOR_CGB_COMPAT_PALETTES_H

// DMG compatibility palettes chosen by the CGB boot ROM.
//
// When a CGB runs a cartridge without CGB support, its boot ROM picks three
// palettes (BG, OBJ0, OBJ1) from the cartridge header: if the licensee is
// Nintendo, the sum of the 16 title bytes is looked up in a table (with the
// fourth title letter breaking ties for some checksums); otherwise, or when
// nothing matches, palette combination 0 is used. BGP/OBP0/OBP1 then index
// these palettes. This emulator skips the boot ROM, so it reproduces the
// selection. The tables are those of SameBoy's free CGB boot ROM
// (BootROMs/cgb_boot.asm: TitleChecksums, PalettePerChecksum,
// Dups4thLetterArray, PaletteCombinations, Palettes), which reproduces the
// official boot ROM's automatic choices (Pan Docs, "Compatibility
// palettes"); SameBoy's extra palettes 30/31 are only reachable by key
// combinations and are omitted. The manual key-combination override during
// the logo animation is not emulated.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

#include "cartridge.h"
#include "hardware.h"

namespace gb::cgb_compat {
using u8 = std::uint8_t;
using u16 = std::uint16_t;

struct header {
    std::array<u8, cart_header::title_end - cart_header::title> title{}; // $0134-$0143
    u8 old_licensee{};          // $014B
    u8 new_licensee_high{};     // $0144
    u8 new_licensee_low{};      // $0145
};

[[nodiscard]] inline header header_info(const cartridge_t& cartridge) noexcept {
    header info;
    for (std::size_t i = 0; i < info.title.size(); ++i) {
        info.title.at(i) = cartridge.read(static_cast<u16>(cart_header::title + i));
    }
    info.old_licensee = cartridge.read(cart_header::old_licensee);
    info.new_licensee_high = cartridge.read(cart_header::new_licensee);
    info.new_licensee_low = cartridge.read(cart_header::new_licensee + 1);
    return info;
}

[[nodiscard]] constexpr bool nintendo_licensee(const header& info) noexcept {
    if (info.old_licensee == cart_header::old_licensee_use_new) {
        return info.new_licensee_high == '0' && info.new_licensee_low == '1';
    }
    return info.old_licensee == cart_header::old_licensee_nintendo;
}

// The value the boot ROM leaves in register B: the title checksum for a
// Nintendo licensee, 0 otherwise.
[[nodiscard]] constexpr u8 title_checksum(const header& info) noexcept {
    if (!nintendo_licensee(info)) {
        return 0;
    }
    unsigned sum = 0;
    for (const u8 c : info.title) {
        sum += c;
    }
    return static_cast<u8>(sum); // modulo 256
}

inline constexpr std::array<u8, 94> title_checksums{
    0x00, 0x88, 0x16, 0x36, 0xD1, 0xDB, 0xF2, 0x3C, 0x8C, 0x92, 0x3D, 0x5C, 0x58, 0xC9, 0x3E, 0x70,
    0x1D, 0x59, 0x69, 0x19, 0x35, 0xA8, 0x14, 0xAA, 0x75, 0x95, 0x99, 0x34, 0x6F, 0x15, 0xFF, 0x97,
    0x4B, 0x90, 0x17, 0x10, 0x39, 0xF7, 0xF6, 0xA2, 0x49, 0x4E, 0x43, 0x68, 0xE0, 0x8B, 0xF0, 0xCE,
    0x0C, 0x29, 0xE8, 0xB7, 0x86, 0x9A, 0x52, 0x01, 0x9D, 0x71, 0x9C, 0xBD, 0x5D, 0x6D, 0x67, 0x3F,
    0x6B,
    // From here on the fourth title letter must match as well.
    0xB3, 0x46, 0x28, 0xA5, 0xC6, 0xD3, 0x27, 0x61, 0x18, 0x66, 0x6A, 0xBF, 0x0D, 0xF4, 0xB3, 0x46,
    0x28, 0xA5, 0xC6, 0xD3, 0x27, 0x61, 0x18, 0x66, 0x6A, 0xBF, 0x0D, 0xF4, 0xB3,
};
inline constexpr std::size_t first_checksum_with_duplicate = 65;
inline constexpr std::array<char, 29> duplicate_fourth_letters{'B', 'E', 'F', 'A', 'A', 'R', 'B', 'E', 'K', 'E',
                                                               'K', ' ', 'R', '-', 'U', 'R', 'A', 'R', ' ', 'I',
                                                               'N', 'A', 'I', 'L', 'I', 'C', 'E', ' ', 'R',
};
// Palette combination per checksum entry. Bit 7 (DMG logo tilemap request)
// is kept separately in `needs_logo_tilemap`, set for these checksums.
inline constexpr std::array<u8, 94> palette_per_checksum{
    0,  4,  5,  35, 34, 3,  31, 15, 10, 5,  19, 36, 7,  37, 30, 44, 21, 32, 31, 20, 5,  33, 13, 14,
    5,  29, 5,  18, 9,  3,  2,  26, 25, 25, 41, 42, 26, 45, 42, 45, 36, 38, 26, 42, 30, 41, 34, 34,
    5,  42, 6,  5,  33, 25, 42, 42, 40, 2,  16, 25, 42, 42, 5,  0,  39, 36, 22, 25, 6,  32, 12, 36,
    11, 39, 18, 39, 24, 31, 50, 17, 46, 6,  27, 0,  47, 41, 41, 0,  0,  19, 34, 23, 18, 29,
};
inline constexpr std::array<u8, 2> logo_tilemap_checksums{0x58, 0x43};

// Palette combinations: start colour (index into `palette_colors`, four
// consecutive colours each) of OBJ0, OBJ1 and BG. Most start at a palette
// boundary (palette * 4); a few deliberately straddle two palettes.
struct combination {
    u8 obj0;
    u8 obj1;
    u8 bg;
    friend constexpr bool operator==(const combination&, const combination&) = default;
};
[[nodiscard]] constexpr combination comb(const unsigned obj0, const unsigned obj1, const unsigned bg) noexcept {
    return {static_cast<u8>(obj0 * 4u), static_cast<u8>(obj1 * 4u), static_cast<u8>(bg * 4u)};
}
[[nodiscard]] constexpr combination raw(const unsigned obj0, const unsigned obj1, const unsigned bg) noexcept {
    return {static_cast<u8>(obj0), static_cast<u8>(obj1), static_cast<u8>(bg)};
}
inline constexpr std::array<combination, 51> palette_combinations{
    comb(4, 4, 29),   comb(18, 18, 18), comb(20, 20, 20), comb(24, 24, 24), comb(9, 9, 9),
    comb(0, 0, 0),    comb(27, 27, 27), comb(5, 5, 5),    comb(12, 12, 12), comb(26, 26, 26),
    comb(16, 8, 8),   comb(4, 28, 28),  comb(4, 2, 2),    comb(3, 4, 4),    comb(4, 29, 29),
    comb(28, 4, 28),  comb(2, 17, 2),   comb(16, 16, 8),  comb(4, 4, 7),    comb(4, 4, 18),
    comb(4, 4, 20),   comb(19, 19, 9),  raw((4 * 4) - 1, (4 * 4) - 1, 11 * 4),
    comb(17, 17, 2),  comb(4, 4, 2),    comb(4, 4, 3),    comb(28, 28, 0),  comb(3, 3, 0),
    comb(0, 0, 1),    comb(18, 22, 18), comb(20, 22, 20), comb(24, 22, 24), comb(16, 22, 8),
    comb(17, 4, 13),  raw((28 * 4) - 1, 0 * 4, 14 * 4), raw((28 * 4) - 1, 4 * 4, 15 * 4),
    raw(19 * 4, (23 * 4) - 1, 9 * 4), comb(16, 28, 10), comb(4, 23, 28), comb(17, 22, 2),
    comb(4, 0, 2),    comb(4, 28, 3),   comb(28, 3, 0),   comb(3, 28, 4),   comb(21, 28, 4),
    comb(3, 28, 0),   comb(25, 3, 28),  comb(0, 28, 8),   comb(4, 3, 28),   comb(28, 3, 6),
    comb(4, 28, 29),
};

inline constexpr std::array<u16, std::size_t{30} * 4> palette_colors{
    0x7FFF, 0x32BF, 0x00D0, 0x0000, 0x639F, 0x4279, 0x15B0, 0x04CB, 0x7FFF, 0x6E31, 0x454A, 0x0000,
    0x7FFF, 0x1BEF, 0x0200, 0x0000, 0x7FFF, 0x421F, 0x1CF2, 0x0000, 0x7FFF, 0x5294, 0x294A, 0x0000,
    0x7FFF, 0x03FF, 0x012F, 0x0000, 0x7FFF, 0x03EF, 0x01D6, 0x0000, 0x7FFF, 0x42B5, 0x3DC8, 0x0000,
    0x7E74, 0x03FF, 0x0180, 0x0000, 0x67FF, 0x77AC, 0x1A13, 0x2D6B, 0x7ED6, 0x4BFF, 0x2175, 0x0000,
    0x53FF, 0x4A5F, 0x7E52, 0x0000, 0x4FFF, 0x7ED2, 0x3A4C, 0x1CE0, 0x03ED, 0x7FFF, 0x255F, 0x0000,
    0x036A, 0x021F, 0x03FF, 0x7FFF, 0x7FFF, 0x01DF, 0x0112, 0x0000, 0x231F, 0x035F, 0x00F2, 0x0009,
    0x7FFF, 0x03EA, 0x011F, 0x0000, 0x299F, 0x001A, 0x000C, 0x0000, 0x7FFF, 0x027F, 0x001F, 0x0000,
    0x7FFF, 0x03E0, 0x0206, 0x0120, 0x7FFF, 0x7EEB, 0x001F, 0x7C00, 0x7FFF, 0x3FFF, 0x7E00, 0x001F,
    0x7FFF, 0x03FF, 0x001F, 0x0000, 0x03FF, 0x001F, 0x000C, 0x0000, 0x7FFF, 0x033F, 0x0193, 0x0000,
    0x0000, 0x4200, 0x037F, 0x7FFF, 0x7FFF, 0x7E8C, 0x7C00, 0x0000, 0x7FFF, 0x1BEF, 0x6180, 0x0000,
};

// Spot checks of the tables above against SameBoy's cgb_boot.asm: the three
// combinations that straddle two palettes (22, 34, 36), the last combination,
// and two PalettePerChecksum entries.
template <typename T> struct reference_entry {
    std::size_t index;
    T expected;
};
inline constexpr auto combination_references = std::to_array<reference_entry<combination>>({
    {22, {15, 15, 44}},
    {34, {111, 0, 56}},
    {36, {76, 91, 36}},
    {50, {16, 112, 116}},
});
inline constexpr auto palette_per_checksum_references = std::to_array<reference_entry<u8>>({
    {12, 7},
    {93, 29},
});
static_assert(std::ranges::all_of(combination_references, [](const auto& entry) {
    return palette_combinations.at(entry.index) == entry.expected;
}));
static_assert(std::ranges::all_of(palette_per_checksum_references, [](const auto& entry) {
    return palette_per_checksum.at(entry.index) == entry.expected;
}));

struct selection {
    unsigned combination{};    // palette combination ID
    bool needs_logo_tilemap{}; // the boot ROM writes the DMG logo tilemap
    std::array<u16, 4> bg{};
    std::array<u16, 4> obj0{};
    std::array<u16, 4> obj1{};
};

// Index into title_checksums of the matching entry, or -1 (SameBoy
// GetPaletteIndex: linear search; entries from first_checksum_with_duplicate
// on also require the fourth title letter to match).
[[nodiscard]] constexpr int checksum_entry(const header& info) noexcept {
    if (!nintendo_licensee(info)) {
        return -1;
    }
    const u8 sum = title_checksum(info);
    for (std::size_t i = 0; i < title_checksums.size(); ++i) {
        if (title_checksums.at(i) != sum) {
            continue;
        }
        if (i < first_checksum_with_duplicate ||
            static_cast<u8>(duplicate_fourth_letters.at(i - first_checksum_with_duplicate)) == info.title.at(3)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

[[nodiscard]] constexpr selection select_palettes(const header& info) noexcept {
    selection result;
    const int entry = checksum_entry(info);
    if (entry >= 0) {
        result.combination = palette_per_checksum.at(static_cast<std::size_t>(entry));
        const u8 sum = title_checksum(info);
        result.needs_logo_tilemap = std::ranges::contains(logo_tilemap_checksums, sum);
    }
    const combination c = palette_combinations.at(result.combination);
    for (unsigned i = 0; i < 4; ++i) {
        result.obj0.at(i) = palette_colors.at(c.obj0 + i);
        result.obj1.at(i) = palette_colors.at(c.obj1 + i);
        result.bg.at(i) = palette_colors.at(c.bg + i);
    }
    return result;
}
} // namespace gb::cgb_compat

#endif
