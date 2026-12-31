// Drives the whole user interface without a window: real keys, a real worker and real
// targets. Usage: test_app_ui <target_micro> <target_edge>
#include "backend/debug_worker.hpp"
#include "backend/folder_listing.hpp"
#include "backend/system_fonts.hpp"
#include "core/trace_timeline.hpp"
#include "ui/app_ui.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace tashdeb;
using namespace std::chrono_literals;

namespace {

int g_checks = 0;
int g_failures = 0;
std::string g_micro;
std::string g_edge;
thread_local std::uint64_t t_allocations = 0;  // the worker thread has its own count

// While this is set, every allocation of the thread is printed, to find its cause.
thread_local const char* t_expect_none = nullptr;

void* counted_malloc(std::size_t size, const char* by) {
    ++t_allocations;
    if (const char* phase = std::exchange(t_expect_none, nullptr)) {  // printf may allocate
        std::printf("  %s: %s allocated %zu bytes\n", phase, by, size);
        t_expect_none = phase;
    }
    return std::malloc(size != 0 ? size : 1);
}

bool check(bool ok, const char* expression, int line) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL test_app_ui.cpp:%d: %s\n", line, expression);
        std::fflush(stdout);
    }
    return ok;
}

#define CHECK(expression) check((expression), #expression, __LINE__)
#define REQUIRE(expression)                          \
    if (!check((expression), #expression, __LINE__)) \
    return

// Dear ImGui with a renderer that accepts everything and draws nothing.
struct Interface {
    TraceTimeline timeline;
    DebugWorker worker{timeline};
    AppUi ui{worker, timeline};

    explicit Interface(float scale = 1.0F, ImVec2 size = {1400, 860}) {
        ImGui::SetAllocatorFunctions([](std::size_t bytes, void*) { return counted_malloc(bytes, "Dear ImGui"); },
                                     [](void* memory, void*) { std::free(memory); });
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.IniFilename = nullptr;
        io.DisplaySize = size;
        io.Fonts->AddFontDefaultVector();
        apply_theme(scale);
        frame();
    }
    ~Interface() { ImGui::DestroyContext(); }
    Interface(const Interface&) = delete;
    Interface& operator=(const Interface&) = delete;

    void frame() {
        ImGui::GetIO().DeltaTime = 1.0F / 60.0F;
        ui.prepare_frame();
        ImGui::NewFrame();
        ui.draw();
        ImGui::Render();
        for (ImTextureData* texture : ImGui::GetPlatformIO().Textures) {
            if (texture->Status == ImTextureStatus_WantDestroy) {
                texture->SetTexID(ImTextureID_Invalid);
                texture->SetStatus(ImTextureStatus_Destroyed);
            } else if (texture->Status != ImTextureStatus_Destroyed) {
                texture->SetTexID(1);
                texture->SetStatus(ImTextureStatus_OK);
            }
        }
    }
    bool frames_until(const std::function<bool()>& done) {
        const auto deadline = std::chrono::steady_clock::now() + 20s;
        while (!done()) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(1ms);
            frame();
        }
        frame();
        return true;
    }
    bool settle() {
        frame();
        return frames_until([this] { return !worker.busy(); });
    }
    void press(ImGuiKey key) {
        ImGui::GetIO().AddKeyEvent(key, true);
        frame();
        ImGui::GetIO().AddKeyEvent(key, false);
        frame();
    }
    void click(ImVec2 position) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(position.x, position.y);
        frame();
        io.AddMouseButtonEvent(0, true);
        frame();
        io.AddMouseButtonEvent(0, false);
        frame();
    }
    bool launch(const std::string& path, std::vector<std::string> args = {}) {
        ui.launch(path, std::move(args));
        return settle() && worker.status().state == WorkerState::Stopped;
    }
    [[nodiscard]] std::uint64_t reg(RegisterId id) const { return ui.registers().get(id); }
};

