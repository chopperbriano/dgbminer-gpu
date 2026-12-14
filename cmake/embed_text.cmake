# cmake -DIN=<file> -DOUT=<file.c> -DNAME=<symbol> -P embed_text.cmake
# Writes <file> as a NUL-terminated C char array.
file(READ "${IN}" hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
string(REGEX REPLACE "((0x..,){32})" "\\1\n" bytes "${bytes}")
file(WRITE "${OUT}" "/* generated from ${IN} */\nconst char ${NAME}[] = {\n${bytes}0x00 };\n")
