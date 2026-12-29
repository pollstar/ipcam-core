# cgi-bin/api: GET|POST zoom. Sourced from api (use zoom), not run by itself: common functions and
# variables (reply, fail, param, app_pid, $TMP, ...) are there.

do_zoom() {
    pid=$(app_pid)
    z=$(zoom_now "$pid")
    if [ "$REQUEST_METHOD" = GET ]; then
        reply 200 "{\"ok\":true,\"zoom\":${z:-null}}"
    fi
    need POST
    [ -n "$z" ] || fail 409 "zoom is off or vrec is not running; enable it: POST $SCRIPT_NAME/video?zoom=1"
    read_params
    if g=$(param grade); then
        :
    elif st=$(param step); then
        case "$st" in 1|+1) d=1 ;; -1) d=-1 ;; *) fail 400 "step must be 1 or -1" ;; esac
        t= n=
        eval "$(echo "$z" | jfv -e 't=@.target' -e 'n=@.grades')"
        for v in "$t" "$n"; do
            case "$v" in ''|*[!0-9]*) fail 500 "no target or grades in zoom status from vrec" ;; esac
        done
        g=$((t + d))
        [ $g -ge 1 ] || g=1
        [ $g -le $n ] || g=$n
    else
        fail 400 "need grade=1..10 or step=1|-1"
    fi
    case "$g" in ''|*[!0-9]*) fail 400 "grade must be a number" ;; esac
    [ "$g" -ge 1 ] && [ "$g" -le 10 ] || fail 400 "grade must be 1..10"
    lock
    echo "zoom=$g" > $TMP.set
    conf_write
    echo "$g" > $ZOOMCMD.tmp && mv -f $ZOOMCMD.tmp $ZOOMCMD && kill -USR1 "$pid" || fail 500 "cannot signal vrec"
    reply 200 "{\"ok\":true,\"grade\":$g,\"changed\":$changed}"
}
