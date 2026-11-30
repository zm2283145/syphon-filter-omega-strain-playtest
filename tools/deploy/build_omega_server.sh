#!/bin/sh
# omega_server's Linux build without CMake (134az1; research/ONLINE_DEPLOY.md section 1). Portable C++20, needs only
# a C++20 compiler (g++ 11+ or clang 14+) and the server's own sources: no game data, no other part of the port.
#   tools/deploy/build_omega_server.sh [SOURCE_ROOT] [OUTPUT]      (defaults: . and ./omega_server)
# JOBS (default 2) compiles that many files at once; CXX picks the compiler. The Dockerfile and the Azure cloud-init
# run this script; `cmake -DOMEGA_SERVER_ONLY=ON` (CMakeLists.txt) is the CMake equivalent.
set -eu
src=${1:-.}
out=${2:-./omega_server}
cxx=${CXX:-g++}
jobs=${JOBS:-2}
flags="-std=c++20 -O2 -pthread -Wall -Wextra"
[ -f "$src/src/port/app/omega_server_main.cpp" ] || { echo "build_omega_server: no omega_server sources under $src" >&2; exit 1; }
obj=$(mktemp -d)
trap 'rm -rf "$obj"' EXIT
ls "$src"/src/port/online/*.cpp "$src/src/port/app/omega_server_main.cpp" "$src/src/port/app/omega_server_load.cpp" |
    xargs -P "$jobs" -I{} sh -c 'f="$1"; o="$2/$(basename "$f" .cpp).o"; echo "  $3 $(basename "$f")"; exec $3 $4 -I"$5/src/port/online" -c "$f" -o "$o"' \
        sh {} "$obj" "$cxx" "$flags" "$src"
$cxx -pthread -o "$out" "$obj"/*.o
echo "build_omega_server: built $out"