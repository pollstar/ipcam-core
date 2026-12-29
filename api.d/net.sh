# cgi-bin/api: onvif, mqtt, wifi, wifi/scan, eth. Sourced from api (use net), not run by itself: common functions and
# variables (reply, fail, param, app_pid, $TMP, ...) are there.

# ---------- ONVIF (ROADMAP_SD 5.38, custom/onvif.sh) ----------

do_onvif() {
    [ -f $ONVIFSH ] || fail 404 "no $ONVIFSH on the card"
    if [ "$REQUEST_METHOD" = GET ]; then
        reply 200 "{\"ok\":true,\"onvif\":$(sh $ONVIFSH status)}"
    fi
    need POST
    read_params
    : > $TMP.new
    if v=$(param on); then
        case "$v" in 0|1) ;; *) fail 400 "on must be 0 or 1" ;; esac
        echo "ONVIF=$v" >> $TMP.new
    fi
    if v=$(param port); then
        case "$v" in ''|*[!0-9]*|0*|??????*) fail 400 "port must be 1..65535" ;; esac
        [ "$v" -le 65535 ] || fail 400 "port must be 1..65535"
        # taken ports: page (HTTP, HTTPS), SSH, telnet, RTSP
        busy="22 23 $(tr -d '\r' < $NETCONF 2>/dev/null | sed -n 's/^HTTPS\{0,1\}_PORT=\([0-9]*\).*/\1/p' | tr '\n' ' ')"
        busy="$busy $(tr -d '\r' < $CONF 2>/dev/null | sed -n 's/^rtsp_port=\([0-9]*\)$/\1/p')"
        grep -q '^HTTP_PORT=' $NETCONF 2>/dev/null || busy="$busy 80"
        grep -q '^HTTPS_PORT=' $NETCONF 2>/dev/null || busy="$busy 443"
        grep -q '^rtsp_port=' $CONF 2>/dev/null || busy="$busy 554"
        for b in $busy; do [ "$v" != "$b" ] || fail 400 "port $v is used by another service of the camera"; done
        echo "ONVIF_PORT=$v" >> $TMP.new
    fi
    if v=$(param user); then
        case "$v" in ''|*[!A-Za-z0-9_.-]*) fail 400 "user: letters, digits, _ . - only" ;; esac
        [ "$(blen "$v")" -le 32 ] || fail 400 "user is longer than 32 characters"
        echo "ONVIF_USER=$(sq "$v")" >> $TMP.new
    fi
    if v=$(param pass); then
        # UsernameToken: hash of nonce + time + password, the server has 128 bytes for all of it — password up to 48
        case "$v" in *[!A-Za-z0-9_.,:\;@%+=/!?*^~-]*) fail 400 "pass: letters, digits and _ . , : ; @ % + = / ! ? * ^ ~ - only" ;; esac
        [ "$(blen "$v")" -le 48 ] || fail 400 "pass is longer than 48 characters"
        echo "ONVIF_PASS=$(sq "$v")" >> $TMP.new
    fi
    if v=$(param events); then
        case "$v" in 0|1) ;; *) fail 400 "events must be 0 or 1" ;; esac
        echo "ONVIF_EVENTS=$v" >> $TMP.new
    fi
    [ -s $TMP.new ] || fail 400 "need on=0|1, port=, user=, pass= or events=0|1"
    lock
    netconf_write $TMP.new /tmp/onvif.net.conf.bak
    rm -f /tmp/onvif.net.conf.bak           # no rollback: the connection to the page does not depend on ONVIF
    sh $ONVIFSH restart < /dev/null > /dev/null 2>&1 9>&- ||
        fail 500 "onvif.sh restart failed, see syslog (tag onvif)" "\"onvif\":$(sh $ONVIFSH status)"
    reply 200 "{\"ok\":true,\"onvif\":$(sh $ONVIFSH status)}"
}

# ---------- MQTT (ROADMAP_SD 5.40, custom/mqtt.sh) ----------

