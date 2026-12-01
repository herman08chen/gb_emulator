#include "frontend_sdl.h"

#include "implementation/audio_output.h"
#include "implementation/debugger.h"
#include "implementation/debugger_ui.h"
#include "implementation/emulator.h"
#include "implementation/hardware.h"
#include "implementation/hex_util.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <format>
#include <numeric>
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
// window: the 640x576 content area (the 160x144 LCD at 4x, the
// 80x72-character debugger panel or the VRAM viewer) fills it. The menu is
// completely hidden until Alt or F9 opens it; the open menu bar is drawn over
// the top of the content, so the picture never moves.
constexpr float canvas_width = 640.0f;
constexpr float content_height = 576.0f;
constexpr float canvas_height = content_height;
constexpr float content_top = 0.0f;
// The open menu bar: the category buttons and a status line below them.
constexpr float menu_bar_height = 32.0f;
constexpr float glyph = 8.0f; // SDL_RenderDebugText's fixed 8x8 font
constexpr float toolbar_left = 3.0f;
constexpr float button_top = 3.0f;
constexpr float button_height = 16.0f;
constexpr float button_padding = 4.0f;
constexpr float button_gap = 2.0f;
// Text is vertically centred in a button.
constexpr float button_text_top = (button_height - glyph) / 2.0f;
// Gap between the last menu bar button and the key hint after it.
constexpr float hint_gap = glyph;
constexpr float status_left = 4.0f;
constexpr float status_top = 22.0f;
// While the menu is closed, a new status message shows for status_lifetime
// in a strip along the bottom of the screen, then disappears.
constexpr float status_toast_padding = 2.0f;
constexpr float status_toast_height = glyph + (2.0f * status_toast_padding);
constexpr float menu_row_height = 12.0f;
constexpr float menu_box_padding = 2.0f;
constexpr float menu_text_inset = 6.0f;
// Menu lists have a one-pixel border on every side.
constexpr float menu_border_width = 1.0f;
constexpr float menu_borders = 2.0f * menu_border_width; // left + right, top + bottom
// Menu entry columns: "* " check mark before the label, " >" submenu marker
// at the right edge.
constexpr float check_column_width = 2.0f * glyph;
constexpr float submenu_column_width = 2.0f * glyph;
constexpr int state_slots = 4;
constexpr std::array<int, 3> speeds{1, 2, 4};
constexpr auto status_lifetime = std::chrono::seconds(5);

// VRAM viewer: 384 tiles per bank in a 16-tile-wide grid, two banks side by
// side (bank 1 only exists on a CGB), drawn at 2x.
constexpr int tile_px = static_cast<int>(tiles::size_px);
constexpr int vram_tiles = static_cast<int>(tiles::per_bank);
constexpr int vram_tiles_per_row = 16;
constexpr int vram_bank_width = vram_tiles_per_row * tile_px;                 // 128
constexpr int vram_bank_height = (vram_tiles / vram_tiles_per_row) * tile_px; // 192
constexpr int vram_bank_gap = 8;
constexpr int vram_texture_width = (2 * vram_bank_width) + vram_bank_gap;
constexpr float vram_scale = 2.0f;
// Vertical layout below the toolbar: the title line, the tile image, then
// two info lines at these offsets below the image.
constexpr float vram_title_top = 8.0f;
constexpr float vram_image_top = 24.0f;
constexpr float vram_registers_gap = 12.0f;
constexpr float vram_note_gap = 28.0f;
constexpr float vram_info_max_left = 56.0f; // the info lines are wider than one bank
constexpr std::uint32_t vram_background = 0x202228FFu; // RGBA

// RGBA8888 pixels as SDL_PIXELFORMAT_RGBA8888 stores them in a 32-bit word.
constexpr unsigned rgba_red_shift = 24;
constexpr unsigned rgba_green_shift = 16;
constexpr unsigned rgba_blue_shift = 8;
constexpr std::uint32_t rgba_opaque = SDL_ALPHA_OPAQUE;
// CGB colours are RGB555: red in bits 0-4, green 5-9, blue 10-14.
constexpr unsigned rgb555_green_shift = 5;
constexpr unsigned rgb555_blue_shift = 10;

