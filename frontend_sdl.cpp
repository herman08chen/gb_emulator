#include "frontend_sdl.h"

#include "implementation/audio_output.h"
#include "implementation/debugger.h"
#include "implementation/debugger_ui.h"
#include "implementation/emulator.h"
#include "implementation/hex_util.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <print>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace gb {
namespace {

// ---------------------------------------------------------------- layout --
// Everything is drawn on a fixed logical canvas that SDL letterboxes into the
// window: the toolbar strip on top and a 640x576 content area below it (the
// 160x144 LCD at 4x, the 80x72-character debugger panel or the VRAM viewer).
constexpr float canvas_width = 640.0f;
constexpr float toolbar_height = 32.0f;
constexpr float content_height = 576.0f;
constexpr float canvas_height = toolbar_height + content_height;
constexpr float glyph = 8.0f; // SDL_RenderDebugText's fixed 8x8 font
constexpr float button_top = 3.0f;
constexpr float button_height = 16.0f;
constexpr float button_padding = 4.0f;
constexpr float button_gap = 2.0f;
constexpr float status_top = 22.0f;
constexpr int state_slots = 4;
constexpr std::array<int, 3> speeds{1, 2, 4};
constexpr auto status_lifetime = std::chrono::seconds(5);

// VRAM viewer: 384 tiles per bank in a 16-tile-wide grid, two banks side by
// side (bank 1 only exists on a CGB), drawn at 2x.
constexpr int vram_tiles_per_row = 16;
constexpr int vram_bank_width = vram_tiles_per_row * 8;      // 128
constexpr int vram_bank_height = (384 / vram_tiles_per_row) * 8; // 192
constexpr int vram_texture_width = (2 * vram_bank_width) + 8;    // gap between banks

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

void check_sdl(const bool ok, const char* what) {
    if (!ok) {
        throw std::runtime_error(std::string(what) + ": " + SDL_GetError());
    }
}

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

std::vector<std::uint8_t> read_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("unable to open " + path.string());
    }
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

// ------------------------------------------------------------ file dialogs --
// SDL may call the dialog callback on another thread and, if the window is
// closed first, after the frontend has returned. The callback therefore only
// posts the result to a mailbox that it keeps alive itself.
enum class dialog_kind { rom, boot_rom };

struct dialog_result {
    dialog_kind kind;
    std::optional<std::filesystem::path> path; // empty: cancelled or failed
    std::string error;
};

struct dialog_mailbox {
    std::mutex mutex;
    std::vector<dialog_result> results;
};

struct dialog_request {
    std::shared_ptr<dialog_mailbox> mailbox;
    dialog_kind kind;
};

void SDLCALL dialog_callback(void* userdata, const char* const* files, int /*filter*/) {
    const std::unique_ptr<dialog_request> request(static_cast<dialog_request*>(userdata));
    dialog_result result{request->kind, std::nullopt, {}};
    if (files == nullptr) {
        result.error = SDL_GetError();
    } else if (files[0] != nullptr) {
        result.path = std::filesystem::path(files[0]);
    }
    const std::scoped_lock lock(request->mailbox->mutex);
    request->mailbox->results.push_back(std::move(result));
}

void open_file_dialog(SDL_Window* window, const std::shared_ptr<dialog_mailbox>& mailbox, const dialog_kind kind,
                      const std::filesystem::path& start) {
    static constexpr std::array<SDL_DialogFileFilter, 2> rom_filters{{
        {"Game Boy ROMs", "gb;gbc;sgb"},
        {"All files", "*"},
    },};
    static constexpr std::array<SDL_DialogFileFilter, 2> boot_filters{{
        {"Boot ROMs (256 or 2304 bytes)", "bin;rom;gb;gbc"},
        {"All files", "*"},
    },};
    const auto& filters = kind == dialog_kind::rom ? rom_filters : boot_filters;
    const std::string location = start.empty() ? std::string{} : (start.string() + "/");
    auto request = std::make_unique<dialog_request>(dialog_request{mailbox, kind});
    // Ownership passes to dialog_callback. SDL calls it once per dialog; if
    // the program exits while a dialog is still open the request is never
    // released, which is preferred to freeing it while SDL may still call
    // back.
    SDL_ShowOpenFileDialog(dialog_callback, request.release(), window, filters.data(),
                           static_cast<int>(filters.size()), location.empty() ? nullptr : location.c_str(), false);
}

// ------------------------------------------------------------------ app --
enum class view_mode { game, debugger, vram };

enum class action {
    open_rom,
    boot_rom,
    reset,
    pause,
    step,
    save_state,
    load_state,
    slot,
    speed,
    mute,
    model,
    screenshot,
    debugger,
    vram,
};

