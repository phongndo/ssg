# The unix socket server and client.
add_library(ssg_ipc ipc.cpp)
target_link_libraries(ssg_ipc PUBLIC ssg_proto PRIVATE ssg_options)

if(SSG_TESTS)
  target_sources(ssg_tests PRIVATE ipc_test.cpp)
  target_link_libraries(ssg_tests PRIVATE ssg_ipc)
endif()
