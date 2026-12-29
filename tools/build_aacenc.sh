#!/bin/sh
# vo-aacenc — AAC-LC encoder for src/core/audio.c: a static .a and headers. Needed only if the board has
# FEAT_AUDIO=1. Fixed-point, but the flags (float ABI) are still taken from vrec: otherwise it will not link.
#
#   CROSS=<prefix> DL=<archive directory> DEST=<where to put> OPT=<flags> tools/build_aacenc.sh
#
# Variables are as in tools/build_live555.sh. $DEST/cppflags — options for compiling audio.c (@$DEST/cppflags).
#
# Source (Apache 2.0 licence):
#   https://github.com/mstorsjo/vo-aacenc/archive/refs/tags/v0.1.3.tar.gz   (save as vo-aacenc-0.1.3.tar.gz)
# The C variant is used, without ARMv5/NEON assembly. autotools are not needed.
#
# Run where the board toolchain is already in PATH: the board project's wrapper brings up the container.
set -eu

AAC=vo-aacenc-0.1.3
AAC_SHA=ae38610405f862237f6c70360c406297cc4222abf82e86722c505ba74b53a97d

[ -n "${CROSS:-}" ] || { echo "CROSS is not set: toolchain prefix" >&2; exit 2; }
[ -n "${DL:-}" ]    || { echo "DL is not set: directory with the source archives" >&2; exit 2; }
[ -n "${DEST:-}" ]  || { echo "DEST is not set: where to put the library" >&2; exit 2; }
[ -n "${OPT:-}" ]   || { echo "OPT is not set: compiler flags" >&2; exit 2; }

command -v "${CROSS}gcc" > /dev/null || { echo "no ${CROSS}gcc in PATH" >&2; exit 1; }
[ -f "$DL/$AAC.tar.gz" ] || { echo "no $DL/$AAC.tar.gz: download link is in the header of $0" >&2; exit 1; }
echo "$AAC_SHA  $DL/$AAC.tar.gz" | sha256sum -c --quiet

rm -rf "${DEST:?}/src" "${DEST:?}/lib" "${DEST:?}/include" "${DEST:?}/cppflags"
mkdir -p "$DEST/src/o" "$DEST/lib" "$DEST/include/vo-aacenc"
tar -xzf "$DL/$AAC.tar.gz" -C "$DEST/src"
S=$DEST/src/$AAC

# -w: third-party code warnings; -O2 on top of OPT: the encoder runs constantly and is small.
for f in "$S"/common/cmnMemory.c "$S"/aacenc/basic_op/*.c "$S"/aacenc/src/*.c; do
    "${CROSS}gcc" $OPT -O2 -w -I"$S/aacenc/inc" -I"$S/aacenc/basic_op" -I"$S/common/include" \
        -c "$f" -o "$DEST/src/o/$(basename "$f" .c).o"
done
"${CROSS}ar" rcs "$DEST/lib/libvo-aacenc.a" "$DEST"/src/o/*.o
cp "$S"/common/include/*.h "$DEST/include/vo-aacenc/"
echo "-I$DEST/include" > "$DEST/cppflags"
echo "=== done: $DEST"
ls -l "$DEST/lib"
