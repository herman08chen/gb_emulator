#ifndef GB_EMULATOR_FRONTEND_SDL_H
#define GB_EMULATOR_FRONTEND_SDL_H

#include <filesystem>

namespace gb {
class emulator_t;

int run_sdl_frontend(emulator_t& emulator, const std::filesystem::path& save_path);
} // namespace gb

#endif
