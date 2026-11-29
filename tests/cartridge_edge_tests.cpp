#include <cassert>
#include <chrono>
#include <cstdint>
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
    rom.at(0x147) = type;
    rom.at(0x148) = rom_size;
    rom.at(0x149) = ram_size;
    for (std::size_t bank = 1; bank < size / 0x4000; ++bank) {
        rom.at(bank * 0x4000) = static_cast<std::uint8_t>(bank);
    }
    return rom;
}

std::uint8_t read_rtc(gb::cartridge_t& cart, const std::uint8_t reg) {
    cart.write(0x0000, 0x0A);
    cart.write(0x4000, reg);
    return cart.read(0xA000);
}

void latch_rtc(gb::cartridge_t& cart) {
    cart.write(0x6000, 0);
    cart.write(0x6000, 1);
}

void test_mbc2_battery_save_round_trip() {
    // MBC2+BATTERY (type 0x06) has 512x4-bit internal RAM.
    const auto path = std::filesystem::temp_directory_path() / "gb_mbc2_save_edge_test.sav";
    auto cart = gb::cartridge_t::from_bytes(make_rom(0x06, 0x00, 0x00));
    cart->write(0x0000, 0x0A); // enable RAM (address bit 8 clear)
    cart->write(0xA000, 0xF5); // stored as 4-bit value
    cart->write(0xA1FF, 0x0A);
    cart->save(path);
    auto loaded = gb::cartridge_t::from_bytes(make_rom(0x06, 0x00, 0x00));
    loaded->load_save(path);
    loaded->write(0x0000, 0x0A);
    assert(loaded->read(0xA000) == 0xF5);
    assert(loaded->read(0xA1FF) == 0xFA);
    std::filesystem::remove(path);
}

void test_mbc3_rtc_day_overflow_wrap() {
    // MBC3+timer+RAM+battery. A crafted save timestamp forces advance_seconds
    // across the 512-day boundary; the day counter must wrap, not zero the clock.
    constexpr std::uint64_t advance = (512ull * 86'400ull) + 3'661ull; // +1d01:01:01 past overflow
    constexpr std::size_t ram_size = 0x2000;
    constexpr std::size_t save_size = ram_size + 5 + sizeof(std::uint64_t);

    const auto path = std::filesystem::temp_directory_path() / "gb_mbc3_rtc_overflow.sav";
    {
        std::vector<std::uint8_t> save(save_size, 0);
        const auto now =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                           std::chrono::system_clock::now().time_since_epoch())
                                           .count());
        const std::uint64_t stamped = now > advance ? now - advance : 0;
        for (unsigned i = 0; i < sizeof(stamped); ++i) {
            save.at(ram_size + 5 + i) = static_cast<std::uint8_t>((stamped >> (i * 8)) & 0xFFu);
        }
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(save.data()),
                     static_cast<std::streamsize>(save.size()));
        assert(output);
    }

    auto cart = gb::cartridge_t::from_bytes(make_rom(0x10, 0x00, 0x02));
    cart->load_save(path);
    latch_rtc(*cart);
    assert(read_rtc(*cart, 0x08) == 1);          // seconds
    assert(read_rtc(*cart, 0x09) == 1);          // minutes
    assert(read_rtc(*cart, 0x0A) == 1);          // hours
    assert(read_rtc(*cart, 0x0B) == 0);          // day low (512 wraps to 0)
    assert((read_rtc(*cart, 0x0C) & 0x80u) != 0); // day overflow
    assert((read_rtc(*cart, 0x0C) & 0x01u) == 0); // day high bit
    std::filesystem::remove(path);

    // Crossing overflow with leftover days must keep the remainder, not clear RTC.
    {
        std::vector<std::uint8_t> save(save_size, 0);
        // Seed day counter at 500 before the wall-clock jump of 20 days + 90s.
        save.at(ram_size + 3) = static_cast<std::uint8_t>(500u & 0xFFu);
        save.at(ram_size + 4) = static_cast<std::uint8_t>((500u >> 8u) & 1u);
        constexpr std::uint64_t jump = (20ull * 86'400ull) + 90ull;
        const auto now =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                           std::chrono::system_clock::now().time_since_epoch())
                                           .count());
        const std::uint64_t stamped = now > jump ? now - jump : 0;
        for (unsigned i = 0; i < sizeof(stamped); ++i) {
            save.at(ram_size + 5 + i) = static_cast<std::uint8_t>((stamped >> (i * 8)) & 0xFFu);
        }
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(save.data()),
                     static_cast<std::streamsize>(save.size()));
        assert(output);
    }
    cart = gb::cartridge_t::from_bytes(make_rom(0x10, 0x00, 0x02));
    cart->load_save(path);
    latch_rtc(*cart);
    // 500 + 20 = 520 → overflow, wrapped day 8, time 00:01:30
    assert(read_rtc(*cart, 0x08) == 30);
    assert(read_rtc(*cart, 0x09) == 1);
    assert(read_rtc(*cart, 0x0A) == 0);
    assert(read_rtc(*cart, 0x0B) == 8);
    assert((read_rtc(*cart, 0x0C) & 0x80u) != 0);
    std::filesystem::remove(path);
}

