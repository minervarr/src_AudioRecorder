# Audio Recorder, the essential code: the capture library (recorder_core) and, when a platform repository
# provides the UI framework, the shared GUI view (recorder_gui). It configures standalone.
#
# Platform repositories (src_linux_AudioRecorder, src_android_AudioRecorder) contain this repository as a
# submodule, define the framework targets they use, set RECORDER_GUI_LINK_LIBS and then add_subdirectory() it.
# What a consumer needs from here is exposed as variables (see ESSENCE.tex):
#   RECORDER_SRC_DIR                 root of this repository
#   RECORDER_FONT_FILE               the one font the UI uses (CMU Serif Roman)
#   RECORDER_MIN_TEXT_SIZE_HEADER    ui_min_text_size.gen.h (host-measured font geometry, checked in)
#   RECORDER_SLANGC_CMAKE            cmake/RecorderSlangc.cmake (call recorder_resolve_slangc() after include())
cmake_minimum_required(VERSION 3.22)
project(audio_recorder LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(CMAKE_BUILD_TYPE Release)
endif()
# The capture path moves samples untouched; keep the compiler from "improving"
# float math anywhere near it (the engine rule, see src_AudioEngine/ESSENCE.tex).
add_compile_options(-ffp-contract=off -fno-math-errno)

set(RECORDER_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}" CACHE INTERNAL "")
set(RECORDER_FONT_FILE "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/cmu_serif_roman.ttf" CACHE INTERNAL "")
set(RECORDER_MIN_TEXT_SIZE_HEADER "${CMAKE_CURRENT_SOURCE_DIR}/gui/ui_min_text_size.gen.h" CACHE INTERNAL "")
set(RECORDER_SLANGC_CMAKE "${CMAKE_CURRENT_SOURCE_DIR}/cmake/RecorderSlangc.cmake" CACHE INTERNAL "")

set(AE_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/src_AudioEngine)
find_package(Threads REQUIRED)

# ---------- audio engine (bundled submodule src_AudioEngine) ----------
set(AUDIO_ENGINE_BUILD_DECODERS ON CACHE BOOL "" FORCE)
add_subdirectory(${AE_ROOT} audio_engine_build)

# ---------- recorder_core: the capture library (no GUI) ----------
# Clipforge and the apps consume this. It carries the single-device session, the multi-interface
# session and the offline aligner; nothing here touches Vulkan or Wayland.
if(TARGET ae_flac)
    add_library(recorder_core STATIC src/session.cc src/multi.cc src/align.cc)
    target_include_directories(recorder_core PUBLIC
        ${PROJECT_SOURCE_DIR}/src
        ${AE_ROOT}/backends/flac ${AE_ROOT}/include)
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
else()
    message(WARNING "ae_flac missing (run `git submodule update --init --recursive`): recorder_core is not built")
endif()

# ---------- recorder_gui: the shared GUI view ----------
# Needs the UI framework (src_VkCanvasLbLaw: app_shell, canvas, text), which only the platform repository
# knows how to build for its OS. It sets RECORDER_GUI_LINK_LIBS to the framework targets (a list) BEFORE
# add_subdirectory(); without it only recorder_core exists (standalone / Clipforge / tests).
if(TARGET recorder_core AND RECORDER_GUI_LINK_LIBS)
    add_library(recorder_gui STATIC gui/recorder_view.cc)
    target_include_directories(recorder_gui PUBLIC ${PROJECT_SOURCE_DIR}/gui)
    target_link_libraries(recorder_gui PUBLIC recorder_core ${RECORDER_GUI_LINK_LIBS})
    target_compile_options(recorder_gui PRIVATE -Wall)
endif()

# The hardware capture and session-align tools live in the sibling repository test_AudioRecorder.
