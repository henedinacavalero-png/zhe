cmake_minimum_required(VERSION 3.16)
project(beauty_vcam LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

# gpupixel is built by scripts\build_app.bat into build/gpupixel first
set(GP_SRC    "${CMAKE_SOURCE_DIR}/third_party/gpupixel")
set(GP_OUT    "${CMAKE_SOURCE_DIR}/build/gpupixel/out")
set(GP_ASSETS "${CMAKE_SOURCE_DIR}/third_party/gpupixel_assets")
set(IMGUI_DIR "${GP_SRC}/third_party/imgui")

if(NOT EXISTS "${GP_OUT}/lib/gpupixel.lib" OR NOT EXISTS "${GP_OUT}/bin/gpupixel.dll")
  message(FATAL_ERROR
    "gpupixel has not been built yet.\n"
    "Run scripts\\build_app.bat, or configure/build it manually:\n"
    "  cmake -S third_party/gpupixel -B build/gpupixel -G \"Visual Studio 17 2022\" -A x64 "
    "-DCMAKE_BUILD_TYPE=Release -DGPUPIXEL_BUILD_DESKTOP_DEMO=OFF "
    "-DGPUPIXEL_ENABLE_FACE_DETECTOR=OFF -DCMAKE_POLICY_VERSION_MINIMUM=3.5\n"
    "  cmake --build build/gpupixel --config Release")
endif()

file(GLOB IMGUI_SOURCES
     "${IMGUI_DIR}/*.cpp"
     "${IMGUI_DIR}/backends/imgui_impl_win32.cpp"
     "${IMGUI_DIR}/backends/imgui_impl_dx11.cpp")

add_executable(beauty_vcam
  src/app.rc
  src/main.cc
  src/config.cc
  src/presets.cc
  src/log.cc
  src/crash_handler.cc
  src/capture/mf_capture.cc
  src/capture/capture_config.cc
  src/capture/dshow_capture.cc
  src/capture/native_props.cc
  src/capture/camera_props.cc
  src/beauty/beauty_engine.cc
  src/beauty/safe_composite.cc
  src/beauty/freq_skin_filter.cc
  src/beauty/portrait_detail.cc
  src/beauty/color_effect_filter.cc
  src/beauty/transform_filter.cc
  src/beauty/chroma_key_filter.cc
  src/beauty/animated_fx_filter.cc
  src/beauty/natural_makeup_filter.cc
  src/beauty/face_warp_filter.cc
  src/sender/softcam_sink.cc
  src/ui/preview_window.cc
  src/ui/popup_preview.cc
  src/ui/ui_theme.cc
  src/ui/jelly_widgets.cc
  src/face/ort_shared_env.cc
  src/face/face_tracker.cc
  src/face/person_segmenter.cc
  src/app.manifest
  ${IMGUI_SOURCES})

# Check HEAD on every build, including incremental builds, detached HEADs and
# worktrees. Only touch the generated header when the revision actually changes.
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/build_revision.cmake" CONTENT [=[
  set(revision unknown)
  if(EXISTS "${source_dir}/.git")
    execute_process(COMMAND git -C "${source_dir}" rev-parse --verify --short=12 HEAD
                    OUTPUT_VARIABLE sha OUTPUT_STRIP_TRAILING_WHITESPACE
                    RESULT_VARIABLE result ERROR_QUIET TIMEOUT 5)
    if(result STREQUAL "0" AND sha MATCHES "^[0-9a-f]+$")
      set(revision "${sha}")
    endif()
  endif()
  set(header "${CMAKE_CURRENT_LIST_DIR}/beauty_build_revision.h")
  set(content "#define BEAUTY_BUILD_REVISION \"${revision}\"\n")
  if(EXISTS "${header}")
    file(READ "${header}" previous)
  endif()
  if(NOT content STREQUAL previous)
    file(WRITE "${header}" "${content}")
  endif()
]=])
add_custom_target(beauty_build_revision
  COMMAND "${CMAKE_COMMAND}" "-Dsource_dir=${CMAKE_CURRENT_SOURCE_DIR}"
          -P "${CMAKE_CURRENT_BINARY_DIR}/build_revision.cmake"
  BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/beauty_build_revision.h"
  VERBATIM)
add_dependencies(beauty_vcam beauty_build_revision)

