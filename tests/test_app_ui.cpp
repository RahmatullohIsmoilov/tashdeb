// Drives the whole user interface without a window: real keys, a real worker and real
// targets. Usage: test_app_ui <target_micro> <target_edge>
#include "backend/debug_worker.hpp"
#include "backend/folder_listing.hpp"
#include "backend/system_fonts.hpp"
#include "core/trace_timeline.hpp"
#include "ui/app_ui.hpp"
#include "ui/draw_util.hpp"
#include "ui/language.hpp"
#include "ui/outside_text.hpp"
#include "ui/safe_text.hpp"
#include "ui/text_order.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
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
#include <span>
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
    ~Interface() {
        ImGui::DestroyContext();
        (void)use_language("en", nullptr);
    }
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
    // Draws a frame and returns the texts in it. Not the ones that Tashdeb draws itself:
    // names from outside and the bits.
    std::string visible_text() {
        ui.prepare_frame();
        ImGui::NewFrame();
        ImGui::LogToBuffer();
        ui.draw();
        std::string text = ImGui::GetCurrentContext()->LogBuffer.c_str();
        ImGui::LogFinish();
        ImGui::Render();
        return text;
    }
    bool shows(std::string_view text) { return visible_text().find(text) != std::string::npos; }
    // The middle of a button in the rows at the top, found with the mouse.
    std::optional<ImVec2> find_button(Text label) {
        const ImGuiID id = ImGui::FindWindowByName("Ribbon")->GetID(tr_label(label));
        const ImVec2 size = ImGui::GetIO().DisplaySize;
        for (float y = 20; y < 130; y += 16) {
            for (float x = 10; x < size.x; x += 12) {
                ImGui::GetIO().AddMousePosEvent(x, y);
                frame();
                if (ImGui::GetCurrentContext()->HoveredId == id) {
                    return ImVec2{x, y};
                }
            }
        }
        return std::nullopt;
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
    void press_with(ImGuiKey modifier, ImGuiKey key) {
        ImGui::GetIO().AddKeyEvent(modifier, true);
        frame();
        press(key);
        ImGui::GetIO().AddKeyEvent(modifier, false);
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

// The middle of the buttons "..." and "Launch". With "Stop", they stand at the right end
// of the first row.
std::pair<ImVec2, ImVec2> button_places() {
    const ImGuiStyle& style = ImGui::GetStyle();
    const auto width = [&](const char* label) {
        return ImGui::CalcTextSize(label).x + style.FramePadding.x * 2 + style.ItemSpacing.x;
    };
    ImGui::NewFrame();
    const float launch = ImGui::GetIO().DisplaySize.x - style.WindowPadding.x - width("Stop") -
                         width("Launch") / 2;
    const float browse = launch - (width("Launch") + width("...")) / 2;
    const float y = style.WindowPadding.y + ImGui::GetFrameHeight() / 2;
    ImGui::EndFrame();
    return {{browse, y}, {launch, y}};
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
    const auto [browse, launch] = button_places();

    app.click(browse);
    REQUIRE(browser.is_open());
    REQUIRE(app.frames_until(loaded));
    std::atomic<bool> cancelled = false;
    CHECK(browser.listing().folder == list_folder(".", cancelled).folder);
    app.press(ImGuiKey_Escape);
    CHECK(!browser.is_open());
    CHECK(app.ui.path()[0] == '\0');

    REQUIRE(app.launch(join_path(folder.text, "Alpha.exe")));
    app.click(browse);
    REQUIRE(app.frames_until(loaded));
    CHECK(selected() == "Alpha.exe");  // the program in the path field
    const std::uint64_t steps = app.worker.status().steps;
    app.press(ImGuiKey_F10);  // the debugger does not listen now
    app.press(ImGuiKey_Space);
    REQUIRE(app.settle());
    CHECK(app.worker.status().steps == steps);
    CHECK(browser.is_open());

    app.press(ImGuiKey_Escape);
    app.click(browse);
    REQUIRE(app.frames_until(loaded));
    app.press_with(ImGuiMod_Ctrl, ImGuiKey_F);
    type("DAS");  // Latin letters find nothing in Cyrillic
    CHECK(browser.selected() == nullptr);
    app.press(ImGuiKey_Enter);
    CHECK(browser.is_open());
    app.press(ImGuiKey_Escape);
    app.click(browse);
    REQUIRE(app.frames_until(loaded));
    app.press_with(ImGuiMod_Ctrl, ImGuiKey_F);
    type(reinterpret_cast<const char*>(u8"аСТ"));  // capital letters make no difference
    CHECK(selected() == kPrograms);
    app.press(ImGuiKey_Enter);
    REQUIRE(app.frames_until(loaded));
    CHECK(browser.listing().folder == join_path(folder.text, kPrograms));
    CHECK(browser.listing().entries.size() == 2);  // the filter starts empty again
    CHECK(selected() == "empty");  // the first one, without a click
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
    app.click(launch);
    REQUIRE(app.settle());
    CHECK(app.worker.status().state == WorkerState::Stopped);  // it is a real program
    app.ui.stop();  // Windows cannot delete the file of a running program
    REQUIRE(app.settle());

    // A double-click opens a folder. Row 0 is "zoo", because ".hidden" is hidden.
    app.ui.launch(join_path(folder.text, "typing err"));
    REQUIRE(app.settle());
    app.click(browse);
    REQUIRE(app.frames_until(loaded));
    const ImGuiWindow* entries = nullptr;
    for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows) {
        if (window->Active && std::string_view(window->Name).find("/entries_") != std::string_view::npos) {
            entries = window;
        }
    }
    REQUIRE(entries != nullptr);
    const ImVec2 row{entries->Pos.x + 100,
                     entries->Pos.y + ImGui::GetStyle().WindowPadding.y + 5};
    app.click(row);
    CHECK(selected() == "zoo");
    app.click(row);
    REQUIRE(app.frames_until(loaded));
    CHECK(browser.listing().folder == join_path(folder.text, "zoo"));
    CHECK(browser.listing().entries.empty());
}

std::string utf8(const char8_t* text) { return reinterpret_cast<const char*>(text); }

std::string repeated(const char8_t* text, int count) {
    std::string result;
    for (int i = 0; i < count; ++i) {
        result += utf8(text);
    }
    return result;
}

// Back and Forward, and letters that jump to a name while nobody searches.
void test_browser_keys() {
    const ProgramFolder folder;
    namespace fs = std::filesystem;
    for (const char8_t* name : {u8"names", u8"New folder", u8"nine", u8"مرحبا", u8"中文", u8"한국어",
                                u8"Қадам"}) {
        fs::create_directories(folder.root / "many" / name);
    }
    fs::create_directories(folder.root / "many" / "names" / "deep");
    const std::string many = join_path(folder.text, "many");
    Interface app;
    ImGuiIO& io = ImGui::GetIO();
    const FileBrowser& browser = app.ui.browser();
    const auto selected = [&] {
        return browser.selected() != nullptr ? browser.selected()->name : std::string();
    };
    const auto wait = [&] { return app.frames_until([&] { return !browser.is_loading(); }); };
    const auto type = [&](const std::string& text) {
        io.AddInputCharactersUTF8(text.c_str());
        app.frame();
        app.frame();
    };
    const auto pause = [&] {
        for (int i = 0; i < 70; ++i) {
            app.frame();
        }
    };
    app.ui.launch(join_path(many, "none"));
    REQUIRE(app.settle());
    app.click(button_places().first);
    REQUIRE(wait());
    REQUIRE(browser.listing().folder == many);

    CHECK(selected() == "names");  // the first one is highlighted from the start
    app.press(ImGuiKey_DownArrow);
    CHECK(selected() == "New folder");
    app.press(ImGuiKey_UpArrow);
    app.press(ImGuiKey_UpArrow);  // stays at the start
    CHECK(selected() == "names");
    app.press(ImGuiKey_End);
    CHECK(selected() == browser.listing().entries.back().name);
    app.press(ImGuiKey_Home);
    CHECK(selected() == "names");
    app.press(ImGuiKey_PageDown);  // the whole list fits on one page
    CHECK(selected() == browser.listing().entries.back().name);
    app.press(ImGuiKey_PageUp);
    CHECK(selected() == "names");
    app.press(ImGuiKey_Escape);
    app.click(button_places().first);
    REQUIRE(wait());
    type("n");  // nobody has chosen the first one yet, so it is not skipped
    CHECK(selected() == "names");
    CHECK(browser.listing().entries.size() == 7);
    type("N");  // the same letter goes on, and starts again behind the last one
    CHECK(selected() == "New folder");
    type("n");
    CHECK(selected() == "nine");
    type("n");
    CHECK(selected() == "names");
    pause();
    type("new f");  // the start of a name, with a space in it
    CHECK(selected() == "New folder");
    pause();
    type("x");  // nothing begins with it
    CHECK(selected() == "New folder");
    for (const auto& [letter, name] : {std::pair{u8"м", u8"New folder"}, {u8"م", u8"مرحبا"},
                                       {u8"қ", u8"Қадам"}, {u8"中", u8"中文"}, {u8"한", u8"한국어"}}) {
        pause();
        type(utf8(letter));
        CHECK(selected() == utf8(name));
    }
    pause();
    type("n");
    const std::uint64_t before = t_allocations;
    pause();
    CHECK(t_allocations == before);

    // Into "names" and "deep", and through the history with every key.
    app.press(ImGuiKey_Enter);
    REQUIRE(wait());
    CHECK(browser.listing().folder == join_path(many, "names"));
    type("d");
    app.press(ImGuiKey_Enter);
    REQUIRE(wait());
    const std::string deep = join_path(join_path(many, "names"), "deep");
    CHECK(browser.listing().folder == deep);
    app.press_with(ImGuiMod_Alt, ImGuiKey_RightArrow);  // there is nothing yet
    REQUIRE(wait());
    CHECK(browser.listing().folder == deep);
    app.press(ImGuiKey_Backspace);
    REQUIRE(wait());
    CHECK(browser.listing().folder == join_path(many, "names"));
    CHECK(selected() == "deep");
    app.press_with(ImGuiMod_Alt, ImGuiKey_LeftArrow);
    REQUIRE(wait());
    CHECK(browser.listing().folder == many);
    CHECK(selected() == "names");
    app.press(ImGuiKey_Backspace);  // the first one
    REQUIRE(wait());
    CHECK(browser.listing().folder == many);
    const auto side_button = [&](int button) {
        io.AddMouseButtonEvent(button, true);
        app.frame();
        io.AddMouseButtonEvent(button, false);
        app.frame();
    };
    side_button(4);
    side_button(4);  // without waiting in between
    REQUIRE(wait());
    CHECK(browser.listing().folder == deep);
    side_button(3);
    REQUIRE(wait());
    CHECK(browser.listing().folder == join_path(many, "names"));

    // The buttons themselves. Back is the first one in the window.
    const ImGuiWindow* window = ImGui::GetTopMostPopupModal();
    REQUIRE(window != nullptr);
    const ImGuiStyle& style = ImGui::GetStyle();
    const ImVec2 back{window->Pos.x + style.WindowPadding.x + 10,
                      window->Pos.y + window->TitleBarHeight + style.WindowPadding.y + 10};
    const ImVec2 forward{back.x + ImGui::CalcTextSize(tr(Text::back)).x +
                             style.FramePadding.x * 2 + style.ItemSpacing.x,
                         back.y};
    app.click(back);
    REQUIRE(wait());
    CHECK(browser.listing().folder == many);
    app.click(forward);
    REQUIRE(wait());
    CHECK(browser.listing().folder == join_path(many, "names"));

    // A new way drops what was in front, and a folder may be gone by now.
    app.press_with(ImGuiMod_Alt, ImGuiKey_UpArrow);
    REQUIRE(wait());
    CHECK(browser.listing().folder == many);
    app.press_with(ImGuiMod_Alt, ImGuiKey_RightArrow);
    REQUIRE(wait());
    CHECK(browser.listing().folder == many);
    fs::remove_all(folder.root / "many" / "names");
    app.press(ImGuiKey_Backspace);
    REQUIRE(wait());
    CHECK(browser.listing().folder == many);

    // In the search field the same keys only edit the text.
    app.press_with(ImGuiMod_Ctrl, ImGuiKey_F);
    type("ni");
    CHECK(selected() == "nine");
    app.press(ImGuiKey_Backspace);
    CHECK(browser.listing().folder == many);
    CHECK(browser.is_open());
    app.press(ImGuiKey_Escape);
    CHECK(!browser.is_open());
}

// The status line knows what is wrong with a path before Launch is pressed.
void test_path_check() {
    const ProgramFolder folder;
    const auto in_folder = [&](const char* name) { return join_path(folder.text, name); };
    std::ofstream(folder.root / "short") << "MZ";
    std::ofstream(folder.root / "nothing");
    CHECK(find_path_kind(in_folder("Alpha.exe")) == PathKind::Program);
    CHECK(find_path_kind(join_path(join_path(folder.text, kPrograms),
                                   reinterpret_cast<const char*>(u8"қадам.exe"))) ==
          PathKind::Program);
    CHECK(find_path_kind(in_folder("Alpha")) == PathKind::Missing);
    CHECK(find_path_kind(in_folder("no/such/place")) == PathKind::Missing);
    CHECK(find_path_kind(folder.text) == PathKind::Folder);
    CHECK(find_path_kind(folder.text + "/") == PathKind::Folder);
    for (const char* name : {"notes.txt", "script.sh", "short", "nothing"}) {
        CHECK(find_path_kind(in_folder(name)) == PathKind::OtherFile);
    }
    std::filesystem::copy_file(g_edge, folder.root / "cut");
    std::filesystem::resize_file(folder.root / "cut",
                                 std::filesystem::file_size(g_edge) / 2);
    CHECK(find_path_kind(in_folder("cut")) == PathKind::Damaged);
#ifdef _WIN32
    CHECK(find_path_kind("\xFF\xFE") == PathKind::Missing);
    // Every one of these stays on this computer.
    for (const char* path : {"\\\\", "\\\\no-such-server", "//no-such-server/",
                             "\\\\localhost\\no-such-share\\a.exe"}) {
        CHECK(is_network_path(path));
        const PathKind kind = find_path_kind(path);
        CHECK(kind == PathKind::Missing || kind == PathKind::Unreachable);
    }
    const std::string network_folder = "\\\\?\\" + folder.text + "\\";
    CHECK(is_network_path(network_folder));
    CHECK(find_path_kind(network_folder + "Alpha.exe") == PathKind::Program);
    CHECK(!is_network_path(folder.text));
#else
    CHECK(!is_network_path("//home"));
    // Permission is a matter for the launch.
    std::filesystem::permissions(folder.root / "b##1.exe", std::filesystem::perms::owner_read);
    CHECK(find_path_kind(in_folder("b##1.exe")) == PathKind::Program);
    std::string content;
    {
        std::ifstream file(g_edge, std::ios::binary);
        content.assign(std::istreambuf_iterator<char>(file), {});
    }
    const std::size_t loader = content.find("/lib64/ld-");
    REQUIRE(loader != std::string::npos);
    content[loader + 1] = 'X';
    std::ofstream(folder.root / "no loader", std::ios::binary) << content;
    CHECK(find_path_kind(in_folder("no loader")) == PathKind::NoLoader);
#endif

    Interface app;
    ImGuiIO& io = ImGui::GetIO();
    const auto known = [&] { return app.ui.path_kind().has_value(); };
    const auto type = [&](const std::string& text) {
        io.AddInputCharactersUTF8(text.c_str());
        app.frame();
        app.frame();
    };
    CHECK(!known() && !app.ui.is_animating());
    const auto [browse, launch] = button_places();
    app.click({browse.x / 2, browse.y});
    const auto start = std::chrono::steady_clock::now();
    type(in_folder("Alph"));
    CHECK(!known());
    CHECK(app.ui.is_animating());  // the window stays awake for the answer
    REQUIRE(app.frames_until(known));
    CHECK(std::chrono::steady_clock::now() - start >= 500ms);  // not while somebody types
    CHECK(app.ui.path_kind() == PathKind::Missing);
    CHECK(!app.ui.is_animating());
    CHECK(app.worker.status().state == WorkerState::NoTarget);  // nothing was started
    type("a.exe");
    CHECK(!known());
    REQUIRE(app.frames_until(known));
    CHECK(app.ui.path_kind() == PathKind::Program);

    const std::uint64_t before = t_allocations;
    for (int i = 0; i < 50; ++i) {
        app.frame();
    }
    CHECK(t_allocations == before);

#ifdef _WIN32
    // Nobody contacts a server while its name is being typed, only after that.
    app.press_with(ImGuiMod_Ctrl, ImGuiKey_A);
    type(network_folder + "Alpha.exe");
    const auto typed = std::chrono::steady_clock::now();
    REQUIRE(app.frames_until([&] { return std::chrono::steady_clock::now() - typed > 1500ms; }));
    CHECK(app.ui.path() == network_folder + "Alpha.exe");
    CHECK(!known());
    const ImVec2 outside{browse.x / 2, ImGui::GetIO().DisplaySize.y - 20};
    app.click(outside);
    REQUIRE(app.frames_until(known));
    CHECK(app.ui.path_kind() == PathKind::Program);
    app.click({browse.x / 2, browse.y});
    app.press_with(ImGuiMod_Ctrl, ImGuiKey_A);
    type("\\\\localhost\\no-such-share\\a.exe");
    app.click(outside);
    REQUIRE(app.frames_until(known));
    CHECK(app.ui.path_kind() == PathKind::Missing || app.ui.path_kind() == PathKind::Unreachable);
    app.click({browse.x / 2, browse.y});
    app.press_with(ImGuiMod_Ctrl, ImGuiKey_A);
    type(in_folder("Alpha.exe"));
    REQUIRE(app.frames_until(known));
#endif

    // Built again after the message: the answer changes without a key.
    type("2");
    REQUIRE(app.frames_until(known));
    CHECK(app.ui.path_kind() == PathKind::Missing);
    std::filesystem::copy_file(g_micro, folder.root / "Alpha.exe2");
    CHECK(app.frames_until([&] { return app.ui.path_kind() == PathKind::Program; }));

    app.click(launch);
    REQUIRE(app.settle());
    CHECK(app.worker.status().state == WorkerState::Stopped);
    CHECK(!known() && !app.ui.is_animating());
    // The path of the next program is checked while this one is still there.
    app.click({browse.x / 2, browse.y});
    type("x");
    REQUIRE(app.frames_until(known));
    CHECK(app.ui.path_kind() == PathKind::Missing);
    CHECK(app.worker.status().state == WorkerState::Stopped);
    app.press(ImGuiKey_Backspace);
    app.ui.stop();  // Windows cannot delete the file of a running program
    REQUIRE(app.settle());
}

// A language in which every text is its own name with the values: "steps" is "[steps {count}]".
// It shows which texts of the window do not come from the language files.
std::string names_as_language() {
    const std::string_view english =
        std::ranges::find(embedded_languages(), "en", &LanguageFile::code)->content;
    std::string content = "language = Names\n";
    for (std::size_t at = 0; at < english.size();) {
        const std::size_t end = std::min(english.find('\n', at), english.size());
        const std::string_view line = english.substr(at, end - at);
        at = end + 1;
        const std::size_t equals = line.find(" = ");
        if (line.starts_with("#") || line.starts_with("language =") || equals == line.npos) {
            continue;
        }
        const std::string name(line.substr(0, equals));
        content += name + " = [" + name;
        for (std::size_t i = line.find('{'); i != line.npos; i = line.find('{', i + 1)) {
            content += " " + std::string(line.substr(i, line.find('}', i) - i + 1));
        }
        content += "]\n";
    }
    return content;
}

// Where a window draws something in this color.
std::optional<ImRect> area_of(const ImGuiWindow& window, ImU32 color) {
    std::optional<ImRect> area;
    for (const ImDrawVert& vertex : window.DrawList->VtxBuffer) {
        if (vertex.col == color) {
            if (!area) {
                area.emplace(vertex.pos, vertex.pos);
            }
            area->Add(vertex.pos);
        }
    }
    return area;
}

const ImGuiWindow* entries_window() {
    for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows) {
        if (window->Active && std::string_view(window->Name).find("/entries_") != std::string_view::npos) {
            return window;
        }
    }
    return nullptr;
}

