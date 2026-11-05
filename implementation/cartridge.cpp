#include "cartridge.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace gb {
namespace {

std::vector<std::uint8_t> read_save_file(const std::filesystem::path& path,
                                         const std::size_t expected_size) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error)
        throw std::runtime_error("unable to inspect cartridge save file: " + error.message());
    if (size != expected_size)
        throw std::runtime_error("cartridge save file has an unexpected size");
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("unable to open cartridge save file");
    std::vector<std::uint8_t> data(expected_size);
    input.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!input || input.peek() != std::char_traits<char>::eof())
        throw std::runtime_error("unable to read complete cartridge save file");
    return data;
}

bool save_exists(const std::filesystem::path& path) {
    std::error_code error;
    const bool exists = std::filesystem::exists(path, error);
    if (error)
        throw std::runtime_error("unable to inspect cartridge save path: " + error.message());
    return exists;
}

std::size_t decode_rom_size(const cartridge_t::u8 code) {
    if (code <= 8)
        return std::size_t{0x8000} << code;
    if (code == 0x52)
        return std::size_t{72} * 0x4000;
    if (code == 0x53)
        return std::size_t{80} * 0x4000;
    if (code == 0x54)
        return std::size_t{96} * 0x4000;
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

class banked_cartridge : public cartridge_t {
  public:
    std::vector<u8> rom;
    std::vector<u8> ram;
    header info;

    banked_cartridge(std::vector<u8> data, header metadata)
        : rom(std::move(data)), ram(metadata.ram_size), info(std::move(metadata)) {
        if (rom.size() < info.rom_size)
            rom.resize(info.rom_size, 0xFF);
    }

    [[nodiscard]] u8 rom_byte(const std::size_t bank, const u16 offset) const noexcept {
        const auto bank_count = rom.size() / 0x4000;
        if (bank_count == 0)
            return 0xFF;
        const auto index = (bank % bank_count) * 0x4000 + offset;
        return index < rom.size() ? rom[index] : 0xFF;
    }

    [[nodiscard]] u8 ram_byte(const std::size_t index) const noexcept {
        return index < ram.size() ? ram[index] : 0xFF;
    }

    void set_ram_byte(const std::size_t index, const u8 value) noexcept {
        if (index < ram.size())
            ram[index] = value;
    }

    [[nodiscard]] u8 debug_read_ram(const std::size_t offset) const noexcept override {
        return offset < ram.size() ? ram[offset] : 0xFF;
    }

  public:
    [[nodiscard]] const header& metadata() const noexcept override {
        return info;
    }
    void load_save(const std::filesystem::path& path) override {
        if (!info.battery || ram.empty())
            return;
        if (!save_exists(path))
            return;
        const auto data = read_save_file(path, ram.size());
        std::copy(data.begin(), data.end(), ram.begin());
    }
    void save(const std::filesystem::path& path) const override {
        if (!info.battery || ram.empty())
            return;
        const auto temporary = path.string() + ".tmp";
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output)
            throw std::runtime_error("unable to open cartridge save file");
        output.write(reinterpret_cast<const char*>(ram.data()),
                     static_cast<std::streamsize>(ram.size()));
        output.flush();
        if (!output)
            throw std::runtime_error("unable to write cartridge save file");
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
};

class rom_only final : public banked_cartridge {
  public:
    explicit rom_only(std::vector<u8> data, header metadata)
        : banked_cartridge(std::move(data), std::move(metadata)) {}
    [[nodiscard]] u8 read(const u16 address) const noexcept override {
        if (address < 0x4000)
            return rom_byte(0, address);
        if (address < 0x8000)
            return rom_byte(1, address - 0x4000);
        if (address >= 0xA000 && address < 0xC000)
            return ram_byte(address - 0xA000);
        return 0xFF;
    }
    void write(const u16 address, const u8 value) noexcept override {
        if (address >= 0xA000 && address < 0xC000)
            set_ram_byte(address - 0xA000, value);
    }
};

class mbc1 final : public banked_cartridge {
    u8 rom_bank{1};
    u8 bank_high{};
    bool ram_mode{};
    bool ram_enabled{};

  public:
    using banked_cartridge::banked_cartridge;
    [[nodiscard]] std::size_t selected_rom_bank(const bool lower) const noexcept {
        if (lower) {
            return ram_mode ? static_cast<std::size_t>(bank_high) << 5 : 0;
        }
        auto bank =
            static_cast<std::size_t>(rom_bank & 0x1F) | (static_cast<std::size_t>(bank_high) << 5);
        return (bank & 0x1F) == 0 ? bank + 1 : bank;
    }
    [[nodiscard]] u8 read(const u16 address) const noexcept override {
        if (address < 0x4000)
            return rom_byte(selected_rom_bank(true), address);
        if (address < 0x8000)
            return rom_byte(selected_rom_bank(false), address - 0x4000);
        if (address >= 0xA000 && address < 0xC000 && ram_enabled && !ram.empty()) {
            const auto bank_count = ram.size() / 0x2000;
            const auto bank = (ram_mode && bank_count > 0) ? (bank_high & 3) % bank_count : 0;
            return ram_byte(static_cast<std::size_t>(bank) * 0x2000 + address - 0xA000);
        }
        return 0xFF;
    }
    void write(const u16 address, const u8 value) noexcept override {
        if (address < 0x2000)
            ram_enabled = (value & 0x0F) == 0x0A;
        else if (address < 0x4000)
            rom_bank = value & 0x1F;
        else if (address < 0x6000)
            bank_high = value & 3;
        else if (address < 0x8000)
            ram_mode = (value & 1) != 0;
        else if (address >= 0xA000 && address < 0xC000 && ram_enabled && !ram.empty()) {
            const auto bank_count = ram.size() / 0x2000;
            const auto bank = (ram_mode && bank_count > 0) ? (bank_high & 3) % bank_count : 0;
            set_ram_byte(static_cast<std::size_t>(bank) * 0x2000 + address - 0xA000, value);
        }
    }
};

class mbc2 final : public banked_cartridge {
    u8 rom_bank{1};
    bool ram_enabled{};
    std::array<u8, 512> internal_ram_{};

  public:
    mbc2(std::vector<u8> data, header metadata)
        : banked_cartridge(std::move(data), std::move(metadata)) {}
    [[nodiscard]] u8 read(const u16 address) const noexcept override {
        if (address < 0x4000)
            return rom_byte(0, address);
        if (address < 0x8000)
            return rom_byte(rom_bank, address - 0x4000);
        if (address >= 0xA000 && address < 0xC000 && ram_enabled) {
            return static_cast<u8>(internal_ram_[(address - 0xA000) & 0x01FF] | 0xF0);
        }
        return 0xFF;
    }
    void write(const u16 address, const u8 value) noexcept override {
        if (address < 0x4000) {
            if ((address & 0x0100) == 0) {
                ram_enabled = (value & 0x0F) == 0x0A;
            } else {
                rom_bank = static_cast<u8>(value & 0x0F);
                if (rom_bank == 0)
                    rom_bank = 1;
            }
        } else if (address >= 0xA000 && address < 0xC000 && ram_enabled) {
            internal_ram_[(address - 0xA000) & 0x01FF] = static_cast<u8>(value & 0x0F);
        }
    }
    [[nodiscard]] u8 debug_read_ram(const std::size_t offset) const noexcept override {
        return offset < internal_ram_.size() ? internal_ram_[offset] : 0xFF;
    }
    void load_save(const std::filesystem::path& path) override {
        if (!info.battery)
            return;
        if (!save_exists(path))
            return;
        const auto data = read_save_file(path, internal_ram_.size());
        std::copy(data.begin(), data.end(), internal_ram_.begin());
    }
    void save(const std::filesystem::path& path) const override {
        if (!info.battery)
            return;
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        if (!output)
            throw std::runtime_error("unable to open cartridge save file");
        output.write(reinterpret_cast<const char*>(internal_ram_.data()),
                     static_cast<std::streamsize>(internal_ram_.size()));
        if (!output)
            throw std::runtime_error("unable to write cartridge save file");
    }
};

class mbc3 final : public banked_cartridge {
    u8 rom_bank{1};
    u8 ram_select{};
    bool ram_enabled{};
    std::array<u8, 5> rtc{};
    std::array<u8, 5> latched_rtc{};
    u8 latch_state{};
    bool latched{};
    std::uint64_t rtc_cycles{};

    static std::uint64_t wall_seconds() {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count());
    }

    void advance_seconds(const std::uint64_t seconds) noexcept {
        if ((rtc[4] & 0x40) != 0)
            return;
        for (std::uint64_t i = 0; i < seconds; ++i) {
            if (++rtc[0] < 60)
                continue;
            rtc[0] = 0;
            if (++rtc[1] < 60)
                continue;
            rtc[1] = 0;
            if (++rtc[2] < 24)
                continue;
            rtc[2] = 0;
            const unsigned days =
                static_cast<unsigned>(rtc[3]) | ((static_cast<unsigned>(rtc[4]) & 1u) << 8);
            const unsigned next_days = days + 1;
            rtc[3] = static_cast<u8>(next_days & 0xFF);
            if (next_days > 0x1FF)
                rtc[4] = static_cast<u8>((rtc[4] & 0x40) | 0x80);
            else
                rtc[4] = static_cast<u8>((rtc[4] & 0xC0) | ((next_days >> 8) & 1));
        }
    }

  public:
    using banked_cartridge::banked_cartridge;
    [[nodiscard]] u8 read(const u16 address) const noexcept override {
        if (address < 0x4000)
            return rom_byte(0, address);
        if (address < 0x8000)
            return rom_byte(rom_bank ? rom_bank : 1, address - 0x4000);
        if (address >= 0xA000 && address < 0xC000 && ram_enabled) {
            if (ram_select <= 3) {
                const auto bank_count = ram.size() / 0x2000;
                const auto bank = bank_count > 0 ? (ram_select % bank_count) : 0;
                return ram_byte(static_cast<std::size_t>(bank) * 0x2000 + address - 0xA000);
            }
            if (ram_select >= 0x08 && ram_select <= 0x0C) {
                return (latched ? latched_rtc : rtc)[ram_select - 0x08];
            }
        }
        return 0xFF;
    }
    void write(const u16 address, const u8 value) noexcept override {
        if (address < 0x2000)
            ram_enabled = (value & 0x0F) == 0x0A;
        else if (address < 0x4000)
            rom_bank = value & 0x7F;
        else if (address < 0x6000)
            ram_select = value;
        else if (address < 0x8000) {
            if (latch_state == 0 && value == 1) {
                latched_rtc = rtc;
                latched = true;
            }
            latch_state = value;
        } else if (address >= 0xA000 && address < 0xC000 && ram_enabled) {
            if (ram_select <= 3) {
                const auto bank_count = ram.size() / 0x2000;
                const auto bank = bank_count > 0 ? (ram_select % bank_count) : 0;
                set_ram_byte(static_cast<std::size_t>(bank) * 0x2000 + address - 0xA000,
                             value);
            } else if (ram_select >= 0x08 && ram_select <= 0x0C) {
                switch (ram_select) {
                case 0x08:
                    rtc[0] = static_cast<u8>(value % 60);
                    break;
                case 0x09:
                    rtc[1] = static_cast<u8>(value % 60);
                    break;
                case 0x0A:
                    rtc[2] = static_cast<u8>(value % 24);
                    break;
                case 0x0B:
                    rtc[3] = value;
                    break;
                case 0x0C:
                    rtc[4] = static_cast<u8>(value & 0xC1);
                    break;
                default:
                    break;
                }
            }
        }
    }
    void tick() noexcept override {
        if ((rtc[4] & 0x40) != 0)
            return;
        if (++rtc_cycles >= 4'194'304) {
            rtc_cycles = 0;
            advance_seconds(1);
        }
    }
    void load_save(const std::filesystem::path& path) override {
        if (!info.battery)
            return;
        if (!save_exists(path))
            return;
        const auto data = read_save_file(path, ram.size() + rtc.size() + sizeof(std::uint64_t));
        std::copy_n(data.begin(), ram.size(), ram.begin());
        std::copy_n(data.begin() + static_cast<std::ptrdiff_t>(ram.size()), rtc.size(),
                    rtc.begin());
        std::array<u8, sizeof(std::uint64_t)> timestamp{};
        std::copy_n(data.end() - static_cast<std::ptrdiff_t>(timestamp.size()), timestamp.size(),
                    timestamp.begin());
        std::uint64_t saved = 0;
        for (unsigned i = 0; i < timestamp.size(); ++i)
            saved |= static_cast<std::uint64_t>(timestamp[i]) << (i * 8);
        const auto now = wall_seconds();
        if (now > saved)
            advance_seconds(now - saved);
        latched_rtc = rtc;
    }
    void save(const std::filesystem::path& path) const override {
        if (!info.battery)
            return;
        const auto temporary = path.string() + ".tmp";
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output)
            throw std::runtime_error("unable to open cartridge save file");
        if (!ram.empty()) {
            output.write(reinterpret_cast<const char*>(ram.data()),
                         static_cast<std::streamsize>(ram.size()));
        }
        output.write(reinterpret_cast<const char*>(rtc.data()),
                     static_cast<std::streamsize>(rtc.size()));
        const auto timestamp = wall_seconds();
        for (unsigned i = 0; i < sizeof(timestamp); ++i) {
            const auto byte = static_cast<u8>(timestamp >> (i * 8));
            output.write(reinterpret_cast<const char*>(&byte), 1);
        }
        output.flush();
        if (!output)
            throw std::runtime_error("unable to write cartridge save file");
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
};