struct button_t {
    action id;
    std::string label;
    bool enabled;
    bool active;   // drawn as switched on
    int width;     // in characters: fixed, so buttons never move when a label changes
    SDL_FRect rect{};
};

struct color {
    std::uint8_t r, g, b;
};
constexpr color toolbar_bg{38, 40, 46};
constexpr color button_bg{64, 68, 78};
constexpr color button_hover{88, 94, 108};
constexpr color button_pressed{44, 46, 54};
constexpr color button_active{48, 104, 72};
constexpr color text_normal{232, 232, 232};
constexpr color text_disabled{120, 122, 130};
constexpr color text_status{170, 200, 230};

class frontend_t {
  public:
    frontend_t(emulator_t& emulator, frontend_options_t options);
    ~frontend_t();
    frontend_t(const frontend_t&) = delete;
    frontend_t& operator=(const frontend_t&) = delete;
    frontend_t(frontend_t&&) = delete;
    frontend_t& operator=(frontend_t&&) = delete;

    frontend_result_t run();

  private:
    emulator_t& emulator_;
    debugger_t debugger_;
    debugger_view_t panel_;
    std::filesystem::path rom_path_;
    std::filesystem::path save_path_;
    bool boot_loaded_;

    view_mode view_{view_mode::game};
    int slot_{1};
    std::size_t speed_index_{};
    bool muted_{};
    float mouse_x_{-1.0f};
    float mouse_y_{-1.0f};
    std::optional<action> pressed_;
    std::string status_;
    std::chrono::steady_clock::time_point status_time_{};
    std::shared_ptr<dialog_mailbox> dialogs_{std::make_shared<dialog_mailbox>()};

    SDL_Window* window_{};
    SDL_Renderer* renderer_{};
    SDL_Texture* lcd_{};
    SDL_Texture* vram_texture_{};
    std::array<std::uint32_t, static_cast<std::size_t>(ppu_t::width) * ppu_t::height> pixels_{};

    [[nodiscard]] bool rom_loaded() const noexcept {
        return !rom_path_.empty();
    }
    [[nodiscard]] std::filesystem::path state_path(const int slot) const {
        auto path = rom_path_;
        path.replace_extension(std::format(".ss{}", slot));
        return path;
    }
    [[nodiscard]] std::filesystem::path dialog_start() const {
        return rom_path_.has_parent_path() ? rom_path_.parent_path() : std::filesystem::path{};
    }
    void set_status(std::string text) {
        status_ = std::move(text);
        status_time_ = std::chrono::steady_clock::now();
    }

    [[nodiscard]] std::vector<button_t> buttons() const;
    void trigger(action id);
    void handle_key(const SDL_KeyboardEvent& key, bool& quit);
    void handle_debug_key(SDL_Scancode key, SDL_Keymod mod);
    void poll_dialogs();
    void load_rom(const std::filesystem::path& path);
    void load_boot_rom(const std::filesystem::path& path);
    void reset_machine();
    void flush_battery_save();
    void save_screenshot();
    void set_view(view_mode mode);
    void run_emulation();

    void draw();
    void draw_toolbar();
    void draw_text(float x, float y, const std::string& text, color c) const;
    void fill(const SDL_FRect& rect, color c) const;
    void update_lcd_pixels();
    void draw_lcd();
    void draw_debugger();
    void draw_vram();
};

frontend_t::frontend_t(emulator_t& emulator, frontend_options_t options)
    : emulator_(emulator), debugger_(emulator), rom_path_(std::move(options.rom)),
      save_path_(std::move(options.save)), boot_loaded_(options.boot_rom_loaded) {
    if (rom_loaded() && save_path_.empty()) {
        // Battery-backed cartridge RAM lives next to the ROM by default.
        save_path_ = std::filesystem::path(rom_path_).replace_extension(".sav");
        try {
            emulator_.load_save(save_path_);
        } catch (const std::exception& error) {
            std::println(stderr, "gb_emulator: battery save not loaded: {}", error.what());
        }
    }
    set_status(rom_loaded() ? "Loaded " + rom_path_.filename().string()
                            : "Open a ROM: Open button, Ctrl+O, or drop a file on the window");
}

frontend_t::~frontend_t() {
    if (vram_texture_ != nullptr) {
        SDL_DestroyTexture(vram_texture_);
    }
    if (lcd_ != nullptr) {
        SDL_DestroyTexture(lcd_);
    }
    if (renderer_ != nullptr) {
        SDL_DestroyRenderer(renderer_);
    }
    if (window_ != nullptr) {
        SDL_DestroyWindow(window_);
    }
}

