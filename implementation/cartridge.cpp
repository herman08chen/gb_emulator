#include "cartridge.h"

#include "bit_util.h"
#include "byte_io.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>

namespace gb {
namespace {

using u8 = cartridge_t::u8;


// ROM size codes, header byte 0x0148 (Pan Docs, "The Cartridge Header"):
// codes 0x00-0x08 mean 32 KiB << code; the unofficial codes 0x52-0x54 mean
// 72, 80 and 96 banks.
constexpr u8 last_power_of_two_rom_size_code = 0x08; // 8 MiB
constexpr std::size_t smallest_rom_size = std::size_t{memory_map::rom_bank_size} * 2;
struct odd_rom_size {
    u8 code;
    std::size_t banks;
};
constexpr std::array odd_rom_sizes{odd_rom_size{0x52, 72}, odd_rom_size{0x53, 80}, odd_rom_size{0x54, 96}};

// External RAM size per RAM size code, header byte 0x0149 (Pan Docs, "The
// Cartridge Header"); code 0x01 (2 KiB) is unofficial.
constexpr std::array<std::size_t, 6> ram_size_by_code{0, 0x800, 0x2000, 0x8000, 0x20000, 0x10000};

// The supported cartridge types, header byte 0x0147 (Pan Docs, "The
// Cartridge Header"): the mapper and whether the cartridge has external RAM
// and a battery.
enum class mapper : std::uint8_t { none, mbc1, mbc2, mbc3, mbc5 };
struct cartridge_type {
    u8 code;
    mapper kind;
    bool ram;
    bool battery;
};
constexpr std::array cartridge_types{
    cartridge_type{cart_type::rom_only, mapper::none, false, false},
    cartridge_type{cart_type::rom_ram, mapper::none, true, false},
    cartridge_type{cart_type::rom_ram_battery, mapper::none, true, true},
    cartridge_type{cart_type::mbc1, mapper::mbc1, false, false},
    cartridge_type{cart_type::mbc1_ram, mapper::mbc1, true, false},
    cartridge_type{cart_type::mbc1_ram_battery, mapper::mbc1, true, true},
    cartridge_type{cart_type::mbc2, mapper::mbc2, false, false},
    cartridge_type{cart_type::mbc2_battery, mapper::mbc2, false, true},
    cartridge_type{cart_type::mbc3_timer_battery, mapper::mbc3, false, true},
    cartridge_type{cart_type::mbc3_timer_ram_battery, mapper::mbc3, true, true},
    cartridge_type{cart_type::mbc3, mapper::mbc3, false, false},
    cartridge_type{cart_type::mbc3_ram, mapper::mbc3, true, false},
    cartridge_type{cart_type::mbc3_ram_battery, mapper::mbc3, true, true},
    cartridge_type{cart_type::mbc5, mapper::mbc5, false, false},
    cartridge_type{cart_type::mbc5_ram, mapper::mbc5, true, false},
    cartridge_type{cart_type::mbc5_ram_battery, mapper::mbc5, true, true},
    cartridge_type{cart_type::mbc5_rumble, mapper::mbc5, false, false},
    cartridge_type{cart_type::mbc5_rumble_ram, mapper::mbc5, true, false},
    cartridge_type{cart_type::mbc5_rumble_ram_battery, mapper::mbc5, true, true},
};

// MBC RAM enable register (0000-1FFF): RAM is enabled while the low nibble
// of the last write is mbc::ram_enable_value (Pan Docs, "MBC1").
constexpr unsigned ram_enable_mask = 0x0F;
[[nodiscard]] constexpr bool enables_ram(const u8 value) noexcept {
    return (static_cast<unsigned>(value) & ram_enable_mask) == mbc::ram_enable_value;
}

// MBC1 (Pan Docs, "MBC1"): a 5-bit ROM bank register (BANK1, 2000-3FFF) and
// a 2-bit register (BANK2, 4000-5FFF) that supplies ROM bank bits 5-6 or the
// RAM bank. MBC1M multicarts wire only 4 bits of BANK1, so BANK2 selects one
// of four 256 KiB games; bit 4 of a BANK1 write is kept for the MBC1M bank 0
// quirk (see selected_rom_bank()).
constexpr unsigned mbc1_bank1_bits = 5;
constexpr unsigned mbc1_bank1_mask = (1u << mbc1_bank1_bits) - 1u;
constexpr unsigned mbc1_bank2_mask = 0x03;
constexpr unsigned mbc1m_bank1_bits = 4;
constexpr unsigned mbc1m_bank1_mask = (1u << mbc1m_bank1_bits) - 1u;
constexpr unsigned mbc1m_bank1_bit4 = 1u << mbc1m_bank1_bits;
constexpr unsigned mbc1_banking_mode_bit = 0x01;
constexpr std::size_t mbc1m_game_size = std::size_t{memory_map::rom_bank_size} << mbc1m_bank1_bits; // 256 KiB
constexpr std::size_t mbc1m_rom_size = 4 * mbc1m_game_size;                                         // 8 Mbit

// MBC2 (Pan Docs, "MBC2"): in 0000-3FFF, address bit 8 selects between RAM
// enable (0) and the 4-bit ROM bank register (1). The built-in RAM holds
// 4-bit values, mirrored across A000-BFFF; the upper nibble reads as 1s.
constexpr unsigned mbc2_rom_bank_select = 0x0100;
constexpr unsigned mbc2_rom_bank_mask = 0x0F;
constexpr unsigned mbc2_ram_address_mask = mbc::mbc2_ram_size - 1u;
constexpr unsigned mbc2_ram_value_mask = 0x0F;
constexpr unsigned mbc2_ram_unused_bits = 0xF0;

// MBC3 (Pan Docs, "MBC3"): a 7-bit ROM bank register; RAM bank values
// 0x00-0x03 select RAM, mbc3_rtc::seconds..day_high an RTC register.
constexpr unsigned mbc3_rom_bank_mask = 0x7F;
constexpr u8 mbc3_last_ram_bank = 0x03;
// Indices of the RTC registers, in the order of their select values
// mbc3_rtc::seconds..day_high: S, M, H, DL (day counter bits 0-7) and DH
// (day counter bit 8, halt, day carry).
constexpr std::size_t rtc_s = 0;
constexpr std::size_t rtc_m = 1;
constexpr std::size_t rtc_h = 2;
constexpr std::size_t rtc_dl = 3;
constexpr std::size_t rtc_dh = 4;
constexpr std::size_t rtc_register_count = mbc3_rtc::day_high - mbc3_rtc::seconds + 1;
// The bits each RTC register implements.
constexpr std::array<unsigned, rtc_register_count> rtc_register_masks{
    0x3F, 0x3F, 0x1F, 0xFF, mbc3_rtc::day_carry | mbc3_rtc::halt | mbc3_rtc::day_bit8,
};
constexpr unsigned rtc_day_counter_bits = 9;
constexpr unsigned rtc_day_counter_mask = (1u << rtc_day_counter_bits) - 1u;
constexpr unsigned seconds_per_minute = std::chrono::minutes::period::num;
constexpr unsigned minutes_per_hour = std::chrono::hours::period::num / std::chrono::minutes::period::num;
constexpr unsigned hours_per_day = std::chrono::days::period::num / std::chrono::hours::period::num;
using rtc_duration = std::chrono::duration<std::uint64_t>;
using rtc_days = std::chrono::duration<std::uint64_t, std::chrono::days::period>;

// MBC5 (Pan Docs, "MBC5"): a 9-bit ROM bank written as its low 8 bits
// (2000-2FFF) and bit 8 (3000-3FFF), and a 4-bit RAM bank register. On
// rumble cartridges bit 3 of the RAM bank register drives the motor.
constexpr std::uint16_t mbc5_rom_bank_high = 0x3000;
constexpr unsigned mbc5_rom_bank_low_mask = 0xFF;
constexpr unsigned mbc5_rom_bank_bit8 = 1u << bits_per_byte;
constexpr unsigned mbc5_ram_bank_mask = 0x0F;
constexpr unsigned mbc5_rumble_motor = 0x08;
constexpr unsigned mbc5_rumble_ram_bank_mask = 0x07;

std::vector<std::uint8_t> read_save_file(const std::filesystem::path& path,
                                         const std::size_t expected_size) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error) {
        throw std::runtime_error("unable to inspect cartridge save file: " + error.message());
    }
    if (size != expected_size) {
        throw std::runtime_error("cartridge save file has an unexpected size");
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("unable to open cartridge save file");
    }
    std::vector<std::uint8_t> data = read_bytes(input, expected_size);
    if (!input || input.peek() != std::char_traits<char>::eof()) {
        throw std::runtime_error("unable to read complete cartridge save file");
    }
    return data;
}

