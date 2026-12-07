# JSON-RPC: requests to commands and results to JSON.
add_library(ssg_proto proto.cpp)
target_link_libraries(ssg_proto PUBLIC ssg_core PRIVATE ssg_options ssg_glaze)

if(SSG_TESTS)
  target_sources(ssg_tests PRIVATE proto_test.cpp)
  target_link_libraries(ssg_tests PRIVATE ssg_proto)
endif()

if(SSG_FUZZ)
  add_executable(ssg_proto_fuzz proto_fuzz.cpp)
  target_link_libraries(ssg_proto_fuzz PRIVATE ssg_proto ssg_core ssg_glaze)
  target_compile_options(ssg_proto_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
  target_link_options(ssg_proto_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
  set_target_properties(ssg_proto_fuzz PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
endif()
