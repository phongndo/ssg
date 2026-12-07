# Lua 5.4.9

The `src/` files of <https://www.lua.org/ftp/lua-5.4.9.tar.gz>, unchanged, less
the `lua` and `luac` programs. ssg compiles them as C++, so a Lua error unwinds
as a C++ exception and runs destructors. To update, replace the files with a
newer release's `src/` and delete `lua.c` and `luac.c`.
