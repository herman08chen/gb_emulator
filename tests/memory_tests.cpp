// Consolidated test suites. Pass one suite name to run a group in isolation.
#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <print>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include "../implementation/byte_io.h"
#include "../implementation/cartridge.h"
#include "../implementation/cpu.h"
#include "../implementation/emulator.h"
#include "../implementation/hardware.h"
#include "../implementation/memory_bus.h"

namespace memory {
namespace {
using gb::cartridge_t;
using gb::memory_bus_t;

// ROM sizes in 16 KiB banks.
constexpr unsigned rom_banks_128k = 8;
constexpr unsigned rom_banks_256k = 16;

// A ROM whose every byte holds the number of its bank.
std::vector<std::uint8_t> make_rom(const std::uint8_t type, const std::uint8_t rom_size_code,
                                   const std::uint8_t ram_size_code, const unsigned banks) {
    constexpr std::size_t bank_size = gb::memory_map::rom_bank_size;
    std::vector<std::uint8_t> rom(banks * bank_size, 0);
    for (unsigned bank = 0; bank < banks; ++bank) {
        std::fill_n(rom.begin() + static_cast<std::ptrdiff_t>(bank * bank_size), bank_size,
                    static_cast<std::uint8_t>(bank));
    }
    rom.at(gb::cart_header::cartridge_type) = type;
    rom.at(gb::cart_header::rom_size) = rom_size_code;
    rom.at(gb::cart_header::ram_size) = ram_size_code;
    return rom;
}

void test_address_map() {
    namespace map = gb::memory_map;
    struct access {
        std::uint16_t write_address;
        std::uint16_t read_address;
        std::uint8_t value;
        std::uint8_t expected;
        bool ppu_port; // write_ppu/read_ppu instead of write/read
    };
    constexpr auto accesses = std::to_array<access>({
        // Without a cartridge the ROM area is plain memory.
        {gb::cart_header::entry_point, gb::cart_header::entry_point, 0xAB, 0xAB, false},
        {0x0200, 0x0200, 0xCD, 0xCD, true},
        {map::vram_start, map::vram_start, 0x12, 0x12, false},
        // Echo RAM mirrors WRAM in both directions.
        {map::wram_start, map::echo_start, 0x34, 0x34, false},
        {map::echo_start + 1, map::wram_start + 1, 0x56, 0x56, false},
        {map::oam_start, map::oam_start, 0x78, 0x78, false},
        // The unusable area ignores writes and reads 0xFF.
        {map::unusable_start, map::unusable_start, 0x9A, 0xFF, false},
        {map::hram_start, map::hram_start, 0xBC, 0xBC, false},
        {gb::io::ie, gb::io::ie, 0xDE, 0xDE, false},
    });
    memory_bus_t bus;
    for (const access& step : accesses) {
        if (step.ppu_port) {
            bus.write_ppu(step.write_address, step.value);
            assert(bus.read_ppu(step.read_address) == step.expected);
        } else {
            bus.write(step.write_address, step.value);
            assert(bus.read(step.read_address) == step.expected);
        }
    }
}

void test_boot_rom_mapping() {
    constexpr std::uint8_t rom_byte = 0x11;
    constexpr std::uint8_t boot_rom_byte = 0x22;
    memory_bus_t bus;
    bus.write(gb::memory_map::rom_bank0_start, rom_byte);
    std::vector<std::uint8_t> boot(gb::memory_map::boot_rom_dmg_size, boot_rom_byte);
    bus.set_boot_rom(boot);
    assert(bus.boot_rom_enabled());
    assert(bus.read(gb::memory_map::rom_bank0_start) == boot_rom_byte);
    bus.write(gb::io::bank, 1);
    assert(!bus.boot_rom_enabled());
    assert(bus.read(gb::memory_map::rom_bank0_start) == rom_byte);
}

void test_io_registers() {
    struct access {
        std::uint16_t address;
        std::uint8_t value;
        std::uint8_t expected;
    };
    constexpr std::uint16_t unmapped_io = 0xFF03;
    constexpr auto accesses = std::to_array<access>({
        // Neither button group selected: every input line reads 1.
        {gb::io::p1, 0x30, 0xFF},
        // Any write resets DIV.
        {gb::io::div, 0xAA, 0},
        {gb::io::if_, 0xFF, 0xFF},
        {unmapped_io, 0x12, 0xFF},
        // KEY0 exists on CGB hardware only.
        {gb::io::key0, 0x12, 0xFF},
    });
    memory_bus_t bus;
    for (const access& step : accesses) {
        bus.write(step.address, step.value);
        assert(bus.read(step.address) == step.expected);
    }
}

void test_rom_only_and_mbc1() {
    auto rom = cartridge_t::from_bytes(
        make_rom(gb::cart_type::rom_only, gb::cart_rom_size::kib_64, gb::cart_ram_size::none, 2));
    memory_bus_t bus(std::move(rom));
    assert(bus.read(gb::cart_header::entry_point) == 0);
    assert(bus.read(gb::memory_map::rom_bankn_start) == 1);

    rom = cartridge_t::from_bytes(
        make_rom(gb::cart_type::mbc1_ram_battery, gb::cart_rom_size::kib_128,
                 gb::cart_ram_size::kib_32, rom_banks_128k));
    bus.insert_cartridge(std::move(rom));
    assert(bus.read(gb::memory_map::rom_bankn_start) == 1);
    bus.write(gb::mbc::rom_bank, 2);
    assert(bus.read(gb::memory_map::rom_bankn_start) == 2);
    constexpr std::uint8_t ram_value = 0x5A;
    bus.write(gb::mbc::ram_enable, gb::mbc::ram_enable_value);
    bus.write(gb::memory_map::ext_ram_start, ram_value);
    assert(bus.read(gb::memory_map::ext_ram_start) == ram_value);
}

void test_mbc3_and_mbc5() {
    // Writing 0 then 1 to the MBC3 latch register latches the clock.
    const auto latch_clock = [](memory_bus_t& mbc3_bus) {
        mbc3_bus.write(gb::mbc::banking_mode, 0);
        mbc3_bus.write(gb::mbc::banking_mode, 1);
    };
    constexpr std::uint16_t switchable_bank = gb::memory_map::rom_bankn_start;
    constexpr std::uint16_t cartridge_ram = gb::memory_map::ext_ram_start;

    auto rom = cartridge_t::from_bytes(make_rom(gb::cart_type::mbc3_timer_ram_battery,
                                                gb::cart_rom_size::kib_128,
                                                gb::cart_ram_size::kib_32, rom_banks_128k));
    memory_bus_t bus(std::move(rom));
    constexpr std::uint8_t mbc3_rom_bank = 3;
    bus.write(gb::mbc::ram_enable, gb::mbc::ram_enable_value);
    bus.write(gb::mbc::rom_bank, mbc3_rom_bank);
    assert(bus.read(switchable_bank) == mbc3_rom_bank);
    constexpr std::uint8_t first_seconds = 0x2A;
    constexpr std::uint8_t second_seconds = 0x37;
    bus.write(gb::mbc::ram_bank, gb::mbc3_rtc::seconds);
    bus.write(cartridge_ram, first_seconds);
    // RTC reads come from the latched copy: a write is visible only after
    // the next latch (Mealybug Tearoom mbc3_rtc).
    latch_clock(bus);
    assert(bus.read(cartridge_ram) == first_seconds);
    bus.write(cartridge_ram, second_seconds);
    latch_clock(bus);
    assert(bus.read(cartridge_ram) == second_seconds);

    bus.insert_cartridge(cartridge_t::from_bytes(
        make_rom(gb::cart_type::mbc5_ram_battery, gb::cart_rom_size::kib_256,
                 gb::cart_ram_size::kib_32, rom_banks_256k)));
    constexpr std::uint8_t mbc5_rom_bank = 5;
    constexpr std::uint8_t ram_value = 0xA5;
    bus.write(gb::mbc::ram_enable, gb::mbc::ram_enable_value);
    bus.write(gb::mbc::rom_bank, mbc5_rom_bank);
    assert(bus.read(switchable_bank) == mbc5_rom_bank);
    bus.write(gb::mbc::ram_bank, 1);
    bus.write(cartridge_ram, ram_value);
    assert(bus.read(cartridge_ram) == ram_value);
}
// The serial observer contract (AUD-CPP-005): the bus copies the callable,
// the captured context belongs to the caller, and registration, replacement
// and clearing are all defined.

// The ROM test suites start a transfer with SC = 0x81: transfer start on the
// internal clock (Pan Docs, "Serial": bit 0 = 1 selects the internal clock).
constexpr auto sc_start_internal_clock = static_cast<std::uint8_t>(gb::sc::transfer_start | gb::sc::internal_clock);
// A transfer shifts eight bits, one every 512 T-cycles.
constexpr unsigned serial_transfer_cycles = 8 * 512;

// Starts a serial transfer of `value`, which completes after
// `serial_transfer_cycles` T-cycles.
void start_serial(memory_bus_t& bus, const std::uint8_t value) {
    bus.write(gb::io::sb, value);
    bus.write(gb::io::sc, sc_start_internal_clock);
}

void test_serial_observer_receives_bytes() {
    memory_bus_t bus;
    std::vector<char> received;
    bus.set_serial_output_callback([&received](const char byte) { received.push_back(byte); });
    assert(bus.serial_output_callback_registered());

    start_serial(bus, 'A');
    bus.tick(serial_transfer_cycles);
    assert((received == std::vector<char>{'A'}));
    // The serial byte buffer keeps working next to the observer.
    assert(bus.take_serial_output() == "A");

    start_serial(bus, 'B');
    bus.tick(serial_transfer_cycles);
    assert((received == std::vector<char>{'A', 'B'}));
    assert(bus.take_serial_output() == "B");
}

void test_serial_observer_preserves_order() {
    memory_bus_t bus;
    std::string received;
    bus.set_serial_output_callback([&received](const char byte) { received.push_back(byte); });
    for (const char value : std::string{"mooneye"}) {
        start_serial(bus, static_cast<std::uint8_t>(value));
        bus.tick(serial_transfer_cycles);
    }
    assert(received == "mooneye");
    assert(bus.take_serial_output() == "mooneye");
}

void test_serial_observer_without_registration_is_safe() {
    memory_bus_t bus;
    assert(!bus.serial_output_callback_registered());
    start_serial(bus, 'x');
    bus.tick(serial_transfer_cycles);
    // Without an observer the byte is only buffered.
    assert(bus.take_serial_output() == "x");
}

void test_serial_observer_clearing_and_replacement() {
    memory_bus_t bus;
    std::vector<char> first;
    std::vector<char> second;
    bus.set_serial_output_callback([&first](const char byte) { first.push_back(byte); });

    start_serial(bus, '1');
    bus.tick(serial_transfer_cycles);
    assert((first == std::vector<char>{'1'}));

    // Replacing the observer redirects the notifications.
    bus.set_serial_output_callback([&second](const char byte) { second.push_back(byte); });
    start_serial(bus, '2');
    bus.tick(serial_transfer_cycles);
    assert((first == std::vector<char>{'1'}));
    assert((second == std::vector<char>{'2'}));

    // Clearing the observer stops the notifications.
    bus.clear_serial_output_callback();
    assert(!bus.serial_output_callback_registered());
    start_serial(bus, '3');
    bus.tick(serial_transfer_cycles);
    assert((first == std::vector<char>{'1'}));
    assert((second == std::vector<char>{'2'}));
    // The byte is still buffered when no observer is registered.
    assert(bus.take_serial_output() == "123");
}

void test_serial_observer_context_is_passed() {
    memory_bus_t bus;
    // The captured context is the caller's; the bus only copies the callable.
    struct context {
        std::vector<char> bytes;
        int calls = 0;
    };
    auto ctx = std::make_shared<context>();
    bus.set_serial_output_callback([ctx](const char byte) {
        ctx->bytes.push_back(byte);
        ++ctx->calls;
    });
    start_serial(bus, 'z');
    bus.tick(serial_transfer_cycles);
    assert(ctx->calls == 1);
    assert((ctx->bytes == std::vector<char>{'z'}));
}

void test_serial_observer_may_replace_itself() {
    memory_bus_t bus;
    std::vector<char> received;
    // The captured context is owned by the callable; the bus copies the
    // callable before calling it, so replacing the observer from inside the
    // callback cannot invalidate the context of the running call.
    bus.set_serial_output_callback(
        [&bus, &received, tag = std::string("keep")](const char byte) {
            received.push_back(byte);
            // Replacing the observer from inside the callback must not
            // invalidate the call that is currently running.
            bus.set_serial_output_callback([](const char) {});
            received.push_back(tag.front());
        });
    start_serial(bus, 'q');
    bus.tick(serial_transfer_cycles);
    assert((received == std::vector<char>{'q', 'k'}));
    start_serial(bus, 'r');
    bus.tick(serial_transfer_cycles);
    // The replacement observer is in place, so the second byte is not
    // delivered to the original observer.
    assert((received == std::vector<char>{'q', 'k'}));
}

void test_serial_observer_timing_is_unchanged() {
    memory_bus_t bus;
    unsigned completed_at = 0;
    unsigned ticks = 0;
    bus.set_serial_output_callback([&](const char) { completed_at = ticks; });
    start_serial(bus, 'k');
    constexpr unsigned timeout = 2 * serial_transfer_cycles;
    while (completed_at == 0 && ticks < timeout) {
        ++ticks;
        bus.tick(1);
    }
    // The byte completes after eight bits of 512 T-cycles, in the T-cycle in
    // which the eighth bit is transferred.
    assert(completed_at == serial_transfer_cycles);
}
} // namespace

// read_u16 reads the low byte first, then the high byte, as write_u16 writes
// them; the access observer sees the order.
void test_read_u16_reads_low_byte_first() {
    memory_bus_t bus;
    constexpr std::uint16_t address = gb::memory_map::wram_start;
    constexpr std::uint16_t value = 0xBEEF;
    bus.write_u16(address, value);
    std::vector<std::uint16_t> reads;
    bus.set_access_observer([&reads](const std::uint16_t accessed, std::uint8_t /*value*/, const bool write) {
        if (!write) {
            reads.push_back(accessed);
        }
    });
    assert(bus.read_u16(address) == value);
    assert((reads == std::vector<std::uint16_t>{address, static_cast<std::uint16_t>(address + 1)}));
}

static void test_memory_edge_cases() {
    constexpr std::uint16_t mbc2_rom_bank_register = 0x0100;
    constexpr std::uint8_t blocked_read = 0xFF;
    constexpr unsigned rom_banks = 2;
    gb::memory_bus_t bus(gb::cartridge_t::from_bytes(
        make_rom(gb::cart_type::mbc2_battery, gb::cart_rom_size::kib_32,
                 gb::cart_ram_size::none, rom_banks)));

    // MBC2 RAM is 512 x 4 bits: the upper nibble reads back as 1s.
    constexpr std::uint8_t ram_value = 0xAB;
    constexpr std::uint8_t ram_value_read = 0xFB;
    bus.write(gb::mbc::ram_enable, gb::mbc::ram_enable_value);
    bus.write(gb::memory_map::ext_ram_start, ram_value);
    assert(bus.read(gb::memory_map::ext_ram_start) == ram_value_read);

    // Bank 2 of a two-bank ROM wraps around to bank 0.
    bus.write(mbc2_rom_bank_register, rom_banks);
    assert(bus.read(gb::memory_map::rom_bankn_start) == 0);

    constexpr std::uint8_t vram_value = 0x12;
    bus.write(gb::memory_map::vram_start, vram_value);
    bus.set_ppu_state(gb::ppu_mode::drawing, true);
    assert(bus.read(gb::memory_map::vram_start) == blocked_read);

    // The PPU reports write blocking separately from read blocking.
    constexpr std::uint8_t blocked_vram_write = 0x34;
    constexpr std::uint8_t blocked_oam_write = 0x56;
    bus.set_ppu_write_blocking(true, true);
    bus.write(gb::memory_map::vram_start, blocked_vram_write);
    bus.write(gb::memory_map::oam_start, blocked_oam_write);
    assert(bus.read_ppu(gb::memory_map::vram_start) == vram_value);
    assert(bus.read_ppu(gb::memory_map::oam_start) == 0x00);

    // Without write blocking, writes reach memory even in mode 3.
    constexpr std::uint8_t vram_write = 0x78;
    constexpr std::uint8_t oam_write = 0x9A;
    bus.set_ppu_write_blocking(false, false);
    bus.write(gb::memory_map::vram_start, vram_write);
    bus.write(gb::memory_map::oam_start, oam_write);
    assert(bus.read_ppu(gb::memory_map::vram_start) == vram_write);
    assert(bus.read_ppu(gb::memory_map::oam_start) == oam_write);

    // LY is read-only.
    constexpr std::uint8_t ly_write = 99;
    bus.write(gb::io::ly, ly_write);
    assert(bus.read(gb::io::ly) != ly_write);
}

int run() {
    test_address_map();
    test_memory_edge_cases();
    test_boot_rom_mapping();
    test_io_registers();
    test_rom_only_and_mbc1();
    test_mbc3_and_mbc5();
    test_serial_observer_receives_bytes();
    test_serial_observer_preserves_order();
    test_serial_observer_without_registration_is_safe();
    test_serial_observer_clearing_and_replacement();
    test_serial_observer_context_is_passed();
    test_serial_observer_may_replace_itself();
    test_serial_observer_timing_is_unchanged();
    test_read_u16_reads_low_byte_first();

    return 0;
}
} // namespace memory

