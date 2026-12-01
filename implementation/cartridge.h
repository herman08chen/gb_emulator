#ifndef GB_EMULATOR_CARTRIDGE_H
#define GB_EMULATOR_CARTRIDGE_H

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "hardware.h"
#include "save_state.h"

namespace gb {

class cartridge_t {
  public:
    using u8 = std::uint8_t;
    using u16 = std::uint16_t;

    struct header {
        std::string title;
        u8 type{};
        std::size_t rom_size{};
        std::size_t ram_size{};
        bool battery{};
        bool cgb_only{};
        bool header_checksum_valid{};
        bool global_checksum_valid{};
        bool rom_size_valid{};
    };

    virtual ~cartridge_t() noexcept = default;
    [[nodiscard]] virtual u8 read(u16 address) const noexcept = 0;
    virtual void write(u16 address, u8 value) noexcept = 0;
    [[nodiscard]] virtual const header& metadata() const noexcept = 0;
    [[nodiscard]] virtual u8 debug_read_ram(std::size_t offset) const noexcept {
        (void)offset;
        return memory_map::open_bus;
    }
    // Debugger display: 16KB ROM bank currently mapped at 0x4000-0x7FFF.
    [[nodiscard]] virtual unsigned current_rom_bank() const noexcept {
        return 1;
    }
    // Debugger display: external RAM bank currently mapped at 0xA000-0xBFFF.
    [[nodiscard]] virtual unsigned current_ram_bank() const noexcept {
        return 0;
    }
    virtual void tick() noexcept {}
    // Save states: the mapper registers, cartridge RAM and RTC (not the ROM).
    virtual void serialize(state_io& io) {
        io.section("CART");
    }
    virtual void load_save(const std::filesystem::path& path);
    virtual void save(const std::filesystem::path& path) const;

    static std::unique_ptr<cartridge_t> from_file(const std::filesystem::path& path);
    static std::unique_ptr<cartridge_t> from_bytes(std::vector<u8> rom);
};

} // namespace gb

#endif
