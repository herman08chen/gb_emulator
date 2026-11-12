#ifndef GB_EMULATOR_DEBUGGER_UI_H
#define GB_EMULATOR_DEBUGGER_UI_H

#include <array>
#include <cstdint>
#include <string>

namespace gb {
class debugger_t;

// The debugger panel: composes 80x72 character lines from live debugger
// state and keeps view state (visible flag, memory cursor, input prompt).
// Pure text - the SDL frontend renders the lines; compose() is unit-testable
// without SDL.
class debugger_view_t {
  public:
    static constexpr std::size_t rows = 72;
    static constexpr std::size_t columns = 80;

    enum class input_kind { none, memory_goto, breakpoint_address };

    struct panel {
        std::array<std::string, rows> lines{};
        int highlight_row{-1}; // row of the next instruction to execute
    };

    [[nodiscard]] bool visible() const noexcept {
        return visible_;
    }
    void set_visible(const bool visible) noexcept {
        visible_ = visible;
    }
    void toggle() noexcept {
        visible_ = !visible_;
    }

    [[nodiscard]] const std::string& status() const noexcept {
        return status_;
    }
    void set_status(std::string status) {
        status_ = std::move(status);
    }

    [[nodiscard]] std::uint16_t memory_address() const noexcept {
        return memory_address_;
    }
    void scroll_memory(int row_delta);

    [[nodiscard]] input_kind input() const noexcept {
        return input_kind_;
    }
    void begin_input(input_kind kind);
    void input_char(char character);
    void backspace();
    void cancel_input();
    // Apply a completed hex input. For breakpoint_address this adds a
    // breakpoint at the entered address; memory_goto only moves the cursor.
    void confirm_input(debugger_t& debugger);

    [[nodiscard]] panel compose(const debugger_t& debugger) const;

  private:
    bool visible_{};
    std::uint16_t memory_address_{};
    input_kind input_kind_{};
    std::string input_text_;
    std::string status_{"Debugger ready"};
};

} // namespace gb

#endif