void test_step_and_rewind() {
    Interface app;
    CHECK(!app.ui.instruction());
    app.press(ImGuiKey_F10);  // nothing is loaded: no key may do anything
    app.press(ImGuiKey_F9);
    app.press(ImGuiKey_Space);
    CHECK(app.worker.status().state == WorkerState::NoTarget);

    REQUIRE(app.launch(g_micro));
    REQUIRE(app.ui.instruction().has_value());
    CHECK(std::string(app.ui.instruction()->text.data()) == "mov ecx, 0x40");
    const std::uint64_t start = app.reg(RegisterId::RIP);

    for (int i = 0; i < 5; ++i) {
        app.press(ImGuiKey_F10);
        REQUIRE(app.settle());
    }
    CHECK(app.timeline.size() == 5);
    CHECK(app.reg(RegisterId::RCX) == 64);
    CHECK(app.reg(RegisterId::RIP) == start + 0x12);

    for (int i = 0; i < 9; ++i) {  // more than there is
        app.press(ImGuiKey_F9);
    }
    CHECK(app.ui.is_rewound());
    CHECK(app.reg(RegisterId::RIP) == start);
    CHECK(!app.ui.can_collapse());
    CHECK(app.worker.status().steps == 5);  // the program did not move

    for (int i = 0; i < 5; ++i) {
        CHECK(app.ui.is_rewound());
        app.press(ImGuiKey_F10);
    }
    CHECK(!app.ui.is_rewound());
    CHECK(app.worker.status().steps == 5);
    CHECK(app.reg(RegisterId::RIP) == start + 0x12);
    app.press(ImGuiKey_F10);
    REQUIRE(app.settle());
    CHECK(app.worker.status().steps == 6);
}

void test_play_and_modes() {
    Interface app;
    REQUIRE(app.launch(g_edge, {"spin"}));
    app.press(ImGuiKey_Space);
    REQUIRE(app.frames_until([&] { return app.worker.status().steps >= 2; }));
    CHECK(app.worker.busy());
    app.ui.set_mode(SpeedMode::Burst);  // speeds up without a stop
    REQUIRE(app.frames_until([&] { return app.worker.status().steps >= 200; }));
    CHECK(app.worker.status().steps_per_second > 50);
    app.press(ImGuiKey_Space);
    REQUIRE(app.settle());
    CHECK(app.worker.status().state == WorkerState::Stopped);
    CHECK(app.reg(RegisterId::RIP) == app.worker.status().registers.rip);

    app.press(ImGuiKey_F9);
    CHECK(app.ui.is_rewound());
    app.press(ImGuiKey_Space);  // playing starts where the program is
    CHECK(!app.ui.is_rewound());
    app.ui.stop();
    REQUIRE(app.settle());
    CHECK(app.worker.status().state == WorkerState::Exited);
    app.press(ImGuiKey_F9);  // the recording outlives the program
    CHECK(app.ui.is_rewound());
    CHECK(app.ui.instruction().has_value());
}

void test_collapse() {
    Interface app;
    REQUIRE(app.launch(g_micro));
    const std::uint64_t start = app.reg(RegisterId::RIP);
    for (int i = 0; i < 40 && !app.ui.can_collapse(); ++i) {
        app.press(ImGuiKey_F10);
        REQUIRE(app.settle());
    }
    REQUIRE(app.ui.can_collapse());
    CHECK(app.ui.instruction()->is_backward_loop_branch);
    CHECK(app.reg(RegisterId::RCX) == 63);
    app.ui.collapse_loop();
    REQUIRE(app.settle());
    CHECK(app.reg(RegisterId::RIP) == start + 0x33);
    CHECK(app.reg(RegisterId::RCX) == 0);
    CHECK(!app.ui.can_collapse());

    // On Windows the program returns into the system, thousands of steps from its end.
    app.worker.run_burst(0);
    REQUIRE(app.frames_until([&] { return app.worker.status().state == WorkerState::Exited; }));
    CHECK(app.worker.status().last_stop->reason == StopReason::TargetExited);
}

void test_trigger() {
    Interface app;
    REQUIRE(app.launch(g_micro));
    app.ui.set_mode(SpeedMode::Burst);
    app.ui.run_until_match({TriggerType::BitFlips, RegisterId::R8, 40});
    REQUIRE(app.settle());
    CHECK(app.worker.status().trigger_fired);
    CHECK(app.reg(RegisterId::R8) == std::uint64_t{1} << 40);
    CHECK(app.ui.mode() == SpeedMode::Microscope);  // ready to look at the match
}

void test_view_follows_target() {
    TraceTimeline timeline;
    DebugWorker worker(timeline);
    TargetView view;
    CHECK(!worker.copy_view(view));
    worker.launch(g_micro);
    while (worker.busy()) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(worker.copy_view(view));
    CHECK(!worker.copy_view(view));  // nothing new
    CHECK(!view.has_last_step);
    CHECK(view.code_base == view.next.prev_regs.rip);  // nothing in front of the entry point
    CHECK(view.code_size >= 0x33);
    CHECK(view.code[0] == 0xB9);
    CHECK(view.next.instruction_len == 5);

    // Up to the PUSH, and over it: the pushed value shows up in the window on the stack.
    worker.run_until_trigger(
        {TriggerType::RipEquals, RegisterId::NONE, 0, view.next.prev_regs.rip + 0x1F});
    worker.step_once();
    while (worker.busy()) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(worker.copy_view(view));
    const std::uint64_t rsp = view.next.prev_regs.get(RegisterId::RSP);
    const std::uint64_t pushed = view.next.prev_regs.get(RegisterId::RDX);
    CHECK(view.stack.pinned == rsp);
    CHECK(view.operand.pinned == rsp);  // of the XOR [rsp], RCX that comes next
    for (const MemoryWindow* window : {&view.stack, &view.operand}) {
        const std::size_t index = window->index_of(rsp);
        REQUIRE(index + 8 <= MemoryWindow::kSize);
        for (std::size_t i = 0; i < 8; ++i) {
            CHECK(window->is_readable(index + i));
            CHECK(window->bytes[index + i] == static_cast<std::uint8_t>(pushed >> (i * 8)));
        }
    }
}