// What a person would do and read, from a mistyped path to the end of a program.
void test_whole_session() {
    const ProgramFolder folder;
    Interface app;
    ImGuiIO& io = ImGui::GetIO();
    const FileBrowser& browser = app.ui.browser();
    const ImGuiWindow& ribbon = *ImGui::FindWindowByName("Ribbon");
    const auto type = [&](const std::string& text) {
        io.AddInputCharactersUTF8(text.c_str());
        app.frame();
        app.frame();
    };
    const auto wait = [&] { return app.frames_until([&] { return !browser.is_loading(); }); };
    const auto [browse, launch] = button_places();
    const ImVec2 field{browse.x / 2, browse.y};
    const auto enter_path = [&](const std::string& path) {
        app.click(field);
        app.press_with(ImGuiMod_Ctrl, ImGuiKey_A);
        type(path);
    };
    CHECK(app.shows("Enter the path of a program and press Launch"));
    std::ofstream(folder.root / "broken") << "x";
    std::filesystem::copy_file(g_edge, folder.root / "cut");
    std::filesystem::resize_file(folder.root / "cut", std::filesystem::file_size(g_edge) / 2);
    for (const auto& [name, problem] :
         {std::pair{"no such.exe", "There is no such file"},
          {"zoo", "This is a folder. Add the name of a program"},
          {"notes.txt", "This file is not an x86_64 program for this system"},
          {"cut", "This program is damaged"}}) {
        enter_path(join_path(folder.text, name));
        CHECK(!app.shows(problem));  // still typing
        CHECK(!area_of(ribbon, color::kAmber).has_value());
        REQUIRE(app.frames_until([&] { return app.ui.path_kind().has_value(); }));
        CHECK(app.shows(problem));
        CHECK(area_of(ribbon, color::kAmber).has_value());
        CHECK(!area_of(ribbon, color::kRed).has_value());
    }
    app.click(launch);  // anyway
    REQUIRE(app.settle());
    CHECK(area_of(ribbon, color::kRed).has_value());
    CHECK(!app.shows("This program is damaged"));

    // Choose a program with a double-click. The blue row is where the selection is.
    enter_path(join_path(folder.text, kPrograms) + "/");
    app.click(browse);
    REQUIRE(wait());
    REQUIRE(browser.listing().entries.size() == 2);
    app.frame();
    const ImGuiWindow* entries = entries_window();
    REQUIRE(entries != nullptr);
    constexpr ImU32 kBlue = IM_COL32(0x1D, 0x4E, 0xD8, 0xFF);
    const float line = ImGui::GetTextLineHeightWithSpacing();
    const float top = entries->Pos.y + ImGui::GetStyle().WindowPadding.y;
    const auto blue_row = [&] {
        const auto area = area_of(*entries, kBlue);
        return area ? static_cast<int>((area->GetCenter().y - top) / line) : -1;
    };
    CHECK(blue_row() == 0);
    app.press(ImGuiKey_DownArrow);
    CHECK(blue_row() == 1);
    app.press(ImGuiKey_UpArrow);
    CHECK(blue_row() == 0);
    const ImVec2 program{entries->Pos.x + 100, top + line * 1.4F};
    app.click(program);
    app.click(program);
    CHECK(!browser.is_open());
    REQUIRE(app.frames_until([&] { return app.ui.path_kind().has_value(); }));
    CHECK(app.shows("Press Launch to start the program"));
    app.click(launch);
    REQUIRE(app.settle());
    CHECK(app.shows("Stopped"));

    for (int i = 0; i < 16; ++i) {
        app.press(ImGuiKey_F10);
        REQUIRE(app.settle());
    }
    CHECK(app.shows("Steps 16"));
    app.press(ImGuiKey_F9);
    CHECK(app.shows("Rewound: after step 15 of 16"));
    // Drag the slider from its right end to its left end.
    const float slider = ImGui::GetStyle().WindowPadding.y + ImGui::GetFrameHeight() * 2.5F +
                         ImGui::GetStyle().ItemSpacing.y * 2;
    io.AddMousePosEvent(1380, slider);
    app.frame();
    io.AddMouseButtonEvent(0, true);
    app.frame();
    std::uint64_t before = 16;
    for (const float x : {1000.0F, 500.0F, 100.0F}) {
        io.AddMousePosEvent(x, slider);
        app.frame();
        app.frame();
        const std::uint64_t rip = app.reg(RegisterId::RIP);
        std::uint64_t position = 0;
        while (position < before &&
               !app.shows("Rewound: after step " + std::to_string(position) + " of 16")) {
            ++position;
        }
        CHECK(position < before);
        CHECK(rip == app.timeline.at(position)->prev_regs.rip);
        before = position;
    }
    io.AddMouseButtonEvent(0, false);
    app.frame();

    const auto burst = app.find_button(Text::burst_heat);
    REQUIRE(burst.has_value());
    app.click(*burst);
    CHECK(app.ui.mode() == SpeedMode::Burst);
    app.press(ImGuiKey_Space);
    REQUIRE(app.frames_until([&] { return app.worker.status().state == WorkerState::Exited; }));
    CHECK(app.shows("The program ended with exit code 0"));
    app.press(ImGuiKey_F9);
    CHECK(app.shows("Rewound: after step"));

    // The library calls run at full speed, until the end.
    REQUIRE(app.launch(g_edge, {"library"}));
    app.press(ImGuiKey_Space);
    REQUIRE(app.frames_until([&] { return app.worker.status().state == WorkerState::Exited; }));
    CHECK(app.shows("The program ended with exit code 0"));
    app.press(ImGuiKey_F9);
    CHECK(app.shows("Rewound: after step"));
    CHECK(app.ui.instruction().has_value());
}

