# Tashdeb

Watch real x86_64 machine bytes and registers flow as live `0`s and `1`s on Windows and Linux.

Tashdeb is a native C++20 debugger and real-time bit-flow visualizer built with SDL2, Dear ImGui and Zydis. It is in early development.

## Build

You need CMake 3.24+, Git and a C++20 compiler. SDL2, Dear ImGui and Zydis are downloaded and built for you.

On Linux, install the X11, Wayland and OpenGL headers first (Ubuntu/Debian):

```bash
sudo apt install build-essential cmake git libgl1-mesa-dev libegl1-mesa-dev libx11-dev \
  libxext-dev libxrandr-dev libxcursor-dev libxi-dev libwayland-dev wayland-protocols libxkbcommon-dev
```

Then, on either system:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

## Measure the stepping speed

`bench_step` single-steps a small program for 5 seconds each: without capturing anything, with the registers, and with registers and memory, which is what Tashdeb records. Close other programs first.

```bash
# Linux
./build/bench_step ./build/target_micro

# Windows
.\build\Release\bench_step.exe .\build\Release\target_micro.exe
```