do_mqtt() {
    [ -f $MQTTSH ] || fail 404 "no $MQTTSH on the card"
    if [ "$REQUEST_METHOD" = GET ]; then
        reply 200 "{\"ok\":true,\"mqtt\":$(sh $MQTTSH status)}"
    fi
    need POST
    read_params
    : > $TMP.new
    for k in on ha; do
        v=$(param $k) || continue
        case "$v" in 0|1) ;; *) fail 400 "$k must be 0 or 1" ;; esac
        [ $k = on ] && echo "MQTT=$v" >> $TMP.new || echo "MQTT_HA=$v" >> $TMP.new
    done
    if v=$(param host); then
        case "$v" in *[!A-Za-z0-9.-]*|-*|.*) fail 400 "host: a name or an IPv4 address" ;; esac
        [ "$(blen "$v")" -le 253 ] || fail 400 "host is longer than 253 characters"
        echo "MQTT_HOST=$(sq "$v")" >> $TMP.new
    fi
    if v=$(param port); then
        case "$v" in ''|*[!0-9]*|0*|??????*) fail 400 "port must be 1..65535" ;; esac
        [ "$v" -le 65535 ] || fail 400 "port must be 1..65535"
        echo "MQTT_PORT=$v" >> $TMP.new
    fi
    if v=$(param user); then
        case "$v" in *[!A-Za-z0-9_.@-]*) fail 400 "user: letters, digits, _ . @ - only" ;; esac
        [ "$(blen "$v")" -le 64 ] || fail 400 "user is longer than 64 characters"
        echo "MQTT_USER=$(sq "$v")" >> $TMP.new
    fi
    if v=$(param pass); then
        case "$v" in *[!A-Za-z0-9_.,:\;@%+=/!?*^~-]*) fail 400 "pass: letters, digits and _ . , : ; @ % + = / ! ? * ^ ~ - only" ;; esac
        [ "$(blen "$v")" -le 64 ] || fail 400 "pass is longer than 64 characters"
        echo "MQTT_PASS=$(sq "$v")" >> $TMP.new
    fi
    if v=$(param prefix); then
        case "$v" in *[!A-Za-z0-9_/-]*|/*|*/|*//*) fail 400 "prefix: letters, digits, _ - and / between parts" ;; esac
        [ "$(blen "$v")" -le 64 ] || fail 400 "prefix is longer than 64 characters"
        echo "MQTT_PREFIX=$(sq "$v")" >> $TMP.new
    fi
    [ -s $TMP.new ] || fail 400 "need on=0|1, host=, port=, user=, pass=, prefix= or ha=0|1"
    lock
    netconf_write $TMP.new /tmp/mqtt.net.conf.bak
    rm -f /tmp/mqtt.net.conf.bak            # no rollback: the connection to the page does not depend on MQTT
    sh $MQTTSH restart < /dev/null > /dev/null 2>&1 9>&- ||
        fail 500 "mqtt.sh restart failed, see syslog (tag mqtt)" "\"mqtt\":$(sh $MQTTSH status)"
    # the connection goes in the background: wait for it or an error, no longer than 5 s
    i=0
    while [ $i -lt 10 ]; do
        st=$(sh $MQTTSH status)
        case "$st" in *'"on":false'*|*'"running":false'*|*'"connected":true'*) break ;; *'"error":""'*) ;; *) break ;; esac
        sleep 0.5
        i=$((i + 1))
    done
    reply 200 "{\"ok\":true,\"mqtt\":$st}"
}

# ---------- Wi-Fi (ROADMAP_SD 3.4, custom/wifi.sh) ----------

valid_ip() {    # valid_ip <a.b.c.d>
    echo "$1" | awk -F. 'NF != 4 || $0 !~ /^[0-9.]+$/ { exit 1 } { for (i = 1; i <= 4; i++) if ($i == "" || $i > 255) exit 1 }'
}

valid_mask() {  # contiguous mask 255.255.255.0 and the like
    valid_ip "$1" || return 1
    echo "$1" | awk -F. '{ m = (($1 * 256 + $2) * 256 + $3) * 256 + $4; inv = 4294967295 - m
                           exit (m == 0 || and(inv, inv + 1) != 0) }'
}

blen() { printf '%s' "$1" | wc -c; }   # length in bytes (SSID — up to 32 bytes, Cyrillic takes 2 each)

sq() {          # value in single quotes for a shell file
    printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"
}

