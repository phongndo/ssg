# Recordings: the reducer's events as JSON lines, for exact replay.
add_library(ssg_record record.cpp)
target_link_libraries(ssg_record PUBLIC ssg_core PRIVATE ssg_options ssg_glaze)

if(SSG_TESTS)
  target_sources(ssg_tests PRIVATE record_test.cpp)
  target_link_libraries(ssg_tests PRIVATE ssg_record)
endif()
