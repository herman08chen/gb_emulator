#include "frontend_sdl.h"

#include "implementation/audio_output.h"
#include "implementation/debugger.h"
#include "implementation/debugger_ui.h"
#include "implementation/emulator.h"

#include <SDL3/SDL.h>

#include <array>
#include <chrono>
#include <iostream>
#include <limits>
#include <memory>
#include <print>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace gb {
namespace {

struct sdl_session {
    ~sdl_session() noexcept {
        SDL_Quit();
    }
    sdl_session() noexcept = default;
    sdl_session(const sdl_session&) = delete;
    sdl_session& operator=(const sdl_session&) = delete;
    sdl_session(sdl_session&&) = delete;
    sdl_session& operator=(sdl_session&&) = delete;
};

void set_key(emulator_t& emulator, const SDL_Scancode key, const bool pressed) noexcept {
    using button = memory_bus_t::button;
    switch (key) {
    case SDL_SCANCODE_RIGHT:
        emulator.bus().set_button(button::right, pressed);
        break;
    case SDL_SCANCODE_LEFT:
        emulator.bus().set_button(button::left, pressed);
        break;
    case SDL_SCANCODE_UP:
        emulator.bus().set_button(button::up, pressed);
        break;
    case SDL_SCANCODE_DOWN:
        emulator.bus().set_button(button::down, pressed);
        break;
    case SDL_SCANCODE_Z:
        emulator.bus().set_button(button::a, pressed);
        break;
    case SDL_SCANCODE_X:
        emulator.bus().set_button(button::b, pressed);
        break;
    case SDL_SCANCODE_BACKSPACE:
        emulator.bus().set_button(button::select, pressed);
        break;
    case SDL_SCANCODE_RETURN:
        emulator.bus().set_button(button::start, pressed);
        break;
    default:
        break;
    }
}

// Release every game button; used when the debugger takes over input.
void release_keys(emulator_t& emulator) noexcept {
    using button = memory_bus_t::button;
    for (const auto next : {
             button::right,
             button::left,
             button::up,
             button::down,
             button::a,
             button::b,
             button::select,
             button::start,
         }) {
        emulator.bus().set_button(next, false);
    }
}

std::string hex4(const unsigned value) {
    constexpr char digits[] = "0123456789ABCDEF";
    std::string out = {
        digits[(value >> 12u) & 0x0Fu],
        digits[(value >> 8u) & 0x0Fu],
        digits[(value >> 4u) & 0x0Fu],
        digits[static_cast<unsigned>(value) & 0x0Fu],
    };
    return out;
}

// Hex digit for debugger text input, or '\0'.
char hex_character(const SDL_Scancode key) noexcept {
    if (key >= SDL_SCANCODE_1 && key <= SDL_SCANCODE_9) {
        return static_cast<char>('1' + (key - SDL_SCANCODE_1));
    }
    if (key == SDL_SCANCODE_0) {
        return '0';
    }
    if (key >= SDL_SCANCODE_A && key <= SDL_SCANCODE_F) {
        return static_cast<char>('A' + (key - SDL_SCANCODE_A));
    }
    return '\0';
}

} // namespace

