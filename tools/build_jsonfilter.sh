#!/bin/sh
# jsonfilter: JSON parsing in scripts (cgi-bin/api etc.) instead of pattern-based sed — an OpenWrt utility
# (jsonpath, ISC) on json-c (MIT). json-c is linked statically, libc is the one the board
# toolchain was built with.
#
#   CROSS=<prefix> DL=<archive directory> DEST=<where to put> tools/build_jsonfilter.sh
#
# Variables (all mandatory except OPT):
#   CROSS   toolchain prefix, e.g. arm-openwrt-linux-muslgnueabi- (with "-" at the end)
#   DL      directory with source archives (outside git, see below)
#   DEST    directory to put the finished jsonfilter into (usually .../out/sd/custom/bin)
#   BUILD   build working directory (default $DEST/../../build/jsonfilter)
#   OPT     compiler flags; default is armv7-a + neon-vfpv4, hard-float
#
# Run inside a container/environment where the board toolchain is already in PATH: this
# script has no Docker of its own — each board brings up its toolchain its own way (Allwinner has tina.sh, Fullhan
# its own). The board project's wrapper sets CROSS/DL/DEST/OPT and calls this script.
#
# Sources — archives in $DL (not kept in git):
#   curl -fL -o jsonpath-b903421.tar.gz https://github.com/openwrt/jsonpath/archive/b9034210bd331749673416c6bf389cccd4e23610.tar.gz
#   curl -fL -o json-c-0.17.tar.gz      https://github.com/json-c/json-c/archive/refs/tags/json-c-0.17-20230812.tar.gz
#   curl -fL -o libubox-a396f38.tar.gz  https://github.com/openwrt/libubox/archive/a396f38a8568a1d670c240465cd8d24fdfdf6463.tar.gz
#
# build images usually have no cmake: json-c is built directly by the compiler, config.h is written
# here (suits both musl and uClibc — only header presence is checked). From libubox only
# list.h, utils.h and utils.c (calloc_a) are needed. The path parser is built by lemon from the jsonpath archive
# (built for the host, a host gcc is needed).
#
# Patches — tools/jsonfilter-patches/:
#   0001 — objects and arrays are printed without spaces and without "\/", fractional numbers in export mode —
#          as in the source: what is cut out of vrec.json matches the source byte for byte;
#   0002 — build mark "compact-2" in the help text, tools/deploy.sh uses it to tell a patched build;
#   0003 — option -j: each value is printed as JSON text (a string in quotes), from such
#          values api assembles parts of the settings.
# Camera scripts depend on 0001 and 0003; change the mark in 0002 on every output format change.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)

[ -n "${CROSS:-}" ] || { echo "не задан CROSS: префикс тулчейна" >&2; exit 2; }
[ -n "${DL:-}" ]    || { echo "не задан DL: каталог с архивами исходников" >&2; exit 2; }
[ -n "${DEST:-}" ]  || { echo "не задан DEST: куда положить jsonfilter" >&2; exit 2; }
B=${BUILD:-$DEST/../../build/jsonfilter}
OPT=${OPT:--Os -pipe -march=armv7-a -mtune=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard -ffunction-sections -fdata-sections}

command -v "${CROSS}gcc" >/dev/null || { echo "нет ${CROSS}gcc в PATH" >&2; exit 1; }
command -v gcc >/dev/null || { echo "нет gcc для хоста (нужен для lemon)" >&2; exit 1; }

# jsonpath and libubox have two checksums: the commit archive (links above) and the branch archive downloaded earlier.
# The contents are the same, the directory name inside differs.
sum_ok() {
    f=$DL/$1; shift
    [ -f "$f" ] || { echo "нет $f: ссылка на загрузку — в шапке $0" >&2; exit 1; }
    have=$(sha256sum < "$f"); have=${have%% *}
    for want in "$@"; do [ "$have" = "$want" ] && return 0; done
    echo "$f: не та контрольная сумма" >&2; exit 1
}
sum_ok jsonpath-b903421.tar.gz b66682e8d66cd86cabe209aba6f395936817656c9a3078df7f33ee6922d5eb38 \
    40a24c8d8e7f515aaf0fde7948814519c58fb5273cb7d26dfd962c1105d5be2f
sum_ok json-c-0.17.tar.gz 024d302a3aadcbf9f78735320a6d5aedf8b77876c8ac8bbb95081ca55054c7eb
sum_ok libubox-a396f38.tar.gz ba9c06eecb95aac050140719635073bd997d10d9c111df12f1e787b2940419dd \
    566c0ca41fedaaa63e266b5e853459daf332cb87f4cc0516ce52c0bde125c729

