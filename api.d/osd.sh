# cgi-bin/api: GET|POST osd. Подключается из api (use osd), сам не запускается: общие функции и
# переменные (reply, fail, param, app_pid, $TMP, ...) — там.

# Новая фигура маски main без @pan,tilt (страница из кэша браузера, ручной POST) — привязать к нынешнему положению
# головы, если голова стоит после хоминга: иначе маска стоит на месте кадра и при повороте не едет за сценой (как зоны, zones.sh).
# Маски едут, а положение не взять (голова едет, хоминг, PTZ выключен, lost, vrec не запущен) — отказ (код 1, причина в
# $TMP.why), а не новая фигура без @: она осталась бы на месте кадра и после поворота открыла бы закрытое. Фигура без @,
# что уже есть в сохранённой маске ($saved), проходит как есть: она и так на месте кадра, а удалять соседние можно всегда.
mask_at() {     # mask_at <значение mask> → то же с @pan,tilt у новых фигур без него
    mask_new "$1" || { echo "$1"; return 0; }      # новых фигур без @ нет — как есть
    # vrec маски не двигает (ptz=0 или ptz_pan_shift = ptz_tilt_shift = 0) — @ не нужен, страница его и не шлёт
    case "$active" in *'"mask_shift":null'*) active= ;; esac    # vrec ещё запускается: сдвиг не задан
    if [ -n "$active" ]; then
        sh=$(echo "$active" | jf -e '@.mask_shift[0]' -e '@.mask_shift[1]' | awk '$1 != 0 { n++ } END { print n + 0 }')
    else                # vrec не запущен — сдвиг из vrec.conf ($saved — до вызова, не в подоболочке)
        sh=$(conf_follow)
    fi
    [ "$sh" -gt 0 ] || { echo "$1"; return 0; }
    if [ -z "$active" ]; then
        if [ -n "$pid" ]; then why="vrec is starting, retry in a few seconds"; else why="vrec is not running; start video"; fi
        echo "head position unknown: $why, or send the mask with @pan,tilt" > $TMP.why; return 1
    fi
    P=$(grep "^{\"pid\":$pid," $PTZSTATE 2>/dev/null)
    why=
    [ -f $PTZCMD ] && why="head is about to move (PTZ command pending)"   # команда ещё не забрана: положение — старое
    [ -n "$why" ] || case "$P" in
    '') why="no PTZ state" ;;
    *'"lost":true'*) why="PTZ lost the position (motor driver error during a move), restart vrec to home" ;;
    *'"state":"off"'*) why="PTZ off" ;;
    *'"state":"error"'*) why="PTZ error" ;;
    esac                # ошибка драйвера на стоящей голове положения не сбивает (как ptz_now в vrec)
    [ -n "$why" ] || case "$P" in *'"homed":true'*) ;; *) why="no homing yet" ;; esac
    [ -n "$why" ] || case "$P" in *'"state":"idle"'*) ;; *) why="head is moving or homing" ;; esac
    if [ -z "$why" ]; then
        at="@$(echo "$P" | jf -e '@.pan.pos'),$(echo "$P" | jf -e '@.tilt.pos')"
        case "$at" in @[0-9]*,[0-9]*) ;; *) why="no position in PTZ state" ;; esac
    fi
    [ -z "$why" ] || { echo "head position unknown ($why): retry when the head stands still, or send the mask with @pan,tilt" > $TMP.why; return 1; }
    # @ — только новым фигурам: сохранённая без @ стоит на месте кадра намеренно (край корпуса) — так и остаётся
    echo "$1" | awk -v at="$at" -v old="$(echo "$saved" | jf -e '@.mask')" 'BEGIN { FS = OFS = ";"; n = split(old, o, ";"); for (i = 1; i <= n; i++) have[o[i]] = 1 }
        { for (i = 1; i <= NF; i++) if ($i != "" && index($i, "@") == 0 && !($i in have)) $i = $i at } 1'
}
conf_follow() { # маски main едут за головой по $saved (vrec.conf): 1 или 0
    echo "$saved" | jf -e '@.ptz' -e '@.ptz_pan_shift' -e '@.ptz_tilt_shift' |
        awk 'NR == 1 { on = $1 != 0 && $1 != "false" } NR > 1 && $1 != 0 { n++ } END { print on && n ? 1 : 0 }'
}
mask_new() {    # mask_new <значение mask>: код 0 — есть фигура без @, которой нет в сохранённой маске ($saved)
    printf '%s' "$1" | awk -v old="$(echo "$saved" | jf -e '@.mask')" 'BEGIN { RS = ";"; n = split(old, o, ";"); for (i = 1; i <= n; i++) have[o[i]] = 1 }
        $0 != "" && index($0, "@") == 0 && !($0 in have) { f = 1 } END { exit !f }'
}