class mbc5 final : public banked_cartridge {
    unsigned rom_bank{1};
    u8 ram_bank{};
    bool ram_enabled{};
    bool rumble_enabled{};

  public:
    using banked_cartridge::banked_cartridge;
    [[nodiscard]] u8 read(const u16 address) const noexcept override {
        if (address < 0x4000)
            return rom_byte(0, address);
        if (address < 0x8000)
            return rom_byte(rom_bank, address - 0x4000);
        if (address >= 0xA000 && address < 0xC000 && ram_enabled)
            return ram_byte(static_cast<std::size_t>(ram_bank & (info.type >= 0x1C ? 0x07 : 0x0F)) *
                                0x2000 +
                            address - 0xA000);
        return 0xFF;
    }
    void write(const u16 address, const u8 value) noexcept override {
        if (address < 0x2000)
            ram_enabled = (value & 0x0F) == 0x0A;
        else if (address < 0x3000)
            rom_bank = (rom_bank & 0x100) | value;
        else if (address < 0x4000)
            rom_bank = (rom_bank & 0xFF) | ((value & 1) << 8);
        else if (address < 0x6000) {
            if (info.type >= 0x1C) {
                rumble_enabled = (value & 0x08) != 0;
                ram_bank = value & 0x07;
            } else
                ram_bank = value & 0x0F;
        } else if (address >= 0xA000 && address < 0xC000 && ram_enabled)
            set_ram_byte(static_cast<std::size_t>(ram_bank) * 0x2000 + address - 0xA000, value);
    }
};

