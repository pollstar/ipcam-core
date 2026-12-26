# cgi-bin/api: photo, snap, mjpeg (и snap_get для ptz). Подключается из api (use snap), сам не запускается: общие функции и
# переменные (reply, fail, param, app_pid, $TMP, ...) — там.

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
    while [ $i -lt 100 ]; do                    # снимок ~0.1–0.3 с на сенсор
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

# ---------- снимок и MJPEG (ROADMAP_SD 5.39) ----------

# snap_get <main|gun> <ширина|0> <макс. возраст кадра, мс>: кадр от vrec → $TMP.jpg (жёсткая ссылка на его файл в
# tmpfs: следующий запрос заменит файл vrec, а эта ссылка останется), размер — $SNAP_BYTES; ошибка — $SNAP_ERR, код 1.
# Запросы идут по одному (блокировка): у vrec один файл запроса и один файл кадра на сенсор.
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
        while [ $i -lt 80 ]; do                 # снимок 0.1–0.2 с, vrec смотрит запросы раз в 50 мс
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

snap_params() {     # src, width, fps из запроса → $src, $w, $fps. Без read_params и чтения vrec.json: меньше процессов —
    need GET        # ответ быстрее (значения простые, декодировать нечего)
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

now_cs() {      # время с загрузки в сотых секунды → $CS
    read -r CS _ < /proc/uptime
    CS=${CS%.*}${CS#*.}
}

# Кадры — те же снимки: vrec кодирует по запросу, не чаще заданного fps; несколько зрителей одного сенсора
# получают одни и те же кадры. Клиент ушёл — запись в закрытый канал (SIGPIPE) завершает скрипт.
do_mjpeg() {
    snap_params
    per=$((100 / fps))                          # период, сотые секунды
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
            bad=$((bad + 1))                    # vrec перезапускают — подождать; не вернулся за ~20 с — конец
            [ $bad -lt 5 ] || break
        fi
        now_cs                                  # период — от запроса до запроса: время снимка и отправки в нём
        d=$((t0 + per - CS))
        [ $d -le 0 ] || sleep "$(printf '%d.%02d' $((d / 100)) $((d % 100)))"
        now_cs
        t0=$CS
        snap_get "$src" "$w" $((per * 8))
    done
    exit 0
}