// With every text of a language in brackets, no text on the screen is without them.
void test_all_texts_translated() {
    add_language("qq", names_as_language());
    Interface app;
    CHECK(embedded_languages().size() == 1);  // the Language button offers English only
    CHECK(app.shows("Bit Flow"));
    app.ui.set_language("qq");
    app.frame();
    const auto check_screen = [&] {
        std::string text = app.visible_text();
        for (std::size_t end = text.find(']'); end != std::string::npos; end = text.find(']')) {
            const std::size_t start = text.rfind('[', end);  // the inner ones first
            if (!CHECK(start != std::string::npos)) {
                return;
            }
            text.replace(start, end - start + 1, " ");
        }
        for (const LanguageFile& file : embedded_languages()) {
            for (std::size_t at = 0; at < file.content.size();) {
                const std::size_t end = std::min(file.content.find('\n', at), file.content.size());
                const std::string_view line = file.content.substr(at, end - at);
                at = end + 1;
                const std::size_t equals = line.find(" = ");
                if (line.starts_with("#") || equals == line.npos) {
                    continue;
                }
                std::string_view english = line.substr(equals + 3);
                english = english.substr(0, english.find('{'));
                if (english.size() > 3 && !CHECK(text.find(english) == std::string::npos)) {
                    std::printf("  not translated: %.*s\n", static_cast<int>(english.size()),
                                english.data());
                }
            }
        }
    };
    check_screen();
    REQUIRE(app.launch(g_edge, {"spin"}));
    for (const bool is_burst : {false, true}) {
        app.ui.set_mode(is_burst ? SpeedMode::Burst : SpeedMode::Microscope);
        app.press(ImGuiKey_F10);
        REQUIRE(app.settle());
        check_screen();
        app.press(ImGuiKey_F9);
        check_screen();
        app.press(ImGuiKey_F10);
    }
    app.click(button_places().first);
    REQUIRE(app.frames_until([&] { return !app.ui.browser().is_loading(); }));
    check_screen();
    app.press(ImGuiKey_Escape);
    app.ui.stop();
    REQUIRE(app.settle());
    check_screen();
    app.ui.set_language("en");
    app.frame();
    CHECK(app.shows("Launch") && !app.shows("[launch]"));
}