std::unique_ptr<cartridge_t> make_cartridge(std::vector<cartridge_t::u8> rom) {
    if (rom.size() < 0x150)
        throw std::runtime_error("cartridge ROM is too small");
    cartridge_t::header metadata;
    for (std::size_t i = 0x134; i < 0x144 && rom[i]; ++i)
        metadata.title += static_cast<char>(rom[i]);
    metadata.type = rom[0x147];
    // 0x80 supports both DMG and CGB; only 0xC0 requires CGB hardware.
    metadata.cgb_only = rom[0x143] == 0xC0;
    metadata.rom_size = decode_rom_size(rom[0x148]);
    metadata.ram_size = decode_ram_size(rom[0x149]);
    cartridge_t::u8 header_checksum = 0;
    for (std::size_t address = 0x134; address <= 0x14C; ++address)
        header_checksum = static_cast<cartridge_t::u8>(header_checksum - rom[address] - 1);
    metadata.header_checksum_valid = header_checksum == rom[0x14D];
    std::uint16_t global_checksum = 0;
    for (std::size_t address = 0; address < rom.size(); ++address) {
        if (address == 0x14E || address == 0x14F)
            continue;
        global_checksum = static_cast<std::uint16_t>(global_checksum + rom[address]);
    }
    metadata.global_checksum_valid =
        global_checksum == static_cast<std::uint16_t>((rom[0x14E] << 8) | rom[0x14F]);
    metadata.rom_size_valid = rom.size() >= metadata.rom_size;
    if (metadata.type == 0x05 || metadata.type == 0x06)
        metadata.ram_size = 512;
    const bool type_has_ram = (metadata.type == 0x02 || metadata.type == 0x03 ||
                               metadata.type == 0x08 || metadata.type == 0x09 ||
                               metadata.type == 0x0C || metadata.type == 0x0D ||
                               metadata.type == 0x10 || metadata.type == 0x12 ||
                               metadata.type == 0x13 || metadata.type == 0x1A ||
                               metadata.type == 0x1B || metadata.type == 0x1D ||
                               metadata.type == 0x1E || metadata.type == 0xFF);
    if (type_has_ram && metadata.ram_size == 0)
        metadata.ram_size = 0x2000;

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
    case 0x03:
        return std::make_unique<mbc1>(std::move(rom), metadata);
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

void cartridge_t::load_save(const std::filesystem::path&) {}
void cartridge_t::save(const std::filesystem::path&) const {}

std::unique_ptr<cartridge_t> cartridge_t::from_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("unable to open cartridge ROM");
    std::vector<u8> data((std::istreambuf_iterator<char>(input)), {});
    return from_bytes(std::move(data));
}

std::unique_ptr<cartridge_t> cartridge_t::from_bytes(std::vector<u8> rom) {
    return make_cartridge(std::move(rom));
}
} // namespace gb
