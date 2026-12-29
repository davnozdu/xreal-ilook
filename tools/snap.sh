#!/bin/sh
# Собирает tools/snap.c под этот компьютер и рисует экраны в КАТАЛОГ (*.ppm).
set -e
cd "$(dirname "$0")/.."
out=${1:?каталог}; mkdir -p "$out" dist
b=third_party/bearssl
[ -f dist/libbearssl-host.a ] || {
    t=$(mktemp -d); r=$PWD
    (cd "$t" && cc -O1 -w -I"$r/$b/inc" -I"$r/$b/src" -c $(find "$r/$b/src" -name '*.c') && ar rcs "$r/dist/libbearssl-host.a" ./*.o)
    rm -rf "$t"
}
cc -std=gnu17 -g -O1 -Wall -Wextra -Wno-unused-function -DPLEX_CACHE='"/tmp/ilook-snap"' -Iclient -Ithird_party/xreal-kbd -I$b/inc \
    tools/snap.c client/plex.c client/ui.c client/osd.c dist/libbearssl-host.a -o dist/snap
./dist/snap "$@"
