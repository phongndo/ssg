# Each folder is one module, with its code, its tests and its build rules.
# Modules include each other from here: #include "core/model.hpp".
add_subdirectory(core)      # state, events, effects and the pure reducer
add_subdirectory(proto)     # JSON-RPC: requests to commands, results to JSON
add_subdirectory(ipc)       # the unix socket server and client
add_subdirectory(config)    # the Lua config
if(APPLE)
  add_subdirectory(platform)  # macOS: event tap, NSWorkspace, SkyLight
endif()
