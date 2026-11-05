#ifndef GB_EMULATOR_DEBUGGER_H
#define GB_EMULATOR_DEBUGGER_H

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_set>

namespace gb {
class emulator_t;

class debugger_t {
  public:
    explicit debugger_t(emulator_t& emulator, std::size_t history_limit = 1024);
    void add_breakpoint(std::uint16_t address);
    void remove_breakpoint(std::uint16_t address);
    [[nodiscard]] bool breakpoint(std::uint16_t address) const;
    [[nodiscard]] bool stopped() const noexcept {
        return stopped_;
    }
    void continue_run(std::uint64_t cycles);
    void step();
    [[nodiscard]] const std::deque<std::string>& history() const noexcept {
        return history_;
    }
    [[nodiscard]] std::string registers() const;
    [[nodiscard]] std::string disassemble(std::uint16_t address) const;

  private:
    emulator_t& emulator_;
    std::size_t history_limit_;
    std::unordered_set<std::uint16_t> breakpoints_;
    std::deque<std::string> history_;
    bool stopped_{};

    void record();
};
} // namespace gb

#endif