// One frame of T-cycles (Pan Docs: 154 lines of 456 dots).
constexpr std::uint64_t frame_cycles = gb::timing::dots_per_frame;
// Page Up/Down in the debugger's memory view: 16 rows of 16 bytes.
constexpr int memory_page_rows = 16;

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
    std::optional<std::filesystem::path> path; // empty: canceled or failed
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
    } else if (*files != nullptr) { // first entry of SDL's null-terminated list
        result.path = std::filesystem::path(*files);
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
    screenshot,
    quit,
    pause,
    reset,
    speed,     // cycle the speed (Tab)
    set_speed, // value: index into speeds
    set_model, // value: 0 auto, 1 DMG, 2 CGB
    mute,
    save_state,
    load_state,
    set_slot, // value: slot number
    debugger,
    vram,
    step,
    clear_breakpoints,
};

// One entry of the menu tree. The top layer is the menu bar (the categories),
// each category opens a drop-down list, and an entry with children opens a
// further submenu beside it. The tree is rebuilt from the current state each
// time it is needed, but its shape never changes, so a path of indices into
// it stays valid from frame to frame.
struct menu_node {
    std::string label;
    std::string hint; // shortcut or note, drawn right-aligned
    action id{action::quit};
    int value{};
    bool enabled{true};
    bool checked{};
    std::vector<menu_node> children;
};

// What the mouse is over. level -1: nothing, -2: the closed-menu button,
// 0: a category on the bar, d >= 1: entry `index` of the list at depth d.
struct menu_hit {
    int level{-1};
    int index{-1};
    bool operator==(const menu_hit&) const = default;
};

// An open list: its box and one rectangle per entry.
struct menu_list_layout {
    SDL_FRect box{};
    std::vector<SDL_FRect> rows;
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
constexpr color menu_bg{50, 53, 61};
constexpr color menu_border{96, 102, 118};
constexpr color panel_text{210, 210, 210};
constexpr color panel_title_text{160, 220, 255};
constexpr color panel_highlight_bg{30, 60, 40};
constexpr color panel_highlight_text{140, 255, 140};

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
    bool quit_{};
    bool menu_open_{};
    bool alt_armed_{};          // Alt went down with no other key since
    std::vector<int> menu_path_; // see menu_path_ notes in frontend_t::menu_lists()
    std::optional<menu_hit> pressed_;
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

    // ---- menu
    [[nodiscard]] std::vector<menu_node> menu_tree() const;
    [[nodiscard]] std::vector<SDL_FRect> menu_bar_rects(const std::vector<menu_node>& tree) const;
    [[nodiscard]] std::vector<menu_list_layout> menu_lists(const std::vector<menu_node>& tree) const;
    [[nodiscard]] menu_hit menu_hit_test(float x, float y) const;
    [[nodiscard]] const menu_node* menu_node_at(const std::vector<menu_node>& tree, std::size_t depth) const;
    void open_menu(bool from_keyboard);
    void close_menu();
    void menu_key(SDL_Scancode key);
    void menu_hover(const menu_hit& hit);
    void menu_mouse(const SDL_MouseButtonEvent& button);
    void activate(const menu_node& node);

    void trigger(action id, int value = 0);
    void handle_key(const SDL_KeyboardEvent& key);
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
    void draw_menu_bar();
    void draw_status_toast() const;
    [[nodiscard]] bool status_fresh() const;
    [[nodiscard]] static std::string fit_status_line(std::string line);
    void draw_menus();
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
                            : "Open a ROM: Ctrl+O, the File menu (Alt or F9), or drop a file here");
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

// ------------------------------------------------------------------ menu --
// A leaf entry, which runs an action, and an entry that opens a submenu.
menu_node item(std::string label, std::string hint, const action id, const int value = 0, const bool enabled = true,
               const bool checked = false) {
    return menu_node{std::move(label), std::move(hint), id, value, enabled, checked, {}};
}
menu_node submenu(std::string label, std::vector<menu_node> children, const bool enabled = true) {
    return menu_node{std::move(label), {}, action::quit, 0, enabled, false, std::move(children)};
}

