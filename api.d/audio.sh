# cgi-bin/api: GET|POST audio, GET audio/level. Sourced from api (use audio), not run by itself: common functions and
# variables (reply, fail, param, app_pid, $TMP, ...) are there.

do_audio() {
    pid=$(app_pid)
    if [ "$1" = level ]; then
        need GET
        lv=
        [ -n "$(vrec_status "$pid")" ] && lv=$(cat $LEVEL 2>/dev/null)
        reply 200 "{\"ok\":true,\"level\":${lv:-null}}"
    fi
    active=$(json_obj audio "$pid")
    if [ "$REQUEST_METHOD" = GET ]; then
        conf_json
        sa=$(jpart "$saved" audio mic_gain audio_record audio_live agc agc_target agc_max_gain agc_speed agc_noise_floor) || fail 500 "$JPART_ERR"
        lv=$(cat $LEVEL 2>/dev/null)
        reply 200 "{\"ok\":true,\"active\":${active:-null},\"saved\":{$sa},\"level\":${lv:-null},\"codecs\":[\"off\",\"aac\",\"g711a\"],\"mic_gain_max\":31}"
    fi
    need POST
    read_params
    : > $TMP.set
    a=$(param audio) && {
        case "$a" in
        off) echo "audio=off" >> $TMP.set ;;
        aac) printf 'audio=aac\naudio_rate=16000\n' >> $TMP.set ;;
        g711a) printf 'audio=g711a\naudio_rate=8000\n' >> $TMP.set ;;
        *) fail 400 "audio must be off, aac or g711a" ;;
        esac
    }
    g=$(int_param mic_gain) && {
        [ "$g" -ge 0 ] && [ "$g" -le 31 ] || fail 400 "mic_gain must be 0..31 (dB)"
        echo "mic_gain=$g" >> $TMP.set
    }
    : > $TMP.live
    for k in audio_record audio_live agc agc_target agc_max_gain agc_speed agc_noise_floor; do
        v=$(param $k) || continue
        case "$k:$v" in
        audio_record:[01]|audio_live:[01]|agc:[01]) ;;
        audio_*|agc:*) fail 400 "$k must be 0 or 1" ;;
        *:|*:-|*:*[!0-9-]*|*:?*-*) fail 400 "$k must be an integer" ;;
        esac
        echo "$k=$v" >> $TMP.set
        echo "$k=$v" >> $TMP.live
    done
    [ -n "$g" ] && echo "mic_gain=$g" >> $TMP.live
    [ -s $TMP.set ] || fail 400 "need audio=off|aac|g711a, mic_gain=0..31, audio_record=0|1 or audio_live=0|1"
    lock
    conf_write
    cur=$(echo "$active" | jf -e '@.codec')
    restarted=false applied=false
    if [ -n "$a" ] && [ "$a" != "${cur:-off}" ] && is_vrec; then
        run_app restart
        restarted=true
        if ! wait_vrec; then
            if [ -s $TMP.old ]; then cp $TMP.old $CONF.new && mv -f $CONF.new $CONF; else rm -f $CONF; fi
            sync
            run_app restart
            wait_vrec && back=running || back="also failed"
            fail 500 "new audio settings did not start, previous vrec.conf restored ($back)" "\"detail\":$(js "$WHY")"
        fi
    elif [ -s $TMP.live ] && [ "${cur:-off}" != off ]; then
        cp $TMP.live $AUDIOCMD.tmp && mv -f $AUDIOCMD.tmp $AUDIOCMD || fail 500 "cannot write $AUDIOCMD"
        applied=true
    fi
    reply 200 "{\"ok\":true,\"changed\":$changed,\"restarted\":$restarted,\"applied\":$applied}"
}