std::vector<button_t> frontend_t::buttons() const {
    const bool rom = rom_loaded();
    const bool paused = debugger_.paused();
    using pref = emulator_t::model_preference;
    const char* model = "Auto";
    if (emulator_.preferred_model() == pref::dmg) {
        model = "DMG";
    } else if (emulator_.preferred_model() == pref::cgb) {
        model = "CGB";
    }
    std::vector<button_t> list{
        {action::open_rom, "Open", true, false, 4},
        {action::boot_rom, "Boot", true, boot_loaded_, 4},
        {action::reset, "Reset", rom, false, 5},
        {action::pause, paused ? "Run" : "Pause", rom, paused, 5},
        {action::step, "Step", rom && paused, false, 4},
        {action::save_state, "Save", rom, false, 4},
        {action::load_state, "Load", rom, false, 4},
        {action::slot, std::format("Slot {}", slot_), rom, false, 6},
        {action::speed, std::format("{}x", speeds.at(speed_index_)), true, speed_index_ != 0, 2},
        {action::mute, "Mute", true, muted_, 4},
        {action::model, model, true, false, 4},
        {action::screenshot, "Shot", rom, false, 4},
        {action::debugger, "Debug", true, view_ == view_mode::debugger, 5},
        {action::vram, "VRAM", true, view_ == view_mode::vram, 4},
    };
    float x = 3.0f;
    for (auto& button : list) {
        const float width = (static_cast<float>(button.width) * glyph) + (2.0f * button_padding);
        button.rect = SDL_FRect{x, button_top, width, button_height};
        x += width + button_gap;
    }
    return list;
}

void frontend_t::set_view(const view_mode mode) {
    view_ = view_ == mode ? view_mode::game : mode;
    panel_.set_visible(view_ == view_mode::debugger);
    if (view_ == view_mode::debugger) {
        release_keys(emulator_);
    }
}

void frontend_t::flush_battery_save() {
    if (!rom_loaded() || save_path_.empty()) {
        return;
    }
    try {
        emulator_.save(save_path_);
    } catch (const std::exception& error) {
        set_status(std::string("Battery save failed: ") + error.what());
    }
}

void frontend_t::reset_machine() {
    debugger_.reset(boot_loaded_);
    set_status(boot_loaded_ ? "Reset (running the boot ROM)" : "Reset");
}

void frontend_t::load_rom(const std::filesystem::path& path) {
    flush_battery_save();
    try {
        emulator_.load_rom(path);
    } catch (const std::exception& error) {
        set_status("Cannot load ROM: " + std::string(error.what()));
        return;
    }
    rom_path_ = path;
    save_path_ = std::filesystem::path(path).replace_extension(".sav");
    try {
        emulator_.load_save(save_path_);
    } catch (const std::exception& error) {
        set_status(std::string("ROM loaded, battery save not: ") + error.what());
    }
    debugger_.reset(boot_loaded_);
    debugger_.resume();
    release_keys(emulator_);
    std::string note;
    if (emulator_.bus().cgb_only_cartridge() && emulator_.model() != hardware_model::cgb) {
        note = " (CGB-only cartridge on a DMG: set the model to CGB or Auto)";
    }
    set_status(std::format("Loaded {} on {}{}", path.filename().string(),
                           emulator_.model() == hardware_model::cgb ? "CGB" : "DMG", note));
}

void frontend_t::load_boot_rom(const std::filesystem::path& path) {
    try {
        auto data = read_file(path);
        const bool cgb = data.size() == 0x900;
        emulator_.set_boot_rom(std::move(data)); // validates the size
        // A boot ROM only fits the console it was dumped from.
        emulator_.set_model_preference(cgb ? emulator_t::model_preference::cgb : emulator_t::model_preference::dmg);
        boot_loaded_ = true;
    } catch (const std::exception& error) {
        set_status("Cannot load boot ROM: " + std::string(error.what()));
        return;
    }
    if (rom_loaded()) {
        flush_battery_save();
        try {
            emulator_.load_rom(rom_path_); // re-resolve the model
            emulator_.load_save(save_path_);
        } catch (const std::exception& error) {
            set_status("Cannot reload ROM: " + std::string(error.what()));
            return;
        }
        debugger_.reset(true);
        debugger_.resume();
    }
    set_status("Boot ROM " + path.filename().string() + " loaded; it runs on every reset");
}

void frontend_t::save_screenshot() {
    update_lcd_pixels();
    auto path = rom_path_.has_parent_path() ? rom_path_.parent_path() : std::filesystem::current_path();
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm local{};
    localtime_r(&now, &local);
    std::array<char, 32> stamp{};
    (void)std::strftime(stamp.data(), stamp.size(), "%Y%m%d-%H%M%S", &local);
    path /= rom_path_.stem().string() + "-" + stamp.data() + ".png";
    SDL_Surface* surface =
        SDL_CreateSurfaceFrom(static_cast<int>(ppu_t::width), static_cast<int>(ppu_t::height),
                              SDL_PIXELFORMAT_RGBA8888, pixels_.data(),
                              static_cast<int>(ppu_t::width * sizeof(std::uint32_t)));
    const bool ok = surface != nullptr && SDL_SavePNG(surface, path.string().c_str());
    if (surface != nullptr) {
        SDL_DestroySurface(surface);
    }
    set_status(ok ? "Screenshot saved: " + path.string() : std::string("Screenshot failed: ") + SDL_GetError());
}