std::vector<menu_node> frontend_t::menu_tree() const {
    const bool rom = rom_loaded();
    const bool paused = debugger_.paused();
    using pref = emulator_t::model_preference;
    const auto model = emulator_.preferred_model();

    std::vector<menu_node> speed;
    speed.reserve(speeds.size());
    for (std::size_t i = 0; i < speeds.size(); ++i) {
        speed.push_back(item(std::format("{}x", speeds.at(i)), i == 0 ? "" : "no sound", action::set_speed,
                             static_cast<int>(i), true, i == speed_index_));
    }
    std::vector<menu_node> slots;
    for (int i = 1; i <= state_slots; ++i) {
        const bool used = rom && std::filesystem::exists(state_path(i));
        slots.push_back(item(std::format("Slot {}", i), used ? "saved" : "empty", action::set_slot, i, true, i == slot_));
    }
    return {
        submenu("File", {
            item("Open ROM...", "Ctrl+O", action::open_rom),
            item(boot_loaded_ ? "Disable boot ROM" : "Load boot ROM...", "", action::boot_rom),
            item("Screenshot", "", action::screenshot, 0, rom),
            item("Quit", "", action::quit),
        }),
        submenu("Emulation", {
            item(paused ? "Run" : "Pause", "P", action::pause, 0, rom),
            item("Reset", "", action::reset, 0, rom),
            submenu(std::format("Speed ({}x)", speeds.at(speed_index_)), std::move(speed)),
            submenu("Model", {
                item("Auto", "", action::set_model, 0, true, model == pref::automatic),
                item("DMG", "", action::set_model, 1, true, model == pref::dmg),
                item("CGB", "", action::set_model, 2, true, model == pref::cgb),
            }),
            item("Mute", "", action::mute, 0, true, muted_),
        }),
        submenu("State", {
            item("Save state", "F2", action::save_state, 0, rom),
            item("Load state", "F4", action::load_state, 0, rom),
            submenu(std::format("Slot ({})", slot_), std::move(slots), rom),
        }),
        submenu("Debug", {
            item("Debugger", "F1", action::debugger, 0, true, view_ == view_mode::debugger),
            item("VRAM viewer", "", action::vram, 0, true, view_ == view_mode::vram),
            item("Step", "", action::step, 0, rom && paused),
            item("Clear breakpoints", "", action::clear_breakpoints, 0, !debugger_.breakpoints().empty()),
        }),
    };
}

std::vector<SDL_FRect> frontend_t::menu_bar_rects(const std::vector<menu_node>& tree) const {
    std::vector<SDL_FRect> rects;
    float x = toolbar_left;
    for (const auto& category : tree) {
        const float width = (static_cast<float>(category.label.size()) * glyph) + (2.0f * button_padding);
        rects.push_back(SDL_FRect{x, button_top, width, button_height});
        x += width + button_gap;
    }
    return rects;
}

// menu_path_ describes what is open. Empty: only the bar, nothing selected.
// Element 0 is the selected category. Element d (d >= 1) is the selected
// entry of the list at depth d, the children of the entry at depth d - 1;
// that list is shown because element d exists. Only the last element may be
// -1, which shows a list with nothing selected in it.
const menu_node* frontend_t::menu_node_at(const std::vector<menu_node>& tree, const std::size_t depth) const {
    // The node whose children form the list at `depth` (depth >= 1).
    const std::vector<menu_node>* list = &tree;
    const menu_node* node = nullptr;
    for (std::size_t d = 0; d < depth; ++d) {
        if (d >= menu_path_.size() || menu_path_.at(d) < 0 ||
            std::cmp_greater_equal(menu_path_.at(d), list->size())) {
            return nullptr;
        }
        node = &list->at(static_cast<std::size_t>(menu_path_.at(d)));
        list = &node->children;
    }
    return node;
}

std::vector<menu_list_layout> frontend_t::menu_lists(const std::vector<menu_node>& tree) const {
    std::vector<menu_list_layout> lists;
    const auto bar = menu_bar_rects(tree);
    for (std::size_t depth = 1; depth < menu_path_.size(); ++depth) {
        const menu_node* parent = menu_node_at(tree, depth);
        if (parent == nullptr || parent->children.empty()) {
            break;
        }
        std::size_t label_chars = 0;
        std::size_t hint_chars = 0;
        bool nested = false;
        for (const auto& child : parent->children) {
            label_chars = std::max(label_chars, child.label.size());
            hint_chars = std::max(hint_chars, child.hint.size());
            nested = nested || !child.children.empty();
        }
        // "* " check column, label, gap, hint, " >" submenu marker.
        const std::size_t chars = 2 + label_chars + (hint_chars > 0 ? 2 + hint_chars : 0) + (nested ? 2 : 0);
        const float width = (static_cast<float>(chars) * glyph) + (2.0f * menu_text_inset);
        const float height = (static_cast<float>(parent->children.size()) * menu_row_height) + (2.0f * menu_box_padding);
        float x = 0.0f;
        float y = 0.0f;
        if (depth == 1) {
            const auto& category = bar.at(static_cast<std::size_t>(menu_path_.front()));
            x = category.x;
            y = menu_bar_height;
        } else {
            // Beside the entry that opened it, or on its left if that would
            // leave the canvas.
            const auto& outer = lists.back();
            const auto& row = outer.rows.at(static_cast<std::size_t>(menu_path_.at(depth - 1)));
            x = outer.box.x + outer.box.w - 1.0f;
            if (x + width > canvas_width) {
                x = outer.box.x - width + 1.0f;
            }
            y = row.y - menu_box_padding;
        }
        x = std::clamp(x, 0.0f, canvas_width - width);
        y = std::clamp(y, 0.0f, canvas_height - height);
        menu_list_layout list{SDL_FRect{x, y, width, height}, {}};
        for (std::size_t i = 0; i < parent->children.size(); ++i) {
            list.rows.push_back(SDL_FRect{
                x + menu_border_width,
                y + menu_box_padding + (static_cast<float>(i) * menu_row_height),
                width - menu_borders,
                menu_row_height,
            });
        }
        lists.push_back(std::move(list));
    }
    return lists;
}

