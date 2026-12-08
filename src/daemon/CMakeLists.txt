# The daemon: runs the reducer on the main thread and performs its effects.
# macOS only; elsewhere `ssg daemon` says so.
if(APPLE)
  add_library(ssg_daemon daemon.cpp)
  target_link_libraries(ssg_daemon PUBLIC ssg_core PRIVATE ssg_config ssg_ipc ssg_platform ssg_record ssg_options)
else()
  add_library(ssg_daemon daemon_unsupported.cpp)
  target_link_libraries(ssg_daemon PUBLIC ssg_core PRIVATE ssg_options)
endif()

if(SSG_TESTS)
  target_sources(ssg_tests PRIVATE lua_snapshots_test.cpp)
endif()