rm -rf "$B"
mkdir -p "$B/jp" "$B/jc" "$B/ubox" "$B/inc/libubox" "$B/inc/json-c" "$DEST"
tar -xzf "$DL/jsonpath-b903421.tar.gz" -C "$B/jp" --strip-components=1
for p in "$HERE"/jsonfilter-patches/*.patch; do
    patch -d "$B/jp" -p1 < "$p" || { echo "патч $p не наложился на jsonpath" >&2; exit 1; }
done
tar -xzf "$DL/json-c-0.17.tar.gz" -C "$B/jc" --strip-components=1
tar -xzf "$DL/libubox-a396f38.tar.gz" -C "$B/ubox" --strip-components=1

# --- json-c: config.h without autoconf
cd "$B/jc"
cat > config.h <<'EOF'
#define HAVE_DLFCN_H 1
#define HAVE_ENDIAN_H 1
#define HAVE_FCNTL_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_LIMITS_H 1
#define HAVE_LOCALE_H 1
#define HAVE_MEMORY_H 1
#define HAVE_STDARG_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRINGS_H 1
#define HAVE_STRING_H 1
#define HAVE_SYSLOG_H 1
#define HAVE_SYS_PARAM_H 1
#define HAVE_SYS_RESOURCE_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_UNISTD_H 1
#define HAVE_ATOMIC_BUILTINS 1
#define HAVE_DECL_INFINITY 1
#define HAVE_DECL_ISINF 1
#define HAVE_DECL_ISNAN 1
#define HAVE_DECL_NAN 1
#define HAVE_DECL__FINITE 0
#define HAVE_DECL__ISNAN 0
#define HAVE_OPEN 1
#define HAVE_REALLOC 1
#define HAVE_SETLOCALE 1
#define HAVE_SNPRINTF 1
#define HAVE_STRCASECMP 1
#define HAVE_STRDUP 1
#define HAVE_STRERROR 1
#define HAVE_STRNCASECMP 1
#define HAVE_VASPRINTF 1
#define HAVE_VPRINTF 1
#define HAVE_VSNPRINTF 1
#define HAVE_VSYSLOG 1
#define HAVE_GETRUSAGE 1
#define HAVE_STRTOLL 1
#define HAVE_STRTOULL 1
#define json_c_strtoll strtoll
#define json_c_strtoull strtoull
#define SIZEOF_INT 4
#define SIZEOF_INT64_T 8
#define SIZEOF_LONG 4
#define SIZEOF_LONG_LONG 8
#define SIZEOF_SIZE_T 4
#define SIZEOF_SSIZE_T 4
#define STDC_HEADERS 1
#define VERSION "0.17"
EOF
printf '#define JSON_C_HAVE_INTTYPES_H 1\n#define JSON_C_HAVE_STDINT_H 1\n' > json_config.h
sed 's/@JSON_H_JSON_PATCH@/#include "json_patch.h"/; s/@JSON_H_JSON_POINTER@/#include "json_pointer.h"/' json.h.cmakein > json.h
JC_SRC="arraylist.c debug.c json_c_version.c json_object.c json_object_iterator.c json_tokener.c json_util.c
    json_visit.c linkhash.c printbuf.c random_seed.c strerror_override.c json_pointer.c json_patch.c"
# shellcheck disable=SC2086
"${CROSS}gcc" $OPT -D_GNU_SOURCE -I. -c $JC_SRC
"${CROSS}ar" rcs libjson-c.a ./*.o
cp ./*.h "$B/inc/json-c/"

# --- libubox: only headers and utils.c
cp "$B/ubox/list.h" "$B/ubox/utils.h" "$B/inc/libubox/"

# --- jsonfilter
cd "$B/jp"
gcc -w -o contrib/lemon contrib/lemon.c
./contrib/lemon parser.y
# shellcheck disable=SC2086
"${CROSS}gcc" $OPT --std=gnu99 -D_GNU_SOURCE -DJSONC -I"$B/inc" -I"$B/inc/json-c" -Wl,--gc-sections \
    main.c ast.c lexer.c parser.c matcher.c "$B/ubox/utils.c" "$B/jc/libjson-c.a" -lm -o jsonfilter
"${CROSS}strip" jsonfilter
install -m 0755 jsonfilter "$DEST/jsonfilter"

echo "=== готово"
ls -l "$DEST/jsonfilter"