bool save_exists(const std::filesystem::path& path) {
    std::error_code error;
    const bool exists = std::filesystem::exists(path, error);
    if (error) {
        throw std::runtime_error("unable to inspect cartridge save path: " + error.message());
    }
    return exists;
}

std::size_t decode_rom_size(const u8 code) {
    if (code <= last_power_of_two_rom_size_code) {
        return smallest_rom_size << code;
    }
    for (const auto& [odd_code, banks] : odd_rom_sizes) {
        if (code == odd_code) {
            return banks * memory_map::rom_bank_size;
        }
    }
    throw std::runtime_error("unsupported cartridge ROM size code");
}

std::size_t decode_ram_size(const u8 code) {
    if (code >= ram_size_by_code.size()) {
        throw std::runtime_error("unsupported cartridge RAM size code");
    }
    return ram_size_by_code.at(code);
}

// Atomically save `data` to `path` using a temp file and rename.
// Used by all cartridge save implementations. Defined below banked_cartridge.
void save_to_file(const std::filesystem::path& path,
                  std::span<const std::uint8_t> data);

class banked_cartridge : public cartridge_t {
  public:
    std::vector<u8> rom;
    std::vector<u8> ram;
    header info;

    banked_cartridge(std::vector<u8> data, header metadata)
        : rom(std::move(data)), ram(metadata.ram_size), info(std::move(metadata)) {
        if (rom.size() < info.rom_size) {
            rom.resize(info.rom_size, memory_map::open_bus);
        }
    }

