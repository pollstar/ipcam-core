#!/bin/sh
# run.sh start|stop|restart|status — запуск приложения камеры с перезапуском после падения.
#
# Платформы не знает: что запускать и откуда — в app.conf рядом с этим файлом.
# Каталог определяется по пути самого скрипта, поэтому работает и с SD (/mnt/sdcard/custom/app),
# и из любого другого места; переопределить — переменной APP_DIR в окружении.
#
#   run.sh start | stop | restart     управление
#   run.sh status                     "running, pid N" и код 0, иначе код 1
#   run.sh supervise                  внутреннее: сам надзиратель (вызывается из start)
#
# По SSH: sh /mnt/sdcard/custom/app/run.sh restart
# Вывод приложения — $LOG (по умолчанию /tmp/app.log); при каждом старте прошлый лог
# переносится в $LOG.1.
#
# Перезапуск после падения: приложение запускает надзиратель (run.sh supervise, pid в
# /tmp/app.sup.pid). Завершилось с ненулевым кодом или по сигналу (OOM, kill -9) — через
# RESTART_DELAY с запускается снова; больше RESTART_MAX падений подряд — больше не
# запускается (в лог и syslog). Подряд — пока приложение работает меньше RESTART_RESET с.
# Код 0 (штатный выход) — не перезапускается.
#
# /tmp/app.want лежит, пока приложение должно работать: ставит start, убирают stop и штатный выход.
# Надзиратель сдался — файл остаётся: по нему сторож платы отличает аварию от остановки руками.
DIR=${APP_DIR:-$(cd "$(dirname "$0")" && pwd)}
PID=${APP_PID:-/tmp/app.pid}
SUP=${APP_SUP:-/tmp/app.sup.pid}
LOG=${APP_LOG:-/tmp/app.log}
WANT=${APP_WANT:-/tmp/app.want}
PATH=/tmp/bin:$PATH

APP= ARGS= LIBS= RMMOD= STOP_WAIT=5 RESTART=1 RESTART_DELAY=5 RESTART_MAX=5 RESTART_RESET=60
if [ -f "$DIR/app.conf" ]; then
    tr -d '\r' < "$DIR/app.conf" > /tmp/app.conf && . /tmp/app.conf
fi

# Часовой пояс — из etc/net.conf: по нему называются файлы записей. Из окружения его брать нельзя: по SSH без
# ~/.profile TZ нет, и приложение писало бы имена в UTC. Нет строки TZ= — остаётся то, что в окружении.
NETCONF=${NETCONF:-$DIR/../etc/net.conf}
if [ -f "$NETCONF" ]; then
    _tz=$(tr -d '\r"'"'" < "$NETCONF" | sed -n 's/^TZ=\([^ #]*\).*/\1/p' | tail -n1)
    [ -n "$_tz" ] && export TZ="$_tz"
fi

log() {     # в stdout (SSH или лог запуска), в syslog и, если запущен не из терминала, в UART
    logger -t app.run "$*"
    echo "[app.run $(cut -d' ' -f1 /proc/uptime)] $*"
    [ -t 1 ] || echo "[app.run $(cut -d' ' -f1 /proc/uptime)] $*" > /dev/console
}

running() {
    [ -f $PID ] && kill -0 "$(cat $PID)" 2>/dev/null
}

sup_running() {
    [ -f $SUP ] && kill -0 "$(cat $SUP)" 2>/dev/null
}

uptime_s() {
    cut -d. -f1 /proc/uptime
}

