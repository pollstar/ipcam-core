#!/bin/sh
# jsonfilter: разбор JSON в скриптах (cgi-bin/api и др.) вместо sed по шаблону — утилита OpenWrt
# (jsonpath, ISC) на json-c (MIT). json-c линкуется статически, libc берётся та, которой собран
# тулчейн платы.
#
#   CROSS=<префикс> DL=<каталог архивов> DEST=<куда положить> tools/build_jsonfilter.sh
#
# Переменные (все обязательны, кроме OPT):
#   CROSS   префикс тулчейна, например arm-openwrt-linux-muslgnueabi- (со знаком "-" на конце)
#   DL      каталог с архивами исходников (вне git, см. ниже)
#   DEST    каталог, куда положить готовый jsonfilter (обычно .../out/sd/custom/bin)
#   BUILD   рабочий каталог сборки (по умолчанию $DEST/../../build/jsonfilter)
#   OPT     флаги компилятора; по умолчанию armv7-a + neon-vfpv4, hard-float
#
# Запускать внутри контейнера/окружения, где тулчейн платы уже в PATH: своего Docker у этого
# скрипта нет — каждая плата поднимает тулчейн по-своему (у Allwinner это tina.sh, у Fullhan
# свой). Обёртка проекта платы задаёт CROSS/DL/DEST/OPT и вызывает этот скрипт.
#
# Исходники — архивы в $DL (в git не идут):
#   curl -fL -o jsonpath-b903421.tar.gz https://github.com/openwrt/jsonpath/archive/b9034210bd331749673416c6bf389cccd4e23610.tar.gz
#   curl -fL -o json-c-0.17.tar.gz      https://github.com/json-c/json-c/archive/refs/tags/json-c-0.17-20230812.tar.gz
#   curl -fL -o libubox-a396f38.tar.gz  https://github.com/openwrt/libubox/archive/a396f38a8568a1d670c240465cd8d24fdfdf6463.tar.gz
#
# cmake в образах сборки обычно нет: json-c собирается прямо компилятором, config.h написан
# здесь (подходит и musl, и uClibc — проверяется только наличием заголовков). Из libubox нужны
# только list.h, utils.h и utils.c (calloc_a). Парсер пути строит lemon из архива jsonpath
# (собирается для хоста, нужен хостовый gcc).
#
# Правки — tools/jsonfilter-patches/:
#   0001 — объекты и массивы печатаются без пробелов и без "\/", дробные числа в режиме export —
#          как в источнике: вырезанное из vrec.json совпадает с источником побайтно;
#   0002 — метка сборки "compact-2" в справке, по ней tools/deploy.sh отличает сборку с патчами;
#   0003 — опция -j: каждое значение печатается текстом JSON (строка в кавычках), из таких
#          значений api собирает части настроек.
# Скрипты камеры зависят от 0001 и 0003; менять метку в 0002 при каждой смене формата вывода.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)

[ -n "${CROSS:-}" ] || { echo "не задан CROSS: префикс тулчейна" >&2; exit 2; }
[ -n "${DL:-}" ]    || { echo "не задан DL: каталог с архивами исходников" >&2; exit 2; }
[ -n "${DEST:-}" ]  || { echo "не задан DEST: куда положить jsonfilter" >&2; exit 2; }
B=${BUILD:-$DEST/../../build/jsonfilter}
OPT=${OPT:--Os -pipe -march=armv7-a -mtune=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard -ffunction-sections -fdata-sections}

command -v "${CROSS}gcc" >/dev/null || { echo "нет ${CROSS}gcc в PATH" >&2; exit 1; }
command -v gcc >/dev/null || { echo "нет gcc для хоста (нужен для lemon)" >&2; exit 1; }

# У jsonpath и libubox две суммы: архив коммита (ссылки выше) и архив ветки, скачанный раньше.
# Содержимое одно, различается имя каталога внутри.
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

# --- json-c: config.h без autoconf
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

# --- libubox: только заголовки и utils.c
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
