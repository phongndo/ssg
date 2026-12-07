# Lua, vendored and compiled as C++: linked statically, and its errors unwind
# as C++ exceptions instead of longjmp, so destructors run.
file(GLOB lua_sources CONFIGURE_DEPENDS lua/*.c)
set_source_files_properties(${lua_sources} PROPERTIES LANGUAGE CXX)
add_library(ssg_lua STATIC ${lua_sources})
target_include_directories(ssg_lua SYSTEM PUBLIC lua)
# POSIX without dlopen: `require` loads Lua files but never native code into
# the daemon.
target_compile_definitions(ssg_lua PUBLIC LUA_USE_POSIX)
target_compile_options(ssg_lua PRIVATE -w)
set_target_properties(ssg_lua PROPERTIES CXX_STANDARD 17)
