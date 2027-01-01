function(ssg_embed module name file)
  add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/${name}.cpp
    COMMAND ${CMAKE_COMMAND} -DMODULE=${module} -DNAME=${name} -DIN=${file} -DOUT=${CMAKE_CURRENT_BINARY_DIR}/${name}.cpp -P
            ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/embed.cmake
    DEPENDS ${file} ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/embed.cmake
    COMMENT "Embedding ${file}" VERBATIM)
endfunction()

# Each folder is one module, with its code, its tests and its build rules.
# Modules include each other from here: #include "core/model.hpp".
add_subdirectory(core)      # state, events, effects and the pure reducer
add_subdirectory(proto)     # JSON-RPC: requests to commands, results to JSON
add_subdirectory(record)    # recordings of the reducer's events, for replay
add_subdirectory(ipc)       # the unix socket server and client
add_subdirectory(config)    # the Lua config
if(APPLE)
  add_subdirectory(platform)  # macOS: event tap, NSWorkspace, SkyLight
endif()
add_subdirectory(daemon)    # runs the reducer and performs its effects
add_subdirectory(cli)       # libssg: the command line, behind include/ssg/ssg.hpp

# The ssg binary: the client everywhere, and the daemon on macOS.
add_executable(ssg main.cpp)
target_link_libraries(ssg PRIVATE libssg ssg_options)
set_target_properties(ssg PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