// The answer about a file that is there already changes with the file, also while nothing
// is drawn. A launch that fails leaves its message until then.
void test_path_changes() {
    const ProgramFolder folder;
    const std::string program = join_path(folder.text, "next.exe");
    const auto file = folder.root / "next.exe";
    Interface app;
    const auto becomes = [&](PathKind kind) {
        return app.frames_until([&] { return app.ui.path_kind() == kind; });
    };
    const auto becomes_asleep = [&](PathKind kind) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (!app.ui.check_path()) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(20ms);
        }
        return app.ui.path_kind() == kind;
    };
    app.ui.launch(program);
    REQUIRE(app.settle());
    CHECK(app.worker.status().state == WorkerState::NoTarget);
    REQUIRE(becomes(PathKind::Missing));
    std::filesystem::copy_file(g_edge, file);
    CHECK(becomes_asleep(PathKind::Program));
    std::filesystem::resize_file(file, std::filesystem::file_size(file) / 2);
    CHECK(becomes_asleep(PathKind::Damaged));
    std::filesystem::remove(file);
    CHECK(becomes(PathKind::Missing));
    std::filesystem::create_directory(file);
    CHECK(becomes(PathKind::Folder));
}

// The order on the screen. The expected texts come from the Unicode algorithm.
void test_text_order() {
    std::array<char, 1536> out{};
    const auto order = [&](const char8_t* text) {
        return std::string(out.data(), order_text(utf8(text), out, [](unsigned int) { return true; }));
    };
    CHECK(order(u8"plain/né 中文.exe") == utf8(u8"plain/né 中文.exe"));
    CHECK(!has_right_to_left(utf8(u8"né 中文")) && has_right_to_left(utf8(u8"a ש")));
    CHECK(order(u8"\u05D0\u05D1 12.exe") == utf8(u8"12 \u05D1\u05D0.exe"));
    // BEH joins on both sides, ALEF only to the letter in front of it.
    CHECK(order(u8"\u0628\u0628\u0628\u0627\u0628") ==
          utf8(u8"\uFE8F\uFE8E\uFE92\uFE92\uFE91"));
    CHECK(order(u8"\u0644\u0627") == utf8(u8"\uFEFB"));        // LAM and ALEF share a form
    CHECK(order(u8"\u0628\u0644\u0627") == utf8(u8"\uFEFC\uFE91"));
    CHECK(order(u8"\u0628\u200C\u0628") == utf8(u8"\uFE8F\uFE8F"));  // kept apart
    CHECK(order(u8"\u0628\u064E\u0628") == utf8(u8"\uFE90\uFE91\u064E"));  // the mark stays
    CHECK(order(u8"\u05D0 (\u05D1)") == utf8(u8"(\u05D1) \u05D0"));
    CHECK(order(u8"\u0628 12-34") == utf8(u8"34-12 \uFE8F"));
    CHECK(order(u8"\uE000 \u05D0") == utf8(u8"\uE000 \u05D0"));
    CHECK(order(u8"/\u05D0\u05D1/\u05D2\u05D3/") ==
          utf8(u8"/\u05D1\u05D0/\u05D3\u05D2/"));  // folders keep their order
    CHECK(order_text(utf8(u8"\u0628\u0628"), out, [](unsigned int) { return false; }) == 4);
    for (std::size_t size = 1; size < 9; ++size) {
        out.fill('#');
        CHECK(order_text(utf8(u8"\u0628\u0628\u0628"), std::span(out).first(size),
                         [](unsigned int) { return true; }) < size);
        CHECK(out[size] == '#');
    }
}

