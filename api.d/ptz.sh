# cgi-bin/api: ptz, ptz/thumb (needs snap.sh). Sourced from api (use ptz), not run by itself: common functions and
# variables (reply, fail, param, app_pid, $TMP, ...) are there.

ptz_now() {     # ptz_now <pid> → /tmp/vrec.ptz.json, if it is from this vrec and PTZ works
    [ -n "$1" ] && grep -q "^{\"pid\":$1," $PTZSTATE 2>/dev/null && ! grep -q '"state":"off"' $PTZSTATE && cat $PTZSTATE
}

ptz_field() {   # ptz_field <axis> <field> → number from the axis object in $P
    echo "$P" | jf -e "@.$1.$2"
}

deg2steps() {   # deg2steps <axis> <degrees> → steps (rounded)
    case "$2" in ''|*[!0-9.-]*|*-*-*) fail 400 "$1 must be a number of degrees" ;; esac
    echo "$2 $(ptz_field "$1" max) $(ptz_field "$1" range_deg)" | awk '{ v = $1 * $2 / $3; printf "%d", v < 0 ? v - 0.5 : v + 0.5 }'
}

presets_json() {    # "presets":[{"slot","name","pan","tilt","zoom","thumb"}...],"boot":N from ptz.conf
    th=                                 # "slot:time" of thumbnails; thumb — file time or 0
    for f in $PTZTHUMB/[1-9].jpg; do [ -f "$f" ] && th="$th ${f##*/}:$(date -r "$f" +%s)"; done
    awk -v th="$th" 'BEGIN { n = split(th, a, " "); for (i = 1; i <= n; i++) { split(a[i], b, ":"); sub(/[.]jpg$/, "", b[1]); t[b[1] + 0] = b[2] } }
         function q(s) { gsub(/\\/, "\\\\", s); gsub(/"/, "\\\"", s); return "\"" s "\"" }
         $1 == "boot" { boot = $2 + 0; next }
         $1 ~ /^[0-9]+$/ && NF >= 4 { name = $0; sub(/^[ \t]*[^ \t]+[ \t]+[^ \t]+[ \t]+[^ \t]+[ \t]+[^ \t]+[ \t]*/, "", name)
             item[$1 + 0] = sprintf("{\"slot\":%d,\"name\":%s,\"pan\":%d,\"tilt\":%d,\"zoom\":%d,\"thumb\":%d}", $1, q(name), $2, $3, $4, t[$1 + 0]) }
         END { printf "\"presets\":["; n = 0
               for (i = 1; i <= '$PRESET_MAX'; i++) if (i in item) printf "%s%s", n++ ? "," : "", item[i]
               if (!(boot in item)) boot = 0
               printf "],\"boot\":%d", boot }' $PRESETS 2>/dev/null || printf '"presets":[],"boot":0'
}

preset_get() {      # preset_get <slot> → "pan tilt zoom" or code 1
    awk -v n="$1" '$1 == n && NF >= 4 { print $2, $3, $4; f = 1 } END { exit !f }' $PRESETS 2>/dev/null
}

preset_write() {    # preset_write <awk program over the old file> — new ptz.conf
    [ -f $PRESETS ] && tr -d '\r' < $PRESETS > $TMP.pold || : > $TMP.pold
    { echo "# custom/app/ptz.conf: PTZ presets, written by HTTP API: <slot> <pan steps> <tilt steps> <zoom grade> <name>"
      grep -v '^#' $TMP.pold | awk "$1"; } > $TMP.pnew || fail 500 "cannot build $PRESETS"
    cp $TMP.pnew $PRESETS.new && mv -f $PRESETS.new $PRESETS && sync || fail 500 "cannot write $PRESETS"
}

thumb_take() {      # thumb_take <slot>: a frame of the main sensor → $PTZTHUMB/<slot>.jpg; the error goes to $THUMB_ERR
    THUMB_ERR=
    # snapshot 5.39: a 320 wide frame straight from vrec, nothing gets into the photo archive and record=1 is not needed
    snap_get main 320 200 || { THUMB_ERR=$SNAP_ERR; return 1; }
    mkdir -p $PTZTHUMB && cp $TMP.jpg $PTZTHUMB/$1.jpg.new && mv -f $PTZTHUMB/$1.jpg.new $PTZTHUMB/$1.jpg ||
        { THUMB_ERR="cannot write $PTZTHUMB/$1.jpg"; return 1; }
    sync
}

do_thumb() {
    need GET
    read_params
    n=$(slot_param slot) || fail 400 "need slot=1..$PRESET_MAX"
    f=$PTZTHUMB/$n.jpg
    [ -f $f ] || fail 404 "no thumbnail for slot $n"
    printf 'Status: 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: %s\r\nCache-Control: max-age=86400\r\n\r\n' \
        "$(ls -ln $f | awk '{ print $5 }')"
    send_file $f
}