void test_window_pinning() {
    MemoryWindow window;
    window.pin(0x1000, 8);
    CHECK(window.base == 0xFF0);
    window.pin(0xFF8, 8);  // a push must not move the bytes on the screen
    CHECK(window.base == 0xFF0);
    window.pin(0x102C, 8);  // would stick out
    CHECK(window.base == 0x1010);
    window.pin(8, 8);
    CHECK(window.base == 0);
    CHECK(window.index_of(~std::uint64_t{0}) == MemoryWindow::kSize);
}

void test_measured_rate() {
    TraceTimeline timeline;
    DebugWorker worker(timeline);
    worker.launch(g_edge, {"spin"});
    worker.run_timed(10);
    std::this_thread::sleep_for(1200ms);
    const double rate = worker.status().steps_per_second;
    // Steps are never early, so only a late step can make the next gap look short.
    CHECK(rate > 0 && rate < 14);
}

// Nothing may be allocated while frames are drawn: stopped, stepping or in a burst.
void test_no_allocation() {
    Interface app;
    REQUIRE(app.launch(g_edge, {"spin"}));
    const auto allocations_in = [&](int frames, const char* phase = nullptr) {
        const std::uint64_t before = t_allocations;
        t_expect_none = phase;
        for (int i = 0; i < frames; ++i) {
            std::this_thread::sleep_for(1ms);
            const std::uint64_t so_far = t_allocations;
            app.frame();
            if (phase != nullptr && t_allocations != so_far) {
                const auto& instruction = app.ui.instruction();
                std::printf("  in frame %d, showing: %s\n", i,
                            instruction ? instruction->text.data() : "no instruction");
                for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows) {
                    const ImDrawList& draw = *window->DrawList;
                    std::printf("  %s: %d of %d vertices, %d of %d indices, path %d, "
                                "scrollbars %d %d\n",
                                window->Name, draw.VtxBuffer.Size, draw.VtxBuffer.Capacity,
                                draw.IdxBuffer.Size, draw.IdxBuffer.Capacity, draw._Path.Capacity,
                                window->ScrollbarX ? 1 : 0, window->ScrollbarY ? 1 : 0);
                }
            }
        }
        t_expect_none = nullptr;
        return t_allocations - before;
    };
    app.ui.set_mode(SpeedMode::Burst);
    app.ui.toggle_play();
    (void)allocations_in(300);  // buffers grow to their final size
    CHECK(allocations_in(300, "burst") == 0);
    app.ui.toggle_play();
    REQUIRE(app.settle());
    (void)allocations_in(20);
    CHECK(allocations_in(100, "stopped") == 0);
    app.press(ImGuiKey_F9);
    (void)allocations_in(20);
    CHECK(allocations_in(100, "rewound") == 0);
}

// Draws until the animation of the shown step is over.
void finish_animation(Interface& app) {
    for (int i = 0; i < 1000 && app.ui.is_animating(); ++i) {
        app.frame();
    }
}

void test_flow_animation() {
    Interface app;
    REQUIRE(app.launch(g_micro));
    CHECK(!app.ui.is_animating());
    app.press(ImGuiKey_F10);
    REQUIRE(app.settle());
    CHECK(app.ui.is_animating());
    float last = app.ui.canvas().progress();
    CHECK(last < 0.5F);
    int frames = 0;
    for (; app.ui.canvas().progress() < 1 && frames < 1000; ++frames) {
        app.frame();
        CHECK(app.ui.canvas().progress() > last);
        last = app.ui.canvas().progress();
    }
    CHECK(frames > 30 && frames <= 61);  // one second, and the sum of 60 frames is rounded
    finish_animation(app);
    CHECK(!app.ui.is_animating());  // otherwise the window would never rest

    app.press(ImGuiKey_F10);
    REQUIRE(app.settle());
    finish_animation(app);
    const auto shown = app.ui.canvas().shown_step();
    app.press(ImGuiKey_F9);  // back: the same step, from its end to its beginning
    CHECK(app.ui.canvas().shown_step() == shown);
    CHECK(app.ui.canvas().is_backward());
    last = app.ui.canvas().progress();
    CHECK(last > 0.9F && last < 1);
    for (frames = 0; app.ui.canvas().progress() > 0 && frames < 1000; ++frames) {
        app.frame();
        CHECK(app.ui.canvas().progress() < last);
        last = app.ui.canvas().progress();
    }
    CHECK(frames > 30 && frames <= 61);
    CHECK(!app.ui.is_animating());
    app.press(ImGuiKey_F10);  // forward: the recorded step plays again
    CHECK(app.ui.canvas().shown_step() == shown);
    CHECK(app.ui.canvas().progress() > 0 && app.ui.canvas().progress() < 0.5F);
    CHECK(!app.ui.is_rewound());

    app.press(ImGuiKey_F9);  // in the middle of a flight the bits turn around
    CHECK(app.ui.canvas().is_backward());
    CHECK(app.ui.canvas().progress() < 0.5F);
}

