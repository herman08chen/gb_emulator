#include "cartridge.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace gb {
namespace {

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
    std::vector<std::uint8_t> data(expected_size);
    input.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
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

std::size_t decode_rom_size(const cartridge_t::u8 code) {
    if (code <= 8) {
        return std::size_t{0x8000} << code;
    }
    if (code == 0x52) {
        return std::size_t{72} * 0x4000;
    }
    if (code == 0x53) {
        return std::size_t{80} * 0x4000;
    }
    if (code == 0x54) {
        return std::size_t{96} * 0x4000;
    }
    throw std::runtime_error("unsupported cartridge ROM size code");
}

std::size_t decode_ram_size(const cartridge_t::u8 code) {
    switch (code) {
    case 0x00:
        return 0;
    case 0x01:
        return 0x800;
    case 0x02:
        return 0x2000;
    case 0x03:
        return 0x8000;
    case 0x04:
        return 0x20000;
    case 0x05:
        return 0x10000;
    default:
        throw std::runtime_error("unsupported cartridge RAM size code");
    }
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
            rom.resize(info.rom_size, 0xFF);
        }
    }

    [[nodiscard]] u8 rom_byte(const std::size_t bank, const u16 offset) const noexcept {
        const auto bank_count = rom.size() / 0x4000;
        if (bank_count == 0) {
            return 0xFF;
        }
        const auto index = ((bank % bank_count) * 0x4000) + offset;
        return index < rom.size() ? rom.at(index) : 0xFF;
    }

    [[nodiscard]] u8 ram_byte(const std::size_t index) const noexcept {
        return index < ram.size() ? ram.at(index) : 0xFF;
    }

    void set_ram_byte(const std::size_t index, const u8 value) noexcept {
        if (index < ram.size()) {
            ram.at(index) = value;
        }
    }

    [[nodiscard]] u8 debug_read_ram(const std::size_t offset) const noexcept override {
        return offset < ram.size() ? ram.at(offset) : 0xFF;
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
    output.write(reinterpret_cast<const char*>(data.data()),
                 static_cast<std::streamsize>(data.size()));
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
        if (address < 0x4000) {
            return rom_byte(0, address);
        }
        if (address < 0x8000) {
            return rom_byte(1, address - 0x4000);
        }
        if (address >= 0xA000 && address < 0xC000) {
            return ram_byte(address - 0xA000);
        }
        return 0xFF;
    }
    void write(const u16 address, const u8 value) noexcept override {
        if (address >= 0xA000 && address < 0xC000) {
            set_ram_byte(address - 0xA000, value);
        }
    }
};

class mbc1 final : public banked_cartridge {
    u8 rom_bank_{1};
    u8 bank_high_{};
    bool cgb_mode_ = false;
    bool ram_mode_{};
    bool ram_enabled_{};
    bool multicart_{};
    bool mbc1m_upper_bank0_{};

