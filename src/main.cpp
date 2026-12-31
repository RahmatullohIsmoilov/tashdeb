// Opens the window, draws one frame after the other and scales everything to the display.
#include "backend/debug_worker.hpp"
#include "backend/system_settings.hpp"
#include "core/trace_timeline.hpp"
#include "ui/app_ui.hpp"
#include "ui/language.hpp"

#include <SDL.h>
#include <SDL_opengl.h>
#include <Zydis/Zydis.h>
#include <imgui.h>
#include <imgui_impl_opengl3.h>
#include <imgui_impl_sdl2.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tashdeb {
namespace {

constexpr int kWindowWidth = 1400;  // at 100% scale
constexpr int kWindowHeight = 860;
constexpr Uint64 kIdleAfterMs = 1000;
constexpr Uint64 kRestAfterMs = 5000;

struct Options {
    std::string target;
    std::vector<std::string> target_args;
    std::string language_file;  // a translation to try
    float scale = 0;  // 0 = ask the system
    bool show_version = false;
    bool show_help = false;
};

void print_usage() {
    std::printf(
        "usage: tashdeb [--scale <factor>] [--language-file <file>]\n"
        "               [--target <path> [arguments of the target...]]\n"
        "       tashdeb --version\n");
}

std::optional<Options> parse_options(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option = argv[i];
        if (option == "--version") {
            options.show_version = true;
        } else if (option == "--help" || option == "-h") {
            options.show_help = true;
        } else if (option == "--scale" && i + 1 < argc) {
            options.scale = std::strtof(argv[++i], nullptr);
            if (!(options.scale >= 0.5F && options.scale <= 4.0F)) {
                std::fprintf(stderr, "tashdeb: --scale takes a number from 0.5 to 4\n");
                return std::nullopt;
            }
        } else if (option == "--language-file" && i + 1 < argc) {
            options.language_file = argv[++i];
        } else if (option == "--target" && i + 1 < argc) {
            options.target = argv[i + 1];
            options.target_args.assign(argv + i + 2, argv + argc);
            break;  // the rest belongs to the target
        } else {
            std::fprintf(stderr, "tashdeb: cannot use '%s'\n", argv[i]);
            print_usage();
            return std::nullopt;
        }
    }
    return options;
}

void print_versions() {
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
}

// ---------------------------------------------------------------------------
// Language
// ---------------------------------------------------------------------------

struct SdlFree {
    void operator()(void* memory) const { SDL_free(memory); }
};

std::optional<std::string> read_file(const std::string& path) {
    std::size_t size = 0;
    const std::unique_ptr<void, SdlFree> content(SDL_LoadFile(path.c_str(), &size));
    if (!content) {
        return std::nullopt;
    }
    return std::string(static_cast<const char*>(content.get()), size);
}

void save_language(const std::string& code) {
    const std::string path = language_setting();
    SDL_RWops* file =
        path.empty() || !make_settings_folder() ? nullptr : SDL_RWFromFile(path.c_str(), "wb");
    const bool is_written =
        file != nullptr && SDL_RWwrite(file, code.data(), 1, code.size()) == code.size();
    if ((file != nullptr && SDL_RWclose(file) != 0) || !is_written) {
        std::fprintf(stderr, "tashdeb: cannot save the language in '%s'\n", path.c_str());
    }
}

// The one the user picked before, or else English.
std::string first_language() {
    const auto saved = read_file(language_setting());
    const auto& known = languages();
    return saved && std::ranges::find(known, *saved, &Language::code) != known.end() ? *saved
                                                                                    : "en";
}

