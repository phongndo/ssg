# The Lua config, and the Lua that ships inside ssg: the ssg.tile module, and
# the config `ssg service start` writes for someone who has none.
function(ssg_embed name file)
  add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/${name}.cpp
    COMMAND ${CMAKE_COMMAND} -DNAME=${name} -DIN=${file} -DOUT=${CMAKE_CURRENT_BINARY_DIR}/${name}.cpp -P
            ${CMAKE_CURRENT_SOURCE_DIR}/embed.cmake
    DEPENDS ${file} ${CMAKE_CURRENT_SOURCE_DIR}/embed.cmake
    COMMENT "Embedding ${file}")
endfunction()
ssg_embed(kPlanLua ${CMAKE_CURRENT_SOURCE_DIR}/lua/ssg/plan.lua)
ssg_embed(kTileLua ${CMAKE_CURRENT_SOURCE_DIR}/lua/ssg/tile.lua)
ssg_embed(kStarterConfig ${PROJECT_SOURCE_DIR}/examples/init.lua)

add_library(ssg_config config.cpp ${CMAKE_CURRENT_BINARY_DIR}/kPlanLua.cpp ${CMAKE_CURRENT_BINARY_DIR}/kTileLua.cpp
                       ${CMAKE_CURRENT_BINARY_DIR}/kStarterConfig.cpp)
target_link_libraries(ssg_config PUBLIC ssg_core PRIVATE ssg_proto ssg_options ssg_lua)

if(SSG_TESTS)
  target_sources(ssg_tests PRIVATE config_test.cpp tile_test.cpp)
  target_link_libraries(ssg_tests PRIVATE ssg_config)
  target_compile_definitions(ssg_tests PRIVATE SSG_EXAMPLE_CONFIG="${PROJECT_SOURCE_DIR}/examples/init.lua")
endif()
