add_executable(rincast-capture-host
  main.cpp
)

set_target_properties(rincast-capture-host PROPERTIES
  OUTPUT_NAME "RinCast Capture"
)

target_compile_definitions(rincast-capture-host PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(rincast-capture-host PRIVATE rincast-capture-common advapi32 user32 d3d11 dxgi wintrust)