OSD_KEYS="osd osd_items osd_text osd_time_fmt osd_pos mask gun_mask gun_osd gun_osd_items gun_osd_text gun_osd_time_fmt gun_osd_pos"
do_osd() {
    pid=$(app_pid)
    active=$(json_obj osd "$pid")
    if [ "$REQUEST_METHOD" = GET ]; then
        conf_json
        so=$(jpart "$saved" $OSD_KEYS) || fail 500 "$JPART_ERR"
        mf=false; [ "$(conf_follow)" = 1 ] && mf=true      # mask_follow: едут ли маски по vrec.conf (vrec не запущен)
        reply 200 "{\"ok\":true,\"saved\":{${so}},\"active\":${active:-null},\"mask_follow\":$mf,\"items\":[\"time\",\"text\",\"res\",\"fps\",\"kbps\",\"rec\",\"file\",\"boxes\"],\"pos\":[\"tl\",\"tr\",\"bl\",\"br\"]}"
    fi
    need POST
    read_params
    # Проверки, что не зависят от сохранённого (400), — до lock: неверный запрос получает свою причину, а не 409
    # «другой запрос меняет камеру».
    keys=
    for k in $OSD_KEYS; do
        v=$(param $k) || continue
        case "$k:$v" in
        osd:[01]|gun_osd:[01]|*osd_items:*|*osd_text:*|*osd_time_fmt:*|*mask:*|*osd_pos:tl|*osd_pos:tr|*osd_pos:bl|*osd_pos:br|*osd_pos:) ;;
        osd:*|gun_osd:*) fail 400 "$k must be 0 or 1" ;;
        *osd_pos:*) fail 400 "$k must be tl, tr, bl or br" ;;
        esac
        keys="$keys $k"
    done
    [ -n "$keys" ] || fail 400 "need osd, osd_items, osd_text, osd_time_fmt, osd_pos, mask (or the same with gun_)"
    lock                                # mask_at: положение, сдвиг и сохранённая маска — под той же блокировкой, что запись
    pid=$(app_pid)
    active=$(json_obj osd "$pid")
    # Для mask_at: сохранённая маска и сдвиг (vrec не запущен) — без отказа: старый vrec.conf, что не проходит
    # проверку, не должен мешать его починить (новый файл проверит conf_write); пусто — все фигуры без @ новые.
    saved=
    if param mask > /dev/null; then
        if [ -f $CONF ]; then saved=$(saved_json $CONF) || saved=; else saved=$($VREC -c "" -S "" -T 2> /dev/null) || saved=; fi
    fi
    : > $TMP.set
    for k in $keys; do
        v=$(param $k)
        if [ "$k" = mask ] && [ -n "$v" ]; then
            v=$(mask_at "$v") || fail 409 "$(cat $TMP.why)"
        fi
        echo "$k=$v" >> $TMP.set        # пустое значение: ключ уходит из vrec.conf, будет умолчание
    done
    conf_write                          # проверка — vrec -T (состав osd_items, символы текста)
    # На ходу — значения, как их увидит vrec из нового vrec.conf (пустое → умолчание).
    : > $TMP.live
    for k in $keys; do
        live_val $k
        echo "$k=$v" >> $TMP.live
    done
    applied=false
    if [ -n "$(vrec_status "$pid")" ]; then
        cp $TMP.live $OSDCMD.tmp && mv -f $OSDCMD.tmp $OSDCMD || fail 500 "cannot write $OSDCMD"
        applied=true
    fi
    so=$(jpart "$saved" $OSD_KEYS) || fail 500 "$JPART_ERR"
    reply 200 "{\"ok\":true,\"changed\":$changed,\"applied\":$applied,\"saved\":{${so}}}"
}
