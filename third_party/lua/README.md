# Lua 5.4.7 (core and the base libraries only)

Unmodified source files of Lua 5.4.7 (https://www.lua.org, MIT licence, see LICENSE), used by the mod script layer
(`src/game/sa_lua.cpp`). Only the interpreter core and the libraries a sandboxed mod script may use are kept:
base, coroutine, string, table, math, utf8. Not included (never built): the stand-alone `lua` / `luac` programs and the
`io`, `os`, `package` (module loading / native libraries) and `debug` libraries, nor `linit.c`.