    [[nodiscard]] static constexpr bool in_ext_ram(const u16 address) noexcept {
        return address >= memory_map::ext_ram_start && address < memory_map::ext_ram_end;
    }
    // Index into `ram` of `address` (in A000-BFFF) in external RAM bank `bank`.
    [[nodiscard]] static constexpr std::size_t ext_ram_index(const std::size_t bank, const u16 address) noexcept {
        return (bank * memory_map::ext_ram_bank_size) + address - memory_map::ext_ram_start;
    }
    [[nodiscard]] std::size_t ram_bank_count() const noexcept {
        return ram.size() / memory_map::ext_ram_bank_size;
    }

    [[nodiscard]] u8 rom_byte(const std::size_t bank, const u16 offset) const noexcept {
        const auto bank_count = rom.size() / memory_map::rom_bank_size;
        if (bank_count == 0) {
            return memory_map::open_bus;
        }
        const auto index = ((bank % bank_count) * memory_map::rom_bank_size) + offset;
        return index < rom.size() ? rom.at(index) : memory_map::open_bus;
    }

    [[nodiscard]] u8 ram_byte(const std::size_t index) const noexcept {
        return index < ram.size() ? ram.at(index) : memory_map::open_bus;
    }

    void set_ram_byte(const std::size_t index, const u8 value) noexcept {
        if (index < ram.size()) {
            ram.at(index) = value;
        }
    }

    [[nodiscard]] u8 debug_read_ram(const std::size_t offset) const noexcept override {
        return offset < ram.size() ? ram.at(offset) : memory_map::open_bus;
    }

    [[nodiscard]] const header& metadata() const noexcept override {
        return info;
    }
    void serialize(state_io& io) override {
        cartridge_t::serialize(io);
        io.bytes(ram, true);
    }
    void load_save(const std::filesystem::path& path) override {
        if (!info.battery || ram.empty()) {
            return;
        }
        if (!save_exists(path)) {
            return;
        }
        const auto data = read_save_file(path, ram.size());
        std::ranges::copy(data, ram.begin());
    }
    void save(const std::filesystem::path& path) const override {
        if (!info.battery || ram.empty()) {
            return;
        }
        save_to_file(path, ram);
    }
};

// Atomically save `data` to `path` using a temp file and rename.
// Used by all cartridge save implementations.
void save_to_file(const std::filesystem::path& path,
                  std::span<const std::uint8_t> data) {
    const auto temporary = path.string() + ".tmp";
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output) {
        throw std::runtime_error("unable to open cartridge save file");
    }
    write_bytes(output, data);
    output.flush();
    if (!output) {
        throw std::runtime_error("unable to write cartridge save file");
    }
    output.close();
    std::error_code error;
    std::filesystem::rename(temporary, path, error);
    if (error) {
        std::filesystem::remove(path, error);
        error.clear();
        std::filesystem::rename(temporary, path, error);
    }
    if (error) {
        std::filesystem::remove(temporary);
        throw std::runtime_error("unable to replace cartridge save file");
    }
}

class rom_only final : public banked_cartridge {
  public:
    explicit rom_only(std::vector<u8> data, header metadata)
        : banked_cartridge(std::move(data), std::move(metadata)) {}
    [[nodiscard]] u8 read(const u16 address) const noexcept override {
        if (address < memory_map::rom_bankn_start) {
            return rom_byte(0, address);
        }
        if (address < memory_map::rom_end) {
            return rom_byte(1, address - memory_map::rom_bankn_start);
        }
        if (in_ext_ram(address)) {
            return ram_byte(ext_ram_index(0, address));
        }
        return memory_map::open_bus;
    }
    void write(const u16 address, const u8 value) noexcept override {
        if (in_ext_ram(address)) {
            set_ram_byte(ext_ram_index(0, address), value);
        }
    }
};

class mbc1 final : public banked_cartridge {
    u8 rom_bank_{1};
    u8 bank_high_{};
    bool ram_mode_{};
    bool ram_enabled_{};
    bool multicart_{};
    bool mbc1m_upper_bank0_{};

