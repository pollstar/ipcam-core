# cgi-bin/api: GET|POST osd. Sourced from api (use osd), not run by itself: common functions and
# variables (reply, fail, param, app_pid, $TMP, ...) are there.

# A new shape of a main mask without @pan,tilt (page from the browser cache, manual POST) — tie it to the current position
# of the head, if the head is standing after homing: otherwise the mask stays at its place in the frame and on rotation does not move with the scene (like zones, zones.sh).
# Masks move, but the position cannot be obtained (head is moving, homing, PTZ off, lost, vrec not running) — refusal (code 1, reason in
# $TMP.why), not a new shape without @: it would stay at its place in the frame and after a rotation would uncover what was hidden. A shape without @
# that is already in the saved mask ($saved) passes as is: it is already at its place in the frame, and deleting neighbouring ones is always possible.
mask_at() {     # mask_at <mask value> → the same with @pan,tilt for new shapes without it
    mask_new "$1" || { echo "$1"; return 0; }      # no new shapes without @ — as is
    # vrec does not move masks (ptz=0 or ptz_pan_shift = ptz_tilt_shift = 0) — @ is not needed, the page does not send it either
    case "$active" in *'"mask_shift":null'*) active= ;; esac    # vrec is still starting: the shift is not set
    if [ -n "$active" ]; then
        sh=$(echo "$active" | jf -e '@.mask_shift[0]' -e '@.mask_shift[1]' | awk '$1 != 0 { n++ } END { print n + 0 }')
    else                # vrec is not running — the shift from vrec.conf ($saved — before the call, not in a subshell)
        sh=$(conf_follow)
    fi
    [ "$sh" -gt 0 ] || { echo "$1"; return 0; }
    if [ -z "$active" ]; then
        if [ -n "$pid" ]; then why="vrec is starting, retry in a few seconds"; else why="vrec is not running; start video"; fi
        echo "head position unknown: $why, or send the mask with @pan,tilt" > $TMP.why; return 1
    fi
    P=$(grep "^{\"pid\":$pid," $PTZSTATE 2>/dev/null)
    why=
    [ -f $PTZCMD ] && why="head is about to move (PTZ command pending)"   # the command is not taken yet: the position is the old one
    [ -n "$why" ] || case "$P" in
    '') why="no PTZ state" ;;
    *'"lost":true'*) why="PTZ lost the position (motor driver error during a move), restart vrec to home" ;;
    *'"state":"off"'*) why="PTZ off" ;;
    *'"state":"error"'*) why="PTZ error" ;;
    esac                # a driver error on a standing head does not throw off the position (like ptz_now in vrec)
    [ -n "$why" ] || case "$P" in *'"homed":true'*) ;; *) why="no homing yet" ;; esac
    [ -n "$why" ] || case "$P" in *'"state":"idle"'*) ;; *) why="head is moving or homing" ;; esac
    if [ -z "$why" ]; then
        at="@$(echo "$P" | jf -e '@.pan.pos'),$(echo "$P" | jf -e '@.tilt.pos')"
        case "$at" in @[0-9]*,[0-9]*) ;; *) why="no position in PTZ state" ;; esac
    fi
    [ -z "$why" ] || { echo "head position unknown ($why): retry when the head stands still, or send the mask with @pan,tilt" > $TMP.why; return 1; }
    # @ — only for new shapes: one saved without @ stays at its place in the frame on purpose (edge of the housing) — it stays so
    echo "$1" | awk -v at="$at" -v old="$(echo "$saved" | jf -e '@.mask')" 'BEGIN { FS = OFS = ";"; n = split(old, o, ";"); for (i = 1; i <= n; i++) have[o[i]] = 1 }
        { for (i = 1; i <= NF; i++) if ($i != "" && index($i, "@") == 0 && !($i in have)) $i = $i at } 1'
}
conf_follow() { # main masks move with the head according to $saved (vrec.conf): 1 or 0
    echo "$saved" | jf -e '@.ptz' -e '@.ptz_pan_shift' -e '@.ptz_tilt_shift' |
        awk 'NR == 1 { on = $1 != 0 && $1 != "false" } NR > 1 && $1 != 0 { n++ } END { print on && n ? 1 : 0 }'
}
mask_new() {    # mask_new <mask value>: code 0 — there is a shape without @ that is not in the saved mask ($saved)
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
        mf=false; [ "$(conf_follow)" = 1 ] && mf=true      # mask_follow: whether masks move according to vrec.conf (vrec is not running)
        reply 200 "{\"ok\":true,\"saved\":{${so}},\"active\":${active:-null},\"mask_follow\":$mf,\"items\":[\"time\",\"text\",\"res\",\"fps\",\"kbps\",\"rec\",\"file\",\"boxes\"],\"pos\":[\"tl\",\"tr\",\"bl\",\"br\"]}"
    fi
    need POST
    read_params
    # Checks that do not depend on what is saved (400) come before lock: a wrong request gets its own reason, not 409
    # "another request is changing the camera".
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
    lock                                # mask_at: position, shift and saved mask — under the same lock as the write
    pid=$(app_pid)
    active=$(json_obj osd "$pid")
    # For mask_at: the saved mask and shift (vrec is not running) — without refusal: an old vrec.conf that does not pass
    # the check must not prevent fixing it (conf_write will check the new file); empty — all shapes without @ are new.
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
        echo "$k=$v" >> $TMP.set        # empty value: the key is removed from vrec.conf, the default will apply
    done
    conf_write                          # check — vrec -T (composition of osd_items, text characters)
    # On the fly — the values as vrec will see them from the new vrec.conf (empty → default).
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