// Tells a translator what is wrong with the file and shows the rest of it.
std::optional<std::string> try_language_file(const std::string& path) {
    auto content = read_file(path);
    if (!content) {
        std::fprintf(stderr, "tashdeb: cannot read '%s'\n", path.c_str());
        return std::nullopt;
    }
    const LanguageReport report = check_language(*content);
    for (const std::string& problem : report.problems) {
        std::printf("%s\n", problem.c_str());
    }
    for (const std::string_view name : report.missing) {
        std::printf("not translated: %.*s\n", static_cast<int>(name.size()), name.data());
    }
    std::printf("%zu problems, %zu of %zu texts translated\n", report.problems.size(),
                kTextCount - report.missing.size(), kTextCount);
    std::fflush(stdout);
    std::string code = "file";  // not the name of any language, so none is replaced
    add_language(code, std::move(*content));
    return code;
}

// ---------------------------------------------------------------------------
// Window
// ---------------------------------------------------------------------------

struct WindowDeleter {
    void operator()(SDL_Window* window) const { SDL_DestroyWindow(window); }
};
struct GlContextDeleter {
    using pointer = SDL_GLContext;
    void operator()(SDL_GLContext context) const { SDL_GL_DeleteContext(context); }
};
struct SdlSession {
    SdlSession() = default;
    ~SdlSession() { SDL_Quit(); }
    SdlSession(const SdlSession&) = delete;
    SdlSession& operator=(const SdlSession&) = delete;
};

struct GlWindow {
    std::unique_ptr<SDL_Window, WindowDeleter> window;
    std::unique_ptr<void, GlContextDeleter> context;  // destroyed first
};

bool is_video_driver(const char* name) {
    const char* current = SDL_GetCurrentVideoDriver();
    return current != nullptr && std::strcmp(current, name) == 0;
}

// The text scale chosen in the desktop settings. SDL reports the physical density of
// the monitor on X11 instead, which would make text huge on a dense laptop screen
// that is set to 100%.
float x11_text_scale() {
    float scale = 1.0F;
    void* library = SDL_LoadObject("libX11.so.6");
    if (library == nullptr) {
        return scale;
    }
    using OpenDisplay = void* (*)(const char*);
    using CloseDisplay = int (*)(void*);
    using ResourceString = char* (*)(void*);
    const auto open = reinterpret_cast<OpenDisplay>(SDL_LoadFunction(library, "XOpenDisplay"));
    const auto close = reinterpret_cast<CloseDisplay>(SDL_LoadFunction(library, "XCloseDisplay"));
    const auto resources =
        reinterpret_cast<ResourceString>(SDL_LoadFunction(library, "XResourceManagerString"));
    if (open != nullptr && close != nullptr && resources != nullptr) {
        if (void* display = open(nullptr)) {
            const char* text = resources(display);
            const char* entry = text != nullptr ? std::strstr(text, "Xft.dpi:") : nullptr;
            if (entry != nullptr) {
                scale = std::strtof(entry + std::strlen("Xft.dpi:"), nullptr) / 96.0F;
            }
            close(display);
        }
    }
    SDL_UnloadObject(library);
    return scale;
}

// Pixels per window unit. Above 1 on Wayland, where windows are measured in points.
float pixel_ratio(SDL_Window* window) {
    int width = 0;
    int height = 0;
    int pixel_width = 0;
    int pixel_height = 0;
    SDL_GetWindowSize(window, &width, &height);
    SDL_GL_GetDrawableSize(window, &pixel_width, &pixel_height);
    return width > 0 && pixel_width > 0
               ? static_cast<float>(pixel_width) / static_cast<float>(width)
               : 1.0F;
}

// The scale of a display where one window unit is one pixel (Windows and X11).
float desktop_scale(int display) {
    if (is_video_driver("wayland")) {
        return 1.0F;
    }
    float scale = 1.0F;
    if (is_video_driver("x11")) {
        static const float text_scale = x11_text_scale();
        scale = text_scale;
    } else if (float dpi = 0; SDL_GetDisplayDPI(display, &dpi, nullptr, nullptr) == 0) {
        scale = dpi / 96.0F;
    }
    return std::isfinite(scale) ? std::clamp(scale, 1.0F, 4.0F) : 1.0F;
}