  public:
    void serialize(state_io& io) override {
        banked_cartridge::serialize(io);
        io.value(rom_bank_);
        io.value(bank_high_);
        io.value(cgb_mode_);
        io.value(ram_mode_);
        io.value(ram_enabled_);
        io.value(multicart_);
        io.value(mbc1m_upper_bank0_);
    }
    mbc1(std::vector<u8> data, header metadata, const bool multicart = false, const bool cgb_mode = false)
        : banked_cartridge(std::move(data), std::move(metadata)), cgb_mode_(cgb_mode), multicart_(multicart) {}
    [[nodiscard]] std::size_t selected_rom_bank(const bool lower) const noexcept {
        // CGB ROM banking at $4000-$7FFF (conditional on cgb_mode_)
        if (cgb_mode_) {
            // CGB mode: use bank number from write to $FF00-$FFFF
            // For CGB, bank 0 maps to $6000-$7FFF window, banks 1-$N map to $4000-$5FFF
            // For simplicity, use rom_bank_ with CGB windowing
            if (lower) {
                return static_cast<std::size_t>(rom_bank_ & 0x0Fu);
            }
            auto bank = static_cast<std::size_t>(rom_bank_ & 0x1Fu) |
                        (static_cast<std::size_t>(bank_high_) << 5u);
            if ((bank & 0x1Fu) == 0) {
                ++bank;
            }
            return bank;
        }
        // DMG mode - original logic
        if (multicart_) {
            // MBC1M: 2-bit outer bank (4000-5FFF) selects a 256KB region; 4-bit inner
            // bank (2000-3FFF, bits 0-3) selects a 16KB bank within that region.
            // Banking mode affects 0000-3FFF like MBC1 (mode 0: bank 0, mode 1:
            // region base). Mooneye multicart_rom_8Mb shows bit 4 of the 2000-3FFF
            // write disables the 4000-7FFF inner-bank-zero quirk for MBC1M, allowing
            // bank 0 within the selected region.
            const auto region = static_cast<std::size_t>(bank_high_ & 0x03u) << 4u;
            if (lower) {
                return ram_mode_ ? region : 0;
            }
            auto bank = region | static_cast<std::size_t>(rom_bank_ & 0x0Fu);
            if ((bank & 0x0Fu) == 0 && !mbc1m_upper_bank0_) {
                ++bank;
            }
            return bank;
        }
        if (lower) {
            return ram_mode_ ? static_cast<std::size_t>(bank_high_) << 5u : 0;
        }
        auto bank = static_cast<std::size_t>(rom_bank_ & 0x1Fu) |
                    (static_cast<std::size_t>(bank_high_) << 5u);
        if ((bank & 0x1Fu) == 0) {
            ++bank;
        }
        return bank;
    }
    [[nodiscard]] unsigned current_rom_bank() const noexcept override {
        return static_cast<unsigned>(selected_rom_bank(false));
    }
    [[nodiscard]] unsigned current_ram_bank() const noexcept override {
        const auto bank_count = ram.size() / 0x2000;
        if (!ram_mode_ || bank_count == 0) {
            return 0;
        }
        return static_cast<unsigned>((bank_high_ & 0x03u) % bank_count);
    }
    [[nodiscard]] u8 read(const u16 address) const noexcept override {

        if (address < 0x4000) {
            return rom_byte(selected_rom_bank(true), address);
        }
        if (address < 0x8000) {
            return rom_byte(selected_rom_bank(false), address - 0x4000);
        }
        if (address >= 0xA000 && address < 0xC000 && ram_enabled_ && !ram.empty()) {
            const auto bank_count = ram.size() / 0x2000;
            const auto bank = (ram_mode_ && bank_count > 0) ? (bank_high_ & 0x03u) % bank_count : 0;
            return ram_byte((static_cast<std::size_t>(bank) * 0x2000) + address - 0xA000);
        }
        return 0xFF;
    }
    void write(const u16 address, const u8 value) noexcept override {
        if (address < 0x2000) {
            ram_enabled_ = (static_cast<unsigned>(value) & 0x0Fu) == 0x0A;
        } else if (address < 0x4000) {
            rom_bank_ = multicart_ ? static_cast<u8>(static_cast<unsigned>(value) & 0x0Fu)
                                   : static_cast<u8>(static_cast<unsigned>(value) & 0x1Fu);
            mbc1m_upper_bank0_ = (static_cast<unsigned>(value) & 0x10u) != 0;
            // Zero-quirk is applied at read time so MBC1M can optionally allow bank 0.
        } else if (address < 0x6000) {
            bank_high_ = static_cast<u8>(static_cast<unsigned>(value) & 0x03u);
        } else if (address < 0x8000) {
            ram_mode_ = (static_cast<unsigned>(value) & 0x01u) != 0;
        } else if (address >= 0xA000 && address < 0xC000 && ram_enabled_ && !ram.empty()) {
            const auto bank_count = ram.size() / 0x2000;
            const auto bank = (ram_mode_ && bank_count > 0) ? (bank_high_ & 0x03u) % bank_count : 0;
            set_ram_byte((static_cast<std::size_t>(bank) * 0x2000) + address - 0xA000, value);
        }
    }
};

