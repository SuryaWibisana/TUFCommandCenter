#!/bin/sh
# Builds TUFCommandCenter.exe with MinGW-w64 (Linux or MSYS2) after running the tests.
set -e
cd "$(dirname "$0")"
mkdir -p build
g++ -std=c++17 -O1 -Wall -Wextra src/test.cpp -o build/test
./build/test
P=${CROSS-x86_64-w64-mingw32-}
${P}windres app.rc build/res.o
CXX=${P}g++-posix; command -v "$CXX" >/dev/null || CXX=${P}g++
"$CXX" -std=c++17 -Os -s -Wall -Wextra -municode -mwindows -static ${EXTRA-} src/main.cpp build/res.o -o build/TUFCommandCenter.exe -lgdiplus -ldwmapi -lcfgmgr32 -lwinhttp -lbcrypt -lole32 -lshell32 -luuid
