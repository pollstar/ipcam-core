# cgi-bin/api: GET|POST video, POST restart|start|stop|reboot. Подключается из api (use video), сам не запускается: общие функции и
# переменные (reply, fail, param, app_pid, $TMP, ...) — там.

sizes() {       # допустимые размеры кадра из vrec -h: "1280x720 1024x576 ..."
    vrec_help
    echo "$SIZES"
}

sizes_json() {
    vrec_help
    _s=
    for _z in $SIZES; do _s="$_s${_s:+,}\"$_z\""; done
    echo "[$_s]"
}

fps_json() {    # {"1280x720":[5,10,15],...} из vrec -h: "fps by size (-f, -F): 1280x720=5,10,15 ..."
    vrec_help
    _s=
    for _z in $FPS; do
        case "$_z" in *=*=*|=*|*=) ;; *=*) _s="$_s${_s:+,}\"${_z%%=*}\":[${_z#*=}]" ;; esac
    done
    echo "{$_s}"
}

do_video_get() {
    conf_json
    app_conf
    active=$(vrec_status "$(app_pid)" | jf -e '@.config')
    reply 200 "{\"ok\":true,\"saved\":$saved,\"active\":${active:-null},\"sizes\":$(sizes_json),\"fps\":$(fps_json),\"args\":$(js "$ARGS")}"
}

# Поворот применяется без перезапуска, если кроме него менять нечего: ни в этом запросе, ни среди сохранённого
# раньше с apply=0. Код 1 — нужен перезапуск (в том числе когда плата или vrec так не умеют).
other_keys() { grep -v '^[[:space:]]*rotate[[:space:]]*=' "$1"; }
other_conf() { sed 's/"rotate": *[0-9]*, *//; s/"outdir": *"[^"]*", *//'; }     # outdir vrec подставляет сам
rotate_live() {
    pid=$(app_pid)
    [ -n "$pid" ] || return 1
    [ "$(other_keys $TMP.ok)" = "$(other_keys $TMP.nk)" ] || return 1
    st=$(vrec_status "$pid")
    [ "$(echo "$st" | jf -e '@.state')" = running ] || return 1
    [ "$(echo "$st" | jf -e '@.config' | jf -e '@' | other_conf)" = "$(echo "$saved" | jf -e '@' | other_conf)" ] || return 1
    want=$(echo "$saved" | jf -e '@.rotate')
    echo "$want" > $ROTATECMD.tmp && mv -f $ROTATECMD.tmp $ROTATECMD || return 1
    i=0
    while [ $i -lt 10 ]; do
        sleep 0.3
        [ "$(vrec_status "$pid" | jf -e '@.config.rotate')" = "$want" ] && return 0
        i=$((i + 1))
    done
    rm -f $ROTATECMD
    return 1
}

do_video_post() {
    [ -x $VREC ] || fail 500 "no $VREC"
    read_params
    apply=$(param apply) || apply=1
    # size=WxH → width + height, gun_size=WxH → gun_width + gun_height; пара проверяется в vrec (frame_sizes).
    : > $TMP.set
    while IFS= read -r kv; do
        k=${kv%%=*} v=${kv#*=}
        case "$k" in
        apply) ;;
        gun) fail 400 "gun (second sensor) is always on and cannot be switched by the API" ;;
        # маски — только через POST osd: там новой фигуре main ставится @pan,tilt (иначе не поедет за сценой) или 409,
        # если положение головы неизвестно; vrec применяет их без перезапуска
        mask|gun_mask) fail 400 "$k is set by POST $SCRIPT_NAME/osd?$k=..., not by video" ;;
        size|gun_size)
            p=${k%size}
            case "$v" in
            '') w= h= ;;
            [1-9]*x[1-9]*) w=${v%%x*} h=${v#*x} ;;
            *) fail 400 "$k must be WxH, one of: $(sizes)" ;;
            esac
            printf '%swidth=%s\n%sheight=%s\n' "$p" "$w" "$p" "$h" >> $TMP.set ;;
        *) echo "$kv" >> $TMP.set ;;
        esac
    done < $TMP.params
    [ -s $TMP.set ] || fail 400 "no settings given, see GET $SCRIPT_NAME/video"
    while IFS= read -r kv; do
        case "${kv%%=*}" in *[!a-z_]*|'') fail 400 "bad key '${kv%%=*}'" ;; esac
    done < $TMP.set
    lock
    conf_write

    restarted=false live=false
    if [ "$apply" != 0 ] && is_vrec && [ $changed = true ] && rotate_live; then
        live=true
    elif [ "$apply" != 0 ] && is_vrec && { [ $changed = true ] || [ -z "$(app_pid)" ]; }; then
        run_app restart
        restarted=true
        if ! wait_vrec; then
            # Возврат прежнего файла и ещё один перезапуск.
            if [ -s $TMP.old ]; then cp $TMP.old $CONF.new && mv -f $CONF.new $CONF; else rm -f $CONF; fi
            sync
            run_app restart
            wait_vrec && back=running || back="also failed"
            fail 500 "new settings did not start, previous vrec.conf restored ($back)" \
                "\"detail\":$(js "$WHY")"
        fi
    fi
    reply 200 "{\"ok\":true,\"changed\":$changed,\"restarted\":$restarted,\"live\":$live,\"saved\":$saved}"
}

do_app() {      # do_app start|stop|restart
    need POST
    lock
    run_app "$1"
    rc=$?
    if [ $rc -eq 0 ] && [ "$1" != stop ] && is_vrec; then
        wait_vrec || fail 500 "$WHY" "\"output\":$(js "$RUN_OUT")"
    fi
    [ $rc -eq 0 ] || fail 500 "run.sh $1 failed" "\"output\":$(js "$RUN_OUT")"
    pid=$(app_pid)
    reply 200 "{\"ok\":true,\"running\":$([ -n "$pid" ] && echo true || echo false),\"pid\":${pid:-null},\"output\":$(js "$RUN_OUT")}"
}

do_reboot() {
    need POST
    lock
    logger -t api "reboot requested from ${REMOTE_ADDR:-?}"
    # Ответ уйдёт до перезагрузки: фоновая цепочка без связи с stdout CGI, httpd не ждёт её.
    setsid sh -c "sleep 1; sh $APPDIR/run.sh stop; sync; reboot" < /dev/null > /dev/null 2>&1 9>&- &
    reply 200 '{"ok":true,"reboot":"in 1 s"}'
}
