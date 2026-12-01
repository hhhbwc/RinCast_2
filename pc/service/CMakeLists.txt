add_executable(rincast-service
  main.cpp
)

set_target_properties(rincast-service PROPERTIES
  OUTPUT_NAME "RinCast Service"
)

target_compile_definitions(rincast-service PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(rincast-service PRIVATE advapi32 bcrypt wtsapi32 userenv)