  public:
    void serialize(state_io& io) override {
        banked_cartridge::serialize(io);
        io.value(rom_bank_);
        io.value(bank_high_);
        io.value(ram_mode_);
        io.value(ram_enabled_);
        io.value(multicart_);
        io.value(mbc1m_upper_bank0_);
    }
    mbc1(std::vector<u8> data, header metadata, const bool multicart = false)
        : banked_cartridge(std::move(data), std::move(metadata)), multicart_(multicart) {}
    [[nodiscard]] std::size_t selected_rom_bank(const bool lower) const noexcept {
        if (multicart_) {
            // MBC1M: 2-bit outer bank (4000-5FFF) selects a 256KB region; 4-bit inner
            // bank (2000-3FFF, bits 0-3) selects a 16KB bank within that region.
            // Banking mode affects 0000-3FFF like MBC1 (mode 0: bank 0, mode 1:
            // region base). Mooneye multicart_rom_8Mb shows bit 4 of the 2000-3FFF
            // write disables the 4000-7FFF inner-bank-zero quirk for MBC1M, allowing
            // bank 0 within the selected region.
            const auto region = static_cast<std::size_t>(bank_high_ & mbc1_bank2_mask) << mbc1m_bank1_bits;
            if (lower) {
                return ram_mode_ ? region : 0;
            }
            auto bank = region | static_cast<std::size_t>(rom_bank_ & mbc1m_bank1_mask);
            if ((bank & mbc1m_bank1_mask) == 0 && !mbc1m_upper_bank0_) {
                ++bank;
            }
            return bank;
        }
        if (lower) {
            return ram_mode_ ? static_cast<std::size_t>(bank_high_) << mbc1_bank1_bits : 0;
        }
        auto bank = static_cast<std::size_t>(rom_bank_ & mbc1_bank1_mask) |
                    (static_cast<std::size_t>(bank_high_) << mbc1_bank1_bits);
        if ((bank & mbc1_bank1_mask) == 0) {
            ++bank;
        }
        return bank;
    }
    [[nodiscard]] unsigned current_rom_bank() const noexcept override {
        return static_cast<unsigned>(selected_rom_bank(false));
    }
    [[nodiscard]] unsigned current_ram_bank() const noexcept override {
        const auto bank_count = ram_bank_count();
        if (!ram_mode_ || bank_count == 0) {
            return 0;
        }
        return static_cast<unsigned>((bank_high_ & mbc1_bank2_mask) % bank_count);
    }
    [[nodiscard]] u8 read(const u16 address) const noexcept override {

        if (address < memory_map::rom_bankn_start) {
            return rom_byte(selected_rom_bank(true), address);
        }
        if (address < memory_map::rom_end) {
            return rom_byte(selected_rom_bank(false), address - memory_map::rom_bankn_start);
        }
        if (in_ext_ram(address) && ram_enabled_ && !ram.empty()) {
            const auto bank_count = ram_bank_count();
            const auto bank = (ram_mode_ && bank_count > 0) ? (bank_high_ & mbc1_bank2_mask) % bank_count : 0;
            return ram_byte(ext_ram_index(bank, address));
        }
        return memory_map::open_bus;
    }
    void write(const u16 address, const u8 value) noexcept override {
        if (address < mbc::rom_bank) {
            ram_enabled_ = enables_ram(value);
        } else if (address < mbc::ram_bank) {
            rom_bank_ = multicart_ ? static_cast<u8>(static_cast<unsigned>(value) & mbc1m_bank1_mask)
                                   : static_cast<u8>(static_cast<unsigned>(value) & mbc1_bank1_mask);
            mbc1m_upper_bank0_ = (static_cast<unsigned>(value) & mbc1m_bank1_bit4) != 0;
            // Zero-quirk is applied at read time so MBC1M can optionally allow bank 0.
        } else if (address < mbc::banking_mode) {
            bank_high_ = static_cast<u8>(static_cast<unsigned>(value) & mbc1_bank2_mask);
        } else if (address < memory_map::rom_end) {
            ram_mode_ = (static_cast<unsigned>(value) & mbc1_banking_mode_bit) != 0;
        } else if (in_ext_ram(address) && ram_enabled_ && !ram.empty()) {
            const auto bank_count = ram_bank_count();
            const auto bank = (ram_mode_ && bank_count > 0) ? (bank_high_ & mbc1_bank2_mask) % bank_count : 0;
            set_ram_byte(ext_ram_index(bank, address), value);
        }
    }
};

class mbc2 final : public banked_cartridge {
    u8 rom_bank{1};
    bool ram_enabled{};
    std::array<u8, mbc::mbc2_ram_size> internal_ram_{};

