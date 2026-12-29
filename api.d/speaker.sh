# cgi-bin/api: speaker, speaker/sound. Sourced from api (use speaker), not run by itself: common functions and
# variables (reply, fail, param, app_pid, $TMP, ...) are there.

# ---------- speaker (ROADMAP_SD 5.21): speaker.c in vrec, commands via /tmp/vrec.spk ----------

spk_now() {     # spk_now <pid> → /tmp/vrec.spk.json, if vrec is alive (the speaker thread writes it at start)
    [ -n "$1" ] && [ -n "$(vrec_status "$1")" ] && cat $SPKSTATE 2>/dev/null
}

sounds_json() { # own sounds (custom/sounds) and stock prompts → "sounds":[...],"stock":[...]
    printf '"sounds":['
    sep=
    for f in $SOUNDS/*.wav $SOUNDS/*.g711a; do
        [ -f "$f" ] || continue
        b=${f##*/}
        printf '%s{"name":"%s","file":"%s","size":%d}' "$sep" "${b%.*}" "$b" "$(wc -c < "$f")"
        sep=,
    done
    printf '],"stock":['
    sep=
    for d in $STOCK_VOICES; do
        for f in $d/*.g711a; do
            [ -f "$f" ] || continue
            b=${f##*/}; b=${b%.g711a}
            case " $seen " in *" $b "*) continue ;; esac
            seen="$seen $b"
            printf '%s"%s"' "$sep" "$b"
            sep=,
        done
    done
    printf ']'
}

spk_send() {    # spk_send <key=value lines> → to vrec, wait until it takes them (the thread looks every 50 ms)
    printf '%s\n' "$1" > $SPKCMD.$$ && mv -f $SPKCMD.$$ $SPKCMD || fail 500 "cannot write $SPKCMD"
    i=0
    while [ -f $SPKCMD ] && [ $i -lt 20 ]; do usleep 50000; i=$((i + 1)); done
    [ -f $SPKCMD ] && { rm -f $SPKCMD; fail 500 "vrec did not take the speaker command"; }
    usleep 100000
    case "$1" in *stop=1*|*on=0*)        # 20 ms fade-out and a tail of silence — wait for "playing":null
        i=0
        while grep -q '"playing":"' $SPKSTATE 2>/dev/null && [ $i -lt 20 ]; do usleep 50000; i=$((i + 1)); done ;;
    esac
}

do_speaker() {
    pid=$(app_pid)
    S=$(spk_now "$pid")
    if [ "$REQUEST_METHOD" = GET ]; then
        conf_json
        ss=$(jpart "$saved" spk spk_volume spk_max spk_talk_volume spk_talk_agc) || fail 500 "$JPART_ERR"
        reply 200 "{\"ok\":true,\"active\":${S:-null},\"saved\":{$ss},\"builtin\":[\"siren\",\"chime\"],$(sounds_json)}"
    fi
    need POST
    read_params
    # Settings: into vrec.conf and at once into vrec.
    : > $TMP.set
    cmd=
    for k in spk:on spk_volume:volume spk_max:max spk_talk_volume:talk_volume spk_talk_agc:talk_agc; do
        v=$(int_param ${k%%:*}) || continue
        case "$k" in
        spk:*|spk_talk_agc:*) [ "$v" = 0 ] || [ "$v" = 1 ] || fail 400 "${k%%:*} must be 0 or 1" ;;
        *) [ "$v" -ge 0 ] && [ "$v" -le 100 ] || fail 400 "${k%%:*} must be 0..100" ;;
        esac
        echo "${k%%:*}=$v" >> $TMP.set
        cmd="$cmd${cmd:+$NL}${k#*:}=$v"
    done
    changed=false
    if [ -s $TMP.set ]; then
        lock
        conf_write
    fi
    # Playback.
    if param stop > /dev/null; then
        cmd="$cmd${cmd:+$NL}stop=1"
    elif w=$(param play); then
        case "$w" in
        siren|chime) ;;
        tone:*) echo "$w" | grep -qE '^tone:[0-9]+:[0-9]+$' || fail 400 "tone must be tone:<Hz>:<ms>" ;;
        *)
            echo "$w" | grep -qE '^[A-Za-z0-9_-]{1,40}$' || fail 400 "play must be siren, chime, tone:<Hz>:<ms> or a sound name"
            found=
            for f in $SOUNDS/$w.wav $SOUNDS/$w.g711a; do [ -f "$f" ] && found=1; done
            for d in $STOCK_VOICES; do [ -f "$d/$w.g711a" ] && found=1; done
            [ -n "$found" ] || fail 404 "no sound \"$w\"; see GET $SCRIPT_NAME/speaker"
            ;;
        esac
        cmd="$cmd${cmd:+$NL}play=$w"
        for k in sec vol repeat; do
            v=$(int_param $k) || continue
            cmd="$cmd${NL}$k=$v"
        done
    fi
    [ -n "$cmd" ] || fail 400 "need play=siren|chime|tone:<Hz>:<ms>|<sound>[&sec=&vol=&repeat=], stop=1, spk=0|1, spk_volume=0..100 or spk_max=0..100"
    applied=false
    if [ -n "$S" ]; then
        spk_send "$cmd"
        applied=true
        S=$(spk_now "$pid")
    elif echo "$cmd" | grep -qE '^(play|stop)='; then
        fail 409 "vrec is not running"
    fi
    reply 200 "{\"ok\":true,\"changed\":$changed,\"applied\":$applied,\"active\":${S:-null}}"
}