void test_timeline_slider() {
    Interface app;
    REQUIRE(app.launch(g_micro));
    const RegisterSet start = app.ui.registers();
    for (int i = 0; i < 30; ++i) {
        app.worker.step_once();
    }
    REQUIRE(app.settle());
    const RegisterSet live = app.ui.registers();
    // Every position shows the state that the recorded step began with.
    for (std::uint64_t i = 30; i-- > 0;) {
        app.ui.seek(i);
        CHECK(app.ui.registers() == app.timeline.at(i)->prev_regs);
        app.frame();
        CHECK(app.ui.canvas().is_backward());
        CHECK(app.ui.canvas().shown_step() == app.timeline.at(i)->step_index);
    }
    CHECK(app.ui.registers() == start);
    app.ui.seek(20);
    app.frame();
    CHECK(!app.ui.canvas().is_backward());
    CHECK(app.ui.canvas().shown_step() == app.timeline.at(19)->step_index);
    app.ui.seek(31);  // behind the end is the end
    CHECK(!app.ui.is_rewound());
    CHECK(app.ui.registers() == live);

    // The slider itself, dragged with the mouse across the ribbon.
    const ImGuiWindow* ribbon = ImGui::FindWindowByName("Ribbon");
    REQUIRE(ribbon != nullptr);
    const float line = ImGui::GetStyle().ItemSpacing.y + ImGui::GetFontSize() +
                       ImGui::GetStyle().FramePadding.y * 2;
    const float y = ImGui::GetStyle().WindowPadding.y + line * 2.4F;
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(1380, y);
    app.frame();
    io.AddMouseButtonEvent(0, true);
    app.frame();
    std::uint64_t moves = 0;
    std::uint64_t last_rip = app.reg(RegisterId::RIP);
    for (float x = 1380; x > 80; x -= 20) {
        io.AddMousePosEvent(x, y);
        app.frame();
        moves += app.reg(RegisterId::RIP) != last_rip ? 1 : 0;
        last_rip = app.reg(RegisterId::RIP);
    }
    CHECK(moves > 20);
    CHECK(app.ui.is_rewound());
    CHECK(app.ui.canvas().is_backward());
    CHECK(app.ui.registers() == start);
    io.AddMouseButtonEvent(0, false);
    app.frame();
    CHECK(app.worker.status().steps == 30);

    // Going on takes up where the program is, and nothing recorded is lost.
    app.press(ImGuiKey_Space);
    REQUIRE(app.frames_until([&] { return app.timeline.total_pushed() > 30; }));
    app.press(ImGuiKey_Space);
    REQUIRE(app.settle());
    CHECK(app.timeline.at(30)->prev_regs == live);
}