menu_hit frontend_t::menu_hit_test(const float x, const float y) const {
    const auto inside = [x, y](const SDL_FRect& r) {
        return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
    };
    if (!menu_open_) {
        return {}; // hidden: nothing to hit
    }
    const auto tree = menu_tree();
    // Deepest list first: submenus are drawn over their parents.
    const auto lists = menu_lists(tree);
    for (std::size_t depth = lists.size(); depth > 0; --depth) {
        const auto& list = lists.at(depth - 1);
        for (std::size_t i = 0; i < list.rows.size(); ++i) {
            if (inside(list.rows.at(i))) {
                return menu_hit{static_cast<int>(depth), static_cast<int>(i)};
            }
        }
        if (inside(list.box)) {
            return menu_hit{static_cast<int>(depth), -1}; // the border
        }
    }
    const auto bar = menu_bar_rects(tree);
    for (std::size_t i = 0; i < bar.size(); ++i) {
        if (inside(bar.at(i))) {
            return menu_hit{0, static_cast<int>(i)};
        }
    }
    return {};
}

void frontend_t::open_menu(const bool from_keyboard) {
    menu_open_ = true;
    menu_path_.clear();
    if (from_keyboard) {
        menu_path_.push_back(0);
    }
    // The menu takes the keyboard: no game button may stay held.
    release_keys(emulator_);
}

void frontend_t::close_menu() {
    menu_open_ = false;
    menu_path_.clear();
    pressed_.reset();
}

void frontend_t::activate(const menu_node& node) {
    if (!node.enabled || !node.children.empty()) {
        return;
    }
    close_menu();
    trigger(node.id, node.value);
}

void frontend_t::menu_key(const SDL_Scancode key) {
    const auto tree = menu_tree();
    const auto categories = static_cast<int>(tree.size());
    if (menu_path_.empty()) {
        if (key == SDL_SCANCODE_ESCAPE) {
            close_menu();
            return;
        }
        menu_path_.push_back(0);
        if (key == SDL_SCANCODE_LEFT || key == SDL_SCANCODE_RIGHT) {
            return; // the first press only selects the first category
        }
    }
    const std::size_t depth = menu_path_.size() - 1; // the level being navigated
    const menu_node* selected = nullptr;
    int list_size = categories;
    if (depth >= 1) {
        const menu_node* parent = menu_node_at(tree, depth);
        list_size = parent != nullptr ? static_cast<int>(parent->children.size()) : 0;
        if (menu_path_.back() >= 0 && menu_path_.back() < list_size && parent != nullptr) {
            selected = &parent->children.at(static_cast<std::size_t>(menu_path_.back()));
        }
    } else {
        selected = &tree.at(static_cast<std::size_t>(menu_path_.front()));
    }
    const auto switch_category = [&](const int step) {
        const int next = (menu_path_.front() + step + categories) % categories;
        const bool dropped = menu_path_.size() >= 2;
        menu_path_ = dropped ? std::vector<int>{next, 0} : std::vector<int>{next};
    };
    const auto open_children = [&] {
        if (selected != nullptr && selected->enabled && !selected->children.empty()) {
            menu_path_.push_back(0);
            return true;
        }
        return false;
    };
    switch (key) {
    case SDL_SCANCODE_ESCAPE:
        menu_path_.pop_back();
        if (menu_path_.empty()) {
            close_menu();
        }
        break;
    case SDL_SCANCODE_LEFT:
        if (depth >= 2) {
            menu_path_.pop_back();
        } else {
            switch_category(-1);
        }
        break;
    case SDL_SCANCODE_RIGHT:
        if (depth == 0 || !open_children()) {
            switch_category(1);
        }
        break;
    case SDL_SCANCODE_DOWN:
    case SDL_SCANCODE_UP:
        if (depth == 0) {
            (void)open_children();
        } else if (list_size > 0) {
            const int step = key == SDL_SCANCODE_DOWN ? 1 : -1;
            int from = menu_path_.back();
            if (from < 0) {
                from = step > 0 ? -1 : 0;
            }
            menu_path_.back() = (from + step + list_size) % list_size;
        }
        break;
    case SDL_SCANCODE_RETURN:
    case SDL_SCANCODE_KP_ENTER:
    case SDL_SCANCODE_SPACE:
        if (!open_children() && depth >= 1 && selected != nullptr) {
            const menu_node chosen = *selected; // activate() rebuilds nothing, but closes the path
            activate(chosen);
        }
        break;
    default:
        break;
    }
}

