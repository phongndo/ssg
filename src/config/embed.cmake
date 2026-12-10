# Writes OUT, a C++ file holding the Lua file IN as ssg::config::NAME, so it
# ships inside the ssg binary.
file(READ "${IN}" content)
file(WRITE "${OUT}" "// Generated from ${IN} by embed.cmake; do not edit.\n#include <string_view>\nnamespace ssg::config {\nextern const std::string_view ${NAME};\nconst std::string_view ${NAME} = R\"ssglua(${content})ssglua\";\n}  // namespace ssg::config\n")