    [[nodiscard]] static std::size_t internal_ram_index(const u16 address) noexcept {
        return (static_cast<unsigned>(address) - memory_map::ext_ram_start) & mbc2_ram_address_mask;
    }

  public:
    void serialize(state_io& io) override {
        banked_cartridge::serialize(io);
        io.value(rom_bank);
        io.value(ram_enabled);
        io.value(internal_ram_);
    }
    mbc2(std::vector<u8> data, header metadata)
        : banked_cartridge(std::move(data), std::move(metadata)) {}
    [[nodiscard]] unsigned current_rom_bank() const noexcept override {
        return rom_bank;
    }
    [[nodiscard]] u8 read(const u16 address) const noexcept override {
        if (address < memory_map::rom_bankn_start) {
            return rom_byte(0, address);
        }
        if (address < memory_map::rom_end) {
            return rom_byte(rom_bank, address - memory_map::rom_bankn_start);
        }
        if (in_ext_ram(address) && ram_enabled) {
            return static_cast<u8>(
                (static_cast<unsigned>(internal_ram_.at(internal_ram_index(address))) | mbc2_ram_unused_bits));
        }
        return memory_map::open_bus;
    }
    void write(const u16 address, const u8 value) noexcept override {
        if (address < memory_map::rom_bankn_start) {
            if ((static_cast<unsigned>(address) & mbc2_rom_bank_select) == 0) {
                ram_enabled = enables_ram(value);
            } else {
                rom_bank = static_cast<u8>(static_cast<unsigned>(value) & mbc2_rom_bank_mask);
                if (rom_bank == 0) {
                    rom_bank = 1;
                }
            }
        } else if (in_ext_ram(address) && ram_enabled) {
            internal_ram_.at(internal_ram_index(address)) =
                static_cast<u8>(static_cast<unsigned>(value) & mbc2_ram_value_mask);
        }
    }
    [[nodiscard]] u8 debug_read_ram(const std::size_t offset) const noexcept override {
        return offset < internal_ram_.size() ? internal_ram_.at(offset) : memory_map::open_bus;
    }
    void load_save(const std::filesystem::path& path) override {
        if (!info.battery) {
            return;
        }
        if (!save_exists(path)) {
            return;
        }
        const auto data = read_save_file(path, internal_ram_.size());
        std::ranges::copy(data, internal_ram_.begin());
    }
    void save(const std::filesystem::path& path) const override {
        if (!info.battery) {
            return;
        }
        save_to_file(path, internal_ram_);
    }
};

class mbc3 final : public banked_cartridge {
    u8 rom_bank{1};
    u8 ram_select{};
    bool ram_enabled{};
    std::array<u8, rtc_register_count> rtc{};
    std::array<u8, rtc_register_count> latched_rtc{};
    u8 latch_state{};
    std::uint64_t rtc_cycles{};

