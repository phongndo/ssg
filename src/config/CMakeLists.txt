# The Lua config.
add_library(ssg_config config.cpp)
target_link_libraries(ssg_config PUBLIC ssg_core PRIVATE ssg_proto ssg_options ssg_lua)

if(SSG_TESTS)
  target_sources(ssg_tests PRIVATE config_test.cpp)
  target_link_libraries(ssg_tests PRIVATE ssg_config)
  target_compile_definitions(ssg_tests PRIVATE SSG_EXAMPLE_CONFIG="${PROJECT_SOURCE_DIR}/examples/init.lua")
endif()