# Надзиратель: запускает приложение и ждёт его. Работает в фоне (setsid), вывод — в никуда,
# сообщения — log().
supervise() {
    echo $$ > $SUP
    fails=0
    while :; do
        [ -f $LOG ] && mv $LOG $LOG.1
        t0=$(uptime_s)
        # sh -c + exec: у приложения свой pid, вывод в $LOG, LD_LIBRARY_PATH только ему.
        LD_LIBRARY_PATH=$LIBS sh -c 'exec "$0" "$@" >> '"$LOG"' 2>&1' "$APP" $ARGS < /dev/null &
        echo $! > $PID
        # Нехватка непрерывного куска памяти при запуске процесса (обычно cgi-bin/api) — ядро
        # убивает самый большой процесс, то есть приложение: видео пропадает. С -500 оно остаётся
        # последним в очереди, пока не займёт больше половины RAM (тогда виновато оно само).
        # Первым в очереди стоит api (+500 у себя).
        echo -500 > /proc/$!/oom_score_adj 2>/dev/null
        wait $!
        rc=$?
        rm -f $PID
        [ $rc -eq 0 ] && { rm -f $WANT; log "$APP exited with code 0, not restarting"; break; }
        [ "$RESTART" = 1 ] || { log "$APP exited with code $rc, RESTART=0: not restarting"; break; }
        [ $(( $(uptime_s) - t0 )) -ge "$RESTART_RESET" ] && fails=0
        fails=$((fails + 1))
        if [ $fails -gt "$RESTART_MAX" ]; then
            log "$APP failed $RESTART_MAX times in a row (code $rc), giving up; last lines: $(tail -n3 $LOG 2>/dev/null | tr '\n' ' ')"
            break
        fi
        log "$APP exited with code $rc (failure $fails of $RESTART_MAX in a row), restart in $RESTART_DELAY s"
        sleep "$RESTART_DELAY"
    done
    rm -f $SUP
}

start() {
    if running; then
        log "already running, pid $(cat $PID)"
        return 0
    fi
    if [ -z "$APP" ]; then
        log "APP not set in $DIR/app.conf, nothing to start"
        return 0
    fi
    if [ ! -f "$APP" ]; then
        log "$APP not found"
        return 1
    fi
    if sup_running; then                # ждёт паузу между перезапусками — перезапустить сразу
        kill "$(cat $SUP)" 2>/dev/null
    fi
    rm -f $PID
    : > $WANT
    # Ненужные модули ядра (RMMOD в app.conf) — до приложения, пока видео никто не держит.
    for m in $RMMOD; do
        [ -d /sys/module/$m ] || continue
        if rmmod $m 2>/dev/null; then log "rmmod $m"; else log "rmmod $m failed"; fi
    done
    # Надзиратель в своей сессии, без терминала: переживает выход из SSH и CGI.
    setsid sh "$0" supervise < /dev/null > /dev/null 2>&1 &
    i=0
    while ! running && [ $i -lt 20 ]; do sleep 0.1; i=$((i + 1)); done
    sleep 1
    if running; then
        log "started $APP $ARGS, pid $(cat $PID), log $LOG"
    else
        log "$APP exited right after start: $(tail -n3 $LOG 2>/dev/null | tr '\n' ' ')"
        return 1
    fi
}

stop() {
    rm -f $WANT
    # Сначала надзиратель, иначе он запустит приложение заново.
    if sup_running; then
        kill "$(cat $SUP)" 2>/dev/null
        rm -f $SUP
    fi
    if ! running; then
        log "not running"
        rm -f $PID
        return 0
    fi
    pid=$(cat $PID)
    kill "$pid"
    i=0
    while kill -0 "$pid" 2>/dev/null && [ $i -lt $((STOP_WAIT * 10)) ]; do sleep 0.1; i=$((i + 1)); done
    if kill -0 "$pid" 2>/dev/null; then
        kill -9 "$pid"
        log "pid $pid did not stop in $STOP_WAIT s, killed"
    else
        log "stopped pid $pid"
    fi
    rm -f $PID
}

case "$1" in
start)   start ;;
stop)    stop ;;
restart) stop; start ;;
status)
    if running; then echo "running, pid $(cat $PID)"
    elif sup_running; then echo "not running, restart pending (supervisor pid $(cat $SUP))"; exit 1
    else echo "not running"; exit 1; fi
    ;;
supervise) supervise ;;
*)
    echo "usage: $0 start|stop|restart|status"
    exit 2
    ;;
esac
