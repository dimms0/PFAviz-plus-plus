#!/bin/sh
# Cross-compiles PFAviz++.exe on Linux with MinGW-w64 (Debian/Ubuntu: apt install g++-mingw-w64-x86-64
# cmake make curl). The first run builds the archive libraries into vendor/archive (build-deps.sh).
#
#   ./build.sh              release build -> build/PFAviz++.exe
#   ./build.sh debug=1      any other arguments go to make (debug=1, native=1, clean, -j4...)
#
# HOST is the MinGW-w64 target prefix (default x86_64-w64-mingw32). The "-posix" compilers are used when
# installed, since they always have std::thread; otherwise the plain ones.
set -e
cd "$(dirname "$0")"
HOST=${HOST:-x86_64-w64-mingw32}

pick() { if command -v "$1-posix" > /dev/null 2>&1; then echo "$1-posix"; else echo "$1"; fi; }
CC=$(pick "$HOST-gcc")
CXX=$(pick "$HOST-g++")
command -v "$CXX" > /dev/null 2>&1 || { echo "ERROR: $CXX not found (install the MinGW-w64 cross compiler)"; exit 1; }
for t in "$HOST-windres" "$HOST-ar" cmake make curl; do
    command -v "$t" > /dev/null 2>&1 || { echo "ERROR: $t not found"; exit 1; }
done

if [ ! -f vendor/archive/lib/libarchive.a ]; then
    CC=$CC AR=$HOST-ar CMAKE_GENERATOR="Unix Makefiles" \
    CMAKE_CROSS="-DCMAKE_SYSTEM_NAME=Windows -DCMAKE_C_COMPILER=$CC -DCMAKE_CXX_COMPILER=$CXX -DCMAKE_RC_COMPILER=$HOST-windres \
-DCMAKE_AR=$(command -v $HOST-ar) -DCMAKE_RANLIB=$(command -v $HOST-ranlib) -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
-DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY -DCMAKE_FIND_ROOT_PATH=$PWD/build/deps/prefix" \
    sh build-deps.sh
fi

exec make -j"$(nproc)" CXX="$CXX" WINDRES="$HOST-windres" "$@"
