add_executable(rincast-service
  main.cpp
)

set_target_properties(rincast-service PROPERTIES
  OUTPUT_NAME "RinCast Service"
)

target_compile_definitions(rincast-service PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(rincast-service PRIVATE ../common)
target_link_libraries(rincast-service PRIVATE advapi32 bcrypt ole32 shell32 wtsapi32 userenv)
