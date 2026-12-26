# cgi-bin/api: storage, files, files/days, files/delete, file. Подключается из api (use files), сам не запускается: общие функции и
# переменные (reply, fail, param, app_pid, $TMP, ...) — там.

STORECMD=/tmp/vrec.store        # store.c в vrec: настройки раздела на ходу, rescan=1 — пересчёт с карты (5.33)

# GET — состояние раздела; POST ?min_free_mb=&min_free_pct=&max_rec_mb=&keep_days=&full_policy=oldest|all|stop|photo —
# в vrec.conf (проверка — vrec -T) и в работающий vrec без перезапуска (через $STORECMD, применится за ~5 с).
do_storage() {
    pid=$(app_pid)
    if [ "$REQUEST_METHOD" = GET ]; then
        st=$(json_obj storage "$pid")
        reply 200 "{\"ok\":true,\"storage\":${st:-null}}"
    fi
    need POST
    read_params
    : > $TMP.set
    keys=
    for k in min_free_mb min_free_pct max_rec_mb keep_days full_policy; do
        v=$(param $k) || continue
        case "$k:$v" in
        full_policy:oldest|full_policy:all|full_policy:stop|full_policy:photo) ;;
        full_policy:*) fail 400 "full_policy must be oldest, all, stop or photo" ;;
        *:*[!0-9]*|*:) fail 400 "$k must be a number" ;;
        esac
        echo "$k=$v" >> $TMP.set
        keys="$keys $k"
    done
    [ -s $TMP.set ] || fail 400 "need min_free_mb, min_free_pct, max_rec_mb, keep_days or full_policy"
    lock
    conf_write                          # диапазоны проверяет vrec -T
    : > $TMP.live
    for k in $keys; do
        live_val $k
        echo "$k=$v" >> $TMP.live
    done
    applied=false
    if [ -n "$(vrec_status "$pid")" ]; then
        cat $TMP.live >> $STORECMD.tmp && mv -f $STORECMD.tmp $STORECMD || fail 500 "cannot write $STORECMD"
        applied=true
    fi
    reply 200 "{\"ok\":true,\"changed\":$changed,\"applied\":$applied}"
}

