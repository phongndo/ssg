# The pure core: state, events, effects and the reducer. Builds and tests on
# any platform, and depends on nothing but the standard library.
add_library(ssg_core keys.cpp reduce.cpp text.cpp)
target_include_directories(ssg_core PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(ssg_core PRIVATE ssg_options)

if(SSG_TESTS)
  target_sources(ssg_tests PRIVATE geometry_test.cpp keys_test.cpp reduce_test.cpp text_test.cpp)
  target_link_libraries(ssg_tests PRIVATE ssg_core)
endif()