float display_scale(SDL_Window* window, float wanted) {
    return wanted > 0 ? wanted
                      : pixel_ratio(window) *
                            desktop_scale(std::max(SDL_GetWindowDisplayIndex(window), 0));
}

GlWindow open_window(float wanted_scale) {
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    // Flat drawing needs no depth buffer. SDL asks for one by default, which costs memory.
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);

    const float scale = wanted_scale > 0 ? wanted_scale : desktop_scale(0);
    int width = static_cast<int>(kWindowWidth * scale);
    int height = static_cast<int>(kWindowHeight * scale);
    if (SDL_Rect usable{}; SDL_GetDisplayUsableBounds(0, &usable) == 0) {
        width = std::min(width, usable.w * 94 / 100);
        height = std::min(height, usable.h * 90 / 100);
    }
    GlWindow result;
    result.window.reset(SDL_CreateWindow(
        "Tashdeb", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, width, height,
        SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI));
    if (result.window) {
        SDL_SetWindowMinimumSize(result.window.get(), std::min(width, 640),
                                 std::min(height, 480));
        result.context.reset(SDL_GL_CreateContext(result.window.get()));
    }
    return result;
}

// Tries the preferred display system first and then the other one, because a virtual
// machine may offer OpenGL 3.3 through only one of them.
GlWindow open_window_on_any_display(float wanted_scale) {
#ifdef TASHDEB_PREFER_WAYLAND
    constexpr std::array<const char*, 2> kDrivers = {"wayland", "x11"};
#else
    constexpr std::array<const char*, 2> kDrivers = {"x11", "wayland"};
#endif
    const bool can_choose = std::strcmp(SDL_GetPlatform(), "Linux") == 0 &&
                            SDL_getenv("SDL_VIDEODRIVER") == nullptr;
    std::string errors;
    for (std::size_t i = 0; i < (can_choose ? kDrivers.size() : 1); ++i) {
        if (can_choose) {
            SDL_SetHint(SDL_HINT_VIDEODRIVER, kDrivers[i]);
        }
        if (SDL_InitSubSystem(SDL_INIT_VIDEO) == 0) {
            GlWindow result = open_window(wanted_scale);
            if (result.context) {
                return result;
            }
            errors += std::string(SDL_GetCurrentVideoDriver()) + ": " + SDL_GetError() + "\n";
            result = {};
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
        } else {
            errors += (can_choose ? std::string(kDrivers[i]) + ": " : std::string()) +
                      SDL_GetError() + "\n";
        }
    }
    SDL_SetError("%s", errors.c_str());
    return {};
}

int report_no_window() {
    const std::string text =
        std::string("Tashdeb needs a display with OpenGL 3.3.\n\n") + SDL_GetError() +
        (std::strcmp(SDL_GetPlatform(), "Linux") == 0
             ? "\nIn a virtual machine, try software drawing:\n"
               "LIBGL_ALWAYS_SOFTWARE=1 ./build/tashdeb"
             : "\nUpdate the driver of your graphics card.");
    std::fprintf(stderr, "%s\n", text.c_str());
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Tashdeb", text.c_str(), nullptr);
    return 1;
}

// ---------------------------------------------------------------------------
// Frames
// ---------------------------------------------------------------------------

struct ImGuiSession {
    explicit ImGuiSession(const GlWindow& target) {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        // One window with docked panels. Panels in windows of their own stay off:
        // Wayland does not let a program choose where its windows go.
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.ConfigFlags &= ~ImGuiConfigFlags_ViewportsEnable;
        io.IniFilename = nullptr;  // no files in the user's working directory
        io.Fonts->AddFontDefaultVector();  // monospaced, sharp at any scale
        ImGui_ImplSDL2_InitForOpenGL(target.window.get(), target.context.get());
        ImGui_ImplOpenGL3_Init("#version 330 core");
    }
    ~ImGuiSession() {
        ImGui_ImplOpenGL3_Shutdown();
        ImGui_ImplSDL2_Shutdown();
        ImGui::DestroyContext();
    }
    ImGuiSession(const ImGuiSession&) = delete;
    ImGuiSession& operator=(const ImGuiSession&) = delete;
};

