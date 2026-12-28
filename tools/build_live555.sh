#!/bin/sh
# live555 — библиотека RTSP-сервера для src/core/rtsp.cpp: статические .a и заголовки. Нужна, только
# если у платы FEAT_RTSP=1.
#
#   CROSS=<префикс> DL=<каталог архивов> DEST=<куда положить> OPT=<флаги> tools/build_live555.sh
#
# Переменные (все обязательны, кроме BUILD и CXXWARN):
#   CROSS   префикс тулчейна со знаком "-" на конце
#   DL      каталог с архивом исходников (вне git, см. ниже)
#   DEST    куда положить lib/*.a, include/<модуль>/*.hh и cppflags
#
# $DEST/cppflags — ключи для компиляции rtsp.cpp (-I и определения), подключать как @$DEST/cppflags. Своих копий
# этих определений в Makefile платы не держать: от них зависит состав классов в заголовках, и расхождение с
# библиотекой видно только падением на камере.
#
#   OPT     флаги компилятора. Умолчания нет намеренно: библиотека линкуется в vrec, и её float ABI
#           обязан совпасть с ним, а у плат он разный
#   BUILD   рабочий каталог (по умолчанию $DEST/src), пересоздаётся
#   CXXWARN предупреждения C++ (по умолчанию -Wall -Werror=format, см. патч 0002). Меняет только make check:
#           на 64-битном ПК %u под sizeof — ошибка формата, на платах — нет
#
# Запускать там, где тулчейн платы уже в PATH: своего Docker здесь нет, контейнер поднимает обёртка
# проекта платы (как у build_jsonfilter.sh).
#
# Исходники — live.2021.05.03, та же версия, что в buildroot OpenIPC. Новые (с 2023) требуют C++20, а он есть
# не в каждом тулчейне плат. Старых релизов на live555.com нет, берём зеркало buildroot:
#   curl -fLO http://sources.buildroot.net/live555/live.2021.05.03.tar.gz
#
# Правки — tools/live555-patches/:
#   0001 — если send() клиенту не уложился в RTPINTERFACE_BLOCKING_WRITE_TIMEOUT_MS, live555 молча перестаёт
#          слать RTP по TCP, а RTSP-сессия остаётся: клиент висит без кадров. Патч пишет это в лог и закрывает
#          соединение, чтобы клиент переподключился.
#   0002 — время в printf приводится к long. С musl 1.2 на 32 битах time_t 64-битный, а формат там %ld: аргументы
#          съезжали, %s в SDP читал мусор, и vrec падал (SIGSEGV) на первом же DESCRIBE. Компилятор об этом только
#          предупреждал, поэтому сборка идёт с -Werror=format.
#   0003 — пока у интерфейсов нет адреса, live555 спрашивал у DNS имя самой камеры: без сети это 10 с ожидания
#          (musl, две попытки по 5 с), и при загрузке vrec, запущенный раньше ответа DHCP, на столько же позже
#          начинал запись. Патч убирает этот запрос. Адрес ищется снова при следующем обращении (DESCRIBE).
#
# Определения, от которых зависит поведение rtsp.cpp:
#   RTPINTERFACE_BLOCKING_WRITE_TIMEOUT_MS=3000 — по умолчанию 500 мс; VLC по Wi-Fi иногда не читает ~1.5 с,
#          и соединение рвалось;
#   ALLOW_SERVER_PORT_REUSE — SO_REUSEADDR на слушающем сокете. Без него после перезапуска vrec порт IPv4 занят
#          соединением прошлого клиента в TIME_WAIT: поднимается только IPv6, а IPv4-клиенты получают отказ;
#   TIME_BASE=time_t — тип секунд в очереди задержек (DelayQueue.hh). По умолчанию long, и с 64-битным time_t на
#          32 битах поля timeval писались бы через ссылку не на тот тип;
#   LOCALE_NOT_USED — без newlocale/uselocale; NO_OPENSSL — RTSP без TLS и SRTP.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
VER=live.2021.05.03
SHA=ae73241f9cc4ab740d60737c0438d62a7635af3822de5d84acf275793de42029
MODS="UsageEnvironment BasicUsageEnvironment groupsock liveMedia"

[ -n "${CROSS:-}" ] || { echo "не задан CROSS: префикс тулчейна" >&2; exit 2; }
[ -n "${DL:-}" ]    || { echo "не задан DL: каталог с архивом исходников" >&2; exit 2; }
[ -n "${DEST:-}" ]  || { echo "не задан DEST: куда положить библиотеки" >&2; exit 2; }
[ -n "${OPT:-}" ]   || { echo "не задан OPT: флаги компилятора (float ABI — как у vrec)" >&2; exit 2; }
SRC=${BUILD:-$DEST/src}
CXXWARN=${CXXWARN:--Wall -Werror=format}

command -v "${CROSS}g++" > /dev/null || { echo "нет ${CROSS}g++ в PATH" >&2; exit 1; }
[ -f "$DL/$VER.tar.gz" ] || { echo "нет $DL/$VER.tar.gz: ссылка на загрузку — в шапке $0" >&2; exit 1; }
echo "$SHA  $DL/$VER.tar.gz" | sha256sum -c --quiet

rm -rf "$SRC" "$DEST/lib" "$DEST/include" "$DEST/cppflags"
mkdir -p "$SRC" "$DEST/lib" "$DEST/include"
tar -xzf "$DL/$VER.tar.gz" -C "$SRC" --strip-components=1
chmod -R u+w "$SRC"
for p in "$HERE"/live555-patches/*.patch; do
    echo "=== patch $(basename "$p")"
    patch -d "$SRC" -p1 --no-backup-if-mismatch < "$p" || { echo "патч $p не наложился" >&2; exit 1; }
done

# Эти определения видны в заголовках, поэтому уходят и в cppflags.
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

for m in $MODS; do                  # только библиотеки: testProgs, mediaServer и прокси не нужны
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
echo "=== готово: $DEST"
ls -l "$DEST/lib"