    static std::uint64_t wall_seconds() {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count());
    }

    // One tick of the RTC's seconds counter. Each register counts in its own
    // width (seconds and minutes 6 bits, hours 5 bits, days 9 bits) and
    // carries only when it passes its normal maximum: 59 -> 0 carries, but
    // an out-of-range value written by software (e.g. minutes = 63) wraps to
    // 0 *without* a carry (Mealybug Tearoom mbc3_rtc, SameBoy).
    void tick_second() noexcept {
        // Increments one register in its own width; true when it carries.
        const auto increment = [this](const std::size_t reg, const unsigned period) {
            auto& counter = rtc.at(reg);
            if (counter + 1u != period) {
                counter = static_cast<u8>((counter + 1u) & rtc_register_masks.at(reg));
                return false;
            }
            counter = 0;
            return true;
        };
        if (!increment(rtc_s, seconds_per_minute) || !increment(rtc_m, minutes_per_hour) ||
            !increment(rtc_h, hours_per_day)) {
            return;
        }
        const unsigned days = (day_counter() + 1u) & rtc_day_counter_mask;
        rtc.at(rtc_dl) = static_cast<u8>(days);
        unsigned high = (static_cast<unsigned>(rtc.at(rtc_dh)) & ~mbc3_rtc::day_bit8) | (days >> bits_per_byte);
        if (days == 0) {
            high |= mbc3_rtc::day_carry;
        }
        rtc.at(rtc_dh) = static_cast<u8>(high);
    }

    // The 9-bit day counter: DL and bit 0 of DH.
    [[nodiscard]] unsigned day_counter() const noexcept {
        return static_cast<unsigned>(rtc.at(rtc_dl)) |
               ((static_cast<unsigned>(rtc.at(rtc_dh)) & mbc3_rtc::day_bit8) << bits_per_byte);
    }

    // Advances a running RTC by whole seconds (catch-up after loading a
    // battery save). Out-of-range registers are stepped one second at a time
    // until they are back in range (at most about 32 hours of steps); after
    // that the result is computed directly.
    void advance_seconds(std::uint64_t seconds) noexcept {
        if ((rtc.at(rtc_dh) & mbc3_rtc::halt) != 0) {
            return;
        }
        while (seconds != 0 && (rtc.at(rtc_s) >= seconds_per_minute || rtc.at(rtc_m) >= minutes_per_hour ||
                                rtc.at(rtc_h) >= hours_per_day)) {
            tick_second();
            --seconds;
        }
        const rtc_duration time_of_day = std::chrono::seconds{rtc.at(rtc_s)} +
                                         std::chrono::minutes{rtc.at(rtc_m)} + std::chrono::hours{rtc.at(rtc_h)};
        const rtc_duration total = time_of_day + rtc_duration{seconds};
        const auto whole_days = std::chrono::floor<rtc_days>(total);
        const std::uint64_t next_days = day_counter() + whole_days.count();
        const std::chrono::hh_mm_ss next_time{std::chrono::duration_cast<std::chrono::seconds>(total - whole_days)};
        rtc.at(rtc_s) = static_cast<u8>(next_time.seconds().count());
        rtc.at(rtc_m) = static_cast<u8>(next_time.minutes().count());
        rtc.at(rtc_h) = static_cast<u8>(next_time.hours().count());
        rtc.at(rtc_dl) = static_cast<u8>(next_days);
        unsigned high = (static_cast<unsigned>(rtc.at(rtc_dh)) & (mbc3_rtc::halt | mbc3_rtc::day_carry)) |
                        static_cast<unsigned>((next_days >> bits_per_byte) & mbc3_rtc::day_bit8);
        if (next_days > rtc_day_counter_mask) {
            high |= mbc3_rtc::day_carry;
        }
        rtc.at(rtc_dh) = static_cast<u8>(high);
    }

  public:
    void serialize(state_io& io) override {
        banked_cartridge::serialize(io);
        io.value(rom_bank);
        io.value(ram_select);
        io.value(ram_enabled);
        io.value(rtc);
        io.value(latched_rtc);
        io.value(latch_state);
        io.value(rtc_cycles);
    }
    using banked_cartridge::banked_cartridge;
    [[nodiscard]] unsigned current_rom_bank() const noexcept override {
        return rom_bank ? rom_bank : 1;
    }
    [[nodiscard]] unsigned current_ram_bank() const noexcept override {
        if (ram_select > mbc3_last_ram_bank) {
            return ram_select; // an RTC register is mapped instead of RAM
        }
        const auto bank_count = ram_bank_count();
        return bank_count > 0 ? static_cast<unsigned>(ram_select % bank_count) : 0;
    }
    [[nodiscard]] bool rtc_selected() const noexcept {
        return ram_select >= mbc3_rtc::seconds && ram_select <= mbc3_rtc::day_high;
    }
    [[nodiscard]] std::size_t selected_rtc_register() const noexcept {
        return static_cast<std::size_t>(ram_select - mbc3_rtc::seconds);
    }
    [[nodiscard]] u8 read(const u16 address) const noexcept override {
        if (address < memory_map::rom_bankn_start) {
            return rom_byte(0, address);
        }
        if (address < memory_map::rom_end) {
            return rom_byte(rom_bank ? rom_bank : 1, address - memory_map::rom_bankn_start);
        }
        if (in_ext_ram(address) && ram_enabled) {
            if (ram_select <= mbc3_last_ram_bank) {
                const auto bank_count = ram_bank_count();
                const auto bank = bank_count > 0 ? (ram_select % bank_count) : 0;
                return ram_byte(ext_ram_index(bank, address));
            }
            if (rtc_selected()) {
                // Reads always see the latched copy (Mealybug mbc3_rtc:
                // a written value is not readable until the next latch).
                return latched_rtc.at(selected_rtc_register());
            }
        }
        return memory_map::open_bus;
    }
    void write(const u16 address, const u8 value) noexcept override {
        if (address < mbc::rom_bank) {
            {
                ram_enabled = enables_ram(value);
            }
        } else if (address < mbc::ram_bank) {
            {
                rom_bank = static_cast<unsigned>(value) & mbc3_rom_bank_mask;
            }
        } else if (address < mbc::banking_mode) {
            {
                ram_select = value;
            }
        } else if (address < memory_map::rom_end) {
            if (latch_state == 0 && value == 1) {
                latched_rtc = rtc;
            }
            latch_state = value;
        } else if (in_ext_ram(address) && ram_enabled) {
            if (ram_select <= mbc3_last_ram_bank) {
                const auto bank_count = ram_bank_count();
                const auto bank = bank_count > 0 ? (ram_select % bank_count) : 0;
                set_ram_byte(ext_ram_index(bank, address), value);
            } else if (rtc_selected()) {
                // The registers keep only their implemented bits; values out
                // of the normal range are stored as written (see
                // tick_second()). Writing the seconds also restarts the
                // sub-second divider.
                const auto reg = selected_rtc_register();
                rtc.at(reg) = static_cast<u8>(static_cast<unsigned>(value) & rtc_register_masks.at(reg));
                if (reg == rtc_s) {
                    rtc_cycles = 0;
                }
            }
        }
    }
    void tick() noexcept override {
        if ((rtc.at(rtc_dh) & mbc3_rtc::halt) != 0) {
            return;
        }
        if (++rtc_cycles >= timing::master_clock_hz) {
            rtc_cycles = 0;
            tick_second();
        }
    }
    void load_save(const std::filesystem::path& path) override {
        if (!info.battery) {
            return;
        }
        if (!save_exists(path)) {
            return;
        }
        const auto data = read_save_file(path, ram.size() + rtc.size() + sizeof(std::uint64_t));
        std::copy_n(data.begin(), ram.size(), ram.begin());
        std::copy_n(data.begin() + static_cast<std::ptrdiff_t>(ram.size()), rtc.size(),
                    rtc.begin());
        std::array<u8, sizeof(std::uint64_t)> timestamp{};
        std::copy_n(data.end() - static_cast<std::ptrdiff_t>(timestamp.size()), timestamp.size(),
                    timestamp.begin());
        std::uint64_t saved = 0;
        for (unsigned i = 0; i < timestamp.size(); ++i) {
            saved |= static_cast<std::uint64_t>(timestamp.at(i)) << (i * bits_per_byte);
        }
        const auto now = wall_seconds();
        if (now > saved) {
            advance_seconds(now - saved);
        }
        latched_rtc = rtc;
    }
    void save(const std::filesystem::path& path) const override {
        if (!info.battery) {
            return;
        }
        // Combine RAM, RTC, and timestamp into a single buffer for atomic save.
        std::vector<u8> buffer;
        buffer.reserve(ram.size() + rtc.size() + sizeof(std::uint64_t));
        if (!ram.empty()) {
            buffer.insert(buffer.end(), ram.begin(), ram.end());
        }
        buffer.insert(buffer.end(), rtc.begin(), rtc.end());
        const auto timestamp = wall_seconds();
        for (unsigned i = 0; i < sizeof(timestamp); ++i) {
            buffer.push_back(static_cast<u8>(timestamp >> (i * bits_per_byte)));
        }
        save_to_file(path, buffer);
    }
};

