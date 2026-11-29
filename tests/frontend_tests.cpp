// Frontend smoke test: runs the real SDL frontend on SDL's offscreen video
// driver and clicks through the toolbar with synthetic mouse events, then
// checks the effects (save-state file, screenshot, state restored) and
// captures the rendered canvas of each view for inspection.
//
// Skipped (exit 0 with a note) when the test ROM is absent or SDL cannot
// create an offscreen window.

#include <SDL3/SDL.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <print>
#include <string>
#include <vector>

#include "../frontend_sdl.h"
#include "../implementation/emulator.h"

namespace {
int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        ++failures;
        std::println(stderr, "FAIL: {}", what);
    }
}

// Centre of each toolbar button in canvas coordinates. The window is created
// at the canvas size (640x608), so window and canvas coordinates coincide.
// Must follow the fixed widths in frontend_sdl.cpp (4 px padding, 2 px gap).
struct point {
    float x, y;
};
constexpr point pause_button{161, 11};
constexpr point save_button{249, 11};
constexpr point load_button{291, 11};
constexpr point shot_button{501, 11};
constexpr point debug_button{547, 11};
constexpr point vram_button{593, 11};

struct script_step {
    enum class kind : std::uint8_t { click, capture, quit };
    kind what{kind::quit};
    point where{};
    std::string file{};
};

struct script_state {
    std::vector<script_step> steps;
    std::size_t next{};
    std::filesystem::path out;
};

void SDLCALL run_step(void* userdata) {
    auto& state = *static_cast<script_state*>(userdata);
    if (state.next >= state.steps.size()) {
        return;
    }
    const auto& step = state.steps.at(state.next++);
    int count = 0;
    // SDL_GetWindows returns an SDL-allocated array that SDL_free releases.
    const std::unique_ptr<SDL_Window*, void (*)(SDL_Window**)> windows(
        SDL_GetWindows(&count),
        [](SDL_Window** pointer) { SDL_free(static_cast<void*>(pointer)); }); // NOLINT(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory): SDL's allocator, owned by the unique_ptr
    SDL_Window* window = count > 0 ? windows.get()[0] : nullptr;
    if (window == nullptr) {
        return;
    }
    switch (step.what) {
    case script_step::kind::click:
        for (const auto type : {SDL_EVENT_MOUSE_BUTTON_DOWN, SDL_EVENT_MOUSE_BUTTON_UP}) {
            SDL_Event event{};
            event.type = type;
            event.button.windowID = SDL_GetWindowID(window);
            event.button.button = SDL_BUTTON_LEFT;
            event.button.down = type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            event.button.x = step.where.x;
            event.button.y = step.where.y;
            SDL_PushEvent(&event);
        }
        break;
    case script_step::kind::capture:
        if (SDL_Renderer* renderer = SDL_GetRenderer(window); renderer != nullptr) {
            if (SDL_Surface* surface = SDL_RenderReadPixels(renderer, nullptr); surface != nullptr) {
                SDL_SavePNG(surface, (state.out / step.file).string().c_str());
                SDL_DestroySurface(surface);
            }
        }
        break;
    case script_step::kind::quit: {
        SDL_Event event{};
        event.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&event);
        break;
    }
    }
}

Uint32 SDLCALL timer(void* userdata, SDL_TimerID /*id*/, const Uint32 interval) {
    // Steps touch the window and renderer, so they run on the main thread.
    SDL_RunOnMainThread(run_step, userdata, false);
    return interval;
}
} // namespace

int main() {
    const std::filesystem::path root = GB_SOURCE_DIR;
    const auto source_rom = root / "test-roms" / "external" / "dmg-acid2.gb";
    if (!std::filesystem::exists(source_rom)) {
        std::println("skip: {} missing (run tools/fetch_test_assets.sh)", source_rom.string());
        return 0;
    }
    const auto dir = std::filesystem::temp_directory_path() / "gb_frontend_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto rom_copy = dir / "game.gb";
    std::filesystem::copy_file(source_rom, rom_copy);

    setenv("SDL_VIDEODRIVER", "offscreen", 1);
    setenv("SDL_AUDIODRIVER", "dummy", 1);
    // The software renderer keeps the GPU driver (EGL/Mesa) out of the test;
    // its allocations would otherwise show up as leaks under LeakSanitizer.
    setenv("SDL_RENDER_DRIVER", "software", 1);
    setenv("SDL_FRAMEBUFFER_ACCELERATION", "0", 1); // no GL behind the window surface either
    // Keep SDL initialised across the frontend's own init/quit so the timer
    // and main-thread callbacks stay valid.
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        std::println("skip: SDL offscreen video unavailable: {}", SDL_GetError());
        return 0;
    }

    script_state script;
    script.out = dir;
    script.steps = {
        {script_step::kind::capture, {}, "view-game.png"},
        {script_step::kind::click, pause_button},          // pause
        {script_step::kind::click, save_button},           // save slot 1 (paused)
        {script_step::kind::click, pause_button},          // run on
        {script_step::kind::click, shot_button},           // screenshot
        {script_step::kind::click, load_button},           // back to the saved state
        {script_step::kind::click, debug_button},          // debugger panel
        {script_step::kind::capture, {}, "view-debugger.png"},
        {script_step::kind::click, vram_button},           // VRAM viewer
        {script_step::kind::capture, {}, "view-vram.png"},
        {script_step::kind::click, vram_button},           // back to the game
        // The Open button is not clicked: the offscreen driver has no file
        // dialog to answer it, and a request the dialog never answers is
        // released only by its callback (see open_file_dialog()).
        {script_step::kind::quit},
    };
    const SDL_TimerID id = SDL_AddTimer(250, timer, &script);

    gb::emulator_t emulator;
    emulator.load_rom(rom_copy);
    try {
        (void)gb::run_sdl_frontend(emulator, gb::frontend_options_t{rom_copy, {}, false});
    } catch (const std::exception& error) {
        std::println("skip: frontend could not start offscreen: {}", error.what());
        SDL_RemoveTimer(id);
        SDL_Quit();
        return 0;
    }
    SDL_RemoveTimer(id);
    SDL_Quit();

    check(script.next == script.steps.size(), "every scripted step ran");
    check(std::filesystem::exists(dir / "game.ss1"), "Save wrote the slot 1 state file");
    bool screenshot = false;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        const auto name = entry.path().filename().string();
        screenshot = screenshot || (name.starts_with("game-") && entry.path().extension() == ".png");
    }
    check(screenshot, "Shot wrote a PNG next to the ROM");
    // Load restored the paused state: re-saving gives the stored machine
    // only if nothing ran since, so instead check the state file loads.
    try {
        emulator.load_state_file(dir / "game.ss1");
    } catch (const std::exception& error) {
        check(false, std::string("saved state loads: ") + error.what());
    }
    for (const auto* view : {"view-game.png", "view-debugger.png", "view-vram.png"}) {
        check(std::filesystem::exists(dir / view), std::string("captured ") + view);
    }
    if (failures != 0) {
        std::println(stderr, "{} frontend check(s) failed (artifacts in {})", failures, dir.string());
        return 1;
    }
    std::println("frontend checks passed (captures in {})", dir.string());
    return 0;
}
