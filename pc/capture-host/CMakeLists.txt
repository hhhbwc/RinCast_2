add_library(rincast-input-pipe-server STATIC
  input_pipe_server.cpp
)
target_include_directories(rincast-input-pipe-server PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(rincast-input-pipe-server PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(rincast-input-pipe-server PUBLIC advapi32 wintrust)
if(MSVC)
  target_compile_options(rincast-input-pipe-server PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus /MP)
endif()

add_executable(rincast-capture-host
  main.cpp
  capture-host.rc
)

set_target_properties(rincast-capture-host PROPERTIES
  OUTPUT_NAME "RinCast Capture"
)

target_compile_definitions(rincast-capture-host PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(rincast-capture-host PRIVATE rincast-input-pipe-server rincast-capture-common advapi32 user32 d3d11 dxgi wintrust)
if(MSVC)
  # capture-host.rc embeds capture-host.manifest as resource ID 1 (PerMonitorV2 + asInvoker), so
  # the linker must not add its own ID 1 manifest. Same pattern as rincast-streamer / rincast-setup.
  target_compile_options(rincast-capture-host PRIVATE $<$<CONFIG:Release>:/sdl /guard:cf>)
  target_link_options(rincast-capture-host PRIVATE /MANIFEST:NO)
  target_link_options(rincast-capture-host PRIVATE $<$<CONFIG:Release>:/guard:cf /CETCOMPAT /HIGHENTROPYVA /DYNAMICBASE>)
endif()
