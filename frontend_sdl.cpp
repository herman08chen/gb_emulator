#include "frontend_sdl.h"

#include "implementation/emulator.h"

#include <SDL3/SDL.h>

#include <array>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <thread>

namespace gb {
namespace {

struct sdl_session {
    ~sdl_session() noexcept {
        SDL_Quit();
    }
    sdl_session() noexcept = default;
    sdl_session(const sdl_session&) = delete;
    sdl_session& operator=(const sdl_session&) = delete;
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

} // namespace

int run_sdl_frontend(emulator_t& emulator, const std::filesystem::path& save_path) {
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
    using audio_ptr = std::unique_ptr<SDL_AudioStream, decltype(&SDL_DestroyAudioStream)>;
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

    audio_ptr audio_stream{nullptr, SDL_DestroyAudioStream};
    if (SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        const SDL_AudioSpec audio_spec{SDL_AUDIO_S16, 2, 48'000};
        audio_stream.reset(SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &audio_spec,
                                                     nullptr, nullptr));
        if (audio_stream)
            SDL_ResumeAudioStreamDevice(audio_stream.get());
    }

    bool quit = false;
    std::array<std::uint32_t, static_cast<std::size_t>(ppu_t::width) * ppu_t::height> pixels{};
    SDL_Event event{};
    using frame_clock = std::chrono::steady_clock;
    constexpr auto frame_period = std::chrono::microseconds(16'742);
    auto next_frame = frame_clock::now();
    while (!quit && emulator.running()) {
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) {
                quit = true;
            } else if (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) {
                if (event.key.scancode == SDL_SCANCODE_ESCAPE && event.type == SDL_EVENT_KEY_DOWN) {
                    quit = true;
                } else if (!event.key.repeat) {
                    set_key(emulator, event.key.scancode, event.type == SDL_EVENT_KEY_DOWN);
                }
            }
        }

        emulator.run_frame();
        if (audio_stream) {
            const auto samples = emulator.bus().take_audio_samples();
            if (!samples.empty()) {
                const auto byte_count = samples.size() * sizeof(std::int16_t);
                SDL_PutAudioStreamData(audio_stream.get(), samples.data(),
                                       static_cast<int>(byte_count));
            }
        }
        next_frame += frame_period;
        std::this_thread::sleep_until(next_frame);
        const auto now = frame_clock::now();
        if (now - next_frame > frame_period)
            next_frame = now;
        const auto& frame = emulator.frame();
        for (std::size_t i = 0; i < pixels.size(); ++i) {
            constexpr std::array<std::uint32_t, 4> palette{0xFFFFFFFFu, 0xFFAAAAAAu, 0xFF555555u,
                                                           0xFF000000u};
            pixels[i] = palette[frame[i] & 3u];
        }
        if (!SDL_UpdateTexture(texture.get(), nullptr, pixels.data(),
                               static_cast<int>(ppu_t::width * sizeof(std::uint32_t)))) {
            throw std::runtime_error(std::string("SDL texture update failed: ") + SDL_GetError());
        }
        if (!SDL_RenderClear(renderer.get()) ||
            !SDL_RenderTexture(renderer.get(), texture.get(), nullptr, nullptr)) {
            throw std::runtime_error(std::string("SDL render failed: ") + SDL_GetError());
        }
        SDL_RenderPresent(renderer.get());
    }

    if (!save_path.empty())
        emulator.save(save_path);
    audio_stream.reset();
    texture.reset();
    renderer.reset();
    window.reset();
    return 0;
}
} // namespace gb
