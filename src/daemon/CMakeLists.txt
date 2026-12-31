# The daemon: runs the reducer on the main thread and performs its effects.
# macOS only; elsewhere `ssg daemon` says so.
if(APPLE)
  add_library(ssg_daemon daemon.cpp)
  target_link_libraries(ssg_daemon PUBLIC ssg_core PRIVATE ssg_config ssg_ipc ssg_platform ssg_record ssg_options)
else()
  add_library(ssg_daemon daemon_unsupported.cpp)
  target_link_libraries(ssg_daemon PUBLIC ssg_core PRIVATE ssg_options)
endif()

add_library(ssg_subscriptions subscriptions.cpp)
target_link_libraries(ssg_subscriptions PUBLIC ssg_ipc PRIVATE ssg_options ssg_glaze)
target_link_libraries(ssg_daemon PRIVATE ssg_subscriptions)

add_library(ssg_desktop desktop.cpp)
target_link_libraries(ssg_desktop PUBLIC ssg_config PRIVATE ssg_options ssg_glaze)
target_link_libraries(ssg_daemon PRIVATE ssg_desktop)

if(SSG_TESTS)
  target_sources(ssg_tests PRIVATE desktop_test.cpp input_test.cpp lua_snapshots_test.cpp subscriptions_test.cpp)
  target_link_libraries(ssg_tests PRIVATE ssg_desktop ssg_subscriptions)
  if(APPLE)
    # Link the production daemon object against the simulated platform.
    add_executable(ssg_daemon_tests daemon_test.cpp ../test_main.cpp $<TARGET_OBJECTS:ssg_daemon>)
    target_link_libraries(ssg_daemon_tests PRIVATE ssg_desktop ssg_subscriptions ssg_record ssg_options
                                                   doctest::doctest "-framework CoreFoundation")
    add_test(NAME ssg_daemon COMMAND ssg_daemon_tests)
    set_tests_properties(ssg_daemon PROPERTIES TIMEOUT 20)
  endif()
endif()
