# start.sh — startup order of the camera's own environment. Run in the background by the board's entry point:
#   sh <CUSTOM>/start.sh > /tmp/custom.log 2>&1 &
# The entry point itself is platform-specific (each camera has its own way to hook into the stock boot)
# and is not part of the common repository — see doc/runtime.md.
#
# This file does not know the platform. Everything that depends on the camera is in two places:
#   etc/net.conf        settings (network, time, ports); sample — etc/net.conf.sample
#   start.local.sh      platform steps: kernel modules, SD card partitions, diagnostics.
#                       Sourced with "." at two points: early (before the network) and late (before
#                       the application) — see local_hook below. No file — the steps are skipped.
#
# A service is brought up only if its script is on the medium: no svc/onvif.sh — ONVIF does not
# start, nothing needs editing here. The same discipline as for api.d (see www/README.md).
#
# stdout goes to the entry point's log, so everything is duplicated to UART via /dev/console.
# Path to self — by shell means only: neither dirname, nor cut, nor head may be called here.
# This block runs BEFORE the own busybox is put in place below, that is, in the camera's stock
# environment, and that can be stripped to the limit: on ST426 (Fullhan) the stock busybox has no
# dirname, basename, cut, tr, head, uname or pidof. With `dirname` the variable
# CUSTOM silently became empty, and after that nothing worked: the own busybox was not installed
# (`--install: applet not found`), users were taken from `//etc/passwd.add`.
# ${0%/*} is dirname for the shell; if there is no "/" in $0, the directory is the current one.
case "$0" in
    */*) _d=${0%/*} ;;
    *)   _d=. ;;
esac
CUSTOM=${CUSTOM:-$(cd "$_d" && pwd)}
SVC=$CUSTOM/svc
log() {
    # Time — with builtin read, for the same reason: cut appears only with the own busybox.
    read _up _rest < /proc/uptime 2>/dev/null
    msg="[start.sh $_up] $*"
    echo "$msg"
    # Duplicate to UART: stdout goes to a file, and the console is the only thing visible during debugging.
    # The check is so that redirection errors do not pour out on the host (make check).
    [ -w /dev/console ] && echo "$msg" > /dev/console
    return 0
}

# Platform steps: start.local.sh is called as the function local_<stage>, if defined.
# The file is sourced once, at the very beginning; the functions may be absent — then the step is skipped.
# A hook that cares about its return code must end with an explicit "return 0"/"return 1":
# otherwise the code comes from its last command (usually log, and that almost always succeeds).
[ -f "$CUSTOM/start.local.sh" ] && . "$CUSTOM/start.local.sh"
local_hook() {
    command -v "local_$1" > /dev/null 2>&1 || return 0
    if "local_$1"; then :; else log "local_$1 returned $?"; fi
}

# The banner reads /proc directly: uname, cut and tr may be missing in the stock busybox,
# and the own one is put in place only by the next block. Kernel version — from /proc/sys/kernel/osrelease
# (the same as `uname -r`), load and memory — by parsing lines in the shell.
read _kver < /proc/sys/kernel/osrelease 2>/dev/null
read _l1 _l2 _l3 _rest < /proc/loadavg 2>/dev/null
_memfree=
while read _k _v _u; do
    [ "$_k" = "MemFree:" ] && { _memfree="$_v ${_u:-kB}"; break; }
done < /proc/meminfo 2>/dev/null
log "=================================================="
log "  custom start.sh, pid $$, kernel $_kver"
log "  $_l1 $_l2 $_l3 load, MemFree $_memfree"
log "=================================================="

# ---------- own busybox ----------
# Full busybox: applet links in /tmp/bin (FAT has no links, rootfs is read-only).
# Binaries run directly from the medium. Without a working busybox there is no point in going on: the stock one
# is built cut down and lacks half of the needed applets.
BB=$CUSTOM/bin/busybox
DB=$CUSTOM/bin/dropbear
if [ -x $BB ] && $BB true 2>/dev/null; then
    mkdir -p /tmp/bin
    $BB --install -s /tmp/bin
    ln -sf $BB /tmp/bin/busybox     # otherwise "busybox" in PATH is the stock one
    if [ -x $DB ]; then
        for p in dropbear dropbearkey scp; do ln -sf $DB /tmp/bin/$p; done
    fi
    for p in aplay arecord; do [ -x $CUSTOM/bin/aplay ] && ln -sf $CUSTOM/bin/aplay /tmp/bin/$p; done
    [ -x $CUSTOM/bin/amixer ] && ln -sf $CUSTOM/bin/amixer /tmp/bin/amixer
    export PATH=/tmp/bin:$PATH
    log "busybox: $($BB | head -n1 | cut -d' ' -f1-2), applets in /tmp/bin"
else
    log "no working $BB, skip users/ssh/network/services"
    BB=
fi

# ---------- platform steps before the network ----------
# Kernel modules, debugfs, medium partitions — everything that must be ready before the services.
local_hook early

# ---------- settings ----------
# Default values; etc/net.conf overrides them (format — KEY=value lines, see the sample).
MAC= MODE=dhcp HOSTNAME= MTU=1500 IP= NETMASK=255.255.255.0 GATEWAY= DNS=
TZ=UTC0 HTTP_PORT=80 HTTPS_PORT=443
if [ -f $CUSTOM/etc/net.conf ]; then
    tr -d '\r' < $CUSTOM/etc/net.conf > /tmp/net.conf && . /tmp/net.conf
fi
# Time zone in POSIX format (musl and uClibc read the TZ variable; the stock has no /etc/localtime).
# Inherited by all processes started by start.sh (syslogd, the application); for SSH — in .profile.
export TZ
[ -n "$HOSTNAME" ] && hostname "$HOSTNAME"      # without this the prompt shows root@(none)

# ---------- logs in RAM ----------
# File in /tmp, 200 KiB + one rotation. Read: tail -f /var/log/messages.
if [ -n "$BB" ] && ! pidof syslogd > /dev/null; then
    mkdir -p /var/log
    /tmp/bin/syslogd -O /var/log/messages -s 100 -b 1 && /tmp/bin/klogd \
        && log "syslogd: /var/log/messages" || log "syslogd FAILED"
fi

# ---------- users ----------
# Copies of passwd/shadow/group in /tmp/etc + lines from etc/*.add, then a bind mount over /etc.
# Running start.sh again does not append the lines a second time.
add_lines() {   # add_lines <file in /tmp/etc> <.add file>
    [ -f "$2" ] || return 0
    [ -n "$(tail -c1 "$1")" ] && echo >> "$1"        # last line without \n
    tr -d '\r' < "$2" | grep -Ev '^[[:space:]]*(#|$)' >> "$1"
}
if [ -n "$BB" ] && [ ! -f /tmp/etc/.done ]; then
    mkdir -p /tmp/etc
    for f in passwd shadow group; do
        cp /etc/$f /tmp/etc/$f
        add_lines /tmp/etc/$f $CUSTOM/etc/$f.add
    done
    # The stock busybox is often built without FEATURE_SHADOWPASSWDS: it does not read shadow and compares
    # the password with the field from passwd, which holds "x". So the hash from shadow.add is moved into passwd
    # (only for users from shadow.add). dropbear also takes the hash from there when the field is not "x".
    if [ -f $CUSTOM/etc/shadow.add ]; then
        tr -d '\r' < $CUSTOM/etc/shadow.add | grep -Ev '^[[:space:]]*(#|$)' > /tmp/etc/.shadow.add
        awk -F: -v OFS=: 'NR == FNR { if ($2 != "") h[$1] = $2; next }
                          $2 == "x" && ($1 in h) { $2 = h[$1] } 1' \
            /tmp/etc/.shadow.add /tmp/etc/passwd > /tmp/etc/.passwd && cat /tmp/etc/.passwd > /tmp/etc/passwd
        rm -f /tmp/etc/.shadow.add /tmp/etc/.passwd
    fi
    chmod 644 /tmp/etc/passwd /tmp/etc/group
    chmod 600 /tmp/etc/shadow
    for f in passwd shadow group; do
        err=$($BB mount -o bind /tmp/etc/$f /etc/$f 2>&1) || log "bind /etc/$f FAILED: $err"
    done
    touch /tmp/etc/.done
    log "users: $(cut -d: -f1,3 /etc/passwd | tr '\n' ' ')"

    # Home directories from passwd.add, if they are in /tmp: .profile with PATH and SSH keys.
    # Permissions 700/600 and the owner are mandatory for dropbear; FAT has none, so we copy.
    tr -d '\r' < $CUSTOM/etc/passwd.add 2>/dev/null | grep -Ev '^[[:space:]]*(#|$)' |
    while IFS=: read -r name _ uid gid _ home _; do
        case "$home" in /tmp/*) ;; *) continue ;; esac
        mkdir -p "$home/.ssh"
        printf 'export PATH=/tmp/bin:$PATH\nexport TZ="%s"\n' "$TZ" > "$home/.profile"
        if [ -f $CUSTOM/etc/authorized_keys ]; then
            tr -d '\r' < $CUSTOM/etc/authorized_keys > "$home/.ssh/authorized_keys"
        fi
        chown -R "$uid:$gid" "$home"
        chmod 700 "$home" "$home/.ssh"
        chmod 600 "$home/.ssh/authorized_keys" 2>/dev/null
        log "home $home for $name"
    done
fi

# ---------- network ----------
# Settings are in etc/net.conf; also changed from the web page ("Network" tab).
if [ -n "$BB" ] && [ -f $SVC/eth.sh ] && [ -d /sys/class/net/eth0 ]; then
    if [ -f /tmp/udhcpc.eth0.pid ] && kill -0 "$(cat /tmp/udhcpc.eth0.pid)" 2>/dev/null; then
        log "eth0: udhcpc already running"
    else
        sh $SVC/eth.sh start < /dev/null || log "eth.sh FAILED"
    fi
fi

# WIFI_MODE in net.conf: off, sta or ap; WIFI_BACKUP=1 — only when there is no connection over the cable.
if [ -n "$BB" ] && [ -f $SVC/wifi.sh ]; then
    sh $SVC/wifi.sh start < /dev/null > /dev/null 2>&1 \
        && log "wifi: mode ${WIFI_MODE:-off}$([ "$WIFI_BACKUP" = 0 ] || echo ', backup'), see syslog (tag wifi)" || log "wifi.sh FAILED"
fi

# ---------- time ----------
# TIME_MODE in net.conf: auto — NTP, and without internet the Date from the router's HTTP response; manual — from the web.
# RTC without a battery: after power-off the clock counts from 1970 until the time arrives.
if [ -n "$BB" ] && [ -f $SVC/timesync.sh ]; then
    sh $SVC/timesync.sh start && log "time: $(date), TZ $TZ" || log "timesync FAILED"
fi

# ---------- HTTP API and page ----------
# busybox httpd, root app/www, API — cgi-bin/api. Port — HTTP_PORT from net.conf.
# Access: etc/httpd.conf (busybox httpd format), without it — Basic auth as user admin
# with the same password as for SSH (":*" — password from /etc/passwd, hence after the users block).
if [ -n "$BB" ] && [ -n "$HTTP_PORT" ] && [ -d $CUSTOM/app/www ]; then
    if pidof httpd > /dev/null; then
        log "httpd already running"
    else
        if [ -f $CUSTOM/etc/httpd.conf ]; then
            tr -d '\r' < $CUSTOM/etc/httpd.conf > /tmp/httpd.conf
        else
            echo '/:admin:*' > /tmp/httpd.conf
        fi
        # httpd goes to the background by itself. CGI errors are returned in the JSON response, stderr is not needed.
        /tmp/bin/httpd -p "$HTTP_PORT" -h $CUSTOM/app/www -c /tmp/httpd.conf -r "${HOSTNAME:-ipcam}" > /dev/null 2>&1
        sleep 1
        if pidof httpd > /dev/null; then
            log "httpd on :$HTTP_PORT, API http://<ip>:$HTTP_PORT/cgi-bin/api/status"
        else
            log "httpd FAILED (port $HTTP_PORT busy?)"
        fi
    fi
fi

# ---------- SSH ----------
# Host key is in a directory that survives a medium replacement (DROPBEAR_KEYDIR, usually a partition
# in flash); if there is none, next to bin/, and then the key changes when the SD card is replaced.
if [ -n "$BB" ] && [ -x $DB ]; then
    if [ -f /tmp/dropbear.pid ] && kill -0 "$(cat /tmp/dropbear.pid)" 2>/dev/null; then
        log "dropbear already running"
    else
        KEYDIR=${DROPBEAR_KEYDIR:-$CUSTOM/etc/dropbear}
        KEY=$KEYDIR/dropbear_ed25519_host_key
        if [ ! -s $KEY ]; then
            mkdir -p $KEYDIR
            rm -f $KEY
            /tmp/bin/dropbearkey -t ed25519 -f $KEY > /dev/null 2>&1 && sync
            log "dropbear: new host key $KEY"
        fi
        # dropbear messages (logins, errors) go to syslog; /tmp/dropbear.log gets startup errors only.
        if /tmp/bin/dropbear -r $KEY -p 22 -P /tmp/dropbear.pid 2>> /tmp/dropbear.log; then
            log "dropbear on :22"
        else
            log "dropbear FAILED: $(tail -n3 /tmp/dropbear.log | tr '\n' ' ')"
        fi
    fi
fi

# telnetd — only if the medium has the flag file etc/telnet (plain-text login, for debugging).
if [ -n "$BB" ] && [ -f $CUSTOM/etc/telnet ]; then
    if pidof telnetd > /dev/null; then
        log "telnetd already running"
    else
        /tmp/bin/telnetd -l /bin/login -p 23 && log "telnetd on :23" || log "telnetd FAILED"
    fi
fi

# ---------- services on top of HTTP ----------
# HTTPS: lighttpd in front of httpd. Needed if the microphone is required in the browser (intercom): access to
# the microphone is granted only over HTTPS. HTTPS_PORT in net.conf (empty or 0 — off).
if [ -n "$BB" ] && [ -f $SVC/https.sh ] && pidof httpd > /dev/null; then
    sh $SVC/https.sh start < /dev/null > /dev/null 2>&1 \
        && log "https: $(sh $SVC/https.sh status)" || log "https.sh FAILED, see syslog (tag https)"
fi

# mDNS — the camera is reachable as http://<HOSTNAME>.local/. After dropbear and httpd: only
# running services are announced. MDNS=0 in net.conf — off.
if [ -n "$BB" ] && [ -f $SVC/mdns.sh ]; then
    sh $SVC/mdns.sh start < /dev/null > /dev/null 2>&1 \
        && log "mdns: $(sh $SVC/mdns.sh status)" || log "mdns.sh FAILED, see syslog (tag mdns)"
fi

# ONVIF: WS-Discovery and services — the camera is found by NVRs, Home Assistant, Frigate. ONVIF=0 — off.
if [ -n "$BB" ] && [ -f $SVC/onvif.sh ]; then
    sh $SVC/onvif.sh start < /dev/null > /dev/null 2>&1 \
        && log "onvif: $(sh $SVC/onvif.sh status)" || log "onvif.sh FAILED, see syslog (tag onvif)"
fi

# MQTT: state, zone events and commands through a broker, auto discovery in Home Assistant.
# MQTT=0 in net.conf (default) — off. Connects in the background and reconnects by itself.
if [ -n "$BB" ] && [ -f $SVC/mqtt.sh ]; then
    sh $SVC/mqtt.sh start < /dev/null > /dev/null 2>&1 \
        && log "mqtt: $(sh $SVC/mqtt.sh status)" || log "mqtt.sh FAILED, see syslog (tag mqtt)"
fi

# ---------- platform steps before the application ----------
# Recordings partition, diagnostics, everything that must be ready before the application starts.
local_hook late

# ---------- copy of the logs to the medium ----------
# Logs live in tmpfs; logsd.sh moves them to the SD card. Starts before the application: boot lines
# accumulate in RAM and go to the SD card once the partition is mounted.
if [ -n "$BB" ] && [ -f $SVC/logsd.sh ]; then
    if pgrep -f logsd.sh > /dev/null; then
        log "logsd already running"
    else
        setsid sh $SVC/logsd.sh < /dev/null > /dev/null 2>&1 &
        log "logsd: logs to card (etc/log.conf), see syslog (tag logsd)"
    fi
fi

# ---------- application ----------
# app/run.sh start|stop|restart|status; what to run — app/app.conf.
if [ -n "$BB" ] && [ -f $CUSTOM/app/run.sh ]; then
    sh $CUSTOM/app/run.sh start
fi

# ---------- one-off commands ----------
# etc/cmd.sh is executed once, output to etc/cmd.log, then the file is renamed to cmd.sh.done.
if [ -f $CUSTOM/etc/cmd.sh ]; then
    log "run $CUSTOM/etc/cmd.sh, output in $CUSTOM/etc/cmd.log"
    sh $CUSTOM/etc/cmd.sh > $CUSTOM/etc/cmd.log 2>&1
    mv $CUSTOM/etc/cmd.sh $CUSTOM/etc/cmd.sh.done
fi
sync

log "done"