frontend_result_t run_sdl_frontend(emulator_t& emulator, const std::filesystem::path& save_path) {
    if (!SDL_SetAppMetadata("Game Boy Emulator", "0.1", "gb-emulator")) {
        throw std::runtime_error(SDL_GetError());
    }
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        throw std::runtime_error(
            std::string("SDL initialization failed: ") + SDL_GetError() +
            ". Run test ROMs with --headless N, or launch from a graphical desktop session.");
    }
    const sdl_session session{};
    using window_ptr = std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)>;
    using renderer_ptr = std::unique_ptr<SDL_Renderer, decltype(&SDL_DestroyRenderer)>;
    using texture_ptr = std::unique_ptr<SDL_Texture, decltype(&SDL_DestroyTexture)>;
    window_ptr window{SDL_CreateWindow("Game Boy Emulator", 640, 576, SDL_WINDOW_RESIZABLE),
                      SDL_DestroyWindow};
    renderer_ptr renderer{window ? SDL_CreateRenderer(window.get(), nullptr) : nullptr,
                          SDL_DestroyRenderer};
    texture_ptr texture{renderer ? SDL_CreateTexture(renderer.get(), SDL_PIXELFORMAT_RGBA8888,
                                                     SDL_TEXTUREACCESS_STREAMING, ppu_t::width,
                                                     ppu_t::height)
                                 : nullptr,
                        SDL_DestroyTexture};
    if (window == nullptr || renderer == nullptr || texture == nullptr) {
        const std::string error = SDL_GetError();
        throw std::runtime_error(std::string("SDL window setup failed: ") + error);
    }
    // Draw in 640x576 logical coordinates (the design size) for both the game
    // and the debugger text; content is stretched to the window like before.
    if (!SDL_SetRenderLogicalPresentation(renderer.get(), 640, 576,
                                          SDL_LOGICAL_PRESENTATION_STRETCH)) {
        throw std::runtime_error(std::string("SDL logical presentation failed: ") + SDL_GetError());
    }

    audio_output_t audio_output{std::make_unique<sdl_audio_backend_t>()};
    const auto audio_status = audio_output.initialize();
    if (!audio_status.audible()) {
        // The emulator keeps running without playback, so this is a
        // diagnostic and not a fatal error.
        std::println(stderr, "gb_emulator: {}", audio_status.describe());
    }

    debugger_t debugger(emulator);
    debugger_view_t view;

    bool quit = false;
    bool audio_failure_reported = false;
    std::array<std::uint32_t, static_cast<std::size_t>(ppu_t::width) * ppu_t::height> pixels{};
    SDL_Event event{};
    using frame_clock = std::chrono::steady_clock;
    constexpr auto frame_period = std::chrono::microseconds(16'742);
    auto next_frame = frame_clock::now();

    const auto handle_debug_key = [&](const SDL_Scancode key, const SDL_Keymod mod) {
        using kind = debugger_view_t::input_kind;
        const bool shift = (mod & SDL_KMOD_SHIFT) != 0;
        if (view.input() != kind::none) {
            // Hex address entry: digits and letters only.
            if (key == SDL_SCANCODE_ESCAPE) {
                view.cancel_input();
            } else if (key == SDL_SCANCODE_RETURN || key == SDL_SCANCODE_KP_ENTER) {
                view.confirm_input(debugger);
            } else if (key == SDL_SCANCODE_BACKSPACE) {
                view.backspace();
            } else if (const auto character = hex_character(key); character != '\0') {
                view.input_char(character);
            }
            return;
        }
        switch (key) {
        case SDL_SCANCODE_F1:
        case SDL_SCANCODE_GRAVE:
            view.toggle();
            if (view.visible()) {
                release_keys(emulator);
            }
            break;
        case SDL_SCANCODE_F5:
            debugger.resume();
            view.set_status("Running");
            break;
        case SDL_SCANCODE_F6:
            debugger.pause();
            view.set_status("Paused");
            break;
        case SDL_SCANCODE_F10:
            debugger.step();
            view.set_status("Stepped one instruction");
            break;
        case SDL_SCANCODE_F12:
            debugger.reset();
            view.set_status("Emulator reset");
            break;
        case SDL_SCANCODE_B:
            if (shift) {
                view.begin_input(kind::breakpoint_address);
            } else {
                const auto pc = debugger.cpu().pc;
                debugger.toggle_breakpoint(pc);
                view.set_status((debugger.has_breakpoint(pc) ? "Breakpoint at $"
                                                             : "Breakpoint removed from $") +
                                hex4(pc));
            }
            break;
        case SDL_SCANCODE_X:
            debugger.clear_breakpoints();
            view.set_status("All breakpoints cleared");
            break;
        case SDL_SCANCODE_G:
            view.begin_input(kind::memory_goto);
            break;
        case SDL_SCANCODE_UP:
            view.scroll_memory(-1);
            break;
        case SDL_SCANCODE_DOWN:
            view.scroll_memory(1);
            break;
        case SDL_SCANCODE_PAGEUP:
            view.scroll_memory(-16);
            break;
        case SDL_SCANCODE_PAGEDOWN:
            view.scroll_memory(16);
            break;
        case SDL_SCANCODE_ESCAPE:
            view.set_visible(false);
            release_keys(emulator);
            break;
        default:
            break;
        }
    };

    while (!quit && emulator.running()) {
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) {
                quit = true;
            } else if (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) {
                const auto key = event.key.scancode;
                if (event.type == SDL_EVENT_KEY_UP) {
                    set_key(emulator, key, false); // always forward releases
                } else if (event.key.repeat) {
                    // ignore auto-repeat
                } else if (view.visible()) {
                    handle_debug_key(key, event.key.mod);
                } else if (key == SDL_SCANCODE_ESCAPE) {
                    quit = true;
                } else {
                    set_key(emulator, key, true);
                }
            }
        }

        // Execution: nothing runs while paused. With breakpoints or an open
        // panel the debugger drives instruction-by-instruction execution;
        // otherwise emulation runs exactly as before.
        if (!debugger.paused()) {
            if (view.visible() || !debugger.breakpoints().empty()) {
                if (debugger.run_for(70224)) {
                    view.set_visible(true);
                    release_keys(emulator);
                    view.set_status("Breakpoint hit at $" + hex4(debugger.cpu().pc));
                }
            } else {
                emulator.run_frame();
            }
        }

        // The samples are drained every frame, also while no playback device is
        // available, so that the APU sample queue does not grow.
        const auto samples = emulator.bus().take_audio_samples();
        const auto status = audio_output.submit(samples);
        if (status.kind() == audio_status_kind::failed && !audio_failure_reported) {
            audio_failure_reported = true;
            std::println(stderr, "gb_emulator: {}", status.describe());
        }
        next_frame += frame_period;
        std::this_thread::sleep_until(next_frame);
        const auto now = frame_clock::now();
        if (now - next_frame > frame_period) {
            next_frame = now;
        }

        if (view.visible()) {
            const auto panel = view.compose(debugger);
            if (!SDL_SetRenderDrawColor(renderer.get(), 0, 0, 0, 255) ||
                !SDL_RenderClear(renderer.get())) {
                throw std::runtime_error(std::string("SDL render failed: ") + SDL_GetError());
            }
            for (std::size_t row = 0; row < debugger_view_t::rows; ++row) {
                const auto& line = panel.lines.at(row);
                if (line.empty()) {
                    continue;
                }
                const bool highlight = std::cmp_equal(row, panel.highlight_row);
                if (highlight) {
                    if (!SDL_SetRenderDrawColor(renderer.get(), 30, 60, 40, 255)) {
                        throw std::runtime_error(std::string("SDL render failed: ") +
                                                 SDL_GetError());
                    }
                    const SDL_FRect bar{0.0f, static_cast<float>(row * 8), 640.0f, 8.0f};
                    if (!SDL_RenderFillRect(renderer.get(), &bar)) {
                        throw std::runtime_error(std::string("SDL render failed: ") +
                                                 SDL_GetError());
                    }
                    if (!SDL_SetRenderDrawColor(renderer.get(), 140, 255, 140, 255)) {
                        throw std::runtime_error(std::string("SDL render failed: ") +
                                                 SDL_GetError());
                    }
                } else if (row == 0) {
                    if (!SDL_SetRenderDrawColor(renderer.get(), 160, 220, 255, 255)) {
                        throw std::runtime_error(std::string("SDL render failed: ") +
                                                 SDL_GetError());
                    }
                } else {
                    if (!SDL_SetRenderDrawColor(renderer.get(), 210, 210, 210, 255)) {
                        throw std::runtime_error(std::string("SDL render failed: ") +
                                                 SDL_GetError());
                    }
                }
                if (!SDL_RenderDebugText(renderer.get(), 0.0f, static_cast<float>(row * 8),
                                         line.c_str())) {
                    throw std::runtime_error(std::string("SDL text render failed: ") +
                                             SDL_GetError());
                }
            }
            SDL_RenderPresent(renderer.get());
        } else {
            const auto& frame = emulator.frame();
            for (std::size_t i = 0; i < pixels.size(); ++i) {
                constexpr std::array<std::uint32_t, 4> palette{
                    0xFFFFFFFFu,
                    0xFFAAAAAAu,
                    0xFF555555u,
                    0xFF000000u,
                };
                pixels.at(i) = palette.at(frame.at(i) & 3u);
            }
            if (!SDL_UpdateTexture(texture.get(), nullptr, pixels.data(),
                                   static_cast<int>(ppu_t::width * sizeof(std::uint32_t)))) {
                throw std::runtime_error(std::string("SDL texture update failed: ") +
                                         SDL_GetError());
            }
            if (!SDL_SetRenderDrawColor(renderer.get(), 0, 0, 0, 255) ||
                !SDL_RenderClear(renderer.get()) ||
                !SDL_RenderTexture(renderer.get(), texture.get(), nullptr, nullptr)) {
                throw std::runtime_error(std::string("SDL render failed: ") + SDL_GetError());
            }
            SDL_RenderPresent(renderer.get());
        }
    }

    if (!save_path.empty()) {
        emulator.save(save_path);
    }
    // The state is captured before the device is closed, so that the result
    // describes the session and not the shutdown.
    const audio_status_t session_audio = audio_output.status();
    audio_output.close();
    texture.reset();
    renderer.reset();
    window.reset();
    return frontend_result_t{0, session_audio};
}
} // namespace gb
