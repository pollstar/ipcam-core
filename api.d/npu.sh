# cgi-bin/api: npu, npu/frame, npu/models. Sourced from api (use npu), not run by itself: common functions and
# variables (reply, fail, param, app_pid, $TMP, ...) are there.

# NPU models (ROADMAP_SD 5.37): stock ones in /usr/bin/ai and own ones on the card in custom/app/models, files *.nb (VeriSilicon) and *.nbg (Fullhan).
NPU_MODEL_DIRS="/usr/bin/ai $APPDIR/models"

do_npu_models() {
    need GET
    list=
    for d in $NPU_MODEL_DIRS; do
        for f in "$d"/*.nb "$d"/*.nbg; do
            [ -f "$f" ] || continue
            case "$f" in *[\"\\]*) continue ;; esac
            sz=$(ls -ln "$f" | awk '{ print $5 }')
            list="$list{\"path\":$(js "$f"),\"name\":$(js "$(basename "${f%.nb*}")"),\"size\":${sz:-0},\"stock\":$([ "$d" = /usr/bin/ai ] && echo true || echo false)},"
        done
    done
    reply 200 "{\"ok\":true,\"dirs\":[\"/usr/bin/ai\",$(js "$APPDIR/models")],\"models\":[${list%,}]}"
}

do_npu() {
    need GET
    pid=$(app_pid)
    np=$(json_obj npu "$pid")
    ng=$(json_obj npu_gun "$pid")
    [ "$1" = frame ] || reply 200 "{\"ok\":true,\"npu\":${np:-null},\"npu_gun\":${ng:-null}}"
    read_params
    src=$(param src) || src=main
    case "$src" in
    main) req=$NPUREQ frame=$NPUFRAME boxf=$NPUBOXES ;;
    gun) req=${NPUREQ}_gun frame=${NPUFRAME%.nv12}_gun.nv12 boxf=${NPUBOXES%.json}_gun.json np=$ng ;;
    *) fail 400 "src must be main or gun" ;;
    esac
    # still=1 (mask editor): a main stream frame taken when the head has stood still for 0.5 s — the mask is tied to it.
    # Own files: the live view and zones (without still) receive frames during movement too.
    still=$(param still) || still=0
    if [ "$still" = 1 ] && [ $src = main ]; then
        req=${NPUREQ}_still frame=${NPUFRAME%.nv12}_still.nv12 boxf=${NPUBOXES%.json}_still.json
    else
        still=0
    fi
    case "$np" in
    *'"state":"running"'*) ;;
    *) fail 409 "NPU on $src is not running; enable it: POST $SCRIPT_NAME/video?npu=1 (gun: npu_gun=1, gun=1)" ;;
    esac
    # Request to vrec: after the next pass of this sensor (once per 1/npu_rate s) it writes the boxes, then the frame
    # and removes the request.
    rm -f $frame $boxf
    : > $req
    i=0 mv=
    while [ ! -f $frame ] && [ $i -lt 30 ]; do
        # the head was moving during the wait — vrec holds the main frame until 0.5 s of standstill (the reason for refusal is below)
        [ $still = 1 ] && [ -z "$mv" ] && grep -q "^{\"pid\":$pid,.*\"moving\":true" $PTZSTATE 2>/dev/null && mv=1
        sleep 0.1
        i=$((i + 1))
    done
    if [ ! -f $frame ]; then
        rm -f $req
        # still=1: vrec gives the frame only when the head has stood still for 0.5 s (a frame taken during movement is no good for masks)
        [ -n "$mv" ] && fail 409 "the head is moving: no still frame in 3 s, retry when it stops"
        fail 500 "no NPU frame ($src) from vrec in 3 s"
    fi
    w= h=
    boxes=$(jf -i $boxf -e '@.boxes')
    eval "$(jfv -i $boxf -e 'w=@.w' -e 'h=@.h')"
    size=${w:+${h:+${w}x$h}}
    printf 'Status: 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %s\r\nX-Npu-Boxes: %s\r\nX-Npu-Size: %s\r\nCache-Control: no-store\r\n\r\n' \
        "$(ls -ln $frame | awk '{ print $5 }')" "${boxes:-[]}" "${size:-320x192}"
    send_file $frame
}
