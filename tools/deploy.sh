#!/bin/sh
# Заливка custom/ на карту камеры по SSH, без вытаскивания карты.
#
#   deploy.sh [-r] <хост> [файл ...]
#
# Вызывается из проекта платы (у каждой свои каталоги и путь на камере), поэтому настройки —
# через окружение; задать их удобно в обёртке tools/deploy.sh проекта:
#
#   SD_SRC    каталоги-источники через пробел, сливаются в указанном порядке (позже — поверх):
#             обычно "<проект>/sd/custom <проект>/out/sd/custom <core>/www ..."
#   SD_DEST   каталог на камере, куда всё ложится (по умолчанию /mnt/sdcard/custom)
#   SD_USER   пользователь SSH по умолчанию (по умолчанию admin)
#   SD_MOUNT  точка монтирования карты, наличие проверяется перед заливкой
#             (по умолчанию каталог верхнего уровня из SD_DEST)
#   SD_KEEP   файлы через пробел, свои у каждой камеры (etc/net.conf ...): если такой на камере уже
#             есть, он остаётся как был. Заменить — указать этот файл в команде явно
#   SSH_OPTS  опции ssh
#
# Файлы указываются относительно корня custom/: start.sh etc/net.conf app/run.sh ...
# Без списка файлов заливается всё, кроме уже имеющихся на камере файлов из SD_KEEP.
# -r — после заливки перезапустить приложение (app/run.sh restart). Перед этим читается
# ~/.profile: там TZ, выставленный при загрузке; без него ssh-команда запустит приложение
# в UTC и имена файлов записей будут со сдвигом.
# Хост — адрес или user@адрес. Опции ssh — через SSH_OPTS.
#
# Один вызов ssh: файлы идут tar-потоком прямо на карту, в <SD_DEST>/.deploy, и оттуда
# переименовываются на место (mv в пределах одной ФС — без копирования). Так заменяются и
# бинарники, которые сейчас запущены с карты (busybox, dropbear): запись поверх работающего
# файла дала бы "Text file busy". В конце — sync.
# Не через /tmp: это tmpfs в RAM, полная заливка (~8 МБ) при работающем приложении доводила
# до OOM.
set -eu

DEST=${SD_DEST:-/mnt/sdcard/custom}
USER_DEF=${SD_USER:-admin}
# Точка монтирования: первый каталог пути (/mnt/sdcard/custom → /mnt/sdcard), если не задана.
MOUNT=${SD_MOUNT:-$(dirname "$DEST")}

restart=
if [ "${1:-}" = -r ]; then restart=1; shift; fi
[ $# -ge 1 ] || { sed -n '2,26p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
host=$1; shift
case "$host" in *@*) ;; *) host=$USER_DEF@$host ;; esac

[ -n "${SD_SRC:-}" ] || { echo "не задан SD_SRC: каталоги-источники через пробел" >&2; exit 2; }

# Из SD_KEEP убираются файлы, названные в команде явно: их заменить и просили.
keep=
for k in ${SD_KEEP:-}; do
    for f in "$@"; do [ "${f#./}" = "$k" ] && continue 2; done
    keep="$keep $k"
done

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT

# Источники сливаются в порядке перечисления: что идёт позже, перекрывает предыдущее.
for d in $SD_SRC; do
    [ -d "$d" ] || { echo "нет каталога-источника $d" >&2; exit 1; }
    cp -a "$d/." "$stage/"
done

# api рассчитан на jsonfilter с патчами tools/jsonfilter-patches (вывод без пробелов):
# метка сборки — в самом файле. Проверяется и при полной заливке: без утилиты или со старой
# сборкой api на карте не работает.
jf_check() {
    [ -f "$stage/bin/jsonfilter" ] || { echo "нет bin/jsonfilter в источниках: сначала tools/build_jsonfilter.sh" >&2; return 1; }
    grep -aq 'compact-2' "$stage/bin/jsonfilter" ||
        { echo "bin/jsonfilter собран без патчей (нет метки compact-2): пересоберите tools/build_jsonfilter.sh" >&2; return 1; }
}
if [ $# -eq 0 ]; then jf_check; fi
if [ $# -gt 0 ]; then
    sel=$(mktemp -d)
    # обработчики api — в app/api.d (подгружаются по адресу запроса): api без них не работает,
    # а они — без api
    for f in "$@"; do
        case "$f" in app/www/cgi-bin/api|app/api.d|app/api.d/*) set -- "$@" app/www/cgi-bin/api $(cd "$stage" && ls app/api.d/*.sh); break ;; esac
    done
    # lib/json.sh нужен всем скриптам (js, jsn): идёт с любым из них, иначе на карте без него
    # они пишут пустые строки
    for f in "$@"; do
        case "$f" in *.sh|app/www/cgi-bin/api) set -- "$@" lib/json.sh; break ;; esac
    done
    # эти скрипты разбирают JSON утилитой bin/jsonfilter (jf в lib/json.sh), api без неё
    # отвечает 500: идёт вместе с любым из них. Остальным скриптам она не нужна — их можно
    # залить и без сборки.
    for f in "$@"; do
        case "$f" in app/www/cgi-bin/api|mqtt.sh|app/onvif-ptz.sh|start.sh) set -- "$@" bin/jsonfilter; break ;; esac
    done
    for f in "$@"; do
        case "$f" in bin/jsonfilter) jf_check || { rm -rf "$sel"; exit 1; }; break ;; esac
    done
    for f in "$@"; do
        [ -e "$stage/$f" ] || { echo "нет $f ни в одном каталоге SD_SRC" >&2; rm -rf "$sel"; exit 1; }
        mkdir -p "$sel/$(dirname "$f")"
        cp -a "$stage/$f" "$sel/$f"
    done
    rm -rf "$stage"; stage=$sel
fi

echo "→ $host:$DEST/"
(cd "$stage" && find . -type f | sed 's|^\./|  |')

# На камере: PATH сессии начинается с /tmp/bin (свой busybox с карты).
tar -C "$stage" --owner=0 --group=0 -cf - . | ssh ${SSH_OPTS:-} "$host" '
set -e
grep -q " '"$MOUNT"' " /proc/mounts || { echo "карта не смонтирована в '"$MOUNT"'" >&2; exit 1; }
d='"$DEST"'/.deploy
rm -rf "$d"; mkdir -p "$d"; cd "$d"
tar -xof -
find . -type f | while read -r f; do
    f=${f#./}
    case " '"$keep"' " in *" $f "*)
        if [ -e "'"$DEST"'/$f" ]; then
            echo "оставлен как был: $f (заменить — указать его в команде явно)"
            continue
        fi ;;
    esac
    mkdir -p "'"$DEST"'/$(dirname "$f")"
    mv -f "$f" "'"$DEST"'/$f"
done
cd /; rm -rf "$d"; sync
echo "готово, sync сделан"
'"${restart:+. ~/.profile 2>/dev/null; sh $DEST/app/run.sh restart}"
