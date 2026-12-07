# The Lua config, and the Lua modules that ship inside ssg (lua/).
set(SSG_TILE_LUA ${CMAKE_CURRENT_SOURCE_DIR}/lua/ssg/tile.lua)
add_custom_command(
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/tile_lua.cpp
  COMMAND ${CMAKE_COMMAND} -DIN=${SSG_TILE_LUA} -DOUT=${CMAKE_CURRENT_BINARY_DIR}/tile_lua.cpp -P
          ${CMAKE_CURRENT_SOURCE_DIR}/embed.cmake
  DEPENDS ${SSG_TILE_LUA} ${CMAKE_CURRENT_SOURCE_DIR}/embed.cmake
  COMMENT "Embedding lua/ssg/tile.lua")

add_library(ssg_config config.cpp ${CMAKE_CURRENT_BINARY_DIR}/tile_lua.cpp)
target_link_libraries(ssg_config PUBLIC ssg_core PRIVATE ssg_proto ssg_options ssg_lua)

if(SSG_TESTS)
  target_sources(ssg_tests PRIVATE config_test.cpp tile_test.cpp)
  target_link_libraries(ssg_tests PRIVATE ssg_config)
  target_compile_definitions(ssg_tests PRIVATE SSG_EXAMPLE_CONFIG="${PROJECT_SOURCE_DIR}/examples/init.lua")
endif()
