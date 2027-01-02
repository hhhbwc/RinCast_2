# RinCast headset app (native part of the Android package).
cmake_minimum_required(VERSION 3.22)
project(rincast-headset CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(RC_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../../../.." ABSOLUTE)

# PICO Neo 2 / Neo 2 Eye (RINCAST_PICO_LEGACY): pre-OpenXR PVR SDK, armeabi-v7a
# only. The blobs are checked in deps/ (gitignored) with fixed hashes; fail the
# build rather than silently linking an unknown library. Phase 4 links them into
# PicoLegacyBackend; here we only verify their presence and integrity.
option(RINCAST_PICO_LEGACY "Target the PICO Neo 2 with the legacy PVR SDK" OFF)
if(RINCAST_PICO_LEGACY)
  set(RC_PICO_LEGACY_DIR "${RC_ROOT}/deps/pico-legacy")
  set(RC_PVR_SO "${RC_PICO_LEGACY_DIR}/armeabi-v7a/libPvr_UnitySDK.so")
  set(RC_TRACK_SO "${RC_PICO_LEGACY_DIR}/armeabi-v7a/libtracking_module.so")
  set(RC_PVR_JAR "${RC_PICO_LEGACY_DIR}/pvr_classes.jar")
  foreach(pair "${RC_PVR_SO}|586f3d2729429bd9fc2a59a23b5a76fa79908c3f3c7c2fcedc05cd210daf539d"
               "${RC_TRACK_SO}|545c7d65b78e0c289abea30a8542044f4fc77bbefbbf3a67ace39b456e35b52d"
               "${RC_PVR_JAR}|4e519568fc95830bbba2d55c122d990b17fd8806284f41fb2ac889c5669ed570")
    string(REPLACE "|" ";" parts "${pair}")
    list(GET parts 0 blob)
    list(GET parts 1 want)
    if(NOT EXISTS "${blob}")
      message(FATAL_ERROR "Neo 2: missing ${blob}. See PICO_NEO2_PHASE1_RESEARCH_20261201.md.")
    endif()
    file(SHA256 "${blob}" got)
    if(NOT got STREQUAL want)
      message(FATAL_ERROR "Neo 2: ${blob} hash ${got} != expected ${want}")
    endif()
  endforeach()
  message(STATUS "Neo 2: legacy PVR SDK verified (${RC_PICO_LEGACY_DIR})")
endif()
# rev2: STL link moved to shared/CMakeLists.txt as a full-path libc++_shared.so dep
# rincast-core brings opus/rnnoise and (on Android) the STL as trailing link deps; the
# order matters to lld, so any change in shared/CMakeLists.txt's link lists needs a touch
# here to reconfigure (AGP's hash only covers this file).
add_subdirectory(${RC_ROOT}/shared ${CMAKE_CURRENT_BINARY_DIR}/rincast-core)

# The OpenXR flavors take the headers from the Khronos Maven package's prefab. The neo2
# legacy flavor has no OpenXR runtime, and its Maven dependency is scoped to the OpenXR
# flavors (it must not package the loader .so), so there is no prefab to find there: its
# sources still compile against the OpenXR API, so they take the repo's copy of the same
# headers from third_party instead.
if(RINCAST_PICO_LEGACY)
  set(RC_OPENXR_HEADERS_DIR "${RC_ROOT}/third_party/openxr")
else()
  find_package(OpenXR REQUIRED CONFIG)
endif()

add_library(native_app_glue STATIC ${ANDROID_NDK}/sources/android/native_app_glue/android_native_app_glue.c)
target_include_directories(native_app_glue PUBLIC ${ANDROID_NDK}/sources/android/native_app_glue)

add_library(rincast SHARED
  app/app.cpp
  app/file_log.cpp
  app/screens.cpp
  app/settings.cpp
  app/strings.cpp
  gfx/gl.cpp
  gfx/hand_renderer.cpp
  gfx/scene.cpp
  gfx/sky.cpp
  gfx/ui_renderer.cpp
  media/audio.cpp
  media/music.cpp
  media/video_decoder.cpp
  media/video_decoder_common.cpp
  net/cloud.cpp
  net/stream_client.cpp
  platform/assets.cpp
  platform/jni_bridge.cpp
  ui/ui.cpp
  ui/window.cpp
  ui/window_render.cpp
  keyboard/keyboard.cpp
  keyboard/kb_layout.cpp
  keyboard/kb_swipe.cpp
  keyboard/kb_sound.cpp
  xr/xr_context.cpp
  xr/passthrough_mask.cpp
  xr/xr_loader.cpp
  xr/xr_input.cpp
  # Neo 2 legacy backend: compiled only in the neo2 flavor. The IXrBackend seam
  # itself is header-only; App still dispatches to XrContext until device phase.
  $<$<BOOL:${RINCAST_PICO_LEGACY}>:xr/pico_legacy_backend.cpp>
  # What differs between headsets; see headsets/headset.h.
  headsets/headset.cpp
  headsets/quest/quest_headset.cpp
  headsets/quest/quest_body.cpp
  headsets/quest/quest_face.cpp
  headsets/pico/pico_headset.cpp
  headsets/pico/pico_body.cpp
  headsets/pico/pico_face.cpp
  headsets/androidxr/androidxr_headset.cpp
  headsets/htc/htc_headset.cpp
  stb_impl.cpp
)
# VERSION is the single source of the version, as for the PC side.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${RC_ROOT}/VERSION")
file(READ "${RC_ROOT}/VERSION" RINCAST_VERSION)
string(STRIP "${RINCAST_VERSION}" RINCAST_VERSION)
execute_process(
  COMMAND git -C "${RC_ROOT}" rev-parse --short HEAD
  OUTPUT_VARIABLE RINCAST_BUILD_ID
  OUTPUT_STRIP_TRAILING_WHITESPACE
  ERROR_QUIET
)
if(NOT RINCAST_BUILD_ID)
  set(RINCAST_BUILD_ID "nogit")
endif()
target_compile_definitions(rincast PRIVATE RINCAST_VERSION_STRING="${RINCAST_VERSION}" RINCAST_BUILD_ID="${RINCAST_BUILD_ID}")
# Expose the neo2 flavor to C++ so pico_legacy_backend.* compile only there.
if(RINCAST_PICO_LEGACY)
  target_compile_definitions(rincast PRIVATE RINCAST_PICO_LEGACY=1)
endif()
target_compile_options(rincast PRIVATE -Wall -Wno-unused-parameter -Wno-missing-field-initializers -fno-strict-aliasing -fvisibility=hidden)
target_include_directories(rincast PRIVATE ${CMAKE_CURRENT_LIST_DIR} ${RC_ROOT}/third_party)
# The glue's entry point must not be stripped.
target_link_options(rincast PRIVATE
  -Wl,-u,ANativeActivity_onCreate
  -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/rincast.map
  -Wl,-z,relro,-z,now
  -Wl,-z,max-page-size=16384
  -Wl,-z,common-page-size=16384)
target_link_libraries(rincast PRIVATE
  rincast-core
  native_app_glue
  android log EGL GLESv3 mediandk aaudio nativewindow jnigraphics
)
# Belt and braces for ANDROID_STL=c++_static: the toolchain normally injects
# -static-libstdc++ itself, and CXX_STANDARD_LIBRARIES pins the static libc++ at the very
# end of every link command so the link survives even if that wiring is skipped. Archives
# are order-sensitive, which is exactly why it belongs here and not in target_link_libraries.
if(ANDROID AND ANDROID_STL STREQUAL "c++_static")
  if(ANDROID_ABI STREQUAL "arm64-v8a")
    set(RC_STL_TRIPLE aarch64-linux-android)
  elseif(ANDROID_ABI STREQUAL "armeabi-v7a")
    set(RC_STL_TRIPLE arm-linux-androideabi)
  elseif(ANDROID_ABI STREQUAL "x86_64")
    set(RC_STL_TRIPLE x86_64-linux-android)
  else()
    set(RC_STL_TRIPLE i686-linux-android)
  endif()
  set(RC_HOST_TAG "${CMAKE_HOST_SYSTEM_NAME}-x86_64")
  set_property(TARGET rincast PROPERTY CXX_STANDARD_LIBRARIES
    "${ANDROID_NDK}/toolchains/llvm/prebuilt/${RC_HOST_TAG}/sysroot/usr/lib/${RC_STL_TRIPLE}/libc++_static.a")
endif()


# The OpenXR loader isn't linked: the app opens one when it starts (xr/xr_loader.cpp), Khronos'
# standard loader or, on PICO headsets from before PICO OS 5.9, PICO's own. Both go next to
# librincast.so, so they're packaged with it. Only the headers come from the Khronos package.
if(RINCAST_PICO_LEGACY)
  target_include_directories(rincast PRIVATE "${RC_OPENXR_HEADERS_DIR}")
else()
  get_target_property(RC_OPENXR_LOADER OpenXR::openxr_loader IMPORTED_LOCATION)
  target_link_libraries(rincast PRIVATE OpenXR::headers)
endif()

# PICO's OpenXR loader (only for standard/quest1 OpenXR flavors, not neo2 legacy PVR).
if(NOT RINCAST_PICO_LEGACY)
  set(RC_PICO_SDK_URL "https://sdk.picovr.com/developer-platform/sdk/PICO_OpenXR_SDK_220.zip")
  set(RC_PICO_SDK_SHA256 2524927c1b791521c5b7bb518878de0a428793f2d91d60b7a3d84bb7eb6f1e9c)
  set(RC_PICO_SDK_ZIP "${RC_ROOT}/deps/pico/PICO_OpenXR_SDK_220.zip")
  if(NOT EXISTS "${RC_PICO_SDK_ZIP}")
    message(STATUS "Downloading PICO's OpenXR loader")
    file(DOWNLOAD "${RC_PICO_SDK_URL}" "${RC_PICO_SDK_ZIP}.part" EXPECTED_HASH SHA256=${RC_PICO_SDK_SHA256} TLS_VERIFY ON)
    file(RENAME "${RC_PICO_SDK_ZIP}.part" "${RC_PICO_SDK_ZIP}")
  endif()
  file(SHA256 "${RC_PICO_SDK_ZIP}" RC_PICO_SDK_ACTUAL)
  if(NOT RC_PICO_SDK_ACTUAL STREQUAL RC_PICO_SDK_SHA256)
    message(FATAL_ERROR "${RC_PICO_SDK_ZIP} isn't the expected file. Delete it to download it again.")
  endif()
  set(RC_PICO_DIR "${CMAKE_CURRENT_BINARY_DIR}/pico-openxr")
  add_custom_command(TARGET rincast POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${RC_OPENXR_LOADER}" "$<TARGET_FILE_DIR:rincast>/libopenxr_loader.so"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${RC_PICO_DIR}"
    COMMAND ${CMAKE_COMMAND} -E chdir "${RC_PICO_DIR}" ${CMAKE_COMMAND} -E tar xf "${RC_PICO_SDK_ZIP}"
            "libs/android.${ANDROID_ABI}/libopenxr_loader.so"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${RC_PICO_DIR}/libs/android.${ANDROID_ABI}/libopenxr_loader.so"
            "$<TARGET_FILE_DIR:rincast>/libopenxr_loader_pico.so")
endif()
# The Quest 1 build also carries Meta's loader, from Meta's OpenXR Mobile SDK 64 (Oculus SDK
# License), downloaded once and checked the same way.
option(RINCAST_QUEST1 "Also package Meta's OpenXR loader for the Quest 1" OFF)
if(RINCAST_QUEST1)
  set(RC_META_SDK_URL "https://securecdn.oculus.com/binaries/download/?id=7577210995650755")
  set(RC_META_SDK_SHA256 c9b5e9ee5effcc93d1bf3763a0a83789d83385cfad803744b3f37f08bcd1bf7c)
  set(RC_META_SDK_ZIP "${RC_ROOT}/deps/meta/ovr_openxr_mobile_sdk_64.zip")
  if(NOT EXISTS "${RC_META_SDK_ZIP}")
    message(STATUS "Downloading Meta's OpenXR loader for the Quest 1")
    file(DOWNLOAD "${RC_META_SDK_URL}" "${RC_META_SDK_ZIP}.part" EXPECTED_HASH SHA256=${RC_META_SDK_SHA256} TLS_VERIFY ON)
    file(RENAME "${RC_META_SDK_ZIP}.part" "${RC_META_SDK_ZIP}")
  endif()
  file(SHA256 "${RC_META_SDK_ZIP}" RC_META_SDK_ACTUAL)
  if(NOT RC_META_SDK_ACTUAL STREQUAL RC_META_SDK_SHA256)
    message(FATAL_ERROR "${RC_META_SDK_ZIP} isn't the expected file. Delete it to download it again.")
  endif()
  set(RC_META_DIR "${CMAKE_CURRENT_BINARY_DIR}/meta-openxr")
  add_custom_command(TARGET rincast POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${RC_META_DIR}"
    COMMAND ${CMAKE_COMMAND} -E chdir "${RC_META_DIR}" ${CMAKE_COMMAND} -E tar xf "${RC_META_SDK_ZIP}"
            "OpenXR/Libs/Android/${ANDROID_ABI}/Release/libopenxr_loader.so"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${RC_META_DIR}/OpenXR/Libs/Android/${ANDROID_ABI}/Release/libopenxr_loader.so"
            "$<TARGET_FILE_DIR:rincast>/libopenxr_loader_quest1.so")
endif()
