# cgi-bin/api: webrtc. Подключается из api (use webrtc), сам не запускается: общие функции и
# переменные (reply, fail, param, app_pid, $TMP, ...) — там.

qparam() {      # qparam <имя> → значение из строки запроса без декодирования (для простых значений)
    printf '%s\n' "$QUERY_STRING" | tr '&' '\n' | sed -n "s/^$1=//p" | head -n 1
}

do_webrtc() {   # SDP не форма: тело читаем сами, read_params не зовём
    case "$REQUEST_METHOD" in POST|DELETE) ;; *) fail 405 "use POST (offer, close=) or DELETE" ;; esac
    sess=$(qparam close)
    if [ -n "$sess" ] || [ "$REQUEST_METHOD" = DELETE ]; then
        case "$sess" in ''|*[!0-9A-Za-z]*) fail 400 "close must be a session id" ;; esac
        [ -d $WEBRTC ] || fail 409 "WebRTC is off in vrec"
        : > $WEBRTC/$sess.ctmp && mv -f $WEBRTC/$sess.ctmp $WEBRTC/$sess.close || fail 500 "cannot write $WEBRTC"
        reply 200 '{"ok":true}'
    fi
    src=$(qparam src)
    case "${src:=main}" in main|gun) ;; *) fail 400 "src must be main or gun" ;; esac
    pid=$(app_pid)
    [ -n "$(vrec_status "$pid")" ] || fail 409 "vrec is not running"
    [ -d $WEBRTC ] || fail 409 "WebRTC is off in vrec (webrtc_port=0) or vrec is too old"
    [ "${CONTENT_LENGTH:-0}" -gt 0 ] && [ "$CONTENT_LENGTH" -le 16000 ] || fail 400 "body must be an SDP offer up to 16000 bytes"
    id=w$$
    { echo "src=$src"; head -c "$CONTENT_LENGTH"; } > $WEBRTC/$id.otmp && mv -f $WEBRTC/$id.otmp $WEBRTC/$id.offer ||
        fail 500 "cannot write $WEBRTC"
    i=0
    while [ ! -f $WEBRTC/$id.answer ] && [ $i -lt 100 ]; do  # ответ ~10–50 мс
        sleep 0.05
        i=$((i + 1))
    done
    if [ ! -f $WEBRTC/$id.answer ]; then
        rm -f $WEBRTC/$id.offer
        fail 500 "no answer from vrec in 5 s"
    fi
    head -n 1 $WEBRTC/$id.answer > $TMP.st
    read -r st sess < $TMP.st
    if [ "$st" != ok ]; then
        e=$(cut -d' ' -f2- $TMP.st)
        rm -f $WEBRTC/$id.answer
        case "$e" in "too many"*) fail 503 "$e" ;; *) fail 400 "$e" ;; esac
    fi
    printf 'Status: 201 Created\r\nContent-Type: application/sdp\r\nCache-Control: no-store\r\nLocation: %s?close=%s\r\n\r\n' \
        "$SCRIPT_NAME/webrtc" "$sess"
    tail -n +2 $WEBRTC/$id.answer
    rm -f $WEBRTC/$id.answer
    exit 0
}