// Letters that the built-in font lacks come from a font of the system, once they appear.
void test_other_alphabets() {
    const bool has_font = std::ranges::any_of(system_fonts(), [](const SystemFont& font) {
        return std::filesystem::exists(font.file);
    });
#ifdef _WIN32
    CHECK(has_font);
#endif
    Interface app;
    ImFont* font = ImGui::GetIO().Fonts->Fonts[0];
    CHECK(!font->IsGlyphInFont(0x049B));
    REQUIRE(app.launch(g_micro));
    CHECK(font->Sources.Size == 1);  // nothing is loaded without a need
    app.ui.launch(utf8(u8"/Дастурлар/қўғҳ/Oʻzbek/αβγ/مرحبا/שלום/中文/日本語/한국어"));
    REQUIRE(app.settle());
    if (!has_font) {
        std::printf("  skipped: this system has none of the fonts\n");
        return;
    }
    const auto missing = [&](std::u32string_view letters) {
        return std::ranges::count_if(letters, [&](char32_t c) {
            return !font->IsGlyphInFont(static_cast<ImWchar>(c));
        });
    };
    CHECK(missing(U"Дастурларқўғҳʻαβγ") == 0);
    CHECK(font->IsGlyphInFont('A'));
#ifdef _WIN32
    constexpr bool kHasAll = true;
#else
    const bool kHasAll = std::ranges::any_of(system_fonts(), [](const SystemFont& candidate) {
        return candidate.scale > 1 && std::filesystem::exists(candidate.file);
    });
#endif
    if (kHasAll) {
        CHECK(missing(U"中文程序简体繁體日本語プログラムひらがな한국어") == 0);
    } else {
        std::printf("  no Chinese font here\n");
    }
    // The joined forms as well, not only the letters.
    CHECK(missing(U"\uFEE3\uFEAE\uFEA3\uFE92\uFE8E\uFEFB\uFEFC\uFB58\uFB94\uFBFE") == 0);
    CHECK(missing(U"שלום") == 0);
    app.ui.launch("\xFF\xD0");  // not valid text
    REQUIRE(app.settle());
    app.ui.launch(utf8(u8"/\u1200\U00013000"));  // whatever no font has: still no crash
    REQUIRE(app.settle());
}

void test_safe_text() {
    std::array<char, 64> out{};
    const auto safe = [&](const std::string& text) {
        const std::size_t length = safe_text(text, out);
        CHECK(length < out.size() && out[length] == '\0');
        return std::string(out.data(), length);
    };
    for (const char8_t* good : {u8"plain name.exe", u8"Oʻzbekcha қўғҳ", u8"é й e\u0301", u8"日本", u8"مَرْحَبًا"}) {
        CHECK(safe(utf8(good)) == utf8(good));
    }
    CHECK(safe("a\nb\tc\x1B[31m\x7F") == "a?b?c?[31m?");
    CHECK(safe(utf8(u8"x\u202Egpj.exe")) == "x?gpj.exe");  // would read as "xexe.jpg"
    CHECK(safe(utf8(u8"a\u200B\uFEFF\u2066b")) == "a???b");
    CHECK(safe(utf8(u8"a\u200Cb \u0627\u200C\u0628")) == utf8(u8"a?b \u0627?\u0628"));
    CHECK(safe(utf8(u8"\u06CC\u200C\u062E")) == utf8(u8"\u06CC\u200C\u062E"));  // Persian
    CHECK(safe("a" + repeated(u8"\u0301", 200) + "b") == utf8(u8"a\u0301\u0301?b"));
    CHECK(safe(utf8(u8"\u0645") + repeated(u8"\u064B\u0651", 200)) ==
          utf8(u8"\u0645\u064B\u0651?"));
    CHECK(safe("a\xFF" "b\xD0") == "a?b?");
    CHECK(safe(std::string(63, 'a')) == std::string(63, 'a'));
    CHECK(safe(std::string(64, 'a')) == std::string(60, 'a') + "...");
    CHECK(safe(repeated(u8"ж", 100)) == repeated(u8"ж", 30) + "...");
    for (std::size_t size = 1; size < 8; ++size) {  // tiny buffers stay in bounds
        out.fill('#');
        CHECK(safe_text("abcdefghij", std::span(out).first(size)) == size - 1);
        CHECK(out[size] == '#');
    }
    CHECK(small_letters(utf8(u8"ABC ÀÉ ΑΩ ДЁЎҚҒҲ")) == utf8(u8"abc àé αω дёўқғҳ"));
    CHECK(small_letters("\xD0") == "\xD0");
}