do_wifi() {
    if [ "$REQUEST_METHOD" = GET ]; then
        reply 200 "{\"ok\":true,\"status\":$(sh $WIFI status),\"config\":$(sh $WIFI config)}"
    fi
    need POST
    read_params
    # Rolling back a single apply would restore the whole net.conf — hence one at a time.
    grep -q '"pending"' /tmp/eth/apply 2>/dev/null && fail 409 "wired network settings are waiting for confirmation"
    # Current WIFI_* from net.conf; request parameters change only what is passed.
    { [ -f $NETCONF ] && tr -d '\r' < $NETCONF; } > $TMP.cur
    (
        WIFI_MODE=off WIFI_BACKUP=1 WIFI_WAIT=30 WIFI_IPMODE=dhcp WIFI_NETMASK=255.255.255.0 WIFI_AP_CHANNEL=6 WIFI_AP_IP=192.168.4.1
        . $TMP.cur
        for k in MODE BACKUP WAIT SSID PSK SSID2 PSK2 SSID3 PSK3 IPMODE IP NETMASK GATEWAY DNS AP_SSID AP_PASS AP_CHANNEL AP_IP; do
            eval "v=\$WIFI_$k"
            echo "WIFI_$k=$(sq "$v")"
        done
    ) > $TMP.old 2> $TMP.err || fail 500 "cannot read $NETCONF: $(cat $TMP.err)"
    . $TMP.old
    for kv in mode:MODE backup:BACKUP wait:WAIT ipmode:IPMODE ip:IP netmask:NETMASK gateway:GATEWAY dns:DNS \
              ap_ssid:AP_SSID ap_pass:AP_PASS ap_channel:AP_CHANNEL ap_ip:AP_IP; do
        v=$(param ${kv%%:*}) && eval "WIFI_${kv#*:}=\$v"
    done
    # Networks: ssidN/pskN, N = 1..3. A new network without pskN is an error; empty ssidN= — remove the network.
    for i in 1 2 3; do
        [ $i = 1 ] && n= || n=$i
        eval "os=\$WIFI_SSID$n"
        s=$(param ssid$i) && eval "WIFI_SSID$n=\$s" || s=$os
        if p=$(param psk$i); then
            eval "WIFI_PSK$n=\$p"
        elif [ -z "$s" ]; then
            eval "WIFI_PSK$n="
        elif [ "$s" != "$os" ]; then
            fail 400 "network $i ($s): need psk$i (64 hex digits, password 8..63 characters, or empty for an open network)"
        fi
        eval "p=\$WIFI_PSK$n"
        [ -z "$s" ] && [ -n "$p" ] && fail 400 "psk$i without ssid$i"
        [ $(blen "$s") -le 32 ] || fail 400 "ssid$i longer than 32 bytes"
        case "$p" in
        '') ;;
        *) echo "$p" | grep -qiE '^[0-9a-f]{64}$' || [ $(blen "$p") -ge 8 -a $(blen "$p") -le 63 ] \
               || fail 400 "psk$i: 64 hex digits or password of 8..63 characters" ;;
        esac
    done
    # Shift empty slots up: network 1 is the most important.
    if [ -z "$WIFI_SSID" ] && [ -n "$WIFI_SSID2$WIFI_SSID3" ]; then
        if [ -n "$WIFI_SSID2" ]; then
            WIFI_SSID=$WIFI_SSID2 WIFI_PSK=$WIFI_PSK2 WIFI_SSID2=$WIFI_SSID3 WIFI_PSK2=$WIFI_PSK3 WIFI_SSID3= WIFI_PSK3=
        else
            WIFI_SSID=$WIFI_SSID3 WIFI_PSK=$WIFI_PSK3 WIFI_SSID3= WIFI_PSK3=
        fi
    fi
    if [ -z "$WIFI_SSID2" ] && [ -n "$WIFI_SSID3" ]; then
        WIFI_SSID2=$WIFI_SSID3 WIFI_PSK2=$WIFI_PSK3 WIFI_SSID3= WIFI_PSK3=
    fi

    case "$WIFI_MODE" in off|sta|ap) ;; *) fail 400 "mode must be off, sta or ap" ;; esac
    case "$WIFI_BACKUP" in 0|1) ;; *) fail 400 "backup must be 0 or 1" ;; esac
    case "$WIFI_WAIT" in ''|*[!0-9]*) fail 400 "wait must be a number of seconds" ;; esac
    [ "$WIFI_WAIT" -ge 10 ] && [ "$WIFI_WAIT" -le 3600 ] || fail 400 "wait must be 10..3600 s"
    [ "$WIFI_MODE" = sta ] && [ -z "$WIFI_SSID" ] && fail 400 "mode sta needs at least one network (ssid1)"
    case "$WIFI_IPMODE" in
    dhcp) ;;
    static)
        valid_ip "$WIFI_IP" || fail 400 "ip: wrong address '$WIFI_IP'"
        valid_mask "$WIFI_NETMASK" || fail 400 "netmask: wrong mask '$WIFI_NETMASK'"
        [ -z "$WIFI_GATEWAY" ] || valid_ip "$WIFI_GATEWAY" || fail 400 "gateway: wrong address '$WIFI_GATEWAY'"
        for d in $WIFI_DNS; do valid_ip "$d" || fail 400 "dns: wrong address '$d'"; done
        ;;
    *) fail 400 "ipmode must be dhcp or static" ;;
    esac
    case "$WIFI_AP_CHANNEL" in [1-9]|1[0-3]) ;; *) fail 400 "ap_channel must be 1..13" ;; esac
    [ $(blen "$WIFI_AP_SSID") -le 32 ] || fail 400 "ap_ssid longer than 32 bytes"
    valid_ip "$WIFI_AP_IP" || fail 400 "ap_ip: wrong address '$WIFI_AP_IP'"
    case "${WIFI_AP_IP##*.}" in 0|255) fail 400 "ap_ip: last number must be 1..254" ;; esac
    eth=$(cat /tmp/udhcpc.eth0.ip 2>/dev/null)
    [ -n "$eth" ] && [ "${eth%.*}" = "${WIFI_AP_IP%.*}" ] && fail 400 "ap_ip $WIFI_AP_IP is in the eth0 network ($eth), choose another, e.g. 192.168.4.1"
    if [ "$WIFI_MODE" = ap ] || [ -n "$WIFI_AP_PASS" ]; then
        n=$(blen "$WIFI_AP_PASS")
        [ $n -ge 8 ] && [ $n -le 63 ] || fail 400 "ap_pass: WPA2 password of 8..63 characters"
    fi

    lock
    {
        for k in MODE BACKUP WAIT SSID PSK SSID2 PSK2 SSID3 PSK3 IPMODE IP NETMASK GATEWAY DNS AP_SSID AP_PASS AP_CHANNEL AP_IP; do
            eval "v=\$WIFI_$k"
            echo "WIFI_$k=$(sq "$v")"
        done
    } > $TMP.new
    netconf_write $TMP.new /tmp/wifi/net.conf.bak
    # Restart and check in the background: if the page is open over Wi-Fi, the connection will be lost now.
    setsid sh $WIFI apply /tmp/wifi/net.conf.bak < /dev/null > /dev/null 2>&1 9>&- &
    reply 200 "{\"ok\":true,\"applying\":true,\"check_s\":45,\"config\":$(sh $WIFI config)}"
}

