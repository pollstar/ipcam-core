# cgi-bin/api: npu, npu/frame, npu/models. Подключается из api (use npu), сам не запускается: общие функции и
# переменные (reply, fail, param, app_pid, $TMP, ...) — там.

# Модели NPU (ROADMAP_SD 5.37): стоковые в /usr/bin/ai и свои на карте в custom/app/models, файлы *.nb (VeriSilicon) и *.nbg (Fullhan).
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
    # still=1 (редактор масок): кадр основного, снятый, когда голова простояла 0,5 с — к нему привязывают маску.
    # Свои файлы: живой просмотр и зоны (без still) получают кадры и на ходу.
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
    # Запрос vrec: после ближайшего прогона этого сенсора (раз в 1/npu_rate с) он пишет рамки, затем кадр
    # и удаляет запрос.
    rm -f $frame $boxf
    : > $req
    i=0 mv=
    while [ ! -f $frame ] && [ $i -lt 30 ]; do
        # голова ехала за время ожидания — vrec держит кадр основного до 0,5 с стоянки (причина отказа ниже)
        [ $still = 1 ] && [ -z "$mv" ] && grep -q "^{\"pid\":$pid,.*\"moving\":true" $PTZSTATE 2>/dev/null && mv=1
        sleep 0.1
        i=$((i + 1))
    done
    if [ ! -f $frame ]; then
        rm -f $req
        # still=1: vrec отдаёт кадр, только когда голова простояла 0,5 с (кадр хода не годится для масок)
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
