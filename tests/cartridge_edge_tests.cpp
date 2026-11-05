#include <cassert>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

#include "../implementation/cartridge.h"

namespace {
std::vector<std::uint8_t> make_rom(const std::uint8_t type, const std::uint8_t rom_size,
                                   const std::uint8_t ram_size) {
    const std::size_t size = 0x8000u << rom_size;
    std::vector<std::uint8_t> rom(size, 0);
    rom[0x147] = type;
    rom[0x148] = rom_size;
    rom[0x149] = ram_size;
    for (std::size_t bank = 1; bank < size / 0x4000; ++bank) {
        rom[bank * 0x4000] = static_cast<std::uint8_t>(bank);
    }
    return rom;
}
} // namespace

int main() {
    auto cartridge = gb::cartridge_t::from_bytes(make_rom(0x03, 0x00, 0x03));
    assert(cartridge->read(0x4000) == 1);
    cartridge->write(0x2000, 0x1F);
    assert(cartridge->read(0x4000) == 1);

    const auto path = std::filesystem::temp_directory_path() / "gb_save_edge_test.sav";
    auto battery = gb::cartridge_t::from_bytes(make_rom(0x03, 0x00, 0x02));
    battery->write(0x0000, 0x0A);
    battery->write(0xA000, 0x5A);
    battery->save(path);
    auto loaded = gb::cartridge_t::from_bytes(make_rom(0x03, 0x00, 0x02));
    loaded->load_save(path);
    loaded->write(0x0000, 0x0A);
    assert(loaded->read(0xA000) == 0x5A);
    for (const std::size_t invalid_size : {0u, 1u, 0x2001u}) {
        {
            std::ofstream malformed(path, std::ios::binary | std::ios::trunc);
            malformed.seekp(static_cast<std::streamoff>(invalid_size - (invalid_size != 0)));
            if (invalid_size != 0)
                malformed.put('\0');
        }
        bool rejected = false;
        try {
            loaded->load_save(path);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        assert(rejected);
        assert(loaded->read(0xA000) == 0x5A);
    }
    std::filesystem::remove(path);

    auto cgb_compatible = make_rom(0x01, 0x00, 0x00);
    cgb_compatible[0x143] = 0x80;
    auto compatible = gb::cartridge_t::from_bytes(std::move(cgb_compatible));
    assert(!compatible->metadata().cgb_only);

    auto cgb_required = make_rom(0x01, 0x00, 0x00);
    cgb_required[0x143] = 0xC0;
    auto required = gb::cartridge_t::from_bytes(std::move(cgb_required));
    assert(required->metadata().cgb_only);
    return 0;
}