void frontend_t::trigger(const action id) {
    switch (id) {
    case action::open_rom:
        open_file_dialog(window_, dialogs_, dialog_kind::rom, dialog_start());
        break;
    case action::boot_rom:
        if (boot_loaded_) {
            // Second click: go back to starting at the post-boot state.
            boot_loaded_ = false;
            if (rom_loaded()) {
                reset_machine();
            }
            set_status("Boot ROM disabled; resets start at the post-boot state");
        } else {
            open_file_dialog(window_, dialogs_, dialog_kind::boot_rom, dialog_start());
        }
        break;
    case action::reset:
        reset_machine();
        break;
    case action::pause:
        if (debugger_.paused()) {
            debugger_.resume();
            set_status("Running");
        } else {
            debugger_.pause();
            release_keys(emulator_);
            set_status("Paused");
        }
        break;
    case action::step:
        debugger_.step();
        set_status("Stepped one instruction: PC=$" + hex4(debugger_.cpu().pc));
        break;
    case action::save_state:
        try {
            emulator_.save_state_file(state_path(slot_));
            set_status(std::format("Saved state to slot {}", slot_));
        } catch (const std::exception& error) {
            set_status(std::string("Save state failed: ") + error.what());
        }
        break;
    case action::load_state:
        if (!std::filesystem::exists(state_path(slot_))) {
            set_status(std::format("Slot {} is empty", slot_));
            break;
        }
        try {
            emulator_.load_state_file(state_path(slot_));
            release_keys(emulator_);
            set_status(std::format("Loaded state from slot {}", slot_));
        } catch (const std::exception& error) {
            set_status(std::string("Load state failed: ") + error.what());
        }
        break;
    case action::slot: {
        slot_ = (slot_ % state_slots) + 1;
        const bool used = std::filesystem::exists(state_path(slot_));
        set_status(std::format("State slot {} ({})", slot_, used ? "saved" : "empty"));
        break;
    }
    case action::speed:
        speed_index_ = (speed_index_ + 1) % speeds.size();
        set_status(speed_index_ == 0 ? std::string("Normal speed")
                                     : std::format("Fast forward {}x (sound off)", speeds.at(speed_index_)));
        break;
    case action::mute:
        muted_ = !muted_;
        set_status(muted_ ? "Sound muted" : "Sound on");
        break;
    case action::model: {
        using pref = emulator_t::model_preference;
        // Auto -> DMG -> CGB -> Auto.
        auto next = pref::automatic;
        if (emulator_.preferred_model() == pref::automatic) {
            next = pref::dmg;
        } else if (emulator_.preferred_model() == pref::dmg) {
            next = pref::cgb;
        }
        emulator_.set_model_preference(next);
        if (boot_loaded_) {
            boot_loaded_ = false; // a boot ROM belongs to one model
        }
        if (rom_loaded()) {
            load_rom(rom_path_);
        } else {
            set_status("Model preference changed");
        }
        break;
    }
    case action::screenshot:
        save_screenshot();
        break;
    case action::debugger:
        set_view(view_mode::debugger);
        break;
    case action::vram:
        set_view(view_mode::vram);
        break;
    }
}

void frontend_t::poll_dialogs() {
    std::vector<dialog_result> results;
    {
        const std::scoped_lock lock(dialogs_->mutex);
        results.swap(dialogs_->results);
    }
    for (const auto& result : results) {
        if (!result.path) {
            if (!result.error.empty()) {
                set_status("File dialog unavailable (" + result.error +
                           "); drop the file on the window instead");
            }
            continue;
        }
        if (result.kind == dialog_kind::rom) {
            load_rom(*result.path);
        } else {
            load_boot_rom(*result.path);
        }
    }
}

