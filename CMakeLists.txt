cmake_minimum_required(VERSION 3.24)

project(tashdeb VERSION 0.1.0 LANGUAGES C CXX)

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
  if(NOT TASHDEB_HAVE_X11 OR NOT TASHDEB_HAVE_WAYLAND)
    message(FATAL_ERROR
      "SDL2 needs the X11 and Wayland development headers "
      "(X11: '${TASHDEB_HAVE_X11}', Wayland: '${TASHDEB_HAVE_WAYLAND}').\n"
      "On Ubuntu/Debian: sudo apt install libx11-dev libxext-dev libxrandr-dev "
      "libxcursor-dev libxi-dev libwayland-dev wayland-protocols libxkbcommon-dev "
      "libegl1-mesa-dev libgl1-mesa-dev\n"
      "Then delete the build directory and configure again.")
  endif()
endif()

find_package(OpenGL REQUIRED)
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

add_executable(tashdeb src/main.cpp)
# The backends arrive in Phase 2. Only the one for this OS is ever compiled.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${TASHDEB_BACKEND_SOURCE}")
  target_sources(tashdeb PRIVATE ${TASHDEB_BACKEND_SOURCE})
endif()
tashdeb_warnings(tashdeb)
target_include_directories(tashdeb PRIVATE src)
target_compile_definitions(tashdeb PRIVATE TASHDEB_VERSION="${PROJECT_VERSION}")
target_link_libraries(tashdeb PRIVATE
  tashdeb_imgui SDL2::SDL2-static Zydis OpenGL::GL Threads::Threads ${CMAKE_DL_LIBS})
if(WIN32)
  target_link_libraries(tashdeb PRIVATE dbghelp)
endif()

# ---------------------------------------------------------------------------
# target_micro: a program with no C runtime and no imports
# ---------------------------------------------------------------------------
add_executable(target_micro tests/target_micro.c)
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

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
include(CTest)
if(BUILD_TESTING)
  add_executable(test_cpu_state tests/test_cpu_state.cpp)
  tashdeb_warnings(test_cpu_state)
  target_include_directories(test_cpu_state PRIVATE src)
  add_test(NAME cpu_state COMMAND test_cpu_state)

  add_executable(test_target_micro tests/test_target_micro.cpp)
  tashdeb_warnings(test_target_micro)
  target_link_libraries(test_target_micro PRIVATE Zydis)
  add_test(NAME target_micro_layout COMMAND test_target_micro $<TARGET_FILE:target_micro>)
  add_test(NAME target_micro_runs COMMAND target_micro)

  add_test(NAME tashdeb_links COMMAND tashdeb)
  if(WIN32)
    set_tests_properties(tashdeb_links PROPERTIES PASS_REGULAR_EXPRESSION "video drivers:.* windows")
  else()
    set_tests_properties(tashdeb_links PROPERTIES PASS_REGULAR_EXPRESSION "video drivers:.* x11.* wayland")
  endif()
endif()