// 20,000 steps are kept. The slider begins at the oldest of them.
void test_full_timeline() {
    Interface app;
    REQUIRE(app.launch(g_edge, {"spin"}));
    app.worker.run_burst(0);
    REQUIRE(app.frames_until([&] { return app.timeline.total_pushed() > 20'500; }));
    app.worker.pause();
    REQUIRE(app.settle());
    const std::uint64_t total = app.timeline.total_pushed();
    app.ui.seek(total - 20'001);  // no longer there
    CHECK(!app.ui.is_rewound());
    app.ui.seek(total - 20'000);
    CHECK(app.ui.is_rewound());
    app.frame();
    CHECK(app.ui.registers() == app.timeline.at(total - 20'000)->prev_regs);
    app.press(ImGuiKey_F9);  // the oldest step stays in view
    CHECK(app.ui.registers() == app.timeline.at(total - 20'000)->prev_regs);
}

// One F10 goes over a library call. The call is played first, then what it changed.
void test_library_call() {
    Interface app;
    CHECK(app.ui.user_code_only());
    REQUIRE(app.launch(g_edge, {"library"}));
    const auto range = app.worker.status().user_code_range;
    std::uint64_t before = 0;
    int presses = 0;
    for (; presses < 20'000 && before + 2 != app.timeline.total_pushed(); ++presses) {
        before = app.timeline.total_pushed();
        app.press(ImGuiKey_F10);
        REQUIRE(app.settle());
        const std::uint64_t rip = app.reg(RegisterId::RIP);
        REQUIRE(rip >= range.first && rip < range.second);
    }
    REQUIRE(app.timeline.latest()->is_library_run);
    CHECK(app.ui.canvas().shown_step() == app.timeline.at(before)->step_index);
    for (int i = 0; i < 100; ++i) {
        app.frame();
    }
    CHECK(app.ui.canvas().shown_step() == app.timeline.at(before + 1)->step_index);
    finish_animation(app);
    CHECK(!app.ui.is_animating());
}

void test_flip_counts() {
    TraceTimeline timeline;
    StepSnapshot step;
    step.curr_regs.set(RegisterId::RAX, 0b101);
    timeline.push(step);
    StepSnapshot next = step;  // one more iteration of a REP instruction
    next.prev_regs = step.curr_regs;
    next.curr_regs.set(RegisterId::RAX, 0b110);
    StepSnapshot merged = step;
    merged.curr_regs = next.curr_regs;
    timeline.replace_latest(merged, next);
    FlipCounts counts;
    timeline.copy_flip_counts(counts);
    CHECK(counts.steps == 2 && timeline.size() == 1);
    CHECK(counts.flips[0][0] == 2);  // 0 to 1 and back, which the merged entry hides
    CHECK(counts.flips[0][1] == 1);
    CHECK(counts.flips[0][2] == 1);
    const std::uint64_t clears = counts.clears;
    timeline.clear();
    timeline.copy_flip_counts(counts);
    CHECK(counts.clears == clears + 1 && counts.steps == 0 && counts.flips[0][0] == 0);
}

void test_heat() {
    Interface app;
    REQUIRE(app.launch(g_edge, {"spin"}));
    const auto heat = [&](RegisterId reg, int bit) {
        return app.ui.canvas().heat({reg, static_cast<std::uint8_t>(bit)});
    };
    CHECK(heat(RegisterId::RIP, 2) == 0);
    app.ui.set_mode(SpeedMode::Burst);
    app.ui.toggle_play();
    REQUIRE(app.frames_until([&] { return app.worker.status().steps >= 1500; }));
    CHECK(heat(RegisterId::RIP, 2) > 0.9F);  // the loop goes on and on
    CHECK(heat(RegisterId::RIP, 63) == 0);
    app.press(ImGuiKey_Space);
    REQUIRE(app.settle());
    const float held = heat(RegisterId::RIP, 2);
    for (int i = 0; i < 100; ++i) {
        app.frame();
    }
    CHECK(heat(RegisterId::RIP, 2) == held);  // a pause keeps the picture
    CHECK(!app.ui.is_animating());
    REQUIRE(app.launch(g_micro));
    CHECK(heat(RegisterId::RIP, 2) == 0);
}

void test_click_on_bit() {
    Interface app;
    app.frame();
    REQUIRE(app.ui.canvas().position_of({RegisterId::R8, 40}).has_value());
    app.click(*app.ui.canvas().position_of({RegisterId::R8, 40}));  // nothing is loaded
    CHECK(app.worker.status().state == WorkerState::NoTarget);

    REQUIRE(app.launch(g_micro));
    app.click(*app.ui.canvas().position_of({RegisterId::R8, 40}));
    REQUIRE(app.settle());
    CHECK(app.worker.status().trigger_fired);
    CHECK(app.reg(RegisterId::R8) == std::uint64_t{1} << 40);
    CHECK(app.ui.is_animating());  // the step that matched is played
}

// In the middle of a burst the heat map has its own places for the bits.
void test_click_in_burst() {
    Interface burst;
    REQUIRE(burst.launch(g_edge, {"spin"}));
    burst.ui.set_mode(SpeedMode::Burst);
    burst.ui.toggle_play();
    REQUIRE(burst.frames_until([&] { return burst.worker.status().steps >= 20; }));
    CHECK(!burst.ui.canvas().position_of({RegisterId::RIP, 0}).has_value());
    burst.click(*burst.ui.canvas().position_of({RegisterId::RFLAGS, rflags_bit::DF}));
    CHECK(burst.worker.busy());  // nothing in the loop changes this flag
    burst.click(*burst.ui.canvas().position_of({RegisterId::RFLAGS, rflags_bit::PF}));
    REQUIRE(burst.settle());
    CHECK(burst.worker.status().trigger_fired);
    CHECK(burst.ui.mode() == SpeedMode::Microscope);
}

// Neither memory nor much time may be spent on a frame full of flying bits.
void test_flow_frames_are_cheap() {
    Interface app;
    REQUIRE(app.launch(g_micro));
    std::uint64_t allocations = 0;
    std::vector<double> milliseconds;
    milliseconds.reserve(20'000);
    int largest = 0;
    for (int i = 0; i < 60; ++i) {
        app.press(ImGuiKey_F10);
        REQUIRE(app.settle());
        if (i == 30) {  // the tooltip gets a window of its own
            const ImVec2 at = *app.ui.canvas().position_of({RegisterId::RDX, 3});
            ImGui::GetIO().AddMousePosEvent(at.x, at.y);
            for (int frame = 0; frame < 5; ++frame) {
                app.frame();
            }
        }
        while (app.ui.is_animating()) {
            const std::uint64_t before = t_allocations;
            const auto start = std::chrono::steady_clock::now();
            app.frame();
            const std::chrono::duration<double, std::milli> spent =
                std::chrono::steady_clock::now() - start;
            allocations += i > 0 ? t_allocations - before : 0;
            milliseconds.push_back(spent.count());
            for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows) {
                largest = std::max(largest, window->DrawList->VtxBuffer.Size);
            }
        }
    }
    CHECK(allocations == 0);
    CHECK(largest < 48'000);  // what the canvas reserves
    std::ranges::sort(milliseconds);
    const double median = milliseconds[milliseconds.size() / 2];
    std::printf("  a frame takes %.2f ms, the slowest 1%% take %.2f ms or more, "
                "at most %d vertices\n",
                median, milliseconds[milliseconds.size() * 99 / 100], largest);
#ifdef NDEBUG
    CHECK(median < 4);
#endif
}

// A folder with programs and other files, which is deleted at the end.
struct ProgramFolder {
    std::filesystem::path root = std::filesystem::temp_directory_path() /
        ("tashdeb-test-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::string text;  // the same as UTF-8

    ProgramFolder() {
        namespace fs = std::filesystem;
        fs::create_directories(root / u8"Дастурлар" / "empty");
        fs::create_directories(root / "zoo");
        fs::create_directories(root / ".hidden");
        fs::copy_file(g_micro, root / "b##1.exe");
        fs::copy_file(g_micro, root / "Alpha.exe");
        fs::copy_file(g_micro, root / u8"Дастурлар" / u8"қадам.exe");
        for (const char* name : {"notes.txt", "script.sh"}) {
            std::ofstream(root / name) << "#!/bin/sh\necho more than twenty bytes\n";
        }
        fs::permissions(root / "script.sh", fs::perms::owner_all);
        const std::u8string utf8 = root.u8string();
        text.assign(utf8.begin(), utf8.end());
    }
    ~ProgramFolder() {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }
    ProgramFolder(const ProgramFolder&) = delete;
    ProgramFolder& operator=(const ProgramFolder&) = delete;
};

std::string names_in(const FolderListing& listing) {
    std::string names;
    for (const FolderEntry& entry : listing.entries) {
        names += entry.name + (entry.is_folder ? "/ " : " ");
    }
    return names;
}

const std::string kPrograms = reinterpret_cast<const char*>(u8"Дастурлар");

void test_folder_listing() {
    const ProgramFolder folder;
    std::atomic<bool> cancelled = false;
    const FolderListing root = list_folder(folder.text, cancelled);
    CHECK(root.error == FolderError::None);
    CHECK(root.folder == folder.text);
    CHECK(names_in(root) == ".hidden/ zoo/ " + kPrograms + "/ Alpha.exe b##1.exe ");
    REQUIRE(root.parent.has_value());
    CHECK(list_folder(*root.parent, cancelled).folder == *root.parent);
    CHECK(list_folder(folder.text + "/", cancelled).folder == folder.text);

    const FolderListing around = list_folder(join_path(folder.text, "Alpha.exe"), cancelled);
    CHECK(around.folder == folder.text && around.file == "Alpha.exe");
    CHECK(list_folder(join_path(folder.text, "typing err"), cancelled).folder == folder.text);
    CHECK(names_in(list_folder(join_path(folder.text, kPrograms), cancelled)) ==
          std::string("empty/ ") + reinterpret_cast<const char*>(u8"қадам.exe "));

    // Without a usable path, the working directory. Every place leads up to the top.
    const std::string here = list_folder(".", cancelled).folder;
    CHECK(!here.empty());
    CHECK(list_folder("no/such/place", cancelled).folder == here);
    CHECK(list_folder("\xFF\xFE/x/y", cancelled).folder == here);
    CHECK(!list_folder(kHomeFolder, cancelled).folder.empty());
    FolderListing top = root;
    int levels = 0;
    for (; top.parent && levels < 100; ++levels) {
        top = list_folder(*top.parent, cancelled);
    }
    CHECK(levels < 100);
    const FolderListing drives = list_folder(kDrives, cancelled);
    CHECK(names_in(top) == names_in(drives) && !drives.entries.empty());
    for (const FolderEntry& entry : drives.entries) {
        CHECK(entry.is_folder || drives.folder == "/");
    }
    cancelled = true;
    CHECK(list_folder(folder.text, cancelled).entries.empty());
}

// The whole way with the mouse and the keyboard, from the "..." button to a launch.
void test_file_browser() {
    const ProgramFolder folder;
    Interface app;
    ImGuiIO& io = ImGui::GetIO();
    const FileBrowser& browser = app.ui.browser();
    const auto loaded = [&] { return !browser.is_loading(); };
    const auto selected = [&] {
        return browser.selected() != nullptr ? browser.selected()->name : std::string();
    };
    const auto type = [&](const char* text) {
        io.AddInputCharactersUTF8(text);
        app.frame();
        app.frame();
    };
    // The buttons "...", "Launch" and "Stop" stand at the right end of the first row.
    const ImGuiStyle& style = ImGui::GetStyle();
    const auto width = [&](const char* label) {
        return ImGui::CalcTextSize(label).x + style.FramePadding.x * 2 + style.ItemSpacing.x;
    };
    ImGui::NewFrame();
    const float launch_x = 1400 - style.WindowPadding.x - width("Stop") - width("Launch") / 2;
    const float browse_x = launch_x - (width("Launch") + width("...")) / 2;
    const float row_y = style.WindowPadding.y + ImGui::GetFrameHeight() / 2;
    ImGui::EndFrame();

    app.click({browse_x, row_y});
    REQUIRE(browser.is_open());
    REQUIRE(app.frames_until(loaded));
    std::atomic<bool> cancelled = false;
    CHECK(browser.listing().folder == list_folder(".", cancelled).folder);
    app.press(ImGuiKey_Escape);
    CHECK(!browser.is_open());
    CHECK(app.ui.path()[0] == '\0');

    REQUIRE(app.launch(join_path(folder.text, "Alpha.exe")));
    app.click({browse_x, row_y});
    REQUIRE(app.frames_until(loaded));
    CHECK(selected() == "Alpha.exe");  // the program in the path field
    const std::uint64_t steps = app.worker.status().steps;
    app.press(ImGuiKey_F10);  // the debugger does not listen now
    app.press(ImGuiKey_Space);
    REQUIRE(app.settle());
    CHECK(app.worker.status().steps == steps);
    CHECK(browser.is_open());

    app.press(ImGuiKey_Escape);
    app.click({browse_x, row_y});
    REQUIRE(app.frames_until(loaded));
    type("DAS");  // Latin letters find nothing in Cyrillic
    CHECK(browser.selected() == nullptr);
    app.press(ImGuiKey_Enter);
    CHECK(browser.is_open());
    app.press(ImGuiKey_Escape);
    app.click({browse_x, row_y});
    REQUIRE(app.frames_until(loaded));
    type(reinterpret_cast<const char*>(u8"аСТ"));  // capital letters make no difference
    CHECK(selected() == kPrograms);
    app.press(ImGuiKey_Enter);
    REQUIRE(app.frames_until(loaded));
    CHECK(browser.listing().folder == join_path(folder.text, kPrograms));
    CHECK(browser.listing().entries.size() == 2);  // the filter starts empty again
    app.press(ImGuiKey_DownArrow);
    CHECK(selected() == "empty");
    app.press(ImGuiKey_DownArrow);
    app.press(ImGuiKey_DownArrow);  // stays at the end

    // Resting in the open window allocates nothing.
    for (int i = 0; i < 20; ++i) {
        app.frame();
    }
    const std::uint64_t before = t_allocations;
    t_expect_none = "file browser";
    for (int i = 0; i < 100; ++i) {
        app.frame();
    }
    t_expect_none = nullptr;
    CHECK(t_allocations == before);

    app.press(ImGuiKey_Enter);
    CHECK(!browser.is_open());
    const std::string program = join_path(join_path(folder.text, kPrograms),
                                          reinterpret_cast<const char*>(u8"қадам.exe"));
    CHECK(app.ui.path() == program);
    app.ui.stop();
    REQUIRE(app.settle());
    app.click({launch_x, row_y});
    REQUIRE(app.settle());
    CHECK(app.worker.status().state == WorkerState::Stopped);  // it is a real program
    app.ui.stop();  // Windows cannot delete the file of a running program
    REQUIRE(app.settle());

    // A double-click opens a folder. Row 0 is "zoo", because ".hidden" is hidden.
    app.ui.launch(join_path(folder.text, "typing err"));
    REQUIRE(app.settle());
    app.click({browse_x, row_y});
    REQUIRE(app.frames_until(loaded));
    const ImGuiWindow* entries = nullptr;
    for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows) {
        if (window->Active && std::string_view(window->Name).find("/entries_") != std::string_view::npos) {
            entries = window;
        }
    }
    REQUIRE(entries != nullptr);
    const ImVec2 row{entries->Pos.x + 100, entries->Pos.y + style.WindowPadding.y + 5};
    app.click(row);
    CHECK(selected() == "zoo");
    app.click(row);
    REQUIRE(app.frames_until(loaded));
    CHECK(browser.listing().folder == join_path(folder.text, "zoo"));
    CHECK(browser.listing().entries.empty());
}

// Letters that the built-in font lacks come from a font of the system, once they appear.
void test_other_alphabets() {
    const bool has_font = std::ranges::any_of(system_font_files(), [](const std::string& file) {
        return std::filesystem::exists(file);
    });
#ifdef _WIN32
    CHECK(has_font);
#endif
    Interface app;
    ImFont* font = ImGui::GetIO().Fonts->Fonts[0];
    CHECK(!font->IsGlyphInFont(0x049B));
    REQUIRE(app.launch(g_micro));
    CHECK(font->Sources.Size == 1);  // nothing is loaded without a need
    app.ui.launch(reinterpret_cast<const char*>(u8"/Дастурлар/қўғҳ/Oʻzbek/αβγ"));
    REQUIRE(app.settle());
    if (!has_font) {
        std::printf("  skipped: this system has none of the fonts\n");
        return;
    }
    for (const char32_t c : U"Дастурларқўғҳʻαβγ") {
        CHECK(c == 0 || font->IsGlyphInFont(static_cast<ImWchar>(c)));
    }
    CHECK(font->IsGlyphInFont('A'));
    app.ui.launch("\xFF\xD0");  // not valid text
    REQUIRE(app.settle());
    app.ui.launch(reinterpret_cast<const char*>(u8"/日本"));  // no font has it: still no crash
    REQUIRE(app.settle());
}

// Every size, scale and mouse position must draw without an assertion or a crash.
void test_scales_and_sizes() {
    for (const float scale : {1.0F, 1.25F, 1.5F, 2.0F}) {
        for (const ImVec2 size : {ImVec2{640, 480}, ImVec2{1100, 700}, ImVec2{2800, 1720}}) {
            Interface app(scale, size);
            REQUIRE(app.launch(g_micro));
            ImGui::NewFrame();
            CHECK(std::abs(ImGui::GetFontSize() - 15.0F * scale) <= 1.0F);
            ImGui::EndFrame();
            for (float y = 10; y < size.y; y += size.y / 9) {
                for (float x = 10; x < size.x; x += size.x / 9) {
                    app.click({x, y});
                }
            }
            app.worker.pause();  // a click may have started a run
            REQUIRE(app.settle());
        }
    }
}

struct TestCase {
    const char* name;
    void (*run)();
};

constexpr TestCase kTests[] = {
    {"step_and_rewind", test_step_and_rewind},
    {"play_and_modes", test_play_and_modes},
    {"collapse", test_collapse},
    {"trigger", test_trigger},
    {"view_follows_target", test_view_follows_target},
    {"window_pinning", test_window_pinning},
    {"measured_rate", test_measured_rate},
    {"no_allocation", test_no_allocation},
    {"flow_animation", test_flow_animation},
    {"timeline_slider", test_timeline_slider},
    {"full_timeline", test_full_timeline},
    {"library_call", test_library_call},
    {"flip_counts", test_flip_counts},
    {"heat", test_heat},
    {"click_on_bit", test_click_on_bit},
    {"click_in_burst", test_click_in_burst},
    {"flow_frames_are_cheap", test_flow_frames_are_cheap},
    {"folder_listing", test_folder_listing},
    {"file_browser", test_file_browser},
    {"other_alphabets", test_other_alphabets},
    {"scales_and_sizes", test_scales_and_sizes},
};

}  // namespace

void* operator new(std::size_t size) {
    if (void* memory = counted_malloc(size, "operator new")) {
        return memory;
    }
    throw std::bad_alloc();
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }

int main(int argc, char** argv) {
    if (argc < 3) {
        std::printf("usage: test_app_ui <target_micro> <target_edge> [test name]\n");
        return 2;
    }
    g_micro = argv[1];
    g_edge = argv[2];
    for (const TestCase& test : kTests) {
        if (argc > 3 && std::string(argv[3]) != test.name) {
            continue;
        }
        std::printf("%s\n", test.name);
        std::fflush(stdout);
        test.run();
    }
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