// Names made to freeze, crash or garble the window.
void test_text_bombs() {
    // Short enough for the 260 characters of a whole path on Windows.
    std::vector<std::string> names = {
        "zalgo" + repeated(u8"\u0301\u0489", 50),
        utf8(u8"مرحبا") + repeated(u8"\u064B\u0651\u0670", 33),
        repeated(u8"\uFDFD", 80),  // one Arabic character as wide as a sentence
        repeated(u8"\uFDFA", 80),
        utf8(u8"สวัสดี") + repeated(u8"\u0E49", 60),
        utf8(u8"నమస్తే \u0C1C\u0C4D\u0C1E\u200C\u0C3E नमस्ते"),
        utf8(u8"שלום \u202E\u202D\u2066\u2067exe.txt"),
        repeated(u8"\u200B\u2060", 40),
        repeated(u8"\U0001F4A3\U0001F469\u200D\U0001F467", 10),
        std::string(110, 'W'),
        repeated(u8"日本", 40)};
#ifndef _WIN32
    names.emplace_back("line\nbreak\r\ttab\x1B[2J\x01");
    names.emplace_back("invalid \xFF\xFE\xC0\xAF\xED\xA0\x80 %s%n ##");
    names.emplace_back(255, 'M');
#endif
    const ProgramFolder folder;
    const std::filesystem::path bombs = folder.root / "bombs";
    for (const std::string& name : names) {
        std::filesystem::create_directories(
            bombs / std::filesystem::path(std::u8string(name.begin(), name.end())));
    }
    std::atomic<bool> cancelled = false;
    const std::string where = join_path(folder.text, "bombs");
    const FolderListing listing = list_folder(where, cancelled);
    CHECK(listing.entries.size() == names.size());

    Interface app;
    const FileBrowser& browser = app.ui.browser();
    app.ui.launch(join_path(where, "none"));  // the button starts in this folder
    REQUIRE(app.settle());
    const float ribbon_height = ImGui::FindWindowByName("Ribbon")->Size.y;
    app.click(button_places().first);
    REQUIRE(app.frames_until([&] { return !browser.is_loading(); }));
    REQUIRE(browser.listing().entries.size() == names.size());
    double slowest = 0;
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto start = std::chrono::steady_clock::now();
        app.press(ImGuiKey_DownArrow);
        const std::chrono::duration<double, std::milli> spent =
            std::chrono::steady_clock::now() - start;
        slowest = std::max(slowest, spent.count());
        REQUIRE(browser.selected() != nullptr);
        // Only drawn differently. The first one is highlighted already.
        CHECK(browser.selected()->name == listing.entries[std::min(i + 1, names.size() - 1)].name);
    }
    for (int i = 0; i < 20; ++i) {
        app.frame();
    }
    const std::uint64_t before = t_allocations;
    for (int i = 0; i < 50; ++i) {
        app.frame();
    }
    CHECK(t_allocations == before);
    app.press(ImGuiKey_Escape);

    // The same names as the path of the program and in the message below it.
    for (const std::string& name : names) {
        app.ui.launch(join_path(where, name), {name, std::string(20'000, 'x')});
        REQUIRE(app.settle());
        CHECK(app.worker.status().state == WorkerState::NoTarget);
        // A long message may move the step counter to the next line, and nothing more.
        CHECK(ImGui::FindWindowByName("Ribbon")->Size.y <=
              ribbon_height + ImGui::GetFrameHeightWithSpacing());
    }
    app.ui.launch(repeated(u8"\u0301", 20'000));  // much longer than the field
    REQUIRE(app.settle());
    app.click(button_places().first);
    REQUIRE(app.frames_until([&] { return !browser.is_loading(); }));
    const ImTextureData* texture = ImGui::GetIO().Fonts->TexData;
    std::printf("  the slowest key press takes %.1f ms, all letters %d x %d pixels\n", slowest,
                texture->Width, texture->Height);
    CHECK(slowest < 250);
    CHECK(texture->Width * texture->Height <= 2048 * 2048);
}

// Nobody has names with every Chinese character, but the memory for them must end.
void test_letter_cache() {
    Interface app;
    FontFallback fonts;
    int largest = 0;
    int frames = 0;
    for (unsigned int code = 0x4E00; code + 200 < 0x9FA0; ++frames) {
        app.ui.prepare_frame();
        fonts.load();
        ImGui::GetIO().DeltaTime = 0.1F;
        ImGui::NewFrame();
        for (int line = 0; line < 4; ++line) {
            std::string text;
            for (int i = 0; i < 50; ++i, ++code) {
                std::array<char, 5> bytes{};
                ImTextCharToUtf8(bytes.data(), code);
                text += bytes.data();
            }
            OutsideText(text, fonts).item(~0U);
        }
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
        const ImTextureData* texture = ImGui::GetIO().Fonts->TexData;
        largest = std::max(largest, texture->Width * texture->Height);
    }
    std::printf("  at most %d pixels in %d frames\n", largest, frames);
    CHECK(largest <= 2048 * 2048);
    ImGui::GetIO().Fonts->Clear();  // before the files that `fonts` holds are closed
}

void test_huge_folder() {
    const ProgramFolder folder;
    std::atomic<bool> cancelled = false;
    CHECK(!list_folder(folder.text, cancelled, 5).is_cut);  // exactly as many as there are
    const FolderListing cut = list_folder(folder.text, cancelled, 4);
    CHECK(cut.is_cut && cut.entries.size() == 4);

    // The most entries there can be, with names that make a search as slow as possible.
    const std::vector<std::string> keys(kMaxEntries, std::string(250, 'a'));
    const std::string wanted = std::string(120, 'a') + "b";
    const auto start = std::chrono::steady_clock::now();
    CHECK(std::ranges::none_of(
        keys, [&](const std::string& key) { return key.find(wanted) != std::string::npos; }));
    const std::chrono::duration<double, std::milli> spent =
        std::chrono::steady_clock::now() - start;
    std::printf("  the slowest search takes %.1f ms\n", spent.count());
}

const char* text_at_index(std::size_t i) { return tr(static_cast<Text>(i)); }

// Every file in languages/ must be good, and English must be complete.
void test_language_files() {
    CHECK(current_language().code == "en" && current_language().name == "English");
    for (std::size_t i = 0; i < kTextCount; ++i) {
        const std::string_view text = text_at_index(i);
        std::size_t values = 0;
        for (std::size_t at = 0; (at = text.find("\xEE\x80", at)) != text.npos; ++at) {
            ++values;
        }
        if (!CHECK(values == kTextValues[i])) {
            std::printf("  en.txt: %s\n", text_at_index(i));
        }
    }
    for (const LanguageFile& file : embedded_languages()) {
        const LanguageReport report = check_language(file.content);
        CHECK(report.problems.empty());
        for (const std::string& problem : report.problems) {
            std::printf("  %.*s.txt, %s\n", static_cast<int>(file.code.size()), file.code.data(),
                        problem.c_str());
        }
        CHECK(file.code != "en" || report.missing.empty());
        std::printf("  %.*s: %zu of %zu texts\n", static_cast<int>(file.code.size()),
                    file.code.data(), kTextCount - report.missing.size(), kTextCount);
    }
    CHECK(!use_language("none", nullptr));
    CHECK(current_language().code == "en");
}

void test_fill_text() {
    add_language("qq", "\xEF\xBB\xBFlanguage = Test\r\nrewound = 100% {total}: {step}\r\n"
                       "steps_per_second = 5% {speed}%s\r\nstep_tip = a\\nb\r\nlaunch =\r\n");
    CHECK(use_language("qq", nullptr));
    CHECK(current_language().name == "Test");
    CHECK(std::string(filled<Text::rewound>(3, 7).data()) == "100% 7: 3");  // in its own order
    CHECK(std::string(slider_format<Text::steps_per_second>("%.1f").data()) == "5%% %.1f%%s");
    CHECK(std::string(tr(Text::step_tip)) == "a\nb");
    CHECK(std::string(tr(Text::launch)) == "Launch");  // an empty line is not translated yet
    CHECK(std::string(tr_label(Text::launch)) == "Launch###launch");
    CHECK(std::string(filled<Text::reads>("8 bytes", TextValue::hex(255)).data()) ==
          "Reads 8 bytes at 0xff");
    CHECK(std::string(filled<Text::steps>(~std::uint64_t{0}).data()) ==
          "Steps 18446744073709551615");
    const std::string longest(5000, 'x');  // a value that does not fit is cut
    CHECK(std::string_view(filled<Text::ended>(longest.c_str()).data()).size() == 1023);
    const std::string letters = "x" + repeated(u8"ж", 2000);
    const FilledText cut = filled<Text::step_handler>(letters.c_str());
    CHECK((static_cast<unsigned char>(std::string_view(cut.data()).back()) & 0xC0U) == 0x80);
    (void)use_language("en", nullptr);
}

// Files from strangers: every broken text is reported and stays English.
void test_broken_languages() {
    const std::vector<std::string> bad = {
        "launch",                                    // no "="
        "no_such_text = x",
        "steps = without the value",
        "steps = {count} {count}",
        "steps = {count} {other}",
        "steps = {other}",
        "steps = {count",
        "steps = count} {count}",
        "steps = {} {count}",
        "steps = %s %n {count} ## x",
        "steps = {count} \\x",
        "steps = {count} \\",
        "steps = {count} \x1B[2J",
        "steps = {count} \xFF\xC0\xAF",
        utf8(u8"steps = {count} \u202Etxt"),
        utf8(u8"steps = {count} \u200B"),
        utf8(u8"steps = {count} \uE001"),            // stands for a value inside of Tashdeb
        "steps = {count} a" + repeated(u8"\u0301", 9),
        "steps = {count} " + std::string(100'000, 'x'),
        "language =\nsteps = x",
        "language = " + std::string(500, 'x'),
        std::string(300 * 1024, '\n'),
        std::string("steps = {count} \0", 17)};
    const std::string english = filled<Text::steps>(5).data();
    for (const std::string& line : bad) {
        const std::string content = "language = Bad\n" + line + "\nstop = Halt";
        CHECK(!check_language(content).problems.empty());
        add_language("qq", content);
        REQUIRE(use_language("qq", nullptr));
        CHECK(filled<Text::steps>(5).data() == english);
        CHECK(line.size() > 256 * 1024 || std::string(tr(Text::stop)) == "Halt");
    }
    const std::string twice = "language = Bad\nstop = One\nstop = Two";
    CHECK(check_language(twice).problems.size() == 1);
    CHECK(check_language(std::string(200'000, 'x') + "=").problems.front().size() < 200);
    CHECK(check_language(repeated(u8"x\n", 50'000)).problems.size() <= 51);

    // Random damage to the English file. Whatever comes out must draw.
    const std::string_view good = std::ranges::find(embedded_languages(), "en",
                                                    &LanguageFile::code)->content;
    std::uint32_t random = 12345;
    const auto next = [&random](std::size_t below) {
        random = random * 1664525 + 1013904223;
        return static_cast<std::size_t>(random >> 8) % below;
    };
    Interface app;
    REQUIRE(app.launch(g_micro));
    app.press(ImGuiKey_F10);
    REQUIRE(app.settle());
    for (int round = 0; round < 200; ++round) {
        std::string content(good);
        for (int i = 0; i < 300; ++i) {
            constexpr std::string_view kNasty = "%{}\\#=n\n\xEE\x80\x81\xD9\x85\xFF\0s ";
            content[next(content.size())] = kNasty[next(kNasty.size())];
        }
        add_language("qq", content);
        app.ui.set_language("qq");
        app.frame();
        app.frame();
    }
    CHECK(app.worker.status().state == WorkerState::Stopped);
}

// The debugger speaks English. Everything it says needs a text that can be translated.
void test_translated_messages() {
    const std::string names = names_as_language();
    const LanguageReport report = check_language(names);
    CHECK(report.problems.empty() && report.missing.empty());
    add_language("qq", names);
    REQUIRE(use_language("qq", nullptr));
    const auto all_glyphs = [](unsigned int) { return true; };
    const auto becomes = [&](const std::string& message, const std::string& wanted) {
        const std::string result = translate_message(message, all_glyphs);
        if (!CHECK(result == wanted)) {
            std::printf("  %s: %s\n", message.c_str(), result.c_str());
        }
    };
    becomes("", "");
    becomes("no program is running", "[no_target]");
    becomes("no program is running today", "no program is running today");
    becomes("cannot run /a: b/c: there is no such file", "[cannot_run /a: b/c [no_such_file]]");
    becomes("cannot run /a: Some reason (error 5)", "[cannot_run /a Some reason (error 5)]");
    becomes("access violation (code 0xc0000005) at 0x8", "[crash [access_violation] 0xc0000005 0x8]");
    becomes("the program stopped before its entry point: the program ended with code 3",
          "[stopped_early [exited 3]]");
    for (const auto& [reason, name] :
         {std::pair{"it is a folder", "is_a_folder"},
          {"another program is using it", "in_use"},
          {"the network path cannot be reached", "network_unreachable"},
          {"a file that it needs to start is missing", "loader_missing"},
          {"a library that it needs is missing or does not fit", "library_missing"},
          {"a library that it needs did not start", "library_failed"}}) {
        becomes(std::string("cannot run /a: ") + reason,
                std::string("[cannot_run /a [") + name + "]]");
    }
    becomes("\x1B[2J\xFF", "?[2J?");
    std::string deep;
    for (int i = 0; i < 50; ++i) {
        deep += "the program stopped before its entry point: ";
    }
    CHECK(translate_message(deep, all_glyphs).starts_with("[stopped_early [stopped_early "));

    // What the debugger of this system really says.
    Interface app;
    app.ui.set_language("qq");
    app.frame();
    const auto says = [&](const std::string& wanted) {
        const std::string message = app.worker.status().message.data();
        const std::string result = translate_message(message, all_glyphs);
        if (!CHECK(!message.empty() && result.starts_with(wanted))) {
            std::printf("  %s: %s\n", message.c_str(), result.c_str());
        }
    };
    const ProgramFolder folder;
    const std::string text_file = folder.text + "/text.exe";
    std::ofstream(text_file) << "no program";
    std::filesystem::permissions(text_file, std::filesystem::perms::owner_all);
    CHECK(!app.launch(folder.text + "/missing.exe"));
    says("[cannot_run " + folder.text + "/missing.exe [no_such_file]]");
    CHECK(!app.launch(text_file));
    says("[cannot_run " + text_file + " [not_a_program]]");
    CHECK(!app.launch(folder.text));
    says("[cannot_run " + folder.text + " [is_a_folder]]");
    REQUIRE(app.launch(g_edge, {"crash"}));
    app.worker.run_burst(0);
    REQUIRE(app.settle());
#ifdef _WIN32
    says("[crash [access_violation] ");
#else
    says("[crash_signal [segmentation_fault] ");
#endif
    app.worker.stop();
    REQUIRE(app.frames_until([&] { return app.worker.status().state == WorkerState::Exited; }));
    says("[stopped_by_user]");

    // So do the two texts of Dear ImGui, in the menu of the panels.
    CHECK(std::string(ImGui::LocalizeGetMsg(ImGuiLocKey_DockingHideTabBar)) ==
          "[hide_tab_bar]###hide_tab_bar");
    CHECK(std::string(ImGui::LocalizeGetMsg(ImGuiLocKey_DockingDragToUndockOrMoveNode)) ==
          "[move_panels_tip]");
}

void test_choose_language() {
    // Every text three times as long, so that nothing fits where English did, and the same
    // name for every button.
    std::string content = "language = Langtest\n";
    for (const char* name : {"launch", "stop", "step", "rewind", "play", "pause", "collapse_loop",
                             "bit_trigger", "user_code_only", "microscope", "burst_heat", "stack",
                             "operand", "canvas_panel", "memory_panel"}) {
        content += std::string(name) + utf8(u8" = Один Один Один 100% %s\n");
    }
    content += "steps_per_second = %d {speed} %n %s\ntimeline_position = %s {step} %n\n";
    add_language("qq", content);
    Interface app;
    REQUIRE(app.launch(g_edge, {"spin"}));
    const ImGuiID canvas = ImGui::FindWindowByName("###canvas_panel")->ID;
    const ImGuiID dock = ImGui::FindWindowByName("###canvas_panel")->DockId;
    CHECK(dock != 0);

    // The button is in the second row. The popup lists the languages in order.
    const ImGuiContext& context = *ImGui::GetCurrentContext();
    const float line = ImGui::GetStyle().ItemSpacing.y + ImGui::GetFontSize() +
                       ImGui::GetStyle().FramePadding.y * 2;
    const float y = ImGui::GetStyle().WindowPadding.y + line * 1.4F;
    float x = 1390;
    for (; x > 900 && context.OpenPopupStack.empty(); x -= 20) {
        app.click({x, y});
    }
    REQUIRE(context.OpenPopupStack.Size == 1);
    CHECK(app.ui.take_picked_language().empty());
    app.frame();
    const ImGuiWindow* popup = context.OpenPopupStack[0].Window;
    REQUIRE(popup != nullptr);
    const auto index = std::ranges::find(languages(), "qq", &Language::code) - languages().begin();
    app.click({popup->Pos.x + 30,
               popup->Pos.y + ImGui::GetStyle().WindowPadding.y + ImGui::GetTextLineHeight() / 2 +
                   ImGui::GetTextLineHeightWithSpacing() * static_cast<float>(index)});
    app.frame();
    CHECK(current_language().code == "qq");
    CHECK(app.ui.take_picked_language() == "qq");
    CHECK(app.ui.take_picked_language().empty());  // once
    CHECK(ImGui::FindWindowByName("###canvas_panel")->ID == canvas);  // the panels stay
    CHECK(ImGui::FindWindowByName("###canvas_panel")->DockId == dock);

    // Drawing in another language allocates nothing either, in both views.
    for (const bool burst : {false, true}) {
        app.ui.set_mode(burst ? SpeedMode::Burst : SpeedMode::Microscope);
        app.press(ImGuiKey_F10);
        REQUIRE(app.settle());
        finish_animation(app);
        for (int i = 0; i < 20; ++i) {
            app.frame();
        }
        const std::uint64_t before = t_allocations;
        t_expect_none = "another language";
        for (int i = 0; i < 50; ++i) {
            app.frame();
        }
        t_expect_none = nullptr;
        CHECK(t_allocations == before);
    }
    app.ui.set_language("en");
    app.frame();
    CHECK(std::string(tr(Text::launch)) == "Launch");
}

// A sentence in such a language starts at the right. Values keep their own direction.
void test_right_to_left_language() {
    const auto any_glyph = [](unsigned int) { return false; };  // no joined forms
    std::array<char, 200> out{};
    const auto sentence = [&](const char8_t* text) {
        return std::string(out.data(), order_text(utf8(text), out, any_glyph, true));
    };
    CHECK(sentence(u8"אבג.") == utf8(u8".גבא"));
    CHECK(sentence(u8"אב F10 גד") == utf8(u8"דג F10 בא"));
    CHECK(sentence(u8"F10 אב") == utf8(u8"בא F10"));
    CHECK(sentence(u8"אב (F10)") == utf8(u8"(F10) בא"));
    CHECK(sentence(u8"אב 12/גד") == utf8(u8"דג/12 בא"));
    CHECK(sentence(u8"אב, RAX 5 bit") == utf8(u8"RAX 5 bit ,בא"));
    CHECK(sentence(u8"Launch it!") == "Launch it!");

    add_language("qq", utf8(u8"language = עברית\nrewound = אב {step} גד {total}.\n"
                            u8"step_tip = אב\\nגד"));
    REQUIRE(use_language("qq", any_glyph));
    CHECK(std::string(filled<Text::rewound>(12, "0x7f").data()) == utf8(u8".0x7f דג 12 בא"));
    CHECK(std::string(tr(Text::step_tip)) == utf8(u8"בא\nדג"));
    CHECK(std::string(tr(Text::stop)) == "Stop");
    (void)use_language("en", nullptr);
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
    {"browser_keys", test_browser_keys},
    {"path_check", test_path_check},
    {"path_changes", test_path_changes},
    {"whole_session", test_whole_session},
    {"all_texts_translated", test_all_texts_translated},
    {"other_alphabets", test_other_alphabets},
    {"text_order", test_text_order},
    {"safe_text", test_safe_text},
    {"letter_cache", test_letter_cache},
    {"text_bombs", test_text_bombs},
    {"huge_folder", test_huge_folder},
    {"language_files", test_language_files},
    {"fill_text", test_fill_text},
    {"broken_languages", test_broken_languages},
    {"translated_messages", test_translated_messages},
    {"choose_language", test_choose_language},
    {"right_to_left_language", test_right_to_left_language},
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
