# Audio Recorder, desktop (Linux, Wayland + Vulkan). Android has its own entry:
# app/src/main/cpp/CMakeLists.txt, driven by Gradle.
cmake_minimum_required(VERSION 3.22)
project(audio_recorder LANGUAGES C CXX)

# ---- Shared first-party libraries (T30): ONE checkout of each, next to this repository (sibling), never a per-app copy.
# Override any of them with -DVK_CANVAS_DIR=... -DFONT_ENGINE_DIR=... -DVKC_DIR=...
get_filename_component(MINERVARR_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(VK_CANVAS_DIR   "${MINERVARR_ROOT}/src-vulkan-canvas-engine"   CACHE PATH "src-vulkan-canvas-engine checkout (shared)")
set(FONT_ENGINE_DIR "${MINERVARR_ROOT}/src-vulkan-font-engine" CACHE PATH "src-vulkan-font-engine checkout (shared)")
set(VKC_DIR         "${MINERVARR_ROOT}/src-vulkan-compute-engine"        CACHE PATH "src-vulkan-compute-engine checkout (shared, optional)")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()
# The capture path moves samples untouched; keep the compiler from "improving"
# float math anywhere near it (the engine rule, see audioengine/CLAUDE.md).
add_compile_options(-ffp-contract=off -fno-math-errno)

set(AE_ROOT         ${PROJECT_SOURCE_DIR}/audioengine)
# The shell lives in the framework (vk_canvas/app_shell); the archived
# standalone App_shell repository is gone. The font engine is its own submodule.
set(APP_SHELL_DIR   ${VK_CANVAS_DIR}/app_shell)

# OFF builds only the audio engine and recorder_core: no Vulkan,
# Wayland or shader compiler needed.
option(RECORDER_BUILD_APP "Build the GUI application" ON)
find_package(Threads REQUIRED)

# ---------- audio engine ----------
set(AUDIO_ENGINE_BUILD_DECODERS ON CACHE BOOL "" FORCE)
add_subdirectory(${AE_ROOT} audio_engine_build)

# ---------- recorder_core: the capture library (no GUI) ----------
# Clipforge and the app both consume this. It carries the single-device session,
# the multi-interface session and the offline aligner; nothing here touches
# Vulkan or Wayland, so it builds with RECORDER_BUILD_APP=OFF.
if(TARGET ae_flac)
    add_library(recorder_core STATIC core/session.cc core/multi.cc core/align.cc)
    target_include_directories(recorder_core PUBLIC
        ${PROJECT_SOURCE_DIR}/core
        ${AE_ROOT}/backends/flac ${AE_ROOT}/core/include)
    target_compile_definitions(recorder_core PUBLIC RECORDER_HAVE_FLAC=1)
    target_link_libraries(recorder_core PUBLIC ae_flac ae_usb Threads::Threads)
    if(TARGET ae_alsa)
        target_link_libraries(recorder_core PUBLIC ae_alsa)
        target_include_directories(recorder_core PUBLIC ${AE_ROOT}/backends/alsa)
        target_compile_definitions(recorder_core PUBLIC RECORDER_HAVE_ALSA=1)
    endif()
    if(TARGET ae_jack)
        target_link_libraries(recorder_core PUBLIC ae_jack)
        target_include_directories(recorder_core PUBLIC ${AE_ROOT}/backends/jack)
        target_compile_definitions(recorder_core PUBLIC RECORDER_HAVE_JACK=1)
    endif()
    target_compile_options(recorder_core PRIVATE -Wall)
endif()

if(RECORDER_BUILD_APP)
# ---------- vk_canvas + app_shell ----------
add_subdirectory(${VK_CANVAS_DIR}/core vk_canvas_build)
add_subdirectory(${VK_CANVAS_DIR}/platform/linux vk_canvas_linux_build)

# What the app tells its shell. APP_SHELL_STATE_HOME names a directory under
# $HOME; empty keeps state beside the executable (a build tree stays one folder).
set(RECORDER_STATE_HOME "" CACHE STRING
    "Directory name under $HOME for settings/cache (e.g. .audio_recorder). Empty = beside the executable.")
set(APP_SHELL_APP_NAME     "audio_recorder"  CACHE STRING "" FORCE)
set(APP_SHELL_WIN_CLASS    "AudioRecorderMain" CACHE STRING "" FORCE)
set(APP_SHELL_WINDOW_TITLE "Audio Recorder"  CACHE STRING "" FORCE)
set(APP_SHELL_APP_ID       "audio-recorder"  CACHE STRING "" FORCE)
if(RECORDER_STATE_HOME)
    set(APP_SHELL_STATE_HOME "${RECORDER_STATE_HOME}" CACHE STRING "" FORCE)
endif()
add_subdirectory(${APP_SHELL_DIR} app_shell_build)

# ---------- shaders ----------
# Compiled SPIR-V lands in <build>/assets/shaders, next to the executable, which
# is where the Wayland host's asset reader looks.
include(${PROJECT_SOURCE_DIR}/cmake/RecorderSlangc.cmake)
recorder_resolve_slangc()
include(${VK_CANVAS_DIR}/cmake/VceShaders.cmake)
set(SHADER_DIR ${CMAKE_BINARY_DIR}/assets/shaders)
# Canvas shaders (overlay/image/shape and the composite/tiling/coverage path) are
# owned by vk_canvas; only the text atlas shaders (text_*) stay in the font engine.
vce_compile_slang(recorder_shaders_font ${SHADER_DIR} ${FONT_ENGINE_DIR}/shaders_src
    text_vert text_frag)
vce_compile_slang_stage(recorder_shaders_compute ${SHADER_DIR} ${VK_CANVAS_DIR}/shaders_src
    compute tiling coverage)
vce_compile_slang(recorder_shaders_canvas ${SHADER_DIR} ${VK_CANVAS_DIR}/shaders_src
    composite_vert composite_frag
    overlay_vert overlay_frag image_vert image_frag shape_vert shape_frag)

# ui_metrics.hh includes this from the build tree (font geometry measured once).
file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
configure_file(${PROJECT_SOURCE_DIR}/platform/android/ui_min_text_size.gen.h
               ${CMAKE_BINARY_DIR}/generated/ui_min_text_size.gen.h COPYONLY)

# ---------- the app ----------
add_executable(audio_recorder
    core/session.cc
    core/multi.cc
    gui/recorder_view.cc
    platform/linux/bridge.cc
    platform/linux/linux_main.cc
    ${VK_CANVAS_DIR}/platform/linux/wayland_platform.cc)

target_include_directories(audio_recorder PRIVATE
    core gui
    ${CMAKE_BINARY_DIR}/generated
    ${AE_ROOT}/backends/flac
    ${AE_ROOT}/core/include
    ${VK_CANVAS_DIR}/platform/linux)

target_compile_options(audio_recorder PRIVATE -Wall)

target_link_libraries(audio_recorder PRIVATE
    app_shell app_shell_wayland
    ae_usb
    vk_canvas_engine vk_canvas_text vk_canvas_wayland
    Threads::Threads)

if(TARGET ae_flac)
    target_link_libraries(audio_recorder PRIVATE ae_flac)
    target_compile_definitions(audio_recorder PRIVATE RECORDER_HAVE_FLAC=1)
else()
    message(WARNING "ae_flac missing (run `git submodule update --init --recursive`): "
                    "recording is disabled")
endif()
if(TARGET ae_alsa)
    target_link_libraries(audio_recorder PRIVATE ae_alsa)
    target_compile_definitions(audio_recorder PRIVATE RECORDER_HAVE_ALSA=1)
endif()
if(TARGET ae_jack)
    target_link_libraries(audio_recorder PRIVATE ae_jack)
    target_compile_definitions(audio_recorder PRIVATE RECORDER_HAVE_JACK=1)
endif()
if(TARGET ae_alsa)
    target_include_directories(audio_recorder PRIVATE ${AE_ROOT}/backends/alsa)
endif()
if(TARGET ae_jack)
    target_include_directories(audio_recorder PRIVATE ${AE_ROOT}/backends/jack)
endif()

add_dependencies(audio_recorder
    recorder_shaders_font recorder_shaders_compute recorder_shaders_canvas)

# The one font the UI uses, where FileAssetReader looks for "fonts/cmu.ttf".
add_custom_command(TARGET audio_recorder POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:audio_recorder>/fonts
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${PROJECT_SOURCE_DIR}/app/src/main/res/font/cmu_serif_roman.ttf
        $<TARGET_FILE_DIR:audio_recorder>/fonts/cmu.ttf)
endif()

# ---------- headless capture tool (hardware verification) ----------
if(TARGET recorder_core)
    add_executable(multi_capture tools/multi_capture.cc)
    target_link_libraries(multi_capture PRIVATE recorder_core)
endif()

# ---------- offline tool: align a multi-interface session ----------
if(TARGET ae_flac)
    add_executable(session_align tools/session_align.cc core/align.cc)
    target_include_directories(session_align PRIVATE core ${AE_ROOT}/backends/flac ${AE_ROOT}/core/include)
    target_link_libraries(session_align PRIVATE ae_flac)
endif()