// Keeps the frame rate at the refresh rate where waiting for the display does not
// work, as in many virtual machines. Otherwise the loop would use a whole CPU core.
class FramePacer {
public:
    explicit FramePacer(SDL_Window* window) {
        SDL_DisplayMode mode{};
        if (SDL_GetWindowDisplayMode(window, &mode) == 0 && mode.refresh_rate >= 30) {
            period_ = 1.0 / mode.refresh_rate;
        }
    }
    // After a pause in which nothing was drawn.
    void restart() { last_ = SDL_GetPerformanceCounter(); }
    void wait() {
        const double left = period_ - seconds_since(last_);
        // A display that already made us wait leaves almost nothing.
        if (left > period_ * 0.25) {
            const Uint64 start = last_;
            SDL_Delay(static_cast<Uint32>(left * 1000.0));
            while (seconds_since(start) < period_) {
                SDL_Delay(0);
            }
        }
        last_ = SDL_GetPerformanceCounter();
    }

private:
    static double seconds_since(Uint64 start) {
        return static_cast<double>(SDL_GetPerformanceCounter() - start) /
               static_cast<double>(SDL_GetPerformanceFrequency());
    }
    double period_ = 1.0 / 60.0;
    Uint64 last_ = SDL_GetPerformanceCounter();
};

// Dear ImGui works in pixels here, so that lines and digits fall on whole pixels at
// every scale. SDL reports the mouse in window units.
void to_pixels(SDL_Event& event, float ratio) {
    if (event.type == SDL_MOUSEMOTION) {
        event.motion.x = static_cast<Sint32>(static_cast<float>(event.motion.x) * ratio);
        event.motion.y = static_cast<Sint32>(static_cast<float>(event.motion.y) * ratio);
    }
}

bool changes_scale(const SDL_Event& event) {
    return event.type == SDL_DISPLAYEVENT ||
           (event.type == SDL_WINDOWEVENT &&
            (event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
             event.window.event == SDL_WINDOWEVENT_DISPLAY_CHANGED));
}

void begin_frame(SDL_Window* window, bool after_idle) {
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplSDL2_NewFrame();
    int width = 0;
    int height = 0;
    SDL_GL_GetDrawableSize(window, &width, &height);
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {static_cast<float>(width), static_cast<float>(height)};
    io.DisplayFramebufferScale = {1, 1};
    if (after_idle) {
        io.DeltaTime = 1.0F / 60.0F;  // the time without frames was not a slow frame
    }
    ImGui::NewFrame();
}

// The few OpenGL functions used here. They are looked up while Tashdeb runs, because a
// program that is linked to OpenGL does not even start where that library is missing.
struct Gl {
    decltype(&::glViewport) viewport = find<decltype(&::glViewport)>("glViewport");
    decltype(&::glClearColor) clear_color = find<decltype(&::glClearColor)>("glClearColor");
    decltype(&::glClear) clear = find<decltype(&::glClear)>("glClear");
    decltype(&::glGetString) get_string = find<decltype(&::glGetString)>("glGetString");

    [[nodiscard]] bool is_complete() const {
        return viewport != nullptr && clear_color != nullptr && clear != nullptr &&
               get_string != nullptr;
    }

private:
    template <typename Function>
    static Function find(const char* name) {
        return reinterpret_cast<Function>(SDL_GL_GetProcAddress(name));
    }
};

void end_frame(SDL_Window* window, const Gl& gl) {
    ImGui::Render();
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    gl.viewport(0, 0, static_cast<int>(size.x), static_cast<int>(size.y));
    gl.clear_color(0x0B / 255.0F, 0x11 / 255.0F, 0x20 / 255.0F, 1.0F);
    gl.clear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    SDL_GL_SwapWindow(window);
}

