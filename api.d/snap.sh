# cgi-bin/api: photo, snap, mjpeg (and snap_get for ptz). Sourced from api (use snap), not run by itself: common functions and
# variables (reply, fail, param, app_pid, $TMP, ...) are there.

do_photo() {
    pid=$(app_pid)
    if [ "$REQUEST_METHOD" = GET ]; then
        ph=$(json_obj photo "$pid")
        reply 200 "{\"ok\":true,\"photo\":${ph:-null}}"
    fi
    need POST
    [ -n "$(vrec_status "$pid")" ] || fail 409 "vrec is not running"
    read_params
    src=$(param src) || src=main
    case "$src" in main|gun|all) ;; *) fail 400 "src must be main, gun or all" ;; esac
    lock
    id="api$$"
    echo "$id $src" > $PHOTOCMD.tmp && mv -f $PHOTOCMD.tmp $PHOTOCMD && kill -HUP "$pid" || fail 500 "cannot signal vrec"
    i=0
    while [ $i -lt 100 ]; do                    # a snapshot takes ~0.1–0.3 s per sensor
        r=$(cat $PHOTORES 2>/dev/null)
        case "$r" in "{\"id\":\"$id\","*) break ;; esac
        sleep 0.1
        i=$((i + 1))
    done
    [ $i -lt 100 ] || fail 500 "no answer from vrec in 10 s"
    files=$(echo "$r" | jf -e '@.files')
    rec=$(cat /tmp/rec.ready 2>/dev/null)
    names=$(echo "$files" | sed "s|\"${rec:-/mnt/sdcard}/|\"|g")
    err=$(echo "$r" | jf -e '@.error')
    case "$(echo "$r" | jf -e '@.ok')" in
    true) reply 200 "{\"ok\":true,\"files\":${names:-[]},\"error\":$(js "$err")}" ;;
    *) reply 500 "{\"ok\":false,\"files\":[],\"error\":$(js "${err:-failed}")}" ;;
    esac
}

# ---------- snapshot and MJPEG (ROADMAP_SD 5.39) ----------

# snap_get <main|gun> <width|0> <max frame age, ms>: frame from vrec → $TMP.jpg (hard link to its file in
# tmpfs: the next request will replace the vrec file, but this link will remain), size — $SNAP_BYTES; error — $SNAP_ERR, code 1.
# Requests go one at a time (lock): vrec has one request file and one frame file per sensor.
SNAP_N=0
snap_get() {
    case "$1" in gun) rq=${SNAPREQ}_gun ;; *) rq=$SNAPREQ ;; esac
    SNAP_N=$((SNAP_N + 1))
    id="s$$.$SNAP_N"
    SNAP_ERR=
    exec 8> /tmp/vrec.snap.lock
    flock 8
    r=
    if echo "$id $2 $3" > $rq.tmp && mv -f $rq.tmp $rq; then
        i=0
        while [ $i -lt 80 ]; do                 # a snapshot takes 0.1–0.2 s, vrec looks at requests every 50 ms
            r=
            [ -f $rq.json ] && read -r r < $rq.json 2>/dev/null
            case "$r" in "{\"id\":\"$id\","*) break ;; esac
            sleep 0.05
            i=$((i + 1))
        done
        if [ $i -ge 80 ]; then
            rm -f $rq
            SNAP_ERR="no answer from vrec in 4 s"
        fi
    else
        SNAP_ERR="cannot write $rq"
    fi
    if [ -z "$SNAP_ERR" ]; then
        case "$r" in
        *'"ok":true'*)
            SNAP_BYTES=${r#*\"bytes\":}
            SNAP_BYTES=${SNAP_BYTES%%,*}
            ln -f $rq.jpg $TMP.jpg 2>/dev/null || SNAP_ERR="no $rq.jpg" ;;
        *)
            SNAP_ERR=${r#*\"error\":\"}
            SNAP_ERR=${SNAP_ERR%\"\}}
            SNAP_ERR=${SNAP_ERR:-snapshot failed} ;;
        esac
    fi
    exec 8>&-
    [ -z "$SNAP_ERR" ]
}

snap_params() {     # src, width, fps from the request → $src, $w, $fps. Without read_params and reading vrec.json: fewer processes —
    need GET        # a faster response (the values are simple, nothing to decode)
    pid=$(app_pid)
    [ -n "$pid" ] && grep -q "^{\"pid\":$pid," $STATUS 2>/dev/null || fail 503 "vrec is not running"
    src=main w=0 fps=2
    IFS='&'
    for kv in $QUERY_STRING; do
        case "$kv" in
        src=main|src=gun) src=${kv#*=} ;;
        src=*) unset IFS; fail 400 "src must be main or gun" ;;
        width=|width=*[!0-9]*|width=?????*) unset IFS; fail 400 "width must be a number of pixels" ;;
        width=*) w=${kv#*=} ;;
        fps=[1-5]) fps=${kv#*=} ;;
        fps=*) unset IFS; fail 400 "fps must be 1..5" ;;
        esac
    done
    unset IFS
}

do_snap() {
    snap_params
    snap_get "$src" "$w" 1000 || fail 503 "$SNAP_ERR"
    printf 'Status: 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: %s\r\nCache-Control: no-store\r\n\r\n' "$SNAP_BYTES"
    exec 3< $TMP.jpg
    rm -f $TMP.*
    exec cat <&3
}

now_cs() {      # time since boot in hundredths of a second → $CS
    read -r CS _ < /proc/uptime
    CS=${CS%.*}${CS#*.}
}

# Frames are the same snapshots: vrec encodes on request, no more often than the given fps; several viewers of one sensor
# get the same frames. Client gone — writing into a closed pipe (SIGPIPE) ends the script.
do_mjpeg() {
    snap_params
    per=$((100 / fps))                          # period, hundredths of a second
    now_cs
    t0=$CS
    snap_get "$src" "$w" $((per * 8)) || fail 503 "$SNAP_ERR"
    trap 'rm -f $TMP.*; exit 0' PIPE
    printf 'Status: 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n'
    bad=0
    while :; do
        if [ -z "$SNAP_ERR" ]; then
            printf -- '--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %s\r\n\r\n' "$SNAP_BYTES" || break
            cat $TMP.jpg || break
            printf '\r\n' || break
            bad=0
        else
            bad=$((bad + 1))                    # vrec is being restarted — wait; did not return within ~20 s — end
            [ $bad -lt 5 ] || break
        fi
        now_cs                                  # the period is from request to request: snapshot and sending time are inside it
        d=$((t0 + per - CS))
        [ $d -le 0 ] || sleep "$(printf '%d.%02d' $((d / 100)) $((d % 100)))"
        now_cs
        t0=$CS
        snap_get "$src" "$w" $((per * 8))
    done
    exit 0
}