class mbc5 final : public banked_cartridge {
    unsigned rom_bank{1};
    u8 ram_bank{};
    bool ram_enabled{};
    bool rumble_enabled{};

  public:
    void serialize(state_io& io) override {
        banked_cartridge::serialize(io);
        io.value(rom_bank);
        io.value(ram_bank);
        io.value(ram_enabled);
        io.value(rumble_enabled);
    }
    using banked_cartridge::banked_cartridge;
    [[nodiscard]] unsigned current_rom_bank() const noexcept override {
        return rom_bank;
    }
    // Rumble cartridges use bit 3 of the RAM bank register for the motor.
    [[nodiscard]] bool has_rumble() const noexcept {
        return info.type >= cart_type::mbc5_rumble;
    }
    [[nodiscard]] unsigned ram_bank_mask() const noexcept {
        return has_rumble() ? mbc5_rumble_ram_bank_mask : mbc5_ram_bank_mask;
    }
    [[nodiscard]] unsigned current_ram_bank() const noexcept override {
        return ram_bank & ram_bank_mask();
    }
    [[nodiscard]] u8 read(const u16 address) const noexcept override {
        if (address < memory_map::rom_bankn_start) {
            return rom_byte(0, address);
        }
        if (address < memory_map::rom_end) {
            return rom_byte(rom_bank, address - memory_map::rom_bankn_start);
        }
        if (in_ext_ram(address) && ram_enabled) {
            return ram_byte(ext_ram_index(static_cast<unsigned>(ram_bank) & ram_bank_mask(), address));
        }
        return memory_map::open_bus;
    }
    void write(const u16 address, const u8 value) noexcept override {
        if (address < mbc::rom_bank) {
            {
                ram_enabled = enables_ram(value);
            }
        } else if (address < mbc5_rom_bank_high) {
            {
                rom_bank = (rom_bank & mbc5_rom_bank_bit8) | static_cast<unsigned>(value);
            }
        } else if (address < mbc::ram_bank) {
            {
                rom_bank = (rom_bank & mbc5_rom_bank_low_mask) | ((static_cast<unsigned>(value) & 1u) << bits_per_byte);
            }
        } else if (address < mbc::banking_mode) {
            if (has_rumble()) {
                rumble_enabled = (static_cast<unsigned>(value) & mbc5_rumble_motor) != 0;
                ram_bank = static_cast<unsigned>(value) & mbc5_rumble_ram_bank_mask;
            } else {
                {
                    ram_bank = static_cast<unsigned>(value) & mbc5_ram_bank_mask;
                }
            }
        } else if (in_ext_ram(address) && ram_enabled) {
            {
                set_ram_byte(ext_ram_index(ram_bank, address), value);
            }
        }
    }
};