int run(const Options& options) {
    // One window unit is one pixel on Windows, on every monitor. Must be set early.
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
    // Ctrl+C in the terminal always ends Tashdeb, even behind a message box. The
    // operating system then ends the target as well.
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    const SdlSession sdl;
    std::string language;
    if (options.language_file.empty()) {
        language = first_language();
    } else if (const auto code = try_language_file(options.language_file)) {
        language = *code;
    } else {
        return 2;
    }
    const GlWindow target = open_window_on_any_display(options.scale);
    if (!target.context) {
        return report_no_window();
    }
    const Gl gl;  // needs the context
    if (!gl.is_complete()) {
        return report_no_window();
    }
    SDL_Window* window = target.window.get();
    if (SDL_GL_SetSwapInterval(-1) != 0) {
        SDL_GL_SetSwapInterval(1);
    }
    const ImGuiSession imgui(target);
    std::printf("OpenGL %s on %s (%s)\n",
                reinterpret_cast<const char*>(gl.get_string(GL_VERSION)),
                reinterpret_cast<const char*>(gl.get_string(GL_RENDERER)),
                SDL_GetCurrentVideoDriver());
    std::fflush(stdout);

    float scale = display_scale(window, options.scale);
    apply_theme(scale);

    TraceTimeline timeline;
    DebugWorker worker(timeline);
    AppUi ui(worker, timeline);
    if (language != "en") {
        ui.set_language(language);
    }
    if (!options.target.empty()) {
        ui.launch(options.target, options.target_args);
    }

    FramePacer pacer(window);
    Uint64 last_change = SDL_GetTicks64();
    bool was_idle = false;
    bool is_resting = false;
    for (;;) {
        // With the target stopped, no animation and no input, every frame would be the same. Drawing
        // it again costs a lot where the CPU draws, as in most virtual machines.
        if (worker.busy() || ui.is_animating() || ImGui::GetIO().WantTextInput) {
            last_change = SDL_GetTicks64();
        } else if (SDL_GetTicks64() - last_change > kIdleAfterMs) {
            if (!std::exchange(was_idle, true)) {
                release_unused_memory();
            }
            if (!is_resting && SDL_GetTicks64() - last_change > kRestAfterMs) {
                is_resting = true;
                hand_back_memory();
            }
            if (SDL_WaitEventTimeout(nullptr, 500) == 0 && !ui.check_path()) {
                continue;
            }
        }
        SDL_Event event;
        while (SDL_PollEvent(&event) != 0) {
            last_change = SDL_GetTicks64();
            to_pixels(event, pixel_ratio(window));
            ImGui_ImplSDL2_ProcessEvent(&event);
            if (event.type == SDL_QUIT) {
                return 0;
            }
            if (changes_scale(event)) {
                if (const float now = display_scale(window, options.scale); now != scale) {
                    scale = now;
                    apply_theme(scale);
                }
            }
        }
        if ((SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0) {
            SDL_WaitEventTimeout(nullptr, 100);
            continue;
        }
        if (was_idle) {
            pacer.restart();
            is_resting = false;
        }
        ui.prepare_frame();
        begin_frame(window, std::exchange(was_idle, false));
        ui.draw();
        end_frame(window, gl);
        if (const std::string picked = ui.take_picked_language(); !picked.empty()) {
            save_language(picked);
        }
        pacer.wait();
    }
}

}  // namespace
}  // namespace tashdeb

int main(int argc, char* argv[]) {
    const auto options = tashdeb::parse_options(argc, argv);
    if (!options) {
        return 2;
    }
    if (options->show_help) {
        tashdeb::print_usage();
        return 0;
    }
    if (options->show_version) {
        tashdeb::print_versions();
        return 0;
    }
    tashdeb::close_own_console();
    return tashdeb::run(*options);
}
