cmake_minimum_required(VERSION 3.22)
project(rincast-headset-tests LANGUAGES CXX)
add_executable(passthrough-geometry-tests passthrough_geometry_tests.cpp)
target_compile_features(passthrough-geometry-tests PRIVATE cxx_std_20)
enable_testing()
add_test(NAME passthrough-geometry COMMAND passthrough-geometry-tests)

# Optional host test of the actual OpenXR mask lifecycle. GLES headers are needed
# by xr_context.h, but no graphics libraries or headset are used by this test.
set(RINCAST_GLES_HEADERS "" CACHE PATH "Directory containing EGL/, GLES2/, GLES3/ and KHR/ headers")
if(RINCAST_GLES_HEADERS)
  add_executable(passthrough-runtime-tests passthrough_runtime_tests.cpp ../app/src/main/cpp/xr/passthrough_mask.cpp)
  target_compile_features(passthrough-runtime-tests PRIVATE cxx_std_20)
  target_include_directories(passthrough-runtime-tests PRIVATE
    ${RINCAST_GLES_HEADERS} ../../third_party/openxr ../../shared/include)
  target_compile_definitions(passthrough-runtime-tests PRIVATE NOMINMAX)
  add_test(NAME passthrough-runtime COMMAND passthrough-runtime-tests)
  add_executable(window-pinning-tests window_pinning_tests.cpp
    ../app/src/main/cpp/ui/window.cpp ../app/src/main/cpp/app/settings.cpp)
  target_compile_features(window-pinning-tests PRIVATE cxx_std_20)
  target_include_directories(window-pinning-tests PRIVATE
    ${RINCAST_GLES_HEADERS} ../app/src/main/cpp ../../shared/include ../../third_party)
  target_compile_definitions(window-pinning-tests PRIVATE NOMINMAX)
  add_test(NAME window-pinning COMMAND window-pinning-tests)
endif()
