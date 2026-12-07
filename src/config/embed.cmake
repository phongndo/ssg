# Writes OUT, a C++ file holding the Lua file IN as kTileLua, so the module
# ships inside the ssg binary.
file(READ "${IN}" content)
file(WRITE "${OUT}" "// Generated from ${IN} by embed.cmake; do not edit.\n#include <string_view>\nnamespace ssg::config {\nextern const std::string_view kTileLua;\nconst std::string_view kTileLua = R\"ssglua(${content})ssglua\";\n}  // namespace ssg::config\n")
