// Prints the version of Tashdeb and of every library linked into it.
// The debugger window replaces this in Phase 4.
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <Zydis/Zydis.h>
#include <imgui.h>

#include <cstdio>

int main() {
    SDL_version sdl{};
    SDL_GetVersion(&sdl);
    const ZyanU64 zydis = ZydisGetVersion();

    std::printf("Tashdeb %s\n", TASHDEB_VERSION);
    std::printf("SDL %d.%d.%d\n", sdl.major, sdl.minor, sdl.patch);
    std::printf("Dear ImGui %s\n", ImGui::GetVersion());
    std::printf("Zydis %d.%d.%d\n", static_cast<int>(ZYDIS_VERSION_MAJOR(zydis)),
                static_cast<int>(ZYDIS_VERSION_MINOR(zydis)),
                static_cast<int>(ZYDIS_VERSION_PATCH(zydis)));

    std::printf("video drivers:");
    for (int i = 0; i < SDL_GetNumVideoDrivers(); ++i) {
        std::printf(" %s", SDL_GetVideoDriver(i));
    }
    std::printf("\n");
    return 0;
}
