cmake_minimum_required(VERSION 3.24)
project(goh_coop LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")  # static CRT: no redist needed

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "Build x64 only: -A x64")
endif()

include(FetchContent)

# MinHook: function hooking (builds a static lib target `minhook`).
FetchContent_Declare(minhook
  GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
  GIT_TAG        v1.3.4
  GIT_SHALLOW    TRUE)
# Dear ImGui: no CMake of its own, we compile the sources we need.
FetchContent_Declare(imgui
  GIT_REPOSITORY https://github.com/ocornut/imgui.git
  GIT_TAG        v1.91.8
  GIT_SHALLOW    TRUE)
# miniz: zip read/write for the Conquest MP mirror saves.
FetchContent_Declare(miniz
  GIT_REPOSITORY https://github.com/richgel999/miniz.git
  GIT_TAG        3.0.2
  GIT_SHALLOW    TRUE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_FUZZERS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(minhook imgui)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)  # miniz 3.0.2 declares cmake_minimum_required(2.8)
FetchContent_MakeAvailable(miniz)
unset(CMAKE_POLICY_VERSION_MINIMUM)

add_library(imgui STATIC
  ${imgui_SOURCE_DIR}/imgui.cpp
  ${imgui_SOURCE_DIR}/imgui_draw.cpp
  ${imgui_SOURCE_DIR}/imgui_tables.cpp
  ${imgui_SOURCE_DIR}/imgui_widgets.cpp
  ${imgui_SOURCE_DIR}/imgui_demo.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp)
target_include_directories(imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_compile_definitions(imgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS)

# The mod DLL, loaded by the game's Miles Sound System from binaries\x64\mss\*.asi
add_library(goh_coop SHARED
  src/dllmain.cpp
  src/log.cpp
  src/version_guard.cpp
  src/overlay.cpp
  src/game/mem.cpp
  src/game/game.cpp
  src/net/steam.cpp
  src/net/room.cpp
  src/net/mirror.cpp
)
target_include_directories(goh_coop PRIVATE src)
target_compile_definitions(goh_coop PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(goh_coop PRIVATE /W4 /permissive- /utf-8 /Zi)
target_link_options(goh_coop PRIVATE /DEBUG /OPT:REF /OPT:ICF /MAP)  # .pdb + .map for crash analysis
target_link_libraries(goh_coop PRIVATE minhook imgui miniz d3d11 dxgi bcrypt)
set_target_properties(goh_coop PROPERTIES SUFFIX ".asi")

# Stage 2 will add: goh_data library + goh_data_dump CLI.

# Offline check of the stage 4 signatures against an exe copy (not shipped).
add_executable(probe_test tools/probe_test/probe_test.cpp src/game/mem.cpp)
target_include_directories(probe_test PRIVATE src)
target_compile_definitions(probe_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(probe_test PRIVATE /W4 /permissive- /utf-8)

# Player installer: goh_coop_setup.exe (+ payload\ folder next to it; see tools/package.ps1).
add_executable(goh_coop_setup WIN32 tools/installer/setup.cpp)
target_include_directories(goh_coop_setup PRIVATE src)
target_compile_definitions(goh_coop_setup PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(goh_coop_setup PRIVATE /W4 /permissive- /utf-8)
target_link_options(goh_coop_setup PRIVATE /ENTRY:wmainCRTStartup)
target_link_libraries(goh_coop_setup PRIVATE miniz bcrypt shell32 ole32 advapi32 winhttp)

# Offline checks for the Conquest MP save handling (not shipped).
add_executable(net_test tools/net_test/net_test.cpp src/net/mirror.cpp src/log.cpp)
target_include_directories(net_test PRIVATE src)
target_compile_definitions(net_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(net_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(net_test PRIVATE miniz)
