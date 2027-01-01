add_executable(rincast-service
  main.cpp
)

set_target_properties(rincast-service PROPERTIES
  OUTPUT_NAME "RinCast Service"
)

target_compile_definitions(rincast-service PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(rincast-service PRIVATE ../common)
target_link_libraries(rincast-service PRIVATE advapi32 bcrypt ole32 shell32 wtsapi32 userenv)

if(MSVC)
  # r34 RI-23/RI-11: highest-privilege SYSTEM service, hardened first (no /WX).
  target_compile_options(rincast-service PRIVATE /W4 /utf-8 /permissive- /Zc:__cplusplus /MP)
  target_compile_options(rincast-service PRIVATE $<$<CONFIG:Release>:/sdl /guard:cf>)
  target_link_options(rincast-service PRIVATE $<$<CONFIG:Release>:/guard:cf /CETCOMPAT /HIGHENTROPYVA /DYNAMICBASE>)
endif()