void frontend_t::handle_debug_key(const SDL_Scancode key, const SDL_Keymod mod) {
    using kind = debugger_view_t::input_kind;
    const bool shift = (mod & SDL_KMOD_SHIFT) != 0;
    if (panel_.input() != kind::none) {
        // Hex address entry: digits and letters only.
        if (key == SDL_SCANCODE_ESCAPE) {
            panel_.cancel_input();
        } else if (key == SDL_SCANCODE_RETURN || key == SDL_SCANCODE_KP_ENTER) {
            panel_.confirm_input(debugger_);
        } else if (key == SDL_SCANCODE_BACKSPACE) {
            panel_.backspace();
        } else if (const auto character = hex_character(key); character != '\0') {
            panel_.input_char(character);
        }
        return;
    }
    switch (key) {
    case SDL_SCANCODE_F1:
    case SDL_SCANCODE_GRAVE:
    case SDL_SCANCODE_ESCAPE:
        set_view(view_mode::debugger); // closes the panel
        break;
    case SDL_SCANCODE_F5:
        debugger_.resume();
        panel_.set_status("Running");
        break;
    case SDL_SCANCODE_F6:
        debugger_.pause();
        panel_.set_status("Paused");
        break;
    case SDL_SCANCODE_F10:
        debugger_.step();
        panel_.set_status("Stepped one instruction");
        break;
    case SDL_SCANCODE_F12:
        debugger_.reset(boot_loaded_);
        panel_.set_status("Emulator reset");
        break;
    case SDL_SCANCODE_B:
        if (shift) {
            panel_.begin_input(kind::breakpoint_address);
        } else {
            const auto pc = debugger_.cpu().pc;
            debugger_.toggle_breakpoint(pc);
            panel_.set_status((debugger_.has_breakpoint(pc) ? "Breakpoint at $" : "Breakpoint removed from $") +
                              hex4(pc));
        }
        break;
    case SDL_SCANCODE_X:
        debugger_.clear_breakpoints();
        panel_.set_status("All breakpoints cleared");
        break;
    case SDL_SCANCODE_G:
        panel_.begin_input(kind::memory_goto);
        break;
    case SDL_SCANCODE_UP:
        panel_.scroll_memory(-1);
        break;
    case SDL_SCANCODE_DOWN:
        panel_.scroll_memory(1);
        break;
    case SDL_SCANCODE_PAGEUP:
        panel_.scroll_memory(-16);
        break;
    case SDL_SCANCODE_PAGEDOWN:
        panel_.scroll_memory(16);
        break;
    default:
        break;
    }
}

void frontend_t::handle_key(const SDL_KeyboardEvent& key, bool& quit) {
    if (!key.down) {
        set_key(emulator_, key.scancode, false); // always forward releases
        return;
    }
    if (key.repeat) {
        return;
    }
    const bool ctrl = (key.mod & SDL_KMOD_CTRL) != 0;
    // Toolbar shortcuts, available in every view.
    if (ctrl && key.scancode == SDL_SCANCODE_O) {
        trigger(action::open_rom);
        return;
    }
    if (key.scancode == SDL_SCANCODE_F2 && rom_loaded()) {
        trigger(action::save_state);
        return;
    }
    if (key.scancode == SDL_SCANCODE_F4 && rom_loaded()) {
        trigger(action::load_state);
        return;
    }
    if (view_ == view_mode::debugger) {
        handle_debug_key(key.scancode, key.mod);
        return;
    }
    switch (key.scancode) {
    case SDL_SCANCODE_ESCAPE:
        if (view_ == view_mode::vram) {
            set_view(view_mode::vram);
        } else {
            quit = true;
        }
        break;
    case SDL_SCANCODE_F1:
    case SDL_SCANCODE_GRAVE:
        set_view(view_mode::debugger);
        break;
    case SDL_SCANCODE_P:
        if (rom_loaded()) {
            trigger(action::pause);
        }
        break;
    case SDL_SCANCODE_TAB:
        trigger(action::speed);
        break;
    default:
        set_key(emulator_, key.scancode, true);
        break;
    }
}

void frontend_t::run_emulation() {
    if (!rom_loaded() || debugger_.paused()) {
        return;
    }
    const auto frames = speeds.at(speed_index_);
    for (int i = 0; i < frames; ++i) {
        // With breakpoints or the debugger panel open, the debugger drives
        // execution instruction by instruction (and records its log).
        if (view_ == view_mode::debugger || !debugger_.breakpoints().empty()) {
            if (debugger_.run_for(70224)) {
                if (view_ != view_mode::debugger) {
                    set_view(view_mode::debugger);
                }
                panel_.set_status("Breakpoint hit at $" + hex4(debugger_.cpu().pc));
                set_status("Breakpoint hit at $" + hex4(debugger_.cpu().pc));
                return;
            }
        } else {
            emulator_.run_frame();
        }
    }
}

// --------------------------------------------------------------- drawing --
void frontend_t::fill(const SDL_FRect& rect, const color c) const {
    check_sdl(SDL_SetRenderDrawColor(renderer_, c.r, c.g, c.b, 255) && SDL_RenderFillRect(renderer_, &rect),
              "SDL render failed");
}

