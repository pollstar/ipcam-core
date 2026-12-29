#!/bin/sh
# live555 — RTSP server library for src/core/rtsp.cpp: static .a files and headers. Needed only
# if the board has FEAT_RTSP=1.
#
#   CROSS=<prefix> DL=<archive directory> DEST=<where to put> OPT=<flags> tools/build_live555.sh
#
# Variables (all mandatory except BUILD and CXXWARN):
#   CROSS   toolchain prefix with "-" at the end
#   DL      directory with the source archive (outside git, see below)
#   DEST    where to put lib/*.a, include/<module>/*.hh and cppflags
#
# $DEST/cppflags — options for compiling rtsp.cpp (-I and defines), pass as @$DEST/cppflags. Do not keep your own copies
# of these defines in the board Makefile: the class layout in the headers depends on them, and a mismatch with
# the library shows only as a crash on the camera.
#
#   OPT     compiler flags. There is deliberately no default: the library is linked into vrec, and its float ABI
#           must match it, and it differs between boards
#   BUILD   working directory (default $DEST/src), recreated
#   CXXWARN C++ warnings (default -Wall -Werror=format, see patch 0002). Changed only by make check:
#           on a 64-bit PC %u for sizeof is a format error, on the boards it is not
#
# Run where the board toolchain is already in PATH: there is no Docker here, the container is brought up by the board
# project's wrapper (as with build_jsonfilter.sh).
#
# Sources — live.2021.05.03, the same version as in the OpenIPC buildroot. Newer ones (since 2023) require C++20, and not
# every board toolchain has it. live555.com has no old releases, take the buildroot mirror:
#   curl -fLO http://sources.buildroot.net/live555/live.2021.05.03.tar.gz
#
# Patches — tools/live555-patches/:
#   0001 — if send() to a client does not fit into RTPINTERFACE_BLOCKING_WRITE_TIMEOUT_MS, live555 silently stops
#          sending RTP over TCP while the RTSP session stays: the client hangs without frames. The patch logs this and closes
#          the connection so that the client reconnects.
#   0002 — time in printf is cast to long. With musl 1.2 on 32 bit time_t is 64-bit, and the format there is %ld: arguments
#          shifted, %s in SDP read garbage, and vrec crashed (SIGSEGV) on the very first DESCRIBE. The compiler only
#          warned about it, so the build uses -Werror=format.
#   0003 — while interfaces had no address, live555 asked DNS for the camera's own name: without a network that is 10 s of waiting
#          (musl, two attempts of 5 s), and at boot vrec, started before the DHCP reply, began recording that much
#          later. The patch removes this query. The address is looked up again on the next request (DESCRIBE).
#
# Defines that rtsp.cpp behaviour depends on:
#   RTPINTERFACE_BLOCKING_WRITE_TIMEOUT_MS=3000 — default is 500 ms; VLC over Wi-Fi sometimes does not read for ~1.5 s,
#          and the connection broke;
#   ALLOW_SERVER_PORT_REUSE — SO_REUSEADDR on the listening socket. Without it after a vrec restart the IPv4 port is taken
#          by the previous client's connection in TIME_WAIT: only IPv6 comes up, and IPv4 clients are refused;
#   TIME_BASE=time_t — type of seconds in the delay queue (DelayQueue.hh). long by default, and with a 64-bit time_t on
#          32 bit the timeval fields would be written through a reference of the wrong type;
#   LOCALE_NOT_USED — without newlocale/uselocale; NO_OPENSSL — RTSP without TLS and SRTP.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
VER=live.2021.05.03
SHA=ae73241f9cc4ab740d60737c0438d62a7635af3822de5d84acf275793de42029
MODS="UsageEnvironment BasicUsageEnvironment groupsock liveMedia"

[ -n "${CROSS:-}" ] || { echo "CROSS is not set: toolchain prefix" >&2; exit 2; }
[ -n "${DL:-}" ]    || { echo "DL is not set: directory with the source archive" >&2; exit 2; }
[ -n "${DEST:-}" ]  || { echo "DEST is not set: where to put the libraries" >&2; exit 2; }
[ -n "${OPT:-}" ]   || { echo "OPT is not set: compiler flags (same float ABI as vrec)" >&2; exit 2; }
SRC=${BUILD:-$DEST/src}
CXXWARN=${CXXWARN:--Wall -Werror=format}

command -v "${CROSS}g++" > /dev/null || { echo "no ${CROSS}g++ in PATH" >&2; exit 1; }
[ -f "$DL/$VER.tar.gz" ] || { echo "no $DL/$VER.tar.gz: download link is in the header of $0" >&2; exit 1; }
echo "$SHA  $DL/$VER.tar.gz" | sha256sum -c --quiet

rm -rf "$SRC" "$DEST/lib" "$DEST/include" "$DEST/cppflags"
mkdir -p "$SRC" "$DEST/lib" "$DEST/include"
tar -xzf "$DL/$VER.tar.gz" -C "$SRC" --strip-components=1
chmod -R u+w "$SRC"
for p in "$HERE"/live555-patches/*.patch; do
    echo "=== patch $(basename "$p")"
    patch -d "$SRC" -p1 --no-backup-if-mismatch < "$p" || { echo "patch $p did not apply" >&2; exit 1; }
done

# These defines are visible in the headers, so they also go into cppflags.
DEFS="-DSOCKLEN_T=socklen_t -D_LARGEFILE_SOURCE=1 -D_FILE_OFFSET_BITS=64 -DNO_OPENSSL=1 -DLOCALE_NOT_USED -DTIME_BASE=time_t"
cat > "$SRC/config.board" <<EOF
COMPILE_OPTS =		\$(INCLUDES) -I. $OPT $DEFS -DALLOW_SERVER_PORT_REUSE -DRTPINTERFACE_BLOCKING_WRITE_TIMEOUT_MS=3000
C =			c
C_COMPILER =		${CROSS}gcc
C_FLAGS =		\$(COMPILE_OPTS)
CPP =			cpp
CPLUSPLUS_COMPILER =	${CROSS}g++
CPLUSPLUS_FLAGS =	\$(COMPILE_OPTS) $CXXWARN -DBSD=1
OBJ =			o
LINK =			${CROSS}g++ -o
LINK_OPTS =		-L.
CONSOLE_LINK_OPTS =	\$(LINK_OPTS)
LIBRARY_LINK =		${CROSS}ar cr \$(EMPTY)
LIBRARY_LINK_OPTS =
LIB_SUFFIX =		a
LIBS_FOR_CONSOLE_APPLICATION =
LIBS_FOR_GUI_APPLICATION =
EXE =
EOF
(cd "$SRC" && sh ./genMakefiles board)

for m in $MODS; do                  # libraries only: testProgs, mediaServer and proxy are not needed
    echo "=== $m"
    make -C "$SRC/$m" -j"$(nproc)"
    cp "$SRC/$m"/lib*.a "$DEST/lib/"
    mkdir -p "$DEST/include/$m"
    cp "$SRC/$m/include"/*.h* "$DEST/include/$m/"
done
{
    echo "$DEFS"
    for m in $MODS; do echo "-I$DEST/include/$m"; done
} > "$DEST/cppflags"
echo "=== done: $DEST"
ls -l "$DEST/lib"
