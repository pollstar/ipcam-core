# cgi-bin/api: storage, files, files/days, files/delete, file. Sourced from api (use files), not run by itself: common functions and
# variables (reply, fail, param, app_pid, $TMP, ...) are there.

STORECMD=/tmp/vrec.store        # store.c in vrec: partition settings on the fly, rescan=1 — recount from the card (5.33)

# GET — partition state; POST ?min_free_mb=&min_free_pct=&max_rec_mb=&keep_days=&full_policy=oldest|all|stop|photo —
# into vrec.conf (check — vrec -T) and into the running vrec without a restart (via $STORECMD, applies within ~5 s).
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
    conf_write                          # ranges are checked by vrec -T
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

# POST files/delete?what=all|video|photo & (from=&to= | undated=1 | all=1) [&dry=1] — delete own recordings (5.33):
# for a period (YYYYMMDD[hhmm[ss]], as in GET files), without a time (names before 2023 — taken before the clock was set) or all.
# Files that vrec is writing now are not touched. With thumbnails. dry=1 — only count. Reply: videos, photos, mb.
do_delete() {
    need POST
    read_params
    rec_dir
    if name=$(param name); then                 # a single file: name=video/<day>/<file>|photo/<day>/<file>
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
        rmdir "${f%/*}" "${t%/*}" 2>/dev/null   # the day became empty — remove the day directories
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
    # currently open files — from /tmp/vrec.json ("file":"<path>" of the pipelines). An empty line first: the file is not empty,
    # otherwise NR == FNR on the deletion list too — everything would go into the "open" ones
    { echo; vrec_status "$(app_pid)" | jf -e '@.file' -e '@.gun.file' | grep .; } > $TMP.open
    : > $TMP.del
    # ls -ln — only of the day directories of the period (stat of every file; see names)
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
    # without the open ones
    awk 'NR == FNR { o[$0] = 1; next } !($2 in o)' $TMP.open $TMP.del > $TMP.del2
    skipped=$(($(wc -l < $TMP.del) - $(wc -l < $TMP.del2)))
    sum=$(awk '{ n[$1]++; b += $3 } END { printf "\"videos\":%d,\"photos\":%d,\"mb\":%.1f", n["v"], n["p"], b / 1048576 }' $TMP.del2)
    [ "$dry" = 1 ] && reply 200 "{\"ok\":true,\"dry\":true,$sum,\"skipped_open\":$skipped}"
    lock
    # a file and its thumbnail: video/<day>/<name>.ts → thumb/video/<day>/<name>.jpg, photo/<day>/<name> → thumb/photo/<day>/<name>
    awk -v r="$REC" '{ f = $2; print f; t = f; sub("^" r "/", r "/thumb/", t); if ($1 == "v") sub(/[.][a-z0-9]+$/, ".jpg", t); print t }' \
        $TMP.del2 | xargs -r rm -f
    for k in video photo; do                    # empty days
        rec_days $k
        for d in $DAYS; do rmdir "$REC/$k/$d" "$REC/thumb/$k/$d" 2>/dev/null; done
    done
    sync
    [ -n "$(vrec_status "$(app_pid)")" ] && echo rescan=1 >> $STORECMD   # store will recount the partition in ~5 s
    reply 200 "{\"ok\":true,\"dry\":false,$sum,\"skipped_open\":$skipped}"
}

RE_VIDEO='^[0-9]{8}_[0-9]{6}[a-z0-9_]*[.](ts|h264)$'
RE_PHOTO='^[0-9]{6}[a-z0-9_]*[.]jpg$'

rec_dir() {     # recordings partition mount point or error 409
    REC=
    read -r REC < /tmp/rec.ready 2>/dev/null
    [ -n "$REC" ] && [ -d "$REC" ] || fail 409 "recordings partition is not mounted"
}

# Period (5.33): FROM, TO — YYYYMMDDhhmmss inclusive; the file key is the time from the name: for video YYYYMMDD_hhmmss…,
# for photos YYYYMMDD (day directory, $kp) + hhmmss…. Both video and photos lie in day directories: <partition>/video|photo/YYYYMMDD/
FROM=0 TO=99999999999999
KEYF='$NF ~ /@RE@/ { k = kp != "" ? kp substr($NF, 1, 6) : substr($NF, 1, 8) substr($NF, 10, 6); if (k >= from && k <= to) print $NF, $5 }'
D8='[0-9][0-9][0-9][0-9][0-9][0-9][0-9][0-9]'

# re_awk <program with /@RE@/> <regex> → program with the regex in the text. busybox awk compiles a regex
# from a variable (-v re=, $0 ~ re) anew on every line: 800 photo names — 1 s instead of 0.08 (5.6).
re_awk() { printf '%s%s%s\n' "${1%%@RE@*}" "$2" "${1#*@RE@}"; }

# names <directory> [prefix] — file names of a directory one per line, ascending, without stat: a glob reads only the
# directory itself. ls (even without -l) does a stat of every name, and vfat looks a name up by scanning the directory: 3100 videos with 60 MB of memory —
# 32 s cold, a glob — 0.15 s. An empty directory gives the line "<prefix>*" — the name regexes do not let it through.
names() { ( cd "$1" 2>/dev/null && printf "$2%s\n" * ); }

# dirs_names <directory>… — names of the day directories in a row, each preceded by a header "<directory>:", as with ls of several directories
dirs_names() { for d; do echo "$d:"; names "$d"; done; }

rec_days() {    # rec_days video|photo → $DAYS: day directories (YYYYMMDD) ascending
    DAYS=
    for d in $(names "$REC/$1"); do
        case "$d" in $D8) DAYS="$DAYS $d" ;; esac
    done
}

# The list in one pass (5.6: before — two ls and 5–6 processes per directory, up to 3 s and 1 MB). Input — dirs_names of
# the day directories (each preceded by a header "<path>/YYYYMMDD:"). Names go ascending, that is, by time. Output: the first line is how many
# files are in the period FROM..TO, then the page — "<name from the partition>", newest first, the first off skipped. Sizes come
# later and only for the page (stat on vfat is expensive, see names). In memory only the last off + lim names (ring m = off + lim + 1).
LIST_AWK='/^\/.*:$/ { day = $0; sub(/:$/, "", day); sub(/.*\//, "", day); next }
$NF ~ /@RE@/ {
    if (photo) { k = day substr($NF, 1, 6); p = "photo/" day "/" } else { k = substr($NF, 1, 8) substr($NF, 10, 6); p = "video/" day "/" }
    if (k < from || k > to) next
    n++; r[n % m] = p $NF
}
END { print n + 0; for (i = n - off; i > n - off - lim && i > 0; i--) print r[i % m] }'

# How many videos and photos per day: one awk per kind, without a process per day.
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

# GET files: pages — offset (how many of the newest to skip), total — total in the selection; period — from, to
# (YYYYMMDD[hhmm[ss]], inclusive; day=YYYYMMDD — a single day). GET files/days — how many videos and photos per day.
# thumb — there is a thumbnail thumb/<name with .jpg>, the page takes it as /rec/thumb/<name .jpg>. Directories — only by reading
# names (names); sizes (ls -ln) and thumbnails — only for the files of the page.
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
        dl="\"$d\"${dl:+,$dl}"              # all days, newest first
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
            ls -ln $pg 2>/dev/null > $TMP.sz            # the file may have gone between reading the directory and stat — size 0
            # thumbnails of the page: names from the thumbnail directories of the page's days, "video/<day>/<name>.jpg" | "photo/<day>/<name>"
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
