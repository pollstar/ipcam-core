# cgi-bin/api: GET status. Sourced from api (use status), not run by itself: common functions and
# variables (reply, fail, param, app_pid, $TMP, ...) are there.

# Polled by the page every 5 s: /proc and /sys files are read with the builtin read, without awk, cat and grep (5.6).

df_json() {     # df_json <mount point> → {"total_mb":..,"free_mb":..} or null
    _f=
    while read -r _ _m _; do [ "$_m" = "$1" ] && _f=1 && break; done < /proc/mounts
    [ -n "$_f" ] || { echo null; return; }
    set -- $(df -k "$1")            # the header is 7 words, then: device, total, used, free, ...
    [ $# -ge 11 ] || { echo null; return; }
    printf '{"total_mb":%d,"free_mb":%d}' $(($9 / 1024)) $((${11} / 1024))
}

dec1() {        # dec1 <integer> <divisor> → quotient with one decimal place (rounded away from zero)
    _n=$1 _s=
    [ "$_n" -lt 0 ] && _s=- _n=$((-_n))
    _n=$(((_n * 10 + $2 / 2) / $2))
    echo "$_s$((_n / 10)).$((_n % 10))"
}

cs() {          # cs <seconds with a fraction, as in /proc/uptime> → hundredths of a second as an integer
    _i=${1%.*} _d=00
    [ "$_i" = "$1" ] || _d=${1#*.}00
    _d=${_d:0:2}
    echo $((_i * 100 + ${_d#0}))
}

rd() {          # rd <variable> <file>: first line of the file (even without a trailing newline) or empty
    eval "$1="
    [ -r "$2" ] && { read -r "$1" || :; } < "$2"
}

do_status() {
    need GET
    read up _ < /proc/uptime
    read l1 l5 l15 _ < /proc/loadavg
    # CPU counters in ticks since boot: [busy, total]; the page computes the percentage from the difference of two polls
    read -r _ c1 c2 c3 c4 c5 c6 c7 c8 c9 c10 _ < /proc/stat
    t=$((c1 + c2 + c3 + c4 + ${c5:-0} + ${c6:-0} + ${c7:-0} + ${c8:-0} + ${c9:-0} + ${c10:-0}))
    cpu="[$((t - c4 - ${c5:-0})),$t]"
    mt=0 mf=0 ma=0
    while read -r k v _; do
        case $k in MemTotal:) mt=$v ;; MemFree:) mf=$v ;; MemAvailable:) ma=$v; break ;; esac
    done < /proc/meminfo
    mem="{\"total_kb\":$mt,\"free_kb\":$mf,\"available_kb\":$ma}"
    temp=null
    for z in /sys/class/thermal/thermal_zone*/temp; do
        rd v "$z" && [ -n "$v" ] && temp=$(dec1 "$v" 1000) && break
    done
    rd ip /tmp/udhcpc.eth0.ip
    rd mac /sys/class/net/eth0/address
    rd wip /tmp/udhcpc.wlan0.ip
    rd rec /tmp/rec.ready
    rd host /proc/sys/kernel/hostname
    app_conf
    pid=$(app_pid)
    video=null v=
    [ -n "$pid" ] && rd v $STATUS
    if [ -n "$v" ]; then
        case "$v" in
        "{\"pid\":$pid,"*)          # data age: updated is CLOCK_MONOTONIC, like /proc/uptime
            u=${v#*\"updated\":}; u=${u%%[,\}]*}
            case "$u" in ''|*[!0-9.]*) video=$v ;; *) video="${v%\}},\"age\":$(dec1 $(($(cs "$up") - $(cs "$u"))) 100)}" ;; esac ;;
        esac
    fi
    reply 200 "{\"ok\":true,\"hostname\":$(js "$host"),\"time\":$(js "$(date '+%Y-%m-%d %H:%M:%S %Z')"),\
\"uptime\":${up%.*},\"load\":[$l1,$l5,$l15],\"cpu\":$cpu,\"mem\":$mem,\"temp_c\":$temp,\
\"net\":{\"ip\":$(js "$ip"),\"mac\":$(js "$mac"),\"wifi_ip\":$(js "$wip")},\
\"sd\":{\"system\":$(df_json /media),\"rec\":$(df_json "${rec:-/mnt/sdcard}"),\"rec_ready\":$([ -n "$rec" ] && echo true || echo false)},\
\"app\":{\"running\":$([ -n "$pid" ] && echo true || echo false),\"pid\":${pid:-null},\"app\":$(js "$APP"),\"args\":$(js "$ARGS")},\
\"video\":$video}"
}