target_include_directories(beauty_vcam PRIVATE
  src
  "${CMAKE_CURRENT_BINARY_DIR}"
  "${GP_SRC}/include"
  "${GP_SRC}/src"
  "${GP_SRC}/third_party"
  "${GP_SRC}/third_party/glad/include"
  "${GP_SRC}/third_party/glfw/include"
  "${CMAKE_SOURCE_DIR}/build/softcam/include"
  "${CMAKE_SOURCE_DIR}/third_party/onnxruntime/include"
  "${IMGUI_DIR}"
  "${IMGUI_DIR}/backends")

target_compile_options(beauty_vcam PRIVATE /utf-8 /W3 /MP /permissive- /wd4251)
# Embed src/app.manifest (PerMonitorV2) as the linker manifest input.
# Delay-load the two heavy runtime DLLs: they are only needed once beauty or
# push starts, and loading them at process start measurably disturbs
# DirectShow capture on this machine (2 fps vs 30 fps in a clean process).
# GUI subsystem: no black console window when teachers double-click the exe or
# autostart minimized. CLI diagnostic probes (--self-test, --beauty-probe, ...)
# still work via AttachConsole(ATTACH_PARENT_PROCESS) + inherited pipes in main().
target_link_options(beauty_vcam PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup /MAP
  /DELAYLOAD:gpupixel.dll /DELAYLOAD:softcam.dll
  /DELAYLOAD:mfplat.dll /DELAYLOAD:mfreadwrite.dll /DELAYLOAD:mf.dll /DELAYLOAD:onnxruntime.dll)

target_link_libraries(beauty_vcam PRIVATE
  "${GP_OUT}/lib/gpupixel.lib"
  "${CMAKE_SOURCE_DIR}/build/softcam/lib/x64/softcam.lib"
  "${CMAKE_SOURCE_DIR}/third_party/onnxruntime/lib/onnxruntime.lib"
  d3d11 dxgi d3dcompiler quartz strmiids
  mfplat mfreadwrite mfuuid mf psapi strmiids version
  ole32 oleaut32 shlwapi user32 gdi32 comdlg32 windowscodecs delayimp dbghelp imm32)

# runtime assets: gpupixel.dll, softcam.dll and the res/ lookup textures
add_custom_command(TARGET beauty_vcam POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${GP_OUT}/bin/gpupixel.dll" "$<TARGET_FILE_DIR:beauty_vcam>/gpupixel.dll"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_SOURCE_DIR}/build/softcam/bin/x64/softcam.dll"
          "$<TARGET_FILE_DIR:beauty_vcam>/softcam.dll"
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          "${GP_ASSETS}/res" "$<TARGET_FILE_DIR:beauty_vcam>/res"
  # ONNX Runtime is delay-loaded; the DLL and the two models still have to sit
  # next to the exe or every face feature silently degrades to "no face".
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_SOURCE_DIR}/third_party/onnxruntime/bin/onnxruntime.dll"
          "$<TARGET_FILE_DIR:beauty_vcam>/onnxruntime.dll"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_SOURCE_DIR}/third_party/onnxruntime/bin/DirectML.dll"
          "$<TARGET_FILE_DIR:beauty_vcam>/DirectML.dll"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_SOURCE_DIR}/third_party/onnxruntime/bin/onnxruntime_providers_shared.dll"
          "$<TARGET_FILE_DIR:beauty_vcam>/onnxruntime_providers_shared.dll"
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          "${CMAKE_SOURCE_DIR}/models" "$<TARGET_FILE_DIR:beauty_vcam>/models"
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          "${CMAKE_SOURCE_DIR}/backgrounds" "$<TARGET_FILE_DIR:beauty_vcam>/backgrounds"
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          "${CMAKE_SOURCE_DIR}/stickers" "$<TARGET_FILE_DIR:beauty_vcam>/stickers"
  COMMENT "Copying runtime DLLs, res/, models/, backgrounds/ and stickers/ next to beauty_vcam.exe")

# Standalone camera driver property-sheet helper. Linked with static CRT (/MT)
# and GUI subsystem so it lives in dist\tools\ with zero VC redist dependency
# and never flashes a black console window on clean classroom machines.
add_executable(show_cam_props src/tools/show_cam_props.cpp)
set_property(TARGET show_cam_props PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
target_compile_options(show_cam_props PRIVATE /utf-8 /W3)
target_link_options(show_cam_props PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup)
target_link_libraries(show_cam_props PRIVATE ole32 oleaut32 strmiids uuid user32)