namespace cartridge {
namespace {
namespace cart_type = gb::cart_type;
namespace cart_rom_size = gb::cart_rom_size;
namespace cart_ram_size = gb::cart_ram_size;
namespace mbc = gb::mbc;
namespace rtc = gb::mbc3_rtc;
constexpr std::uint16_t ext_ram = gb::memory_map::ext_ram_start;

// Battery-save layout of an MBC3+TIMER+RAM+BATTERY cartridge with 8 KiB of
// RAM (cartridge.cpp): the RAM, the five RTC registers in register order
// (S, M, H, DL, DH), then the save time as a little-endian 64-bit Unix
// timestamp in seconds.
constexpr std::size_t mbc3_ram_size = gb::memory_map::ext_ram_bank_size;
constexpr std::size_t save_rtc_offset = mbc3_ram_size;
constexpr std::size_t rtc_register_count = std::size_t{rtc::day_high} - rtc::seconds + 1;
constexpr std::size_t save_rtc(const std::uint8_t reg) {
    return save_rtc_offset + reg - rtc::seconds;
}
constexpr std::size_t save_timestamp_offset = save_rtc_offset + rtc_register_count;
constexpr std::size_t mbc3_save_size = save_timestamp_offset + sizeof(std::uint64_t);

std::vector<std::uint8_t> make_rom(const std::uint8_t type, const std::uint8_t rom_size,
                                   const std::uint8_t ram_size) {
    constexpr std::size_t smallest_rom = std::size_t{2} * gb::memory_map::rom_bank_size; // ROM size code 0
    const std::size_t size = smallest_rom << rom_size;
    std::vector<std::uint8_t> rom(size, 0);
    rom.at(gb::cart_header::cartridge_type) = type;
    rom.at(gb::cart_header::rom_size) = rom_size;
    rom.at(gb::cart_header::ram_size) = ram_size;
    for (std::size_t bank = 1; bank < size / gb::memory_map::rom_bank_size; ++bank) {
        rom.at(bank * gb::memory_map::rom_bank_size) = static_cast<std::uint8_t>(bank);
    }
    return rom;
}

std::unique_ptr<gb::cartridge_t> make_mbc3_rtc_cartridge() {
    return gb::cartridge_t::from_bytes(
        make_rom(cart_type::mbc3_timer_ram_battery, cart_rom_size::kib_32, cart_ram_size::kib_8));
}

std::uint8_t read_rtc(gb::cartridge_t& cart, const std::uint8_t reg) {
    cart.write(mbc::ram_enable, mbc::ram_enable_value);
    cart.write(mbc::ram_bank, reg);
    return cart.read(ext_ram);
}

void latch_rtc(gb::cartridge_t& cart) {
    cart.write(mbc::banking_mode, 0);
    cart.write(mbc::banking_mode, 1);
}

// Stamps an MBC3 battery save with the wall-clock time `seconds_ago` seconds
// before now and writes it to `path`.
void write_mbc3_save(const std::filesystem::path& path, std::vector<std::uint8_t> save,
                     const std::uint64_t seconds_ago) {
    const auto now = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
    const std::uint64_t stamped = now > seconds_ago ? now - seconds_ago : 0;
    for (unsigned i = 0; i < sizeof(stamped); ++i) {
        save.at(save_timestamp_offset + i) = static_cast<std::uint8_t>(stamped >> (i * CHAR_BIT));
    }
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    gb::write_bytes(output, save);
    assert(output);
}

void test_mbc2_battery_save_round_trip() {
    // MBC2+BATTERY has 512x4-bit internal RAM.
    constexpr std::uint16_t last_mbc2_ram = ext_ram + mbc::mbc2_ram_size - 1;
    constexpr std::uint8_t first_value = 0xF5;
    constexpr std::uint8_t last_value = 0x0A;
    constexpr unsigned upper_nibble = 0xF0; // MBC2 RAM reads its unused upper nibble as 1s
    const auto path = std::filesystem::temp_directory_path() / "gb_mbc2_save_edge_test.sav";
    auto cart =
        gb::cartridge_t::from_bytes(make_rom(cart_type::mbc2_battery, cart_rom_size::kib_32, cart_ram_size::none));
    cart->write(mbc::ram_enable, mbc::ram_enable_value); // enable RAM (address bit 8 clear)
    cart->write(ext_ram, first_value);                   // stored as 4-bit value
    cart->write(last_mbc2_ram, last_value);
    cart->save(path);
    auto loaded =
        gb::cartridge_t::from_bytes(make_rom(cart_type::mbc2_battery, cart_rom_size::kib_32, cart_ram_size::none));
    loaded->load_save(path);
    loaded->write(mbc::ram_enable, mbc::ram_enable_value);
    assert(loaded->read(ext_ram) == first_value);
    assert(loaded->read(last_mbc2_ram) == (upper_nibble | last_value));
    std::filesystem::remove(path);
}

void test_mbc3_rtc_day_overflow_wrap() {
    // MBC3+timer+RAM+battery. A crafted save timestamp forces advance_seconds
    // across the 512-day boundary; the day counter must wrap, not zero the clock.
    constexpr std::uint64_t advance = (512ull * 86'400ull) + 3'661ull; // +1d01:01:01 past overflow

    const auto path = std::filesystem::temp_directory_path() / "gb_mbc3_rtc_overflow.sav";
    write_mbc3_save(path, std::vector<std::uint8_t>(mbc3_save_size, 0), advance);

    auto cart = make_mbc3_rtc_cartridge();
    cart->load_save(path);
    latch_rtc(*cart);
    assert(read_rtc(*cart, rtc::seconds) == 1);
    assert(read_rtc(*cart, rtc::minutes) == 1);
    assert(read_rtc(*cart, rtc::hours) == 1);
    assert(read_rtc(*cart, rtc::day_low) == 0); // 512 wraps to 0
    assert((read_rtc(*cart, rtc::day_high) & rtc::day_carry) != 0);
    assert((read_rtc(*cart, rtc::day_high) & rtc::day_bit8) == 0);
    std::filesystem::remove(path);

    // Crossing overflow with leftover days must keep the remainder, not clear RTC.
    // Seed day counter at 500 before the wall-clock jump of 20 days + 90s:
    // 500 + 20 = 520 → overflow, wrapped day 8, time 00:01:30.
    constexpr unsigned seeded_days = 500;
    constexpr std::uint64_t jump_seconds = 90;
    constexpr std::uint64_t jump = (20ull * 86'400ull) + jump_seconds;
    constexpr unsigned wrapped_day = 8;
    constexpr std::uint64_t seconds_per_minute = 60;
    {
        std::vector<std::uint8_t> save(mbc3_save_size, 0);
        constexpr unsigned day_low_bits = 8; // DL holds day bits 0-7, DH bit 0 holds bit 8
        save.at(save_rtc(rtc::day_low)) = static_cast<std::uint8_t>(seeded_days);
        save.at(save_rtc(rtc::day_high)) = static_cast<std::uint8_t>((seeded_days >> day_low_bits) & rtc::day_bit8);
        write_mbc3_save(path, std::move(save), jump);
    }
    cart = make_mbc3_rtc_cartridge();
    cart->load_save(path);
    latch_rtc(*cart);
    assert(read_rtc(*cart, rtc::seconds) == jump_seconds % seconds_per_minute);
    assert(read_rtc(*cart, rtc::minutes) == jump_seconds / seconds_per_minute);
    assert(read_rtc(*cart, rtc::hours) == 0);
    assert(read_rtc(*cart, rtc::day_low) == wrapped_day);
    assert((read_rtc(*cart, rtc::day_high) & rtc::day_carry) != 0);
    std::filesystem::remove(path);
}

// Catch-up after loading a battery save starts from out-of-range registers as
// written by software: minutes = 63 wraps to 0 on the next minute carry
// without carrying into the hours (Mealybug mbc3_rtc rule). A plain
// "total seconds" computation would give 01:04:01 instead.
void test_mbc3_rtc_catch_up_from_out_of_range_registers() {
    constexpr std::uint64_t jump = 2;
    constexpr std::uint8_t last_second = 59;
    constexpr std::uint8_t out_of_range_minutes = 63;
    const auto path = std::filesystem::temp_directory_path() / "gb_mbc3_rtc_out_of_range.sav";
    {
        std::vector<std::uint8_t> save(mbc3_save_size, 0);
        save.at(save_rtc(rtc::seconds)) = last_second;
        save.at(save_rtc(rtc::minutes)) = out_of_range_minutes;
        // The wall clock is at least 2 s past epoch, so the stamp never clamps.
        write_mbc3_save(path, std::move(save), jump);
    }
    auto cart = make_mbc3_rtc_cartridge();
    cart->load_save(path);
    latch_rtc(*cart);
    assert(read_rtc(*cart, rtc::hours) == 0);   // no carry from minutes 63
    assert(read_rtc(*cart, rtc::minutes) == 0); // minutes 63 -> 0
    const auto seconds = read_rtc(*cart, rtc::seconds);
    assert(seconds >= 1 && seconds <= 2); // 59 -> 0 -> 1 (+1 if the wall clock ticked)
    std::filesystem::remove(path);
}

// Register widths and the latch (Mealybug mbc3_rtc "register sizes" and
// "written value is not readable until latched").
void test_mbc3_rtc_register_widths_and_latch() {
    // Implemented register widths: seconds and minutes 6 bits, hours 5 bits,
    // day high: carry, halt and day bit 8.
    constexpr std::uint8_t six_bits = 0x3F;
    constexpr std::uint8_t five_bits = 0x1F;
    constexpr unsigned day_high_bits = rtc::day_carry | rtc::halt | rtc::day_bit8;
    constexpr std::uint8_t latched_minutes = 0x10;
    constexpr std::uint8_t next_minutes = 0x20;
    constexpr std::uint8_t all_bits_set = 0xFF;
    auto cart = make_mbc3_rtc_cartridge();
    const auto write_rtc = [&](const std::uint8_t reg, const std::uint8_t value) {
        cart->write(mbc::ram_enable, mbc::ram_enable_value);
        cart->write(mbc::ram_bank, reg);
        cart->write(ext_ram, value);
    };
    write_rtc(rtc::day_high, rtc::halt);
    write_rtc(rtc::minutes, latched_minutes);
    latch_rtc(*cart);
    write_rtc(rtc::minutes, next_minutes);
    assert(read_rtc(*cart, rtc::minutes) == latched_minutes); // not visible before the next latch
    latch_rtc(*cart);
    assert(read_rtc(*cart, rtc::minutes) == next_minutes);
    for (const auto reg : {rtc::seconds, rtc::minutes, rtc::hours, rtc::day_high}) {
        write_rtc(reg, all_bits_set);
    }
    latch_rtc(*cart);
    assert(read_rtc(*cart, rtc::seconds) == six_bits);
    assert(read_rtc(*cart, rtc::minutes) == six_bits);
    assert(read_rtc(*cart, rtc::hours) == five_bits);
    assert(read_rtc(*cart, rtc::day_high) == day_high_bits);
}
} // namespace

int run() {
    // A 32 KiB MBC1 ROM has only banks 0 and 1: selecting bank 0x1F wraps to 1.
    constexpr std::uint8_t out_of_range_bank = 0x1F;
    auto cartridge =
        gb::cartridge_t::from_bytes(make_rom(cart_type::mbc1_ram_battery, cart_rom_size::kib_32, cart_ram_size::kib_32));
    assert(cartridge->read(gb::memory_map::rom_bankn_start) == 1);
    cartridge->write(mbc::rom_bank, out_of_range_bank);
    assert(cartridge->read(gb::memory_map::rom_bankn_start) == 1);

    constexpr std::uint8_t saved_value = 0x5A;
    const auto path = std::filesystem::temp_directory_path() / "gb_save_edge_test.sav";
    std::filesystem::remove(path); // remove stale file from any previous run
    auto battery =
        gb::cartridge_t::from_bytes(make_rom(cart_type::mbc1_ram_battery, cart_rom_size::kib_32, cart_ram_size::kib_8));
    battery->write(mbc::ram_enable, mbc::ram_enable_value);
    battery->write(ext_ram, saved_value);
    battery->save(path);
    auto loaded =
        gb::cartridge_t::from_bytes(make_rom(cart_type::mbc1_ram_battery, cart_rom_size::kib_32, cart_ram_size::kib_8));
    loaded->load_save(path);
    loaded->write(mbc::ram_enable, mbc::ram_enable_value);
    assert(loaded->read(ext_ram) == saved_value);
    // Empty, one byte, and one byte longer than the 8 KiB RAM.
    constexpr std::size_t one_byte_too_long = std::size_t{gb::memory_map::ext_ram_bank_size} + 1;
    for (const std::size_t invalid_size : {std::size_t{0}, std::size_t{1}, one_byte_too_long}) {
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
        assert(loaded->read(ext_ram) == saved_value);
    }
    std::filesystem::remove(path);

    auto cgb_compatible = make_rom(cart_type::mbc1, cart_rom_size::kib_32, cart_ram_size::none);
    cgb_compatible.at(gb::cart_header::cgb_flag) = gb::cart_header::cgb_flag_compatible;
    auto compatible = gb::cartridge_t::from_bytes(std::move(cgb_compatible));
    assert(!compatible->metadata().cgb_only);

    auto cgb_required = make_rom(cart_type::mbc1, cart_rom_size::kib_32, cart_ram_size::none);
    cgb_required.at(gb::cart_header::cgb_flag) = gb::cart_header::cgb_flag_only;
    auto required = gb::cartridge_t::from_bytes(std::move(cgb_required));
    assert(required->metadata().cgb_only);

    test_mbc2_battery_save_round_trip();
    test_mbc3_rtc_day_overflow_wrap();
    test_mbc3_rtc_catch_up_from_out_of_range_registers();
    test_mbc3_rtc_register_widths_and_latch();
    return 0;
}
} // namespace cartridge


int run(const int argc, char** argv) {
    if (argc != 2) {
        return 2;
    }
    const std::string_view suite{argv[1]};
    if (suite == "memory") {
        return memory::run();
    }
    if (suite == "cartridge") {
        return cartridge::run();
    }
    return 2;
}

int main(const int argc, char** argv) {
    return run(argc, argv);
}