void frontend_t::draw_text(const float x, const float y, const std::string& text, const color c) const {
    check_sdl(SDL_SetRenderDrawColor(renderer_, c.r, c.g, c.b, 255) && SDL_RenderDebugText(renderer_, x, y, text.c_str()),
              "SDL text render failed");
}

void frontend_t::draw_toolbar() {
    fill(SDL_FRect{0.0f, 0.0f, canvas_width, toolbar_height}, toolbar_bg);
    for (const auto& button : buttons()) {
        const bool hover = button.enabled && mouse_x_ >= button.rect.x && mouse_x_ < button.rect.x + button.rect.w &&
                           mouse_y_ >= button.rect.y && mouse_y_ < button.rect.y + button.rect.h;
        color bg = button_bg;
        if (button.active) {
            bg = button_active;
        }
        if (hover) {
            bg = pressed_ == button.id ? button_pressed : button_hover;
        }
        fill(button.rect, bg);
        const float label_width = static_cast<float>(button.label.size()) * glyph;
        draw_text(button.rect.x + ((button.rect.w - label_width) / 2.0f), button.rect.y + ((button_height - glyph) / 2.0f),
                  button.label,
                  button.enabled ? text_normal : text_disabled);
    }
    // Status line: the latest message for a few seconds, then a summary.
    std::string line = status_;
    if (std::chrono::steady_clock::now() - status_time_ > status_lifetime && rom_loaded()) {
        line = std::format("{} | {}{}{}{}", rom_path_.filename().string(),
                           emulator_.model() == hardware_model::cgb ? "CGB" : "DMG",
                           debugger_.paused() ? " | paused" : "",
                           speed_index_ != 0 ? std::format(" | {}x", speeds.at(speed_index_)) : "",
                           std::format(" | slot {}", slot_));
    }
    const auto max_chars = static_cast<std::size_t>((canvas_width - 8.0f) / glyph);
    if (line.size() > max_chars) {
        line = line.substr(0, max_chars - 3) + "...";
    }
    draw_text(4.0f, status_top, line, text_status);
}

void frontend_t::update_lcd_pixels() {
    if (emulator_.model() == hardware_model::cgb) {
        // CGB: RGB555, each component expanded to 8 bits with
        // (c << 3) | (c >> 2). No LCD colour correction.
        const auto& frame = emulator_.ppu().color_frame();
        for (std::size_t i = 0; i < pixels_.size(); ++i) {
            const unsigned value = frame.at(i);
            const auto expand = [value](const unsigned shift) {
                const unsigned c = (value >> shift) & 0x1Fu;
                return (c << 3u) | (c >> 2u);
            };
            pixels_.at(i) = (expand(0) << 24u) | (expand(5) << 16u) | (expand(10) << 8u) | 0xFFu;
        }
    } else {
        constexpr std::array<std::uint32_t, 4> palette{0xFFFFFFFFu, 0xAAAAAAFFu, 0x555555FFu, 0x000000FFu};
        const auto& frame = emulator_.frame();
        for (std::size_t i = 0; i < pixels_.size(); ++i) {
            pixels_.at(i) = palette.at(frame.at(i) & 3u);
        }
    }
}

void frontend_t::draw_lcd() {
    if (!rom_loaded()) {
        draw_text(184.0f, toolbar_height + 270.0f, "No ROM loaded", text_disabled);
        draw_text(96.0f, toolbar_height + 290.0f, "Click Open, press Ctrl+O, or drop a ROM here", text_disabled);
        return;
    }
    update_lcd_pixels();
    check_sdl(SDL_UpdateTexture(lcd_, nullptr, pixels_.data(), static_cast<int>(ppu_t::width * sizeof(std::uint32_t))),
              "SDL texture update failed");
    const SDL_FRect target{0.0f, toolbar_height, canvas_width, content_height};
    check_sdl(SDL_RenderTexture(renderer_, lcd_, nullptr, &target), "SDL render failed");
}

void frontend_t::draw_debugger() {
    const auto panel = panel_.compose(debugger_);
    for (std::size_t row = 0; row < debugger_view_t::rows; ++row) {
        const auto& line = panel.lines.at(row);
        if (line.empty()) {
            continue;
        }
        const float y = toolbar_height + (static_cast<float>(row) * glyph);
        color c{210, 210, 210};
        if (std::cmp_equal(row, panel.highlight_row)) {
            fill(SDL_FRect{0.0f, y, canvas_width, glyph}, color{30, 60, 40});
            c = color{140, 255, 140};
        } else if (row == 0) {
            c = color{160, 220, 255};
        }
        draw_text(0.0f, y, line, c);
    }
}

