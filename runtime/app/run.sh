#!/bin/sh
# run.sh start|stop|restart|status — starts the camera application and restarts it after a crash.
#
# It does not know the platform: what to run and from where is in app.conf next to this file.
# The directory is derived from the path of the script itself, so it works from SD (/mnt/sdcard/custom/app)
# and from any other place; override with the APP_DIR environment variable.
#
#   run.sh start | stop | restart     control
#   run.sh status                     "running, pid N" and code 0, otherwise code 1
#   run.sh supervise                  internal: the supervisor itself (called from start)
#
# Over SSH: sh /mnt/sdcard/custom/app/run.sh restart
# Application output goes to $LOG (default /tmp/app.log); at each start the previous log
# is moved to $LOG.1.
#
# Restart after a crash: the application is started by the supervisor (run.sh supervise, pid in
# /tmp/app.sup.pid). If it exited with a non-zero code or by a signal (OOM, kill -9), after
# RESTART_DELAY s it is started again; after more than RESTART_MAX crashes in a row it is no longer
# started (reported to the log and syslog). In a row — while the application runs for less than RESTART_RESET s.
# Code 0 (normal exit) — not restarted.
#
# /tmp/app.want exists while the application is supposed to run: start creates it, stop and a normal exit remove it.
# If the supervisor gave up, the file stays: by it the board watchdog tells a failure from a manual stop.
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

# Time zone comes from etc/net.conf: recording files are named by it. It cannot be taken from the environment: over SSH without
# ~/.profile there is no TZ, and the application would write names in UTC. No TZ= line — the environment value stays.
NETCONF=${NETCONF:-$DIR/../etc/net.conf}
if [ -f "$NETCONF" ]; then
    _tz=$(tr -d '\r"'"'" < "$NETCONF" | sed -n 's/^TZ=\([^ #]*\).*/\1/p' | tail -n1)
    [ -n "$_tz" ] && export TZ="$_tz"
fi

log() {     # to stdout (SSH or the startup log), to syslog and, if not started from a terminal, to UART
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

# Supervisor: starts the application and waits for it. Runs in the background (setsid), output goes nowhere,
# messages — log().
supervise() {
    echo $$ > $SUP
    fails=0
    while :; do
        [ -f $LOG ] && mv $LOG $LOG.1
        t0=$(uptime_s)
        # sh -c + exec: the application has its own pid, output to $LOG, LD_LIBRARY_PATH for it only.
        LD_LIBRARY_PATH=$LIBS sh -c 'exec "$0" "$@" >> '"$LOG"' 2>&1' "$APP" $ARGS < /dev/null &
        echo $! > $PID
        # When a contiguous chunk of memory is lacking at process start (usually cgi-bin/api), the kernel
        # kills the biggest process, that is, the application: video disappears. With -500 it stays
        # last in line until it takes more than half of RAM (then it is itself to blame).
        # First in line is api (+500 on its side).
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
    if sup_running; then                # waiting out the pause between restarts — restart right away
        kill "$(cat $SUP)" 2>/dev/null
    fi
    rm -f $PID
    : > $WANT
    # Unneeded kernel modules (RMMOD in app.conf) — before the application, while nobody holds the video.
    for m in $RMMOD; do
        [ -d /sys/module/$m ] || continue
        if rmmod $m 2>/dev/null; then log "rmmod $m"; else log "rmmod $m failed"; fi
    done
    # The supervisor is in its own session, without a terminal: survives leaving SSH and CGI.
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
    # The supervisor first, otherwise it would start the application again.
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