do_sound() {    # POST speaker/sound?name=X (body — WAV) | POST speaker/sound?name=X&delete=1
    need POST
    name= del=
    for kv in $(echo "$QUERY_STRING" | tr '&' ' '); do
        case "$kv" in
        name=*) name=$(httpd -d "${kv#name=}") ;;
        delete=1) del=1 ;;
        esac
    done
    echo "$name" | grep -qE '^[A-Za-z0-9_-]{1,40}$' || fail 400 "name must be [A-Za-z0-9_-], up to 40 characters"
    case "$name" in siren|chime) fail 400 "\"$name\" is a built-in sound" ;; esac
    lock
    if [ -n "$del" ]; then
        [ -f $SOUNDS/$name.wav ] || [ -f $SOUNDS/$name.g711a ] || fail 404 "no sound \"$name\" in custom/sounds"
        rm -f $SOUNDS/$name.wav $SOUNDS/$name.g711a
        sync
        reply 200 "{\"ok\":true,\"deleted\":$(js "$name"),$(sounds_json)}"
    fi
    len=${CONTENT_LENGTH:-0}
    [ "$len" -gt 44 ] 2>/dev/null || fail 400 "body must be a WAV file"
    [ "$len" -le $SOUND_MAX ] || fail 400 "WAV larger than $SOUND_MAX bytes (1 minute of 16 kHz mono is ~1.9 MB: shorten or use 8 kHz)"
    n=$(ls $SOUNDS/*.wav $SOUNDS/*.g711a 2>/dev/null | wc -l)
    [ -f $SOUNDS/$name.wav ] || [ "$n" -lt $SOUND_COUNT ] || fail 400 "already $SOUND_COUNT sounds, delete one first"
    mkdir -p $SOUNDS || fail 500 "cannot create $SOUNDS"
    head -c "$len" > $TMP.wav
    [ "$(wc -c < $TMP.wav)" -eq "$len" ] || fail 400 "body is shorter than Content-Length"
    [ "$(head -c 4 $TMP.wav)" = RIFF ] && [ "$(dd if=$TMP.wav bs=1 skip=8 count=4 2>/dev/null)" = WAVE ] ||
        fail 400 "not a WAV file (RIFF/WAVE header expected); convert: ffmpeg -i in.mp3 -ac 1 -ar 16000 out.wav"
    cp $TMP.wav $SOUNDS/$name.wav.new && mv -f $SOUNDS/$name.wav.new $SOUNDS/$name.wav && sync ||
        fail 500 "cannot write $SOUNDS/$name.wav"
    reply 200 "{\"ok\":true,\"saved\":$(js "$name"),$(sounds_json)}"
}