void frontend_t::draw_vram() {
    // Tile data as raw colour numbers 0-3 (white..black), independent of the
    // palettes, so the stored graphics are visible as they are.
    constexpr std::array<std::uint32_t, 4> shades{0xFFFFFFFFu, 0xAAAAAAFFu, 0x555555FFu, 0x000000FFu};
    std::vector<std::uint32_t> image(static_cast<std::size_t>(vram_texture_width) * vram_bank_height, 0x202228FFu);
    const unsigned banks = emulator_.model() == hardware_model::cgb ? 2u : 1u;
    const auto& bus = emulator_.bus();
    for (unsigned bank = 0; bank < banks; ++bank) {
        const int origin_x = static_cast<int>(bank) * (vram_bank_width + 8);
        for (int tile = 0; tile < 384; ++tile) {
            const int tile_x = origin_x + ((tile % vram_tiles_per_row) * 8);
            const int tile_y = (tile / vram_tiles_per_row) * 8;
            for (int row = 0; row < 8; ++row) {
                const auto offset = static_cast<std::uint16_t>((tile * 16) + (row * 2));
                const unsigned low = bus.vram_byte(bank, offset);
                const unsigned high = bus.vram_byte(bank, static_cast<std::uint16_t>(offset + 1));
                for (int column = 0; column < 8; ++column) {
                    const unsigned bit = 7u - static_cast<unsigned>(column);
                    const unsigned value = ((low >> bit) & 1u) | (((high >> bit) & 1u) << 1u);
                    image.at((static_cast<std::size_t>(tile_y + row) * vram_texture_width) +
                             static_cast<std::size_t>(tile_x + column)) = shades.at(value);
                }
            }
        }
    }
    check_sdl(SDL_UpdateTexture(vram_texture_, nullptr, image.data(),
                                static_cast<int>(vram_texture_width * sizeof(std::uint32_t))),
              "SDL texture update failed");
    // A DMG has one VRAM bank: show only that part of the texture.
    const int source_width = banks == 2 ? vram_texture_width : vram_bank_width;
    const SDL_FRect source{0.0f, 0.0f, static_cast<float>(source_width), static_cast<float>(vram_bank_height)};
    const float width = static_cast<float>(source_width) * 2.0f;
    const float x = (canvas_width - width) / 2.0f;
    const SDL_FRect target{x, toolbar_height + 24.0f, width, static_cast<float>(vram_bank_height) * 2.0f};
    check_sdl(SDL_RenderTexture(renderer_, vram_texture_, &source, &target), "SDL render failed");
    const float text_x = std::min(x, 56.0f); // the info lines are wider than one bank
    draw_text(x, toolbar_height + 8.0f, "VRAM tiles $8000-$97FF (bank 0)", text_status);
    if (banks == 2) {
        draw_text(x + ((vram_bank_width + 8) * 2.0f), toolbar_height + 8.0f, "bank 1", text_status);
    }
    const auto& state = debugger_.state();
    draw_text(text_x, toolbar_height + 24.0f + (vram_bank_height * 2.0f) + 12.0f,
              std::format("LCDC={} STAT={} LY={} SCX={} SCY={} WX={} WY={} BGP={}", hex2(state.lcdc),
                          hex2(state.stat), hex2(state.ly), hex2(bus.read_unrestricted(0xFF43)),
                          hex2(bus.read_unrestricted(0xFF42)), hex2(bus.read_unrestricted(0xFF4B)),
                          hex2(bus.read_unrestricted(0xFF4A)), hex2(bus.read_unrestricted(0xFF47))),
              text_normal);
    draw_text(text_x, toolbar_height + 24.0f + (vram_bank_height * 2.0f) + 28.0f,
              "Shown as raw colour numbers (palettes not applied). Esc closes.", text_disabled);
}

void frontend_t::draw() {
    check_sdl(SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255) && SDL_RenderClear(renderer_), "SDL render failed");
    switch (view_) {
    case view_mode::game:
        draw_lcd();
        break;
    case view_mode::debugger:
        draw_debugger();
        break;
    case view_mode::vram:
        draw_vram();
        break;
    }
    draw_toolbar();
    SDL_RenderPresent(renderer_);
}