do_wifi_scan() {
    r=$(sh $WIFI scan 2>/dev/null)
    case "$r" in \[*) reply 200 "{\"ok\":true,\"networks\":$r}" ;; esac
    fail 500 "scan failed: $r"
}

# netconf_write <new KEY='value' lines> <copy of the old net.conf>: replace keys in place, append new ones
# at the end, keep the old file for rollback. On FAT — via a temporary file and mv.
netconf_write() {
    { [ -f $NETCONF ] && tr -d '\r' < $NETCONF; } > $TMP.cur
    mkdir -p "${2%/*}"
    cp $TMP.cur "$2"
    awk -F= 'NR == FNR { v[$1] = $0; next }
             /^[A-Z_0-9]+=/ && ($1 in v) { if (!done[$1]++) print v[$1]; next }
             { print }
             END { for (k in v) if (!done[k]) print v[k] }' "$1" $TMP.cur > $TMP.net \
        && mv -f $TMP.net $NETCONF && sync || fail 500 "cannot write $NETCONF"
}

ip_num() { echo "$1" | awk -F. '{ printf "%.0f", (($1 * 256 + $2) * 256 + $3) * 256 + $4 }'; }

via_if() {      # which interface the request came through
    ip route get "$REMOTE_ADDR" 2>/dev/null | sed -n 's/.* dev \([^ ]*\).*/\1/p' | head -n1
}