void frontend_t::menu_hover(const menu_hit& hit) {
    if (hit.level == 0) {
        if (menu_path_.size() >= 2 && menu_path_.front() != hit.index) {
            menu_path_ = {hit.index, -1}; // a drop-down is open: follow the mouse
        } else if (menu_path_.size() <= 1) {
            menu_path_ = {hit.index};
        }
        return;
    }
    if (hit.level < 1 || hit.index < 0) {
        return;
    }
    const auto depth = static_cast<std::size_t>(hit.level);
    if (menu_path_.size() > depth && menu_path_.at(depth) == hit.index) {
        return; // already selected: keep any submenu it opened
    }
    menu_path_.resize(depth + 1);
    menu_path_.at(depth) = hit.index;
    const auto tree = menu_tree();
    if (const menu_node* parent = menu_node_at(tree, depth); parent != nullptr) {
        const auto& entry = parent->children.at(static_cast<std::size_t>(hit.index));
        if (entry.enabled && !entry.children.empty()) {
            menu_path_.push_back(-1);
        }
    }
}

void frontend_t::menu_mouse(const SDL_MouseButtonEvent& button) {
    const auto hit = menu_hit_test(button.x, button.y);
    if (button.down) {
        pressed_ = hit;
        if (hit.level == -1) {
            if (menu_open_) {
                close_menu(); // a click outside the menu dismisses it
            }
        } else if (hit.level == 0) {
            const bool same = menu_path_.size() >= 2 && menu_path_.front() == hit.index;
            menu_path_ = same ? std::vector<int>{hit.index} : std::vector<int>{hit.index, -1};
        } else {
            menu_hover(hit);
        }
        return;
    }
    // A click: press and release on the same entry.
    if (menu_open_ && pressed_ == hit && hit.level >= 1 && hit.index >= 0) {
        const auto tree = menu_tree();
        if (const menu_node* parent = menu_node_at(tree, static_cast<std::size_t>(hit.level)); parent != nullptr) {
            const menu_node chosen = parent->children.at(static_cast<std::size_t>(hit.index));
            activate(chosen);
        }
    }
    pressed_.reset();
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
    constexpr std::size_t stamp_capacity = 32; // "YYYYMMDD-HHMMSS" and the terminator fit
    std::array<char, stamp_capacity> stamp{};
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

void frontend_t::trigger(const action id, const int value) {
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
    case action::screenshot:
        save_screenshot();
        break;
    case action::quit:
        quit_ = true;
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
    case action::set_slot: {
        slot_ = std::clamp(value, 1, state_slots);
        const bool used = std::filesystem::exists(state_path(slot_));
        set_status(std::format("State slot {} ({})", slot_, used ? "saved" : "empty"));
        break;
    }
    case action::speed:
    case action::set_speed:
        speed_index_ = id == action::speed ? (speed_index_ + 1) % speeds.size()
                                           : std::min(static_cast<std::size_t>(std::max(value, 0)), speeds.size() - 1);
        set_status(speed_index_ == 0 ? std::string("Normal speed")
                                     : std::format("Fast forward {}x (sound off)", speeds.at(speed_index_)));
        break;
    case action::mute:
        muted_ = !muted_;
        set_status(muted_ ? "Sound muted" : "Sound on");
        break;
    case action::set_model: {
        using pref = emulator_t::model_preference;
        pref next = pref::automatic;
        if (value == 1) {
            next = pref::dmg;
        } else if (value == 2) {
            next = pref::cgb;
        }
        if (next == emulator_.preferred_model()) {
            break;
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
    case action::debugger:
        set_view(view_mode::debugger);
        break;
    case action::vram:
        set_view(view_mode::vram);
        break;
    case action::clear_breakpoints:
        debugger_.clear_breakpoints();
        panel_.set_status("All breakpoints cleared");
        set_status("All breakpoints cleared");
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
        panel_.scroll_memory(-memory_page_rows);
        break;
    case SDL_SCANCODE_PAGEDOWN:
        panel_.scroll_memory(memory_page_rows);
        break;
    default:
        break;
    }
}

void frontend_t::handle_key(const SDL_KeyboardEvent& key) {
    const bool alt_key = key.scancode == SDL_SCANCODE_LALT || key.scancode == SDL_SCANCODE_RALT;
    if (!key.down) {
        // Alt pressed and released on its own toggles the menu (as in most
        // desktop applications); Alt+anything else does not.
        if (alt_key && alt_armed_) {
            alt_armed_ = false;
            menu_open_ ? close_menu() : open_menu(true);
            return;
        }
        set_key(emulator_, key.scancode, false); // always forward releases
        return;
    }
    if (alt_key) {
        alt_armed_ = !key.repeat;
        return;
    }
    alt_armed_ = false;
    if (key.scancode == SDL_SCANCODE_F9 && !key.repeat) {
        menu_open_ ? close_menu() : open_menu(true);
        return;
    }
    if (menu_open_) {
        // The menu has the keyboard; held arrows repeat.
        const bool arrow = key.scancode == SDL_SCANCODE_UP || key.scancode == SDL_SCANCODE_DOWN ||
                           key.scancode == SDL_SCANCODE_LEFT || key.scancode == SDL_SCANCODE_RIGHT;
        if (!key.repeat || arrow) {
            menu_key(key.scancode);
        }
        return;
    }
    if (key.repeat) {
        return;
    }
    const bool ctrl = (key.mod & SDL_KMOD_CTRL) != 0;
    // Menu shortcuts, available in every view.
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
            quit_ = true;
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
            if (debugger_.run_for(frame_cycles)) {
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
    check_sdl(SDL_SetRenderDrawColor(renderer_, c.r, c.g, c.b, SDL_ALPHA_OPAQUE) && SDL_RenderFillRect(renderer_, &rect),
              "SDL render failed");
}

void frontend_t::draw_text(const float x, const float y, const std::string& text, const color c) const {
    check_sdl(SDL_SetRenderDrawColor(renderer_, c.r, c.g, c.b, SDL_ALPHA_OPAQUE) && SDL_RenderDebugText(renderer_, x, y, text.c_str()),
              "SDL text render failed");
}

void frontend_t::draw_menu_bar() {
    if (!menu_open_) {
        draw_status_toast();
        return;
    }
    fill(SDL_FRect{0.0f, 0.0f, canvas_width, menu_bar_height}, toolbar_bg);
    const auto hover = menu_hit_test(mouse_x_, mouse_y_);
    const auto tree = menu_tree();
    const auto bar = menu_bar_rects(tree);
    for (std::size_t i = 0; i < tree.size(); ++i) {
        const bool selected = !menu_path_.empty() && std::cmp_equal(menu_path_.front(), i);
        const bool dropped = selected && menu_path_.size() >= 2;
        color bg = button_bg;
        if (dropped) {
            bg = button_active;
        } else if (selected || (hover.level == 0 && std::cmp_equal(hover.index, i))) {
            bg = button_hover;
        }
        fill(bar.at(i), bg);
        draw_text(bar.at(i).x + button_padding, bar.at(i).y + button_text_top, tree.at(i).label, text_normal);
    }
    const float hint_x = bar.back().x + bar.back().w + hint_gap;
    draw_text(hint_x, button_top + button_text_top, "Arrows, Enter, Esc", text_disabled);
    // Status line: the latest message for a few seconds, then a summary.
    std::string line = status_;
    if (!status_fresh() && rom_loaded()) {
        line = std::format("{} | {}{}{}{}", rom_path_.filename().string(),
                           emulator_.model() == hardware_model::cgb ? "CGB" : "DMG",
                           debugger_.paused() ? " | paused" : "",
                           speed_index_ != 0 ? std::format(" | {}x", speeds.at(speed_index_)) : "",
                           std::format(" | slot {}", slot_));
    }
    draw_text(status_left, status_top, fit_status_line(line), text_status);
}

void frontend_t::draw_status_toast() const {
    if (!status_fresh() || status_.empty()) {
        return;
    }
    const float top = canvas_height - status_toast_height;
    fill(SDL_FRect{0.0f, top, canvas_width, status_toast_height}, toolbar_bg);
    draw_text(status_left, top + status_toast_padding, fit_status_line(status_), text_status);
}

bool frontend_t::status_fresh() const {
    return std::chrono::steady_clock::now() - status_time_ <= status_lifetime;
}

std::string frontend_t::fit_status_line(std::string line) {
    const auto max_chars = static_cast<std::size_t>((canvas_width - (2.0f * status_left)) / glyph);
    if (line.size() > max_chars) {
        constexpr std::string_view ellipsis = "...";
        line = std::string(line.substr(0, max_chars - ellipsis.size())) + std::string(ellipsis);
    }
    return line;
}

void frontend_t::draw_menus() {
    if (!menu_open_) {
        return;
    }
    const auto tree = menu_tree();
    const auto lists = menu_lists(tree);
    for (std::size_t depth = 1; depth <= lists.size(); ++depth) {
        const auto& list = lists.at(depth - 1);
        const menu_node* parent = menu_node_at(tree, depth);
        if (parent == nullptr) {
            break;
        }
        fill(list.box, menu_border);
        const SDL_FRect interior{
            list.box.x + menu_border_width,
            list.box.y + menu_border_width,
            list.box.w - menu_borders,
            list.box.h - menu_borders,
        };
        fill(interior, menu_bg);
        const int selected = menu_path_.at(depth);
        for (std::size_t i = 0; i < parent->children.size(); ++i) {
            const auto& entry = parent->children.at(i);
            const auto& row = list.rows.at(i);
            if (std::cmp_equal(selected, i)) {
                fill(row, entry.enabled ? button_hover : button_bg);
            }
            const float text_y = row.y + ((menu_row_height - glyph) / 2.0f);
            const float left = list.box.x + menu_text_inset;
            const float right = list.box.x + list.box.w - menu_text_inset;
            const color c = entry.enabled ? text_normal : text_disabled;
            if (entry.checked) {
                draw_text(left, text_y, "*", text_status);
            }
            draw_text(left + check_column_width, text_y, entry.label, c);
            float hint_right = right;
            if (!entry.children.empty()) {
                draw_text(right - glyph, text_y, ">", c);
            }
            // The submenu marker column is reserved whenever the list has one.
            const bool nested = std::ranges::any_of(parent->children, [](const menu_node& n) {
                return !n.children.empty();
            });
            if (nested) {
                hint_right -= submenu_column_width;
            }
            if (!entry.hint.empty()) {
                draw_text(hint_right - (static_cast<float>(entry.hint.size()) * glyph), text_y, entry.hint,
                          text_disabled);
            }
        }
    }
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
            pixels_.at(i) = (expand(0) << rgba_red_shift) | (expand(rgb555_green_shift) << rgba_green_shift) |
                            (expand(rgb555_blue_shift) << rgba_blue_shift) | rgba_opaque;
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
        constexpr float title_top = 270.0f;
        constexpr float hint_top = 290.0f;
        const auto centred = [](const std::string_view text) {
            return std::midpoint(0.0f, canvas_width - (static_cast<float>(text.size()) * glyph));
        };
        constexpr std::string_view title = "No ROM loaded";
        constexpr std::string_view hint = "Press Ctrl+O, open the menu with Alt or F9, or drop a ROM";
        draw_text(centred(title), content_top + title_top, std::string(title), text_disabled);
        draw_text(centred(hint), content_top + hint_top, std::string(hint), text_disabled);
        return;
    }
    update_lcd_pixels();
    check_sdl(SDL_UpdateTexture(lcd_, nullptr, pixels_.data(), static_cast<int>(ppu_t::width * sizeof(std::uint32_t))),
              "SDL texture update failed");
    const SDL_FRect target{0.0f, content_top, canvas_width, content_height};
    check_sdl(SDL_RenderTexture(renderer_, lcd_, nullptr, &target), "SDL render failed");
}

void frontend_t::draw_debugger() {
    const auto panel = panel_.compose(debugger_);
    for (std::size_t row = 0; row < debugger_view_t::rows; ++row) {
        const auto& line = panel.lines.at(row);
        if (line.empty()) {
            continue;
        }
        const float y = content_top + (static_cast<float>(row) * glyph);
        color c = panel_text;
        if (std::cmp_equal(row, panel.highlight_row)) {
            fill(SDL_FRect{0.0f, y, canvas_width, glyph}, panel_highlight_bg);
            c = panel_highlight_text;
        } else if (row == 0) {
            c = panel_title_text;
        }
        draw_text(0.0f, y, line, c);
    }
}

void frontend_t::draw_vram() {
    // Tile data as raw colour numbers 0-3 (white..black), independent of the
    // palettes, so the stored graphics are visible as they are.
    constexpr std::array<std::uint32_t, 4> shades{0xFFFFFFFFu, 0xAAAAAAFFu, 0x555555FFu, 0x000000FFu};
    std::vector<std::uint32_t> image(static_cast<std::size_t>(vram_texture_width) * vram_bank_height, vram_background);
    const unsigned banks = emulator_.model() == hardware_model::cgb ? 2u : 1u;
    const auto& bus = emulator_.bus();
    for (unsigned bank = 0; bank < banks; ++bank) {
        const int origin_x = static_cast<int>(bank) * (vram_bank_width + vram_bank_gap);
        for (int tile = 0; tile < vram_tiles; ++tile) {
            const int tile_x = origin_x + ((tile % vram_tiles_per_row) * tile_px);
            const int tile_y = (tile / vram_tiles_per_row) * tile_px;
            for (int row = 0; row < tile_px; ++row) {
                const auto offset = static_cast<std::uint16_t>((tile * static_cast<int>(tiles::bytes)) +
                                                               (row * static_cast<int>(tiles::bytes_per_row)));
                const unsigned low = bus.vram_byte(bank, offset);
                const unsigned high = bus.vram_byte(bank, static_cast<std::uint16_t>(offset + 1));
                for (int column = 0; column < tile_px; ++column) {
                    const unsigned bit = (tiles::size_px - 1u) - static_cast<unsigned>(column); // pixel 0 is bit 7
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
    const float width = static_cast<float>(source_width) * vram_scale;
    const float x = (canvas_width - width) / 2.0f;
    const float image_height = static_cast<float>(vram_bank_height) * vram_scale;
    const SDL_FRect target{x, content_top + vram_image_top, width, image_height};
    check_sdl(SDL_RenderTexture(renderer_, vram_texture_, &source, &target), "SDL render failed");
    const float text_x = std::min(x, vram_info_max_left);
    draw_text(x, content_top + vram_title_top, "VRAM tiles $8000-$97FF (bank 0)", text_status);
    if (banks == 2) {
        draw_text(x + (static_cast<float>(vram_bank_width + vram_bank_gap) * vram_scale), content_top + vram_title_top,
                  "bank 1", text_status);
    }
    const auto& state = debugger_.state();
    draw_text(text_x, content_top + vram_image_top + image_height + vram_registers_gap,
              std::format("LCDC={} STAT={} LY={} SCX={} SCY={} WX={} WY={} BGP={}", hex2(state.lcdc),
                          hex2(state.stat), hex2(state.ly), hex2(bus.read_unrestricted(io::scx)),
                          hex2(bus.read_unrestricted(io::scy)), hex2(bus.read_unrestricted(io::wx)),
                          hex2(bus.read_unrestricted(io::wy)), hex2(bus.read_unrestricted(io::bgp))),
              text_normal);
    draw_text(text_x, content_top + vram_image_top + image_height + vram_note_gap,
              "Shown as raw colour numbers (palettes not applied). Esc closes.", text_disabled);
}

void frontend_t::draw() {
    check_sdl(SDL_SetRenderDrawColor(renderer_, 0, 0, 0, SDL_ALPHA_OPAQUE) && SDL_RenderClear(renderer_), "SDL render failed");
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
    draw_menu_bar();
    draw_menus();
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
    SDL_Event event{};
    while (!quit_ && emulator_.running()) {
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_MOUSE_MOTION || event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
                SDL_ConvertEventToRenderCoordinates(renderer_, &event);
            }
            switch (event.type) {
            case SDL_EVENT_QUIT:
                quit_ = true;
                break;
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP:
                handle_key(event.key);
                break;
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                alt_armed_ = false; // e.g. Alt+Tab: the release goes elsewhere
                break;
            case SDL_EVENT_MOUSE_MOTION:
                mouse_x_ = event.motion.x;
                mouse_y_ = event.motion.y;
                if (menu_open_) {
                    menu_hover(menu_hit_test(mouse_x_, mouse_y_));
                }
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
                alt_armed_ = false;
                menu_mouse(event.button);
                break;
            }
            case SDL_EVENT_DROP_FILE:
                if (event.drop.data != nullptr) {
                    const std::filesystem::path dropped(event.drop.data);
                    const auto size = std::filesystem::is_regular_file(dropped) ? std::filesystem::file_size(dropped) : 0;
                    // 256- and 2304-byte files are boot ROMs; anything else is a cartridge.
                    if (size == memory_map::boot_rom_dmg_size || size == memory_map::boot_rom_cgb_size) {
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
