# libssg: the command line, the one thing the binary calls. Its interface is
# include/ssg/ssg.hpp.
add_library(libssg cli.cpp api.cpp automation.cpp output.cpp bench.cpp replay.cpp service.cpp
                   space.cpp visibility.cpp restore.cpp task.cpp)
set_target_properties(libssg PROPERTIES OUTPUT_NAME ssg)
target_include_directories(libssg PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(libssg PRIVATE ssg_daemon ssg_desktop ssg_config ssg_ipc ssg_record ssg_options ssg_glaze)

if(APPLE)
  target_link_libraries(libssg PRIVATE ssg_platform)
endif()

if(SSG_TESTS)
  target_sources(ssg_tests PRIVATE service_test.cpp automation_test.cpp space_test.cpp)
  target_link_libraries(ssg_tests PRIVATE libssg ssg_glaze)
endif()