# POST files/delete?what=all|video|photo & (from=&to= | undated=1 | all=1) [&dry=1] — удалить свои записи (5.33):
# за период (ГГГГММДД[ччмм[сс]], как в GET files), без времени (имена до 2023 — сняты до установки часов) или все.
# Файлы, которые vrec пишет сейчас, не трогаются. С миниатюрами. dry=1 — только посчитать. Ответ: videos, photos, mb.
do_delete() {
    need POST
    read_params
    rec_dir
    if name=$(param name); then                 # один файл: name=video/<день>/<файл>|photo/<день>/<файл>
        echo "$name" | grep -qE '^(video/[0-9]{8}/[0-9]{8}_[0-9]{6}[a-z0-9_]*[.](ts|h264)|photo/[0-9]{8}/[0-9]{6}[a-z0-9_]*[.]jpg)$' ||
            fail 400 "bad name"
        f=$REC/$name
        [ -f "$f" ] || fail 404 "no $name"
        vrec_status "$(app_pid)" | grep -q "\"file\":\"$f\"" && fail 409 "$name is being recorded now"
        lock
        t=$REC/thumb/$name
        case "$name" in video/*) t=${t%.*}.jpg ;; esac
        mb=$(ls -ln "$f" | awk '{ printf "%.1f", $5 / 1048576 }')
        rm -f "$f" || fail 500 "cannot delete $name"
        rm -f "$t"
        rmdir "${f%/*}" "${t%/*}" 2>/dev/null   # день опустел — убрать каталоги дня
        sync
        [ -n "$(vrec_status "$(app_pid)")" ] && echo rescan=1 >> $STORECMD
        case "$name" in video/*) v=1 p=0 ;; *) v=0 p=1 ;; esac
        reply 200 "{\"ok\":true,\"dry\":false,\"videos\":$v,\"photos\":$p,\"mb\":$mb,\"skipped_open\":0}"
    fi
    what=$(param what) || what=all
    case "$what" in all|video|photo) ;; *) fail 400 "what must be all, video or photo" ;; esac
    if [ "$(param all)" = 1 ]; then :
    elif [ "$(param undated)" = 1 ]; then TO=20221231235959
    else
        for k in from to; do
            v=$(param $k) && [ -n "$v" ] || fail 400 "need from= and to=, undated=1 or all=1"
            echo "$v" | grep -qE '^[0-9]{8}([0-9]{4}([0-9]{2})?)?$' || fail 400 "$k must be YYYYMMDD[hhmm[ss]]"
            if [ $k = from ]; then FROM=$(when "$v" 00000000000000); else TO=$(when "$v" 99999999235959); fi
        done
    fi
    dry=$(param dry) || dry=0
    # открытые сейчас файлы — из /tmp/vrec.json ("file":"<путь>" у конвейеров). Пустая строка первой: файл не пустой,
    # иначе NR == FNR и на списке удаления — всё ушло бы в «открытые»
    { echo; vrec_status "$(app_pid)" | jf -e '@.file' -e '@.gun.file' | grep .; } > $TMP.open
    : > $TMP.del
    # ls -ln — только каталогов дней периода (stat каждого файла; см. names)
    d0=${FROM:0:8} d1=${TO:0:8}
    for k in video photo; do
        [ $what = all ] || [ $what = $k ] || continue
        if [ $k = video ]; then re=$RE_VIDEO kp=; else re=$RE_PHOTO; fi
        rec_days $k
        for d in $DAYS; do
            [ "$d" -ge "$d0" ] && [ "$d" -le "$d1" ] || continue
            [ $k = photo ] && kp=$d
            ls -ln "$REC/$k/$d" 2>/dev/null | awk -v kp="$kp" -v from="$FROM" -v to="$TO" "$(re_awk "$KEYF" "$re")" |
                awk -v t=${k%${k#?}} -v d="$REC/$k/$d" '{ print t, d "/" $1, $2 }' >> $TMP.del
        done
    done
    # без открытых
    awk 'NR == FNR { o[$0] = 1; next } !($2 in o)' $TMP.open $TMP.del > $TMP.del2
    skipped=$(($(wc -l < $TMP.del) - $(wc -l < $TMP.del2)))
    sum=$(awk '{ n[$1]++; b += $3 } END { printf "\"videos\":%d,\"photos\":%d,\"mb\":%.1f", n["v"], n["p"], b / 1048576 }' $TMP.del2)
    [ "$dry" = 1 ] && reply 200 "{\"ok\":true,\"dry\":true,$sum,\"skipped_open\":$skipped}"
    lock
    # файл и его миниатюра: video/<день>/<имя>.ts → thumb/video/<день>/<имя>.jpg, photo/<день>/<имя> → thumb/photo/<день>/<имя>
    awk -v r="$REC" '{ f = $2; print f; t = f; sub("^" r "/", r "/thumb/", t); if ($1 == "v") sub(/[.][a-z0-9]+$/, ".jpg", t); print t }' \
        $TMP.del2 | xargs -r rm -f
    for k in video photo; do                    # пустые дни
        rec_days $k
        for d in $DAYS; do rmdir "$REC/$k/$d" "$REC/thumb/$k/$d" 2>/dev/null; done
    done
    sync
    [ -n "$(vrec_status "$(app_pid)")" ] && echo rescan=1 >> $STORECMD   # store пересчитает раздел за ~5 с
    reply 200 "{\"ok\":true,\"dry\":false,$sum,\"skipped_open\":$skipped}"
}

RE_VIDEO='^[0-9]{8}_[0-9]{6}[a-z0-9_]*[.](ts|h264)$'
RE_PHOTO='^[0-9]{6}[a-z0-9_]*[.]jpg$'

rec_dir() {     # точка монтирования раздела записей или ошибка 409
    REC=
    read -r REC < /tmp/rec.ready 2>/dev/null
    [ -n "$REC" ] && [ -d "$REC" ] || fail 409 "recordings partition is not mounted"
}

# Период (5.33): FROM, TO — ГГГГММДДччммсс включительно; ключ файла — время из имени: у видео ГГГГММДД_ччммсс…,
# у фото ГГГГММДД (каталог дня, $kp) + ччммсс…. И видео, и фото лежат по каталогам дней: <раздел>/video|photo/ГГГГММДД/
FROM=0 TO=99999999999999
KEYF='$NF ~ /@RE@/ { k = kp != "" ? kp substr($NF, 1, 6) : substr($NF, 1, 8) substr($NF, 10, 6); if (k >= from && k <= to) print $NF, $5 }'
D8='[0-9][0-9][0-9][0-9][0-9][0-9][0-9][0-9]'

# re_awk <программа с /@RE@/> <регулярка> → программа с регуляркой в тексте. busybox awk компилирует регулярку
# из переменной (-v re=, $0 ~ re) заново на каждой строке: 800 имён фото — 1 с вместо 0,08 (5.6).
re_awk() { printf '%s%s%s\n' "${1%%@RE@*}" "$2" "${1#*@RE@}"; }

# names <каталог> [приставка] — имена файлов каталога по строке, по возрастанию, без stat: глоб читает только сам
# каталог. ls (и без -l) делает stat каждого имени, а vfat ищет имя перебором каталога: 3100 видео при 60 МБ памяти —
# 32 с на холодную, глоб — 0,15 с. Пустой каталог даёт строку "<приставка>*" — регулярки имён её не пропускают.
names() { ( cd "$1" 2>/dev/null && printf "$2%s\n" * ); }

# dirs_names <каталог>… — names каталогов дней подряд, перед каждым заголовок "<каталог>:", как у ls нескольких каталогов
dirs_names() { for d; do echo "$d:"; names "$d"; done; }

rec_days() {    # rec_days video|photo → $DAYS: каталоги дней (ГГГГММДД) по возрастанию
    DAYS=
    for d in $(names "$REC/$1"); do
        case "$d" in $D8) DAYS="$DAYS $d" ;; esac
    done
}

# Список одним проходом (5.6: раньше — два ls и по 5–6 процессов на каталог, до 3 с и 1 МБ). Вход — dirs_names
# каталогов дней (перед каждым — заголовок "<путь>/ГГГГММДД:"). Имена идут по возрастанию, то есть по времени. Выход: первая строка — сколько
# файлов в периоде FROM..TO, дальше страница — "<имя от раздела>", новые первыми, первые off пропущены. Размеры —
# потом и только у страницы (stat на vfat дорог, см. names). В памяти только последние off + lim имён (кольцо m = off + lim + 1).
LIST_AWK='/^\/.*:$/ { day = $0; sub(/:$/, "", day); sub(/.*\//, "", day); next }
$NF ~ /@RE@/ {
    if (photo) { k = day substr($NF, 1, 6); p = "photo/" day "/" } else { k = substr($NF, 1, 8) substr($NF, 10, 6); p = "video/" day "/" }
    if (k < from || k > to) next
    n++; r[n % m] = p $NF
}
END { print n + 0; for (i = n - off; i > n - off - lim && i > 0; i--) print r[i % m] }'

# Сколько видео и фото по дням: одним awk на вид, без процесса на каждый день.
files_days() {
    rec_days video
    dirs=
    for d in $DAYS; do dirs="$dirs $REC/video/$d"; done
    v=
    [ -z "$dirs" ] || v=$(dirs_names $dirs | awk "$(re_awk '$0 ~ /@RE@/ { d = substr($0, 1, 8); if (d != p) o[++k] = p = d; c[d]++ }
        END { for (i = 1; i <= k; i++) printf "%s\"%s\":%d", (i > 1 ? "," : ""), o[i], c[o[i]] }' "$RE_VIDEO")")
    rec_days photo
    dirs=
    for d in $DAYS; do dirs="$dirs $REC/photo/$d"; done
    ph=
    [ -z "$dirs" ] || ph=$(dirs_names $dirs | awk "$(re_awk '
        /^\/.*:$/ { day = $0; sub(/:$/, "", day); sub(/.*\//, "", day); next }
        $0 ~ /@RE@/ { if (!(day in c)) o[++k] = day; c[day]++ }
        END { for (i = 1; i <= k; i++) printf "%s\"%s\":%d", (i > 1 ? "," : ""), o[i], c[o[i]] }' "$RE_PHOTO")")
    reply 200 "{\"ok\":true,\"video\":{$v},\"photo\":{$ph}}"
}

# GET files: страницы — offset (сколько самых новых пропустить), total — всего в выборке; период — from, to
# (ГГГГММДД[ччмм[сс]], включительно; day=ГГГГММДД — один день). GET files/days — сколько видео и фото по дням.
# thumb — есть миниатюра thumb/<имя с .jpg>, страница берёт её как /rec/thumb/<имя .jpg>. Каталоги — только чтением
# имён (names); размеры (ls -ln) и миниатюры — только у файлов страницы.
do_files() {
    need GET
    read_params
    rec_dir
    [ "$1" = days ] && files_days
    n=$(param limit) || n=50
    case "$n" in ''|*[!0-9]*) fail 400 "limit must be a number" ;; esac
    [ "$n" -le 1000 ] || n=1000
    off=$(param offset) || off=0
    case "$off" in ''|*[!0-9]*) fail 400 "offset must be a number" ;; esac
    if d=$(param day) && [ -n "$d" ]; then
        case "$d" in $D8) ;; *) fail 400 "day must be YYYYMMDD" ;; esac
        FROM=${d}000000 TO=${d}235959
    fi
    for k in from to; do
        v=$(param $k) && [ -n "$v" ] || continue
        case "$v" in *[!0-9]*) v=x ;; esac
        case ${#v} in 8|12|14) ;; *) fail 400 "$k must be YYYYMMDD[hhmm[ss]]" ;; esac
        if [ $k = from ]; then FROM=$(when "$v" 00000000000000); else TO=$(when "$v" 99999999235959); fi
    done
    per="\"from\":\"$FROM\",\"to\":\"$TO\""
    case "$(param dir)" in
    ''|video) dir=video photo=0 re=$RE_VIDEO ;;
    photo) dir=photo photo=1 re=$RE_PHOTO ;;
    *) fail 400 "dir must be video or photo" ;;
    esac
    dirs= dl=
    rec_days $dir
    d0=${FROM:0:8} d1=${TO:0:8}
    for d in $DAYS; do
        dl="\"$d\"${dl:+,$dl}"              # все дни, новые первыми
        [ "$d" -ge "$d0" ] && [ "$d" -le "$d1" ] || continue
        dirs="$dirs $REC/$dir/$d"
    done
    [ $photo = 1 ] && per="\"days\":[$dl],$per"
    total=0 list=
    if [ -n "$dirs" ]; then
        dirs_names $dirs |
            awk -v photo=$photo -v from="$FROM" -v to="$TO" \
            -v off="$off" -v lim="$n" -v m=$((off + n + 1)) "$(re_awk "$LIST_AWK" "$re")" > $TMP.pg
        read -r total < $TMP.pg
        pg=$(awk -v r="$REC" 'NR > 1 { printf " %s/%s", r, $0 }' $TMP.pg)
        if [ -n "$pg" ]; then
            ls -ln $pg 2>/dev/null > $TMP.sz            # файл мог уйти между чтением каталога и stat — размер 0
            # миниатюры страницы: имена каталогов миниатюр дней страницы, "video/<день>/<имя>.jpg" | "photo/<день>/<имя>"
            for d in $(awk -F/ 'NR > 1 && $2 != p { print p = $2 }' $TMP.pg); do
                names "$REC/thumb/$dir/$d" "$dir/$d/"
            done > $TMP.th
            list=$(awk -v r="$REC/" -v th=$TMP.th -v sz=$TMP.sz '
                FILENAME == th { t[$0] = 1; next }
                FILENAME == sz { s[$NF] = $5; next }
                FNR > 1 { b = $0; sub(/[.][a-z0-9]+$/, ".jpg", b)
                    printf "%s{\"name\":\"%s\",\"size\":%d,\"thumb\":%s}", (k++ ? "," : ""), $0, s[r $0], (b in t) ? "true" : "false" }' \
                $TMP.th $TMP.sz $TMP.pg)
        fi
    fi
    reply 200 "{\"ok\":true,\"dir\":\"$dir\",$per,\"offset\":$off,\"total\":${total:-0},\"files\":[$list]}"
}

do_file() {
    need GET
    read_params
    name=$(param name) || fail 400 "need name=video/<file>.ts|.h264 or photo/<day>/<file>.jpg"
    echo "$name" | grep -qE '^(video/[0-9]{8}/[0-9]{8}_[0-9]{6}[a-z0-9_]*[.](ts|h264)|photo/[0-9]{8}/[0-9]{6}[a-z0-9_]*[.]jpg)$' ||
        fail 400 "bad name"
    rec_dir
    f=$REC/$name
    [ -f "$f" ] || fail 404 "no $name"
    case "$name" in *.jpg) ct=image/jpeg disp=inline ;; *.ts) ct=video/mp2t disp=attachment ;; *) ct=video/h264 disp=attachment ;; esac
    [ "$(param dl)" = 1 ] && disp=attachment
    size=$(ls -ln "$f" | awk '{ print $5 }')
    printf 'Status: 200 OK\r\nContent-Type: %s\r\nContent-Length: %s\r\nContent-Disposition: %s; filename="%s"\r\nCache-Control: max-age=3600\r\n\r\n' \
        "$ct" "$size" "$disp" "${name##*/}"
    send_file "$f"
}
