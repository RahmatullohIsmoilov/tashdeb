cmake_minimum_required(VERSION 3.24)

# The C runtime becomes part of tashdeb.exe, so it needs no Visual C++ package. The
# dependencies ask for old CMake policies, which would ignore this setting.
set(CMAKE_POLICY_DEFAULT_CMP0091 NEW)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

project(tashdeb VERSION 0.1.1 LANGUAGES C CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
  message(FATAL_ERROR "Tashdeb supports x86_64 targets only (got ${CMAKE_SYSTEM_PROCESSOR}).")
endif()
if(NOT WIN32 AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "Tashdeb supports Windows and Linux only (got ${CMAKE_SYSTEM_NAME}).")
endif()

get_property(TASHDEB_MULTI_CONFIG GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT TASHDEB_MULTI_CONFIG AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Link-time optimization in a Release build. MSVC gets it for Tashdeb's own code only:
# with the dependencies included, its linker never finished.
set(CMAKE_POLICY_DEFAULT_CMP0069 NEW)
include(CheckIPOSupported)
check_ipo_supported(RESULT TASHDEB_HAVE_LTO LANGUAGES C CXX)
if(TASHDEB_HAVE_LTO AND NOT MSVC)
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
endif()

# ---------------------------------------------------------------------------
# Dependencies, built from source and linked statically
# ---------------------------------------------------------------------------
include(FetchContent)

set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST OFF CACHE BOOL "" FORCE)
set(SDL_AUDIO OFF CACHE BOOL "" FORCE)  # a debugger makes no sound
set(SDL2_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
set(SDL2_DISABLE_UNINSTALL ON CACHE BOOL "" FORCE)
if(UNIX)
  set(SDL_X11 ON CACHE BOOL "" FORCE)
  set(SDL_WAYLAND ON CACHE BOOL "" FORCE)
endif()

set(ZYDIS_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_DOXYGEN OFF CACHE BOOL "" FORCE)

FetchContent_Declare(SDL2
  GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
  GIT_TAG release-2.30.12
  GIT_SHALLOW ON)
FetchContent_Declare(zydis
  GIT_REPOSITORY https://github.com/zyantific/zydis.git
  GIT_TAG v4.1.0
  GIT_SHALLOW ON)
# Docking branch, pinned to a tagged commit so every build uses the same source.
FetchContent_Declare(imgui
  GIT_REPOSITORY https://github.com/ocornut/imgui.git
  GIT_TAG v1.93.1-docking
  GIT_SHALLOW ON)
FetchContent_MakeAvailable(SDL2 zydis imgui)

# SDL silently drops a video driver when its headers are missing. Stop here
# instead of producing a binary that cannot run on half the Linux desktops.
if(UNIX)
  get_directory_property(TASHDEB_HAVE_X11 DIRECTORY "${sdl2_SOURCE_DIR}" DEFINITION HAVE_X11)
  get_directory_property(TASHDEB_HAVE_WAYLAND DIRECTORY "${sdl2_SOURCE_DIR}" DEFINITION HAVE_WAYLAND)
  # GNOME draws no title bar for Wayland windows. libdecor does that instead. Without
  # it, Tashdeb runs through XWayland, which is blurry at 125% or 150%.
  get_directory_property(TASHDEB_HAVE_LIBDECOR DIRECTORY "${sdl2_SOURCE_DIR}" DEFINITION HAVE_LIBDECOR_H)
  if(NOT TASHDEB_HAVE_LIBDECOR)
    message(STATUS "Tashdeb: libdecor-0-dev not found, so X11 is preferred over Wayland")
  endif()
  if(NOT TASHDEB_HAVE_X11 OR NOT TASHDEB_HAVE_WAYLAND)
    message(FATAL_ERROR
      "SDL2 needs the X11 and Wayland development headers "
      "(X11: '${TASHDEB_HAVE_X11}', Wayland: '${TASHDEB_HAVE_WAYLAND}').\n"
      "On Ubuntu/Debian: sudo apt install libx11-dev libxext-dev libxrandr-dev "
      "libxcursor-dev libxi-dev libwayland-dev wayland-protocols libxkbcommon-dev "
      "libegl1-mesa-dev libgl1-mesa-dev libdecor-0-dev\n"
      "Then delete the build directory and configure again.")
  endif()
endif()

find_package(Threads REQUIRED)

# An object library, so an unresolved backend symbol fails the link right away.
add_library(tashdeb_imgui OBJECT
  "${imgui_SOURCE_DIR}/imgui.cpp"
  "${imgui_SOURCE_DIR}/imgui_draw.cpp"
  "${imgui_SOURCE_DIR}/imgui_tables.cpp"
  "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
  "${imgui_SOURCE_DIR}/backends/imgui_impl_sdl2.cpp"
  "${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp")
target_include_directories(tashdeb_imgui SYSTEM PUBLIC
  "${imgui_SOURCE_DIR}"
  "${imgui_SOURCE_DIR}/backends")
target_link_libraries(tashdeb_imgui PUBLIC SDL2::SDL2-static)

if(TASHDEB_HAVE_LTO)
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)  # for the targets below
endif()

# ---------------------------------------------------------------------------
# Tashdeb
# ---------------------------------------------------------------------------
function(tashdeb_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
  endif()
endfunction()

if(WIN32)
  set(TASHDEB_BACKEND_SOURCE src/backend/win32_backend.cpp)
else()
  set(TASHDEB_BACKEND_SOURCE src/backend/linux_backend.cpp)
endif()

# Everything except the user interface, shared by the program, tests and benchmark.
# Only the backend for this OS is ever compiled.
add_library(tashdeb_engine STATIC
  src/core/decoder.cpp
  src/core/flow_graph.cpp
  ${TASHDEB_BACKEND_SOURCE}
  src/backend/step_recorder.cpp
  src/backend/target_view.cpp
  src/backend/library_exit.cpp
  src/backend/folder_listing.cpp
  src/backend/system_fonts.cpp
  src/backend/system_settings.cpp
  src/backend/debug_worker.cpp)
tashdeb_warnings(tashdeb_engine)
target_include_directories(tashdeb_engine PUBLIC src)
target_link_libraries(tashdeb_engine PUBLIC Zydis Threads::Threads)

include(cmake/EmbedLanguages.cmake)
set(TASHDEB_LANGUAGES_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_languages.cpp")
tashdeb_embed_languages("${CMAKE_CURRENT_SOURCE_DIR}/languages" "${TASHDEB_LANGUAGES_SOURCE}")

add_library(tashdeb_ui STATIC
  src/ui/app_ui.cpp src/ui/bit_canvas.cpp src/ui/file_browser.cpp
  src/ui/font_fallback.cpp src/ui/safe_text.cpp src/ui/language.cpp
  src/ui/text_order.cpp src/ui/outside_text.cpp "${TASHDEB_LANGUAGES_SOURCE}")
tashdeb_warnings(tashdeb_ui)
target_link_libraries(tashdeb_ui PUBLIC tashdeb_engine)
target_include_directories(tashdeb_ui SYSTEM PUBLIC "${imgui_SOURCE_DIR}")

add_executable(tashdeb src/main.cpp)
tashdeb_warnings(tashdeb)
if(TASHDEB_HAVE_LIBDECOR)
  target_compile_definitions(tashdeb PRIVATE TASHDEB_PREFER_WAYLAND)
endif()
target_compile_definitions(tashdeb PRIVATE TASHDEB_VERSION="${PROJECT_VERSION}")
target_link_libraries(tashdeb PRIVATE
  tashdeb_ui tashdeb_imgui SDL2::SDL2main SDL2::SDL2-static ${CMAKE_DL_LIBS})
if(WIN32)
  target_link_libraries(tashdeb PRIVATE dbghelp)
endif()
if(MSVC)
  target_sources(tashdeb PRIVATE src/tashdeb.manifest)
endif()
if(NOT MSVC)
  # Stripped, and without a libstdc++ of a certain version on the user's system.
  target_link_options(tashdeb PRIVATE
    -static-libgcc -static-libstdc++ $<$<CONFIG:Release>:-s>)
endif()

# ---------------------------------------------------------------------------
# target_micro: a program with no C runtime and no imports
# ---------------------------------------------------------------------------
add_executable(target_micro tests/target_micro.c)
# Its machine code is checked byte by byte, and it has no runtime to start one.
set_target_properties(target_micro PROPERTIES INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF)
if(NOT MSVC)
  # Without optimization Clang encodes short jumps in their long form. -O2 keeps
  # the machine code identical in Debug and Release.
  target_compile_options(target_micro PRIVATE -O2)
endif()
if(MSVC)
  target_link_options(target_micro PRIVATE
    /NODEFAULTLIB /ENTRY:_start /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /MANIFEST:NO /DEBUG:NONE)
elseif(WIN32)
  target_link_options(target_micro PRIVATE
    -nostdlib -static -Wl,-e,_start -Wl,--subsystem,console)
else()
  target_compile_options(target_micro PRIVATE -ffreestanding -fno-pie)
  target_link_options(target_micro PRIVATE
    -nostdlib -static -no-pie -Wl,-e,_start -Wl,--build-id=none -Wl,-z,noseparate-code)
endif()

# target_edge: an ordinary C program full of cases that are hard to debug
add_executable(target_edge tests/target_edge.c)
# The C library stays in a DLL here, so that there are library calls to skip.
set_target_properties(target_edge PROPERTIES
  INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF
  MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
target_link_libraries(target_edge PRIVATE Threads::Threads)
if(MSVC)
  # Incremental linking would put a jump in front of every function address.
  target_link_options(target_edge PRIVATE /INCREMENTAL:NO)
else()
  # The first call of each library function then goes through the dynamic linker, which
  # is the harder case for User Code Only. Later calls are direct.
  target_link_options(target_edge PRIVATE -Wl,-z,lazy)
endif()

add_executable(bench_step tests/bench_step.cpp)
tashdeb_warnings(bench_step)
target_link_libraries(bench_step PRIVATE tashdeb_engine)
add_dependencies(bench_step target_micro)

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
include(CTest)
if(BUILD_TESTING)
  add_executable(test_cpu_state tests/test_cpu_state.cpp)
  tashdeb_warnings(test_cpu_state)
  target_include_directories(test_cpu_state PRIVATE src)
  add_test(NAME cpu_state COMMAND test_cpu_state)

  add_executable(test_decoder tests/test_decoder.cpp)
  tashdeb_warnings(test_decoder)
  target_link_libraries(test_decoder PRIVATE tashdeb_engine)
  add_test(NAME decoder COMMAND test_decoder)

  add_executable(test_target_micro tests/test_target_micro.cpp)
  tashdeb_warnings(test_target_micro)
  target_link_libraries(test_target_micro PRIVATE Zydis)
  add_test(NAME target_micro_layout COMMAND test_target_micro $<TARGET_FILE:target_micro>)
  add_test(NAME target_micro_runs COMMAND target_micro)

  add_executable(test_backend tests/test_backend.cpp)
  tashdeb_warnings(test_backend)
  target_link_libraries(test_backend PRIVATE tashdeb_engine)
  add_test(NAME backend
    COMMAND test_backend $<TARGET_FILE:target_micro> $<TARGET_FILE:target_edge>)
  # Only proves that the benchmark runs. Real numbers need the default 5 seconds.
  add_test(NAME bench_step_runs COMMAND bench_step $<TARGET_FILE:target_micro> 0.2)
  set_tests_properties(backend bench_step_runs PROPERTIES TIMEOUT 300 RUN_SERIAL ON)

  # The whole interface without a window or a graphics card.
  add_executable(test_app_ui tests/test_app_ui.cpp)
  tashdeb_warnings(test_app_ui)
  target_link_libraries(test_app_ui PRIVATE
    tashdeb_ui tashdeb_imgui SDL2::SDL2-static ${CMAKE_DL_LIBS})
  add_test(NAME app_ui
    COMMAND test_app_ui $<TARGET_FILE:target_micro> $<TARGET_FILE:target_edge>)
  set_tests_properties(app_ui PROPERTIES TIMEOUT 120 RUN_SERIAL ON)

  add_test(NAME tashdeb_links COMMAND tashdeb --version)
  if(WIN32)
    set_tests_properties(tashdeb_links PROPERTIES PASS_REGULAR_EXPRESSION "video drivers:.* windows")
  else()
    set_tests_properties(tashdeb_links PROPERTIES PASS_REGULAR_EXPRESSION "video drivers:.* x11.* wayland")
  endif()
endif()