frontend_result_t frontend_t::run() {
    window_ = SDL_CreateWindow("Game Boy Emulator", static_cast<int>(canvas_width), static_cast<int>(canvas_height),
                               SDL_WINDOW_RESIZABLE);
    renderer_ = window_ != nullptr ? SDL_CreateRenderer(window_, nullptr) : nullptr;
    if (renderer_ != nullptr) {
        lcd_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_STREAMING,
                                 static_cast<int>(ppu_t::width), static_cast<int>(ppu_t::height));
        vram_texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_STREAMING,
                                          vram_texture_width, vram_bank_height);
    }
    if (window_ == nullptr || renderer_ == nullptr || lcd_ == nullptr || vram_texture_ == nullptr) {
        throw std::runtime_error(std::string("SDL window setup failed: ") + SDL_GetError());
    }
    check_sdl(SDL_SetRenderLogicalPresentation(renderer_, static_cast<int>(canvas_width),
                                               static_cast<int>(canvas_height), SDL_LOGICAL_PRESENTATION_LETTERBOX),
              "SDL logical presentation failed");
    check_sdl(SDL_SetTextureScaleMode(lcd_, SDL_SCALEMODE_NEAREST), "SDL texture scale mode failed");
    check_sdl(SDL_SetTextureScaleMode(vram_texture_, SDL_SCALEMODE_NEAREST), "SDL texture scale mode failed");
    if (!rom_loaded()) {
        debugger_.pause();
    }

    audio_output_t audio_output{std::make_unique<sdl_audio_backend_t>()};
    const auto audio_status = audio_output.initialize();
    if (!audio_status.audible()) {
        // The emulator keeps running without playback, so this is a
        // diagnostic and not a fatal error.
        std::println(stderr, "gb_emulator: {}", audio_status.describe());
    }
    bool audio_failure_reported = false;

    using frame_clock = std::chrono::steady_clock;
    constexpr auto frame_period = std::chrono::microseconds(16'742);
    auto next_frame = frame_clock::now();
    bool quit = false;
    SDL_Event event{};
    while (!quit && emulator_.running()) {
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_MOUSE_MOTION || event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
                SDL_ConvertEventToRenderCoordinates(renderer_, &event);
            }
            switch (event.type) {
            case SDL_EVENT_QUIT:
                quit = true;
                break;
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP:
                handle_key(event.key, quit);
                break;
            case SDL_EVENT_MOUSE_MOTION:
                mouse_x_ = event.motion.x;
                mouse_y_ = event.motion.y;
                break;
            case SDL_EVENT_WINDOW_MOUSE_LEAVE:
                mouse_x_ = mouse_y_ = -1.0f;
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP: {
                if (event.button.button != SDL_BUTTON_LEFT) {
                    break;
                }
                mouse_x_ = event.button.x;
                mouse_y_ = event.button.y;
                std::optional<action> hit;
                for (const auto& button : buttons()) {
                    if (button.enabled && mouse_x_ >= button.rect.x && mouse_x_ < button.rect.x + button.rect.w &&
                        mouse_y_ >= button.rect.y && mouse_y_ < button.rect.y + button.rect.h) {
                        hit = button.id;
                    }
                }
                if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
                    pressed_ = hit;
                } else {
                    // A click: press and release on the same button.
                    if (hit && pressed_ == hit) {
                        trigger(*hit);
                    }
                    pressed_.reset();
                }
                break;
            }
            case SDL_EVENT_DROP_FILE:
                if (event.drop.data != nullptr) {
                    const std::filesystem::path dropped(event.drop.data);
                    const auto size = std::filesystem::is_regular_file(dropped) ? std::filesystem::file_size(dropped) : 0;
                    // 256- and 2304-byte files are boot ROMs; anything else is a cartridge.
                    if (size == 0x100 || size == 0x900) {
                        load_boot_rom(dropped);
                    } else {
                        load_rom(dropped);
                    }
                }
                break;
            default:
                break;
            }
        }
        poll_dialogs();
        run_emulation();

        // Samples are drained every frame (also while muted, paused or fast
        // forwarding) so that the APU queue does not grow; they are only
        // played at normal speed.
        const auto samples = emulator_.bus().take_audio_samples();
        if (!muted_ && speed_index_ == 0 && !debugger_.paused()) {
            const auto status = audio_output.submit(samples);
            if (status.kind() == audio_status_kind::failed && !audio_failure_reported) {
                audio_failure_reported = true;
                std::println(stderr, "gb_emulator: {}", status.describe());
            }
        }
        next_frame += frame_period;
        std::this_thread::sleep_until(next_frame);
        const auto now = frame_clock::now();
        if (now - next_frame > frame_period) {
            next_frame = now;
        }
        draw();
    }

    flush_battery_save();
    // The state is captured before the device is closed, so that the result
    // describes the session and not the shutdown.
    const audio_status_t session_audio = audio_output.status();
    audio_output.close();
    return frontend_result_t{0, session_audio};
}

} // namespace

frontend_result_t run_sdl_frontend(emulator_t& emulator, frontend_options_t options) {
    if (!SDL_SetAppMetadata("Game Boy Emulator", "0.1", "gb-emulator")) {
        throw std::runtime_error(SDL_GetError());
    }
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        throw std::runtime_error(std::string("SDL initialization failed: ") + SDL_GetError() +
                                 ". Run test ROMs with --headless N, or launch from a graphical desktop session.");
    }
    const sdl_session session{};
    frontend_t frontend(emulator, std::move(options));
    return frontend.run();
}
} // namespace gb
