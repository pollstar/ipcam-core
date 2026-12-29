# cgi-bin/api: zones, events. Sourced from api (use zones), not run by itself: common functions and
# variables (reply, fail, param, app_pid, $TMP, ...) are there.

# ---------- zones (ROADMAP_SD 5.15) ----------

zones_reply() {     # zones_reply [JSON fields]: zone file (parsed by vrec -Z), state from vrec, whether there are stock zones
    conf=$($APPDIR/vrec -Z $ZONES 2>/dev/null)     # and on an error in the file — JSON {"error":"..."}
    [ -n "$conf" ] || conf=null
    st=
    pid=$(app_pid)
    [ -n "$pid" ] && is_vrec && st=$(cat $ZSTATE 2>/dev/null)
    stock=false
    [ -s $STOCK_ZONES ] && stock=true
    reply 200 "{\"ok\":true,${1:+$1,}\"conf\":$conf,\"state\":${st:-null},\"stock\":$stock}"
}

zones_stock() {     # stock /config/alarm_zone.cfg → zone: lines: 4 records of 40 bytes (u16 w, h; u8 ?, id, n, pad; n × u16 x, y)
    od -An -tu1 -v $STOCK_ZONES | awk '
    { for (i = 1; i <= NF; i++) b[n++] = $i }
    function u16(o) { return b[o] + 256 * b[o + 1] }
    END {
        for (r = 0; r + 40 <= n; r += 40) {
            w = u16(r); h = u16(r + 2); np = b[r + 6]
            if (w < 16 || h < 16 || np < 3 || np > 7) continue
            pts = ""
            for (k = 0; k < np; k++) {
                x = u16(r + 8 + 4 * k) * 100 / w; y = u16(r + 10 + 4 * k) * 100 / h
                if (x > 100) x = 100; if (y > 100) y = 100
                pts = pts (k ? ";" : "") sprintf("%.1f,%.1f", x, y)
            }
            printf "zone gun 1 motion 3 0 %s Stock %d\n", pts, ++z
        }
    }'
}

do_zones() {
    case "$REQUEST_METHOD" in
    GET)
        if [ "$QUERY_STRING" = state=1 ]; then     # state only — for the page's frequent polling, without vrec -Z
            st=
            pid=$(app_pid)
            [ -n "$pid" ] && is_vrec && st=$(cat $ZSTATE 2>/dev/null)
            reply 200 "{\"ok\":true,\"state\":${st:-null}}"
        fi
        zones_reply ;;
    POST) ;;
    *) fail 405 "use GET or POST" ;;
    esac
    case "$QUERY_STRING" in
    import=stock)
        [ -s $STOCK_ZONES ] || fail 404 "no $STOCK_ZONES"
        zones_stock > $TMP.stock
        [ -s $TMP.stock ] || fail 400 "no zones in $STOCK_ZONES"
        { cat $ZONES 2>/dev/null; cat $TMP.stock; } > $TMP.zones ;;
    '')
        len=${CONTENT_LENGTH:-0}
        [ "$len" -le 4096 ] 2>/dev/null || fail 400 "body larger than 4096 bytes"
        head -c "$len" > $TMP.body
        [ "$(wc -c < $TMP.body)" -eq "$len" ] || fail 400 "body is shorter than Content-Length"
        tr -d '\r' < $TMP.body > $TMP.zones ;;
    *) fail 400 "POST zones: body — zones.conf text, or ?import=stock" ;;
    esac
    # A main zone without @pan,tilt (old page, manual POST) — tie it to the current position of the head: otherwise it
    # stays at its place in the frame and on rotation does not move with the scene. The position is from the vrec state (the head was standing).
    pos=$(jf -i $ZSTATE -e '@.pos[0]' -e '@.pos[1]' | tr '\n' ',')    # "pan,tilt," or empty (pos: null)
    pos=${pos%,}
    if [ -n "$pos" ]; then
        awk -v at="@$pos" '$1 == "zone" && $2 == "main" && NF >= 7 && substr($7, 1, 1) != "@" { $7 = at " " $7 } { print }' \
            $TMP.zones > $TMP.zat && mv -f $TMP.zat $TMP.zones
    fi
    $APPDIR/vrec -Z $TMP.zones > $TMP.check 2>&1 ||
        fail 400 "$(jf -i $TMP.check -e '@.error')"
    lock
    { echo "# custom/app/zones.conf: zones (ROADMAP_SD 5.15), written by HTTP API; format — vrec zones.c"
      grep -v '^# custom/app/zones.conf' $TMP.zones; } > $ZONES.new && mv -f $ZONES.new $ZONES && sync ||
        fail 500 "cannot write $ZONES"
    zones_reply '"saved":true'      # vrec re-reads the file itself (once a second by mtime)
}

do_events() {
    need GET
    ev=
    pid=$(app_pid)
    [ -n "$pid" ] && is_vrec && ev=$(jf -i $ZEVENTS -e '@.events')
    reply 200 "{\"ok\":true,\"events\":${ev:-[]}}"
}
