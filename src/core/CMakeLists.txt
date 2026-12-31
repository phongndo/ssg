# The pure core: state, events, effects and the reducer. Builds and tests on
# any platform, and depends on nothing but the standard library.
add_library(ssg_core keys.cpp plan.cpp reduce.cpp text.cpp)
target_include_directories(ssg_core PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(ssg_core PUBLIC SSG_VERSION="${PROJECT_VERSION}")
target_link_libraries(ssg_core PRIVATE ssg_options)

if(SSG_TESTS)
  target_sources(ssg_tests PRIVATE geometry_test.cpp highlight_test.cpp keys_test.cpp plan_test.cpp reduce_test.cpp text_test.cpp)
  target_link_libraries(ssg_tests PRIVATE ssg_core)
endif()

if(SSG_FUZZ)
  add_executable(ssg_reduce_fuzz reduce_fuzz.cpp)
  target_link_libraries(ssg_reduce_fuzz PRIVATE ssg_core)
  target_compile_options(ssg_reduce_fuzz PRIVATE -fsanitize=fuzzer)
  target_link_options(ssg_reduce_fuzz PRIVATE -fsanitize=fuzzer)
  set_target_properties(ssg_reduce_fuzz PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
endif()