// Catch-up after loading a battery save starts from out-of-range registers as
// written by software: minutes = 63 wraps to 0 on the next minute carry
// without carrying into the hours (Mealybug mbc3_rtc rule). A plain
// "total seconds" computation would give 01:04:01 instead.
void test_mbc3_rtc_catch_up_from_out_of_range_registers() {
    constexpr std::size_t ram_size = 0x2000;
    constexpr std::size_t save_size = ram_size + 5 + sizeof(std::uint64_t);
    constexpr std::uint64_t jump = 2;
    const auto path = std::filesystem::temp_directory_path() / "gb_mbc3_rtc_out_of_range.sav";
    {
        std::vector<std::uint8_t> save(save_size, 0);
        save.at(ram_size + 0) = 59; // seconds
        save.at(ram_size + 1) = 63; // minutes (out of range)
        const auto now =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                           std::chrono::system_clock::now().time_since_epoch())
                                           .count());
        const std::uint64_t stamped = now - jump;
        for (unsigned i = 0; i < sizeof(stamped); ++i) {
            save.at(ram_size + 5 + i) = static_cast<std::uint8_t>((stamped >> (i * 8)) & 0xFFu);
        }
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(save.data()),
                     static_cast<std::streamsize>(save.size()));
        assert(output);
    }
    auto cart = gb::cartridge_t::from_bytes(make_rom(0x10, 0x00, 0x02));
    cart->load_save(path);
    latch_rtc(*cart);
    assert(read_rtc(*cart, 0x0A) == 0); // hours: no carry from minutes 63
    assert(read_rtc(*cart, 0x09) == 0); // minutes 63 -> 0
    const auto seconds = read_rtc(*cart, 0x08);
    assert(seconds >= 1 && seconds <= 2); // 59 -> 0 -> 1 (+1 if the wall clock ticked)
    std::filesystem::remove(path);
}

// Register widths and the latch (Mealybug mbc3_rtc "register sizes" and
// "written value is not readable until latched").
void test_mbc3_rtc_register_widths_and_latch() {
    auto cart = gb::cartridge_t::from_bytes(make_rom(0x10, 0x00, 0x02));
    const auto write_rtc = [&](const std::uint8_t reg, const std::uint8_t value) {
        cart->write(0x0000, 0x0A);
        cart->write(0x4000, reg);
        cart->write(0xA000, value);
    };
    write_rtc(0x0C, 0x40); // halt
    write_rtc(0x09, 0x10);
    latch_rtc(*cart);
    write_rtc(0x09, 0x20);
    assert(read_rtc(*cart, 0x09) == 0x10); // not visible before the next latch
    latch_rtc(*cart);
    assert(read_rtc(*cart, 0x09) == 0x20);
    write_rtc(0x08, 0xFF);
    write_rtc(0x09, 0xFF);
    write_rtc(0x0A, 0xFF);
    write_rtc(0x0C, 0xFF);
    latch_rtc(*cart);
    assert(read_rtc(*cart, 0x08) == 0x3F);
    assert(read_rtc(*cart, 0x09) == 0x3F);
    assert(read_rtc(*cart, 0x0A) == 0x1F);
    assert(read_rtc(*cart, 0x0C) == 0xC1);
}
} // namespace

int main() {
    auto cartridge = gb::cartridge_t::from_bytes(make_rom(0x03, 0x00, 0x03));
    assert(cartridge->read(0x4000) == 1);
    cartridge->write(0x2000, 0x1F);
    assert(cartridge->read(0x4000) == 1);

    const auto path = std::filesystem::temp_directory_path() / "gb_save_edge_test.sav";
    std::filesystem::remove(path); // remove stale file from any previous run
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
            if (invalid_size != 0) {
                malformed.put('\0');
            }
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
    cgb_compatible.at(0x143) = 0x80;
    auto compatible = gb::cartridge_t::from_bytes(std::move(cgb_compatible));
    assert(!compatible->metadata().cgb_only);

    auto cgb_required = make_rom(0x01, 0x00, 0x00);
    cgb_required.at(0x143) = 0xC0;
    auto required = gb::cartridge_t::from_bytes(std::move(cgb_required));
    assert(required->metadata().cgb_only);

    test_mbc2_battery_save_round_trip();
    test_mbc3_rtc_day_overflow_wrap();
    test_mbc3_rtc_catch_up_from_out_of_range_registers();
    test_mbc3_rtc_register_widths_and_latch();
    return 0;
}
