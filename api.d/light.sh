# cgi-bin/api: GET|POST light. Sourced from api (use light), not run by itself: common functions and
# variables (reply, fail, param, app_pid, $TMP, ...) are there.

light_modes='["off","ir_mono","white","white_night","white_auto"]'
light_saved() { # light_saved "<saved json>" → "light":..,"light_night":..,...,"motion_min":..
    jpart "$1" light light_night light_day light_hold white_bright white_sec motion_min
}

do_light() {
    pid=$(app_pid)
    if [ "$REQUEST_METHOD" = GET ]; then
        conf_json
        active=$(json_obj light "$pid")
        ls=$(light_saved "$saved") || fail 500 "$JPART_ERR"
        reply 200 "{\"ok\":true,\"active\":${active:-null},\"saved\":{$ls},\"modes\":$light_modes}"
    fi
    need POST
    read_params
    cmd=
    : > $TMP.set
    for k in mode daynight white sec white_bright white_sec light_night light_day light_hold motion_min; do
        v=$(param $k) || continue
        case "$k" in
        mode)
            case "$v" in off|ir_mono|white|white_night|white_auto) ;;
            *) fail 400 "mode must be one of $light_modes" ;; esac
            echo "light=$v" >> $TMP.set ;;
        daynight)
            case "$v" in auto|day|night) ;; *) fail 400 "daynight must be auto, day or night" ;; esac ;;
        *)
            case "$v" in ''|*[!0-9]*) fail 400 "$k must be a number" ;; esac
            case "$k" in white|sec) ;; *) echo "$k=$v" >> $TMP.set ;; esac ;;
        esac
        cmd="$cmd $k=$v"
    done
    [ -n "$cmd" ] || fail 400 "need mode, daynight, white or settings (white_bright, white_sec, light_night, light_day, light_hold, motion_min)"
    lock
    changed=false
    [ -s $TMP.set ] && conf_write       # ranges are checked by vrec -T
    applied=false
    if [ -n "$(vrec_status "$pid")" ]; then
        echo "$cmd" > $LIGHTCMD.tmp && mv -f $LIGHTCMD.tmp $LIGHTCMD && kill -USR2 "$pid" || fail 500 "cannot signal vrec"
        applied=true
    elif [ -n "$(param white)$(param daynight)" ]; then
        fail 409 "vrec is not running"
    fi
    reply 200 "{\"ok\":true,\"changed\":$changed,\"applied\":$applied}"
}
