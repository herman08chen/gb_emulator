#ifndef GB_EMULATOR_SAVE_STATE_H
#define GB_EMULATOR_SAVE_STATE_H

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace gb {

// Save-state serializer. Every component implements
// `void serialize(state_io& io)` and passes each of its state members to the
// same calls in the same order; the one function then both writes and reads
// the state, so the two directions cannot drift apart.
//
// The format is a flat little-endian byte stream of the members (trivially
// copyable values are stored as their object representation, so a state is
// only valid for the build and host it was written by, like the save states
// of most emulators). Components separate their parts with `section()`
// markers, which turns a layout mismatch into an error instead of a garbled
// machine.
class state_io {
  public:
    using u8 = std::uint8_t;

    // A writer appends to an internal buffer.
    state_io() = default;
    // A reader consumes `data`, which must outlive the reader.
    explicit state_io(const std::span<const u8> data) noexcept : input_(data), loading_(true) {}

    [[nodiscard]] bool loading() const noexcept {
        return loading_;
    }
    [[nodiscard]] const std::vector<u8>& data() const noexcept {
        return output_;
    }
    [[nodiscard]] bool at_end() const noexcept {
        return position_ == input_.size();
    }

    // Any trivially copyable value: integers, enums, bools, std::array of
    // them and plain structs.
    template <typename T>
        requires std::is_trivially_copyable_v<T>
    void value(T& item) {
        raw(&item, sizeof(T));
    }

    // A byte vector whose size is part of the state. With `fixed_size` the
    // stored size must match the current one (cartridge RAM: the size comes
    // from the loaded ROM), otherwise the vector is resized.
    void bytes(std::vector<u8>& item, const bool fixed_size = false) {
        std::uint64_t size = item.size();
        value(size);
        if (loading_) {
            if (fixed_size && size != item.size()) {
                throw std::runtime_error("save state does not match the loaded cartridge (RAM size differs)");
            }
            if (size > input_.size() - position_) {
                throw std::runtime_error("save state is truncated");
            }
            item.resize(static_cast<std::size_t>(size));
        }
        raw(item.data(), item.size());
    }

    // A four-character marker that must appear at the same place on load.
    void section(const std::string_view tag) {
        std::array<char, 4> marker{};
        std::memcpy(marker.data(), tag.data(), std::min<std::size_t>(tag.size(), marker.size()));
        auto stored = marker;
        value(stored);
        if (loading_ && stored != marker) {
            throw std::runtime_error("save state is corrupt or from another version (expected section '" +
                                     std::string(tag) + "')");
        }
    }

  private:
    void raw(void* item, const std::size_t size) {
        if (size == 0) {
            return; // an empty vector's data() may be null; memcpy(nullptr, ..., 0) is undefined
        }
        if (loading_) {
            if (size > input_.size() - position_) {
                throw std::runtime_error("save state is truncated");
            }
            std::memcpy(item, std::span(input_).subspan(position_, size).data(), size);
            position_ += size;
        } else {
            const std::span bytes(static_cast<const u8*>(item), size);
            output_.insert(output_.end(), bytes.begin(), bytes.end());
        }
    }

    std::vector<u8> output_;
    std::span<const u8> input_;
    std::size_t position_{};
    bool loading_{};
};

} // namespace gb

#endif
