#ifndef GB_EMULATOR_FRONTEND_SDL_H
#define GB_EMULATOR_FRONTEND_SDL_H

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>

#include <SDL3/SDL.h>

#include "implementation/audio_output.h"

namespace gb {
class emulator_t;

// The outcome of an SDL frontend session.
struct frontend_result_t {
    // The process exit code of the session.
    int exit_code{0};
    // The final state of the host audio output. The frontend reports the
    // failures it encounters while it runs, this is the resulting state.
    audio_status_t audio{};
};

// The SDL implementation of the host audio backend. The stream is owned by
// the backend, so an invalid handle is never handed to SDL.
class sdl_audio_backend_t final : public audio_backend_t {
  public:
    bool open(std::string& error) override {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            error = SDL_GetError();
            return false;
        }
        const SDL_AudioSpec spec{SDL_AUDIO_S16, 2, 48'000};
        stream_.reset(SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr,
                                                nullptr));
        if (!stream_) {
            error = SDL_GetError();
            return false;
        }
        return true;
    }

    bool resume(std::string& error) override {
        if (!SDL_ResumeAudioStreamDevice(stream_.get())) {
            error = SDL_GetError();
            return false;
        }
        return true;
    }

    bool queue(const std::int16_t* samples, const std::size_t count, std::string& error) override {
        const auto byte_count = count * sizeof(std::int16_t);
        if (byte_count > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
            !SDL_PutAudioStreamData(stream_.get(), samples, static_cast<int>(byte_count))) {
            error = SDL_GetError();
            return false;
        }
        return true;
    }

    void close() noexcept override {
        stream_.reset();
    }

  private:
    using audio_ptr = std::unique_ptr<SDL_AudioStream, decltype(&SDL_DestroyAudioStream)>;
    audio_ptr stream_{nullptr, SDL_DestroyAudioStream};
};

// What the SDL frontend starts with. `rom` is empty when no ROM was given
// (the window then waits for one to be opened); `save` is the battery save
// file (default: the ROM path with a .sav extension).
struct frontend_options_t {
    std::filesystem::path rom;
    std::filesystem::path save;
    bool boot_rom_loaded{};
};

// The windowed frontend: the LCD, a layered menu bar that stays completely
// hidden until Alt (on its own) or F9 opens it
// (File: open ROM, boot ROM, screenshot, quit; Emulation: pause, reset,
// speed, console model, mute; State: save/load with four slots; Debug:
// debugger panel, VRAM viewer, step, clear breakpoints) and keyboard input.
[[nodiscard]] frontend_result_t run_sdl_frontend(emulator_t& emulator, frontend_options_t options);
} // namespace gb

#endif
