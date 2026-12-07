# libssg: the command line, the one thing the binary calls. Its interface is
# include/ssg/ssg.hpp.
add_library(libssg cli.cpp output.cpp bench.cpp replay.cpp)
set_target_properties(libssg PROPERTIES OUTPUT_NAME ssg)
target_include_directories(libssg PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(libssg PRIVATE ssg_daemon ssg_config ssg_ipc ssg_record ssg_options ssg_glaze)