class mbc2 final : public banked_cartridge {
    u8 rom_bank{1};
    bool ram_enabled{};
    std::array<u8, 512> internal_ram_{};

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
        if (address < 0x4000) {
            return rom_byte(0, address);
        }
        if (address < 0x8000) {
            return rom_byte(rom_bank, address - 0x4000);
        }
        if (address >= 0xA000 && address < 0xC000 && ram_enabled) {
            return static_cast<u8>(
                (static_cast<unsigned>(internal_ram_.at((address - 0xA000u) & 0x01FFu)) | 0xF0u));
        }
        return 0xFF;
    }
    void write(const u16 address, const u8 value) noexcept override {
        if (address < 0x4000) {
            if ((static_cast<unsigned>(address) & 0x0100u) == 0) {
                ram_enabled = (static_cast<unsigned>(value) & 0x0Fu) == 0x0A;
            } else {
                rom_bank = static_cast<u8>(static_cast<unsigned>(value) & 0x0Fu);
                if (rom_bank == 0) {
                    rom_bank = 1;
                }
            }
        } else if (address >= 0xA000 && address < 0xC000 && ram_enabled) {
            internal_ram_.at((address - 0xA000u) & 0x01FFu) =
                static_cast<u8>(static_cast<unsigned>(value) & 0x0Fu);
        }
    }
    [[nodiscard]] u8 debug_read_ram(const std::size_t offset) const noexcept override {
        return offset < internal_ram_.size() ? internal_ram_.at(offset) : 0xFF;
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
    std::array<u8, 5> rtc{};
    std::array<u8, 5> latched_rtc{};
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
        auto& seconds = rtc.at(0);
        auto& minutes = rtc.at(1);
        auto& hours = rtc.at(2);
        if (seconds != 59) {
            seconds = static_cast<u8>((seconds + 1u) & 0x3Fu);
            return;
        }
        seconds = 0;
        if (minutes != 59) {
            minutes = static_cast<u8>((minutes + 1u) & 0x3Fu);
            return;
        }
        minutes = 0;
        if (hours != 23) {
            hours = static_cast<u8>((hours + 1u) & 0x1Fu);
            return;
        }
        hours = 0;
        unsigned days = static_cast<unsigned>(rtc.at(3)) | ((static_cast<unsigned>(rtc.at(4)) & 1u) << 8u);
        days = (days + 1u) & 0x1FFu;
        rtc.at(3) = static_cast<u8>(days & 0xFFu);
        unsigned high = (static_cast<unsigned>(rtc.at(4)) & 0xFEu) | (days >> 8u);
        if (days == 0) {
            high |= 0x80u; // day counter carry
        }
        rtc.at(4) = static_cast<u8>(high);
    }

    // Advances a running RTC by whole seconds (catch-up after loading a
    // battery save). Out-of-range registers are stepped one second at a time
    // until they are back in range (at most about 32 hours of steps); after
    // that the result is computed directly.
    void advance_seconds(std::uint64_t seconds) noexcept {
        if ((rtc.at(4) & 0x40u) != 0) {
            return;
        }
        while (seconds != 0 && (rtc.at(0) > 59 || rtc.at(1) > 59 || rtc.at(2) > 23)) {
            tick_second();
            --seconds;
        }
        const unsigned days =
            static_cast<unsigned>(rtc.at(3)) | ((static_cast<unsigned>(rtc.at(4)) & 1u) << 8u);
        const unsigned seconds_today = static_cast<unsigned>(rtc.at(0)) +
                                       (static_cast<unsigned>(rtc.at(1)) * 60u) +
                                       (static_cast<unsigned>(rtc.at(2)) * 3600u);
        const std::uint64_t total = seconds_today + seconds;
        const std::uint64_t next_days = days + (total / 86'400u);
        const auto next_seconds = static_cast<unsigned>(total % 86'400u);
        rtc.at(0) = static_cast<u8>(next_seconds % 60);
        rtc.at(1) = static_cast<u8>((next_seconds / 60) % 60);
        rtc.at(2) = static_cast<u8>(next_seconds / 3600);
        rtc.at(3) = static_cast<u8>(next_days & 0xFFu);
        unsigned high = (static_cast<unsigned>(rtc.at(4)) & 0xC0u) | ((next_days >> 8u) & 1u);
        if (next_days > 0x1FF) {
            high |= 0x80u;
        }
        rtc.at(4) = static_cast<u8>(high);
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
        if (ram_select > 3) {
            return ram_select; // an RTC register is mapped instead of RAM
        }
        const auto bank_count = ram.size() / 0x2000;
        return bank_count > 0 ? static_cast<unsigned>(ram_select % bank_count) : 0;
    }
    [[nodiscard]] u8 read(const u16 address) const noexcept override {
        if (address < 0x4000) {
            return rom_byte(0, address);
        }
        if (address < 0x8000) {
            return rom_byte(rom_bank ? rom_bank : 1, address - 0x4000);
        }
        if (address >= 0xA000 && address < 0xC000 && ram_enabled) {
            if (ram_select <= 3) {
                const auto bank_count = ram.size() / 0x2000;
                const auto bank = bank_count > 0 ? (ram_select % bank_count) : 0;
                return ram_byte((static_cast<std::size_t>(bank) * 0x2000) + address - 0xA000);
            }
            if (ram_select >= 0x08 && ram_select <= 0x0C) {
                // Reads always see the latched copy (Mealybug mbc3_rtc:
                // a written value is not readable until the next latch).
                return latched_rtc.at(ram_select - 0x08);
            }
        }
        return 0xFF;
    }
    void write(const u16 address, const u8 value) noexcept override {
        if (address < 0x2000) {
            {
                ram_enabled = (static_cast<unsigned>(value) & 0x0Fu) == 0x0A;
            }
        } else if (address < 0x4000) {
            {
                rom_bank = static_cast<unsigned>(value) & 0x7Fu;
            }
        } else if (address < 0x6000) {
            {
                ram_select = value;
            }
        } else if (address < 0x8000) {
            if (latch_state == 0 && value == 1) {
                latched_rtc = rtc;
            }
            latch_state = value;
        } else if (address >= 0xA000 && address < 0xC000 && ram_enabled) {
            if (ram_select <= 3) {
                const auto bank_count = ram.size() / 0x2000;
                const auto bank = bank_count > 0 ? (ram_select % bank_count) : 0;
                set_ram_byte((static_cast<std::size_t>(bank) * 0x2000) + address - 0xA000, value);
            } else if (ram_select >= 0x08 && ram_select <= 0x0C) {
                // The registers keep only their implemented bits; values out
                // of the normal range are stored as written (see
                // tick_second()). Writing the seconds also restarts the
                // sub-second divider.
                switch (ram_select) {
                case 0x08:
                    rtc.at(0) = static_cast<u8>(static_cast<unsigned>(value) & 0x3Fu);
                    rtc_cycles = 0;
                    break;
                case 0x09:
                    rtc.at(1) = static_cast<u8>(static_cast<unsigned>(value) & 0x3Fu);
                    break;
                case 0x0A:
                    rtc.at(2) = static_cast<u8>(static_cast<unsigned>(value) & 0x1Fu);
                    break;
                case 0x0B:
                    rtc.at(3) = value;
                    break;
                case 0x0C:
                    rtc.at(4) = static_cast<u8>(static_cast<unsigned>(value) & 0xC1u);
                    break;
                default:
                    break;
                }
            }
        }
    }
    void tick() noexcept override {
        if ((rtc.at(4) & 0x40u) != 0) {
            return;
        }
        if (++rtc_cycles >= 4'194'304) {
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
            saved |= static_cast<std::uint64_t>(timestamp.at(i)) << (i * 8);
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
            buffer.push_back(static_cast<u8>(timestamp >> (i * 8)));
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
    [[nodiscard]] unsigned current_ram_bank() const noexcept override {
        return ram_bank & (info.type >= 0x1C ? 0x07u : 0x0Fu);
    }
    [[nodiscard]] u8 read(const u16 address) const noexcept override {
        if (address < 0x4000) {
            return rom_byte(0, address);
        }
        if (address < 0x8000) {
            return rom_byte(rom_bank, address - 0x4000);
        }
        if (address >= 0xA000 && address < 0xC000 && ram_enabled) {
            return ram_byte(
                (static_cast<std::size_t>(static_cast<unsigned>(ram_bank) &
                                          (info.type >= 0x1C ? 0x07u : 0x0Fu)) *
                 0x2000) +
                address - 0xA000);
        }
        return 0xFF;
    }
    void write(const u16 address, const u8 value) noexcept override {
        if (address < 0x2000) {
            {
                ram_enabled = (static_cast<unsigned>(value) & 0x0Fu) == 0x0A;
            }
        } else if (address < 0x3000) {
            {
                rom_bank = (rom_bank & 0x100u) | static_cast<unsigned>(value);
            }
        } else if (address < 0x4000) {
            {
                rom_bank = (rom_bank & 0xFFu) | ((static_cast<unsigned>(value) & 1u) << 8u);
            }
        } else if (address < 0x6000) {
            if (info.type >= 0x1C) {
                rumble_enabled = (static_cast<unsigned>(value) & 0x08u) != 0;
                ram_bank = static_cast<unsigned>(value) & 0x07u;
            } else {
                {
                    ram_bank = static_cast<unsigned>(value) & 0x0Fu;
                }
            }
        } else if (address >= 0xA000 && address < 0xC000 && ram_enabled) {
            {
                set_ram_byte((static_cast<std::size_t>(ram_bank) * 0x2000) + address - 0xA000,
                             value);
            }
        }
    }
};

std::unique_ptr<cartridge_t> make_cartridge(std::vector<cartridge_t::u8> rom) {
    if (rom.size() < 0x150) {
        throw std::runtime_error("cartridge ROM is too small");
    }
    cartridge_t::header metadata;
    for (std::size_t i = 0x134; i < 0x144 && rom.at(i); ++i) {
        metadata.title += static_cast<char>(rom.at(i));
    }
    metadata.type = rom.at(0x147);
    // 0x80 supports both DMG and CGB; only 0xC0 requires CGB hardware.
    metadata.cgb_only = rom.at(0x143) == 0xC0;
    metadata.rom_size = decode_rom_size(rom.at(0x148));
    metadata.ram_size = decode_ram_size(rom.at(0x149));
    cartridge_t::u8 header_checksum = 0;
    for (std::size_t address = 0x134; address <= 0x14C; ++address) {
        header_checksum = static_cast<cartridge_t::u8>(header_checksum - rom.at(address) - 1);
    }
    metadata.header_checksum_valid = header_checksum == rom.at(0x14D);
    std::uint16_t global_checksum = 0;
    for (std::size_t address = 0; address < rom.size(); ++address) {
        if (address == 0x14E || address == 0x14F) {
            continue;
        }
        global_checksum = static_cast<std::uint16_t>(global_checksum + rom.at(address));
    }
    metadata.global_checksum_valid =
        global_checksum == static_cast<std::uint16_t>((static_cast<unsigned>(rom.at(0x14E)) << 8u) |
                                                      static_cast<unsigned>(rom.at(0x14F)));
    metadata.rom_size_valid = rom.size() >= metadata.rom_size;
    if (metadata.type == 0x05 || metadata.type == 0x06) {
        metadata.ram_size = 512;
    }
    const bool type_has_ram =
        (metadata.type == 0x02 || metadata.type == 0x03 || metadata.type == 0x08 ||
         metadata.type == 0x09 || metadata.type == 0x0C || metadata.type == 0x0D ||
         metadata.type == 0x10 || metadata.type == 0x12 || metadata.type == 0x13 ||
         metadata.type == 0x1A || metadata.type == 0x1B || metadata.type == 0x1D ||
         metadata.type == 0x1E || metadata.type == 0xFF);
    if (type_has_ram && metadata.ram_size == 0) {
        metadata.ram_size = 0x2000;
    }

    metadata.battery = metadata.type == 0x03 || metadata.type == 0x06 || metadata.type == 0x09 ||
                       metadata.type == 0x0D || metadata.type == 0x0F || metadata.type == 0x10 ||
                       metadata.type == 0x13 || metadata.type == 0x1B || metadata.type == 0x1E;
    switch (metadata.type) {
    case 0x00:
    case 0x08:
    case 0x09:
        return std::make_unique<rom_only>(std::move(rom), metadata);
    case 0x01:
    case 0x02:
    case 0x03: {
        bool multicart = false;
        if (rom.size() >= 0x100000 && rom.size() >= 0x40134) {
            const auto same_logo = [&](const std::size_t base) {
                return std::equal(rom.begin() + 0x0104, rom.begin() + 0x0134,
                                  rom.begin() + static_cast<std::ptrdiff_t>(base + 0x0104));
            };
            multicart = same_logo(0x40000) && (rom.size() < 0x80134 || same_logo(0x80000));
        }
        return std::make_unique<mbc1>(std::move(rom), metadata, multicart);
    }
    case 0x05:
    case 0x06:
        return std::make_unique<mbc2>(std::move(rom), metadata);
    case 0x0F:
    case 0x10:
    case 0x11:
    case 0x12:
    case 0x13:
        return std::make_unique<mbc3>(std::move(rom), metadata);
    case 0x19:
    case 0x1A:
    case 0x1B:
    case 0x1C:
    case 0x1D:
    case 0x1E:
        return std::make_unique<mbc5>(std::move(rom), metadata);
    default:
        throw std::runtime_error("unsupported cartridge type");
    }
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
