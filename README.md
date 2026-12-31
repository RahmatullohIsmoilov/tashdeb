# Tashdeb

Watch real x86_64 machine bytes and registers flow as live `0`s and `1`s on Windows and Linux.

Tashdeb is a native C++20 debugger and real-time bit-flow visualizer built with SDL2, Dear ImGui and Zydis. It is in early development.

## Download

The [Releases](https://github.com/RahmatullohIsmoilov/tashdeb/releases) page has ready-made builds: `tashdeb-windows-x64.zip` for Windows and `tashdeb-linux-x86_64.tar.gz` for Linux with glibc 2.36 or newer, such as Ubuntu 24.04 and Debian 12. Unpack one and run this in its folder:

```bash
# Linux
./tashdeb --target ./target_micro

# Windows
.\tashdeb.exe --target .\target_micro.exe
```

Before version 1.0, anything can change from one version to the next. The release notes say what changed, and the [roadmap](#roadmap) says what is planned.

## Build

You need CMake 3.24+, Git and a C++20 compiler. SDL2, Dear ImGui and Zydis are downloaded and built for you.

On Linux, install the X11, Wayland and OpenGL headers first (Ubuntu/Debian):

```bash
sudo apt install build-essential cmake git libgl1-mesa-dev libegl1-mesa-dev libx11-dev \
  libxext-dev libxrandr-dev libxcursor-dev libxi-dev libwayland-dev wayland-protocols libxkbcommon-dev \
  libdecor-0-dev
```

Then, on either system:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

## Use

```bash
# Linux
./build/tashdeb --target ./build/target_micro

# Windows
.\build\Release\tashdeb.exe --target .\build\Release\target_micro.exe
```

Everything after the path is passed to the program. On Windows, a program that prints text shows it in the terminal that Tashdeb was started from. If you start Tashdeb with a double click, that program gets a window of its own, which closes when it ends. You can also start Tashdeb alone, press **...** to choose a program from your folders, and press Launch. The status line says if a path that you type leads nowhere, to a folder or to a file that cannot be started, and notices when that changes. Problems with permission appear after Launch. A network path such as `\\server\folder` is checked when you click outside the field, so that a half typed name does not contact another computer. The list shows folders and programs only (`.exe` files on Windows, x86_64 ELF programs on Linux). Move the blue row with the arrow keys, Page Up, Page Down, Home and End, and press Enter to open it. Press a letter to jump to the next name that begins with it, or type the first letters quickly. Press Ctrl+F or click the search field to find a part of a name, or type a dot there to see hidden folders. **Back** and **Forward** (Alt+Left, Alt+Right) go through the folders that you have visited, as the side buttons of a mouse do. Names in Cyrillic, Greek, Arabic, Hebrew, Chinese, Japanese and Korean are drawn with the fonts of your system. On Linux, Chinese, Japanese and Korean need the package `fonts-noto-cjk`, which Ubuntu Desktop usually has.

| Key | Action |
|---|---|
| F10 | Run one instruction, or go one recorded step forward after a rewind |
| F9 | Go one recorded step back and watch its bits fly in reverse |
| Space | Play or pause |

- **Bit Flow** shows the step that just ran: its bytes fly from `RIP` to the decoder, the operands to the ALU, and the result into the registers, the flags or memory. Lower the speed to watch longer.
- In **Burst Heat** the same panel colors every register bit by how often it flips, from dark (never) through cyan to amber (every 10 steps or more often). A pause keeps the picture.
- **Point at a bit** to see its weight and how often it flipped. **Click it** to run until it flips.
- **Microscope** plays 0.5 to 10 instructions per second. **Burst Heat** requests 100 to 5,000 and shows the speed that was really achieved.
- **Timeline** goes through the last 20,000 recorded steps when you drag it. Only the view goes back, not the program: Play always goes on where the program is.
- **User Code Only** runs library functions such as `printf` at full speed and stops right behind the call. It is on by default. Switch it off to step through library code as well.
- **Collapse Loop** runs to the end of a loop at full speed. It lights up on the jump back to the start of a loop and on `REP` instructions.
- **Bit-Trigger** runs until a bit flips or has a value, a flag changes, or `RIP` reaches an address.
- **Language** changes the language of the window. Tashdeb starts in English and remembers what you pick. Only English is there so far. [Add yours](languages/README.md): it is one text file, and you do not need to know C++.
- Amber marks the bits that the last instruction changed.

Tashdeb needs OpenGL 3.3. If a virtual machine does not offer it, start Tashdeb with `LIBGL_ALWAYS_SOFTWARE=1` in front of the command. If the text has the wrong size, add `--scale 1.5` before `--target`.

### Limits of User Code Only

Some code of your own program runs without being shown, until the program is back behind the library call or stops for another reason:

- functions that a library calls, such as the comparison function of `qsort`
- code reached by a C++ exception or `longjmp` that leaves a library function without returning from it

A trigger on an address (**Bit-Trigger**, "RIP reaches address") stops there anyway.

## Measure the stepping speed

`bench_step` single-steps a small program for 5 seconds each: without capturing anything, with the registers, and with registers and memory, which is what Tashdeb records. Close other programs first.

```bash
# Linux
./build/bench_step ./build/target_micro

# Windows
.\build\Release\bench_step.exe .\build\Release\target_micro.exe
```

## Roadmap

Plans can change, and the later goals have no version or order yet.

- **v0.2.0, edit bits:** click a `0` or `1` in a stopped program, see the instruction change at once, then step through it.
- **v0.3.0, build a program:** start from an empty program, add instructions as bits or as text such as `mov ecx, 5`, and save the result as a real Windows or Linux program.
- **Later, professional work:** grow into a debugger for large programs too.
  - Finding your way: function names, search, and what calls what.
  - Everyday debugging: many breakpoints at once, conditions on them, and attaching to a program that is already running.
  - Plugins, once the design has settled.
- **Later, video and audio:** look into video and audio bitstreams the same way.
