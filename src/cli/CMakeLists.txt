# libssg: the command line, the one thing the binary calls. Its interface is
# include/ssg/ssg.hpp.
ssg_embed(cli kSkill ${PROJECT_SOURCE_DIR}/skills/ssg/SKILL.md)
ssg_embed(cli kGuide ${PROJECT_SOURCE_DIR}/skills/ssg/guide.md)
# Preserve the exact previous entry point for users who copied it by hand.
ssg_embed(cli kLegacySkill ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/skill-0.2.0.txt)
add_library(libssg cli.cpp api.cpp automation.cpp output.cpp bench.cpp replay.cpp service.cpp skill.cpp
                   skill_targets.cpp space.cpp visibility.cpp restore.cpp task.cpp
                   ${CMAKE_CURRENT_BINARY_DIR}/kSkill.cpp ${CMAKE_CURRENT_BINARY_DIR}/kGuide.cpp
                   ${CMAKE_CURRENT_BINARY_DIR}/kLegacySkill.cpp)
set_target_properties(libssg PROPERTIES OUTPUT_NAME ssg)
target_include_directories(libssg PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(libssg PRIVATE ssg_daemon ssg_desktop ssg_config ssg_ipc ssg_record ssg_options ssg_glaze)

if(APPLE)
  target_link_libraries(libssg PRIVATE ssg_platform)
endif()

if(SSG_TESTS)
  add_test(NAME agent-skill COMMAND ${PROJECT_SOURCE_DIR}/scripts/check-skill $<TARGET_FILE:ssg>)
  find_program(SSG_PYTHON python3)
  if(SSG_PYTHON)
    add_test(NAME agent-cli COMMAND ${SSG_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/agent_test.py $<TARGET_FILE:ssg>)
  endif()
  target_sources(ssg_tests PRIVATE service_test.cpp automation_test.cpp space_test.cpp)
  target_link_libraries(ssg_tests PRIVATE libssg ssg_glaze)
endif()
