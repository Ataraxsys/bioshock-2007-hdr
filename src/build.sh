#!/bin/bash
# build.sh <output.dll> [-DDEVTEST]
cd "$(dirname "$0")" && i686-w64-mingw32-gcc -O2 -s -shared -static -Wall -Wno-parentheses -Wno-cast-function-type -Wno-missing-braces -Wno-misleading-indentation $2 -o "$1" dxgi.c dxgi.def
