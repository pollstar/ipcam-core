# cgi-bin/api: GET log, GET|POST logsd, GET|POST time. Подключается из api (use sys), сам не запускается: общие функции и
# переменные (reply, fail, param, app_pid, $TMP, ...) — там.

do_log() {
    need GET
    read_params
    n=$(param lines) || n=50
    case "$n" in ''|*[!0-9]*) fail 400 "lines must be a number" ;; esac
    [ "$n" -le 500 ] || n=500
    case "$(param src)" in
    ''|app) f=/tmp/app.log ;;
    sys) f=/var/log/messages ;;
    *) fail 400 "src must be app or sys" ;;
    esac
    [ -f $f ] || reply 200 "{\"ok\":true,\"file\":$(js $f),\"lines\":[]}"
    lines=$(tail -n "$n" $f | while IFS= read -r l; do printf '%s,' "$(js "$l")"; done)
    reply 200 "{\"ok\":true,\"file\":$(js $f),\"lines\":[${lines%,}]}"
}

do_logsd() {
    running=$(pgrep -f logsd.sh > /dev/null && echo true || echo false)
    if [ "$REQUEST_METHOD" = GET ]; then
        st=$(cat $LOGSTATE 2>/dev/null)
        reply 200 "{\"ok\":true,\"running\":$running,\"state\":${st:-null}}"
    fi
    need POST
    read_params
    v=$(param on) || fail 400 "need on=0|1"
    case "$v" in 0|1) ;; *) fail 400 "on must be 0 or 1" ;; esac
    lock
    # LOG_SD=... заменить или дописать; на FAT — через временный файл и mv.
    { [ -f $LOGCONF ] && grep -v '^LOG_SD=' $LOGCONF | tr -d '\r'; echo "LOG_SD=$v"; } > $TMP.log \
        && mv -f $TMP.log $LOGCONF && sync || fail 500 "cannot write $LOGCONF"
    reply 200 "{\"ok\":true,\"on\":$([ $v = 1 ] && echo true || echo false),\"running\":$running,\"applies_in_s\":10}"
}

do_time() {
    if [ "$REQUEST_METHOD" = GET ]; then
        reply 200 "{\"ok\":true,\"clock\":$(sh $TIMESYNC status)}"
    fi
    need POST
    read_params
    m=$(param mode)
    e=$(param epoch)
    [ -n "$m$e" ] || fail 400 "need mode=auto|manual or epoch=<unix time>"
    lock
    if [ -n "$m" ]; then
        case "$m" in auto|manual) ;; *) fail 400 "mode must be auto or manual" ;; esac
        # TIME_MODE=... заменить на месте или дописать; на FAT — через временный файл и mv.
        { [ -f $NETCONF ] && tr -d '\r' < $NETCONF; } |
            awk -v m="$m" '/^TIME_MODE=/ { print "TIME_MODE=" m; done = 1; next } { print } END { if (!done) print "TIME_MODE=" m }' \
            > $TMP.net && mv -f $TMP.net $NETCONF && sync || fail 500 "cannot write $NETCONF"
        sh $TIMESYNC restart < /dev/null > /dev/null 2>&1 9>&-   # 9 — lock: ntpd и опросу HTTP не наследовать
    fi
    if [ -n "$e" ]; then
        case "$e" in *[!0-9]*) fail 400 "epoch must be a number" ;; esac
        cur=$(sh $TIMESYNC status)
        case "$cur" in *'"mode":"manual"'*) ;; *) fail 409 "time is automatic; switch to manual: POST $SCRIPT_NAME/time?mode=manual" ;; esac
        err=$(sh $TIMESYNC set "$e" 2>&1) || fail 400 "cannot set time: $err"
    fi
    reply 200 "{\"ok\":true,\"clock\":$(sh $TIMESYNC status)}"
}