# ---------- wired network (ROADMAP_SD 5.26, custom/eth.sh) ----------
do_eth() {
    if [ "$REQUEST_METHOD" = GET ]; then
        reply 200 "{\"ok\":true,\"via\":$(js "$(via_if)"),\"status\":$(sh $ETH status),\"config\":$(sh $ETH config)}"
    fi
    need POST
    read_params
    if [ "$(param confirm)" = 1 ]; then
        sh $ETH confirm
        reply 200 "{\"ok\":true,\"confirmed\":true}"
    fi
    grep -q '"pending"' /tmp/eth/apply 2>/dev/null && fail 409 "previous network settings are waiting for confirmation"
    grep -q '"pending"' /tmp/wifi/apply 2>/dev/null && fail 409 "Wi-Fi settings are being applied, try in a minute"
    { [ -f $NETCONF ] && tr -d '\r' < $NETCONF; } > $TMP.cur
    (
        MAC= MODE=dhcp HOSTNAME= MTU=1500 IP= NETMASK=255.255.255.0 GATEWAY= DNS= WIFI_AP_IP=192.168.4.1 WIFI_MODE=off
        . $TMP.cur
        for k in MAC MODE HOSTNAME MTU IP NETMASK GATEWAY DNS WIFI_AP_IP WIFI_MODE; do eval "v=\$$k"; echo "$k=$(sq "$v")"; done
    ) > $TMP.old 2> $TMP.err || fail 500 "cannot read $NETCONF: $(cat $TMP.err)"
    . $TMP.old
    for kv in mode:MODE ip:IP netmask:NETMASK gateway:GATEWAY dns:DNS hostname:HOSTNAME mtu:MTU mac:MAC; do
        v=$(param ${kv%%:*}) && eval "${kv#*:}=\$v"
    done
    MAC=$(echo "$MAC" | tr A-F a-f)
    case "$MODE" in
    dhcp) ;;
    static)
        valid_ip "$IP" || fail 400 "ip: wrong address '$IP'"
        valid_mask "$NETMASK" || fail 400 "netmask: wrong mask '$NETMASK'"
        a=$(ip_num "$IP") m=$(ip_num "$NETMASK")
        net=$(awk -v a=$a -v m=$m 'BEGIN { printf "%.0f", and(a, m) }')
        bc=$(awk -v n=$net -v m=$m 'BEGIN { printf "%.0f", n + 4294967295 - m }')
        [ "$a" != "$net" ] && [ "$a" != "$bc" ] || fail 400 "ip $IP is the network or broadcast address for $NETMASK"
        if [ -n "$GATEWAY" ]; then
            valid_ip "$GATEWAY" || fail 400 "gateway: wrong address '$GATEWAY'"
            g=$(ip_num "$GATEWAY")
            [ "$(awk -v g=$g -v m=$m 'BEGIN { printf "%.0f", and(g, m) }')" = "$net" ] \
                || fail 400 "gateway $GATEWAY is not in the network of $IP/$NETMASK"
            [ "$g" != "$a" ] || fail 400 "gateway equals ip"
        fi
        for d in $DNS; do valid_ip "$d" || fail 400 "dns: wrong address '$d'"; done
        [ "$WIFI_MODE" = ap ] && [ "${IP%.*}" = "${WIFI_AP_IP%.*}" ] && fail 400 "ip $IP is in the Wi-Fi access point network ($WIFI_AP_IP)"
        # Is the address taken by another device? (only if it is new for the camera)
        if [ "$IP" != "$(cat /tmp/udhcpc.eth0.ip 2>/dev/null)" ] && [ "$(cat /sys/class/net/eth0/carrier 2>/dev/null)" = 1 ]; then
            arping -D -q -c 2 -w 3 -I eth0 "$IP" > /dev/null 2>&1 || fail 400 "ip $IP is already used by another device on the network"
        fi
        ;;
    *) fail 400 "mode must be dhcp or static" ;;
    esac
    [ -z "$HOSTNAME" ] || echo "$HOSTNAME" | grep -qE '^[A-Za-z0-9]([A-Za-z0-9-]{0,61}[A-Za-z0-9])?$' \
        || fail 400 "hostname: latin letters, digits and '-', up to 63 characters"
    case "$MTU" in
    '') ;;
    *[!0-9]*) fail 400 "mtu must be a number" ;;
    *) [ "$MTU" -ge 576 ] && [ "$MTU" -le 1500 ] || fail 400 "mtu must be 576..1500" ;;
    esac
    if [ -n "$MAC" ]; then
        echo "$MAC" | grep -qE '^([0-9a-f]{2}:){5}[0-9a-f]{2}$' || fail 400 "mac: format aa:bb:cc:dd:ee:ff"
        [ $((0x${MAC%%:*} & 1)) = 0 ] || fail 400 "mac: multicast address (first byte must be even)"
        [ "$MAC" != 00:00:00:00:00:00 ] || fail 400 "mac: all zeros"
    fi
    lock
    for k in MAC MODE HOSTNAME MTU IP NETMASK GATEWAY DNS; do eval "v=\$$k"; echo "$k=$(sq "$v")"; done > $TMP.new
    netconf_write $TMP.new /tmp/eth/net.conf.bak
    # Restart in the background: the address may change. A page that sees the camera again sends confirm=1.
    setsid sh $ETH apply /tmp/eth/net.conf.bak < /dev/null > /dev/null 2>&1 9>&- &
    reply 200 "{\"ok\":true,\"applying\":true,\"confirm_s\":90,\"new_ip\":$([ "$MODE" = static ] && js "$IP" || echo null),\"config\":$(sh $ETH config)}"
}