std::unique_ptr<cartridge_t> make_cartridge(std::vector<u8> rom) {
    if (rom.size() < cart_header::end) {
        throw std::runtime_error("cartridge ROM is too small");
    }
    cartridge_t::header metadata;
    for (std::size_t i = cart_header::title; i < cart_header::title_end && rom.at(i); ++i) {
        metadata.title += static_cast<char>(rom.at(i));
    }
    metadata.type = rom.at(cart_header::cartridge_type);
    // cart_header::cgb_flag_compatible supports both DMG and CGB; only
    // cart_header::cgb_flag_only requires CGB hardware.
    metadata.cgb_only = rom.at(cart_header::cgb_flag) == cart_header::cgb_flag_only;
    metadata.rom_size = decode_rom_size(rom.at(cart_header::rom_size));
    metadata.ram_size = decode_ram_size(rom.at(cart_header::ram_size));
    u8 header_checksum = 0;
    for (std::size_t address = cart_header::checksum_start; address < cart_header::header_checksum; ++address) {
        header_checksum = static_cast<u8>(header_checksum - rom.at(address) - 1);
    }
    metadata.header_checksum_valid = header_checksum == rom.at(cart_header::header_checksum);
    // The global checksum is stored big-endian and excludes its own two bytes.
    const std::size_t global_checksum_low = cart_header::global_checksum + 1u;
    std::uint16_t global_checksum = 0;
    for (std::size_t address = 0; address < rom.size(); ++address) {
        if (address == cart_header::global_checksum || address == global_checksum_low) {
            continue;
        }
        global_checksum = static_cast<std::uint16_t>(global_checksum + rom.at(address));
    }
    metadata.global_checksum_valid =
        global_checksum ==
        static_cast<std::uint16_t>((static_cast<unsigned>(rom.at(cart_header::global_checksum)) << bits_per_byte) |
                                   static_cast<unsigned>(rom.at(global_checksum_low)));
    metadata.rom_size_valid = rom.size() >= metadata.rom_size;
    const auto* type = std::ranges::find(cartridge_types, metadata.type, &cartridge_type::code);
    if (type == cartridge_types.end()) {
        throw std::runtime_error("unsupported cartridge type");
    }
    if (type->kind == mapper::mbc2) {
        metadata.ram_size = mbc::mbc2_ram_size;
    }
    if (type->ram && metadata.ram_size == 0) {
        metadata.ram_size = memory_map::ext_ram_bank_size;
    }
    metadata.battery = type->battery;
    switch (type->kind) {
    case mapper::none:
        return std::make_unique<rom_only>(std::move(rom), metadata);
    case mapper::mbc1: {
        // An MBC1M multicart holds four 256 KiB games, each with its own
        // header: it is detected by the Nintendo logo repeating at the
        // start of the second and third game.
        bool multicart = false;
        if (rom.size() >= mbc1m_rom_size) {
            const auto same_logo = [&](const std::size_t base) {
                return std::equal(rom.begin() + cart_header::logo, rom.begin() + cart_header::logo_end,
                                  rom.begin() + static_cast<std::ptrdiff_t>(base + cart_header::logo));
            };
            multicart = same_logo(mbc1m_game_size) &&
                        (rom.size() < (2 * mbc1m_game_size) + cart_header::logo_end || same_logo(2 * mbc1m_game_size));
        }
        return std::make_unique<mbc1>(std::move(rom), metadata, multicart);
    }
    case mapper::mbc2:
        return std::make_unique<mbc2>(std::move(rom), metadata);
    case mapper::mbc3:
        return std::make_unique<mbc3>(std::move(rom), metadata);
    case mapper::mbc5:
        return std::make_unique<mbc5>(std::move(rom), metadata);
    }
    throw std::runtime_error("unsupported cartridge type");
}
} // namespace

void cartridge_t::load_save(const std::filesystem::path& /*path*/) {}
void cartridge_t::save(const std::filesystem::path& /*path*/) const {}

std::unique_ptr<cartridge_t> cartridge_t::from_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("unable to open cartridge ROM");
    }
    std::vector<u8> data((std::istreambuf_iterator<char>(input)), {});
    return from_bytes(std::move(data));
}

std::unique_ptr<cartridge_t> cartridge_t::from_bytes(std::vector<u8> rom) {
    return make_cartridge(std::move(rom));
}
} // namespace gb
