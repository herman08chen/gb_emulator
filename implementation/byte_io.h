#ifndef GB_EMULATOR_BYTE_IO_H
#define GB_EMULATOR_BYTE_IO_H

// Binary stream I/O for byte buffers. istream::read/ostream::write take
// char*, which would need a reinterpret_cast from std::uint8_t* (Core
// Guidelines Type.1); these helpers drive the stream buffer through
// streambuf iterators instead and report failures through the stream state.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ios>
#include <istream>
#include <iterator>
#include <ostream>
#include <span>
#include <vector>

namespace gb {
// Writes `data` to `output`. Sets badbit on `output` if the stream buffer
// rejects a byte.
inline void write_bytes(std::ostream& output, const std::span<const std::uint8_t> data) {
    if (!output) {
        return;
    }
    const auto result = std::ranges::transform(data, std::ostreambuf_iterator<char>(output),
                                               [](const std::uint8_t byte) { return static_cast<char>(byte); });
    if (result.out.failed()) {
        output.setstate(std::ios::badbit);
    }
}

// Reads exactly `size` bytes from `input`. If the stream ends first, the
// bytes read so far are returned and failbit and eofbit are set on `input`.
[[nodiscard]] inline std::vector<std::uint8_t> read_bytes(std::istream& input, const std::size_t size) {
    std::vector<std::uint8_t> data;
    if (!input) {
        return data;
    }
    data.reserve(size);
    std::istreambuf_iterator<char> it(input);
    const std::istreambuf_iterator<char> end;
    for (; data.size() < size && it != end; ++it) {
        data.push_back(static_cast<std::uint8_t>(*it));
    }
    if (data.size() < size) {
        input.setstate(std::ios::failbit | std::ios::eofbit);
    }
    return data;
}
} // namespace gb

#endif