slot_param() {      # slot_param <name> → slot number 1..8 or error 400
    v=$(param "$1") || return 1
    case "$v" in [1-9]) [ "$v" -le $PRESET_MAX ] && { echo "$v"; return 0; } ;; esac
    fail 400 "$1 must be a slot 1..$PRESET_MAX"
}

name_param() {      # name_param → name without control characters, up to 120 bytes (40 Cyrillic letters); code 1 — no name=
    v=$(param name) || return 1
    v=$(printf '%s' "$v" | tr -d '\000-\037\177' | sed 's/^ *//; s/ *$//')
    [ ${#v} -le 120 ] || fail 400 "name is longer than 120 bytes"
    echo "$v"
}

ptz_reply() {
    reply 200 "{\"ok\":true${1:+,$1},\"ptz\":${2:-$(ptz_now "$pid" || echo null)},$(presets_json)}"
}

# Position lost (driver failure during movement, "lost" in $P): a target in steps counts from a counter that cannot be trusted, the head would
# go to the wrong place (vrec rejects such a goto itself too). Arrow moves and stop are allowed.
not_lost() {
    case "$P" in *'"lost":true'*) fail 409 "PTZ lost the head position (motor driver error during a move): restart video to home, then $1" ;; esac
}

do_presets() {      # save / goto / rename / del / boot; did not return — not about presets
    if n=$(slot_param save); then
        [ -n "$P" ] || fail 409 "PTZ is off or vrec is not running"
        echo "$P" | grep -q '"state":"idle"' || fail 409 "PTZ is not idle (homing or moving), try again when it stops"
        not_lost save
        pa=$(ptz_field pan pos) ta=$(ptz_field tilt pos)
        z=$(zoom_now "$pid" | jf -e '@.target')
        name=$(name_param) || name=$(preset_get "$n" > /dev/null && awk -v n="$n" '$1 == n { sub(/^[ \t]*[^ \t]+[ \t]+[^ \t]+[ \t]+[^ \t]+[ \t]+[^ \t]+[ \t]*/, ""); print }' $PRESETS)
        [ -n "$name" ] || name="Position $n"
        lock
        LINE="$n $pa $ta ${z:-0} $name"
        export LINE
        preset_write "\$1 != $n { print } END { print ENVIRON[\"LINE\"] }"
        rm -f $PTZTHUMB/$n.jpg          # the old thumbnail is from another position
        thumb_take "$n"
        ptz_reply "\"saved\":$n,\"thumb_error\":$(js "$THUMB_ERR")"
    elif n=$(slot_param goto); then
        [ -n "$P" ] || fail 409 "PTZ is off or vrec is not running"
        not_lost "go to the preset"
        set -- $(preset_get "$n") || fail 404 "slot $n is empty"
        [ $# -ge 3 ] || fail 404 "slot $n is empty"
        cmd="goto $1 $2" zg=$3
        if [ "$zg" -gt 0 ] && [ -n "$(zoom_now "$pid")" ]; then     # zoom step of the slot, as POST zoom
            lock
            echo "zoom=$zg" > $TMP.set
            conf_write
            echo "$zg" > $ZOOMCMD.tmp && mv -f $ZOOMCMD.tmp $ZOOMCMD && kill -USR1 "$pid" || fail 500 "cannot signal vrec"
        fi
        return 1                        # from here on as an ordinary goto command
    elif n=$(slot_param thumb); then
        [ -n "$P" ] || fail 409 "PTZ is off or vrec is not running"
        not_lost "take the thumbnail"
        set -- $(preset_get "$n")
        [ $# -ge 3 ] || fail 404 "slot $n is empty"
        lock
        wait_z=0
        if [ "$3" -gt 0 ] && [ -n "$(zoom_now "$pid")" ] &&
           [ "$(zoom_now "$pid" | jf -e '@.target')" != "$3" ]; then
            echo "zoom=$3" > $TMP.set
            conf_write
            echo "$3" > $ZOOMCMD.tmp && mv -f $ZOOMCMD.tmp $ZOOMCMD && kill -USR1 "$pid" || fail 500 "cannot signal vrec"
            wait_z=1
        fi
        echo "goto $1 $2" > $PTZCMD.$$ && mv -f $PTZCMD.$$ $PTZCMD || fail 500 "cannot write $PTZCMD"
        i=0                             # arrive: the command is taken, the axis stands on the target (up to 40 s)
        while [ $i -lt 400 ]; do
            sleep 0.1
            i=$((i + 1))
            [ -f $PTZCMD ] && continue
            P=$(ptz_now "$pid")
            echo "$P" | grep -q '"state":"idle"' && [ "$(ptz_field pan pos)" = "$1" ] && [ "$(ptz_field tilt pos)" = "$2" ] && break
        done
        [ $i -lt 400 ] || fail 500 "PTZ did not reach slot $n in 40 s"
        sleep $((1 + wait_z))           # exposure after movement, zoom animation
        thumb_take "$n" || fail 500 "thumbnail: $THUMB_ERR"
        ptz_reply "\"thumb\":$n"
    elif n=$(slot_param rename); then
        name=$(name_param) || fail 400 "need name="
        [ -n "$name" ] || fail 400 "name is empty"
        preset_get "$n" > /dev/null || fail 404 "slot $n is empty"
        lock
        NAME=$name
        export NAME
        preset_write "\$1 == $n { print \$1, \$2, \$3, \$4, ENVIRON[\"NAME\"]; next } { print }"
        ptz_reply "\"renamed\":$n"
    elif n=$(slot_param del); then
        preset_get "$n" > /dev/null || fail 404 "slot $n is empty"
        lock
        preset_write "\$1 != $n && !(\$1 == \"boot\" && \$2 == $n) { print }"
        rm -f $PTZTHUMB/$n.jpg
        ptz_reply "\"deleted\":$n"
    elif v=$(param boot); then
        case "$v" in [0-9]) [ "$v" -le $PRESET_MAX ] || fail 400 "boot must be 0..$PRESET_MAX" ;; *) fail 400 "boot must be 0..$PRESET_MAX" ;; esac
        [ "$v" = 0 ] || preset_get "$v" > /dev/null || fail 404 "slot $v is empty"
        lock
        preset_write "\$1 != \"boot\" { print } END { if ($v) print \"boot $v\" }"
        ptz_reply "\"boot\":$v"
    else
        return 2
    fi
}

do_ptz() {
    pid=$(app_pid)
    P=$(ptz_now "$pid")
    if [ "$REQUEST_METHOD" = GET ]; then
        ptz_reply "" "${P:-null}"
    fi
    need POST
    read_params
    cmd=
    do_presets                          # goto=N sets $cmd and returns here
    [ -n "$P" ] || fail 409 "PTZ is off or vrec is not running; enable it: POST $SCRIPT_NAME/video?ptz=1"
    # Directions are relative to the picture: with a 180° rotation (rotate=1) the axes are reversed.
    flip= prev=
    eval "$(vrec_status "$pid" | jfv -e 'flip=@.config.rotate' -e 'prev=@.config.ptz_pan_reverse')"
    dir_fix() {         # picture is rotated — both axes reversed; ptz_pan_reverse — left/right as well
        d=$1
        if [ "$flip" = 1 ]; then
            case "$d" in left) d=right ;; right) d=left ;; up) d=down ;; down) d=up ;; esac
        fi
        if [ "$prev" = 1 ]; then
            case "$d" in left) d=right ;; right) d=left ;; esac
        fi
        echo "$d"
    }
    if [ -n "$cmd" ]; then
        :
    elif param stop > /dev/null; then
        cmd=stop
    elif d=$(param move); then
        case "$(dir_fix "$d")" in
        left) cmd="move -1 0" ;; right) cmd="move 1 0" ;; up) cmd="move 0 1" ;; down) cmd="move 0 -1" ;;
        *) fail 400 "move must be left|right|up|down" ;;
        esac
    elif d=$(param step); then
        deg=$(param deg) || deg=10
        d=$(dir_fix "$d")
        case "$d" in left|right) ax=pan ;; up|down) ax=tilt ;; *) fail 400 "step must be left|right|up|down" ;; esac
        n=$(deg2steps $ax "$deg")
        [ "$n" -gt 0 ] || n=1
        case "$d" in left|down) n=-$n ;; esac
        [ $ax = pan ] && cmd="step $n 0" || cmd="step 0 $n"
    elif dp=$(int_param dpan) || dt=$(int_param dtilt); then
        dt=$(int_param dtilt) || dt=0
        cmd="step ${dp:-0} $dt"
    else
        pa=-1 ta=-1
        if v=$(param pan); then pa=$(deg2steps pan "$v"); fi
        if v=$(param tilt); then ta=$(deg2steps tilt "$v"); fi
        if v=$(int_param pan_steps); then pa=$v; fi
        if v=$(int_param tilt_steps); then ta=$v; fi
        [ "$pa" != -1 ] || [ "$ta" != -1 ] ||
            fail 400 "need pan=&tilt= (degrees), pan_steps=&tilt_steps=, step=left|right|up|down, dpan=&dtilt=, move=... or stop=1"
        [ "$pa" -ge -1 ] 2>/dev/null && [ "$ta" -ge -1 ] 2>/dev/null || fail 400 "position must not be negative"
        not_lost "move to a position"
        cmd="goto $pa $ta"
    fi
    echo "$cmd" > $PTZCMD.$$ && mv -f $PTZCMD.$$ $PTZCMD || fail 500 "cannot write $PTZCMD"
    i=0                                 # the PTZ thread takes a command once every 20 ms
    while [ -f $PTZCMD ] && [ $i -lt 20 ]; do usleep 50000; i=$((i + 1)); done
    [ -f $PTZCMD ] && fail 500 "vrec did not take the PTZ command"
    usleep 60000                        # and writes the state after the move has started
    ptz_reply "\"command\":$(js "$cmd")"
}
