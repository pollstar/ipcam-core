# start.sh — порядок запуска своего окружения камеры. Запускается точкой входа платы в фоне:
#   sh <CUSTOM>/start.sh > /tmp/custom.log 2>&1 &
# Сама точка входа платформенная (у каждой камеры свой способ зацепиться за стоковую загрузку)
# и в общий репозиторий не входит — см. doc/runtime.md.
#
# Платформы этот файл не знает. Всё, что зависит от камеры, — в двух местах:
#   etc/net.conf        настройки (сеть, время, порты); образец — etc/net.conf.sample
#   start.local.sh      платформенные шаги: модули ядра, разделы карты, диагностика.
#                       Подключается через "." в двух точках: early (до сети) и late (перед
#                       приложением) — см. local_hook ниже. Нет файла — шаги пропускаются.
#
# Служба поднимается, только если её скрипт лежит на носителе: нет svc/onvif.sh — ONVIF не
# стартует, править здесь ничего не надо. Та же дисциплина, что у api.d (см. www/README.md).
#
# stdout уходит в лог точки входа, поэтому всё дублируется в UART через /dev/console.
# Путь к себе — только средствами шелла: ни dirname, ни cut, ни head здесь звать нельзя.
# Этот блок выполняется ДО того, как ниже встанет свой busybox, то есть в стоковом окружении
# камеры, а оно бывает урезано до предела: на ST426 (Fullhan) в стоковом busybox нет ни
# dirname, ни basename, ни cut, ни tr, ни head, ни uname, ни pidof. С `dirname` переменная
# CUSTOM молча становилась пустой, и дальше не работало ничего: свой busybox не ставился
# (`--install: applet not found`), пользователи брались из `//etc/passwd.add`.
# ${0%/*} — это dirname для шелла; если в $0 нет "/", каталог текущий.
case "$0" in
    */*) _d=${0%/*} ;;
    *)   _d=. ;;
esac
CUSTOM=${CUSTOM:-$(cd "$_d" && pwd)}
SVC=$CUSTOM/svc
log() {
    # Время — builtin read, по той же причине: cut появится только со своим busybox.
    read _up _rest < /proc/uptime 2>/dev/null
    msg="[start.sh $_up] $*"
    echo "$msg"
    # Дублируем в UART: stdout уходит в файл, а консоль — единственное, что видно при отладке.
    # Проверка — чтобы на хосте (make check) не сыпались ошибки перенаправления.
    [ -w /dev/console ] && echo "$msg" > /dev/console
    return 0
}

# Платформенные шаги: start.local.sh вызывается как функция local_<этап>, если определена.
# Файл подключается один раз, в самом начале; функций может не быть — тогда шаг пропускается.
# Хук, которому важен свой код возврата, должен закончиться явным "return 0"/"return 1":
# иначе код достанется от последней команды в нём (обычно log, а он почти всегда успешен).
[ -f "$CUSTOM/start.local.sh" ] && . "$CUSTOM/start.local.sh"
local_hook() {
    command -v "local_$1" > /dev/null 2>&1 || return 0
    if "local_$1"; then :; else log "local_$1 returned $?"; fi
}

# Баннер читает /proc напрямую: uname, cut и tr в стоковом busybox могут отсутствовать,
# а свой встанет только следующим блоком. Версия ядра — из /proc/sys/kernel/osrelease
# (то же, что `uname -r`), нагрузка и память — разбором строк шеллом.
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

# ---------- свой busybox ----------
# Полный busybox: ссылки на applet'ы в /tmp/bin (на FAT ссылок нет, rootfs read-only).
# Бинарники запускаются прямо с носителя. Без рабочего busybox дальше идти незачем: стоковый
# собран урезанным, в нём нет половины нужных applet'ов.
BB=$CUSTOM/bin/busybox
DB=$CUSTOM/bin/dropbear
if [ -x $BB ] && $BB true 2>/dev/null; then
    mkdir -p /tmp/bin
    $BB --install -s /tmp/bin
    ln -sf $BB /tmp/bin/busybox     # иначе "busybox" в PATH — стоковый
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

# ---------- платформенное до сети ----------
# Модули ядра, debugfs, разделы носителя — всё, что должно быть готово раньше служб.
local_hook early

# ---------- настройки ----------
# Значения по умолчанию; etc/net.conf их перекрывает (формат — строки KEY=value, см. образец).
MAC= MODE=dhcp HOSTNAME= MTU=1500 IP= NETMASK=255.255.255.0 GATEWAY= DNS=
TZ=UTC0 HTTP_PORT=80 HTTPS_PORT=443
if [ -f $CUSTOM/etc/net.conf ]; then
    tr -d '\r' < $CUSTOM/etc/net.conf > /tmp/net.conf && . /tmp/net.conf
fi
# Часовой пояс в формате POSIX (musl и uClibc читают переменную TZ; /etc/localtime в стоке нет).
# Наследуют все процессы, которые запускает start.sh (syslogd, приложение); для SSH — в .profile.
export TZ
[ -n "$HOSTNAME" ] && hostname "$HOSTNAME"      # без этого в приглашении root@(none)

# ---------- логи в RAM ----------
# Файл в /tmp, 200 КиБ + одна ротация. Читать: tail -f /var/log/messages.
if [ -n "$BB" ] && ! pidof syslogd > /dev/null; then
    mkdir -p /var/log
    /tmp/bin/syslogd -O /var/log/messages -s 100 -b 1 && /tmp/bin/klogd \
        && log "syslogd: /var/log/messages" || log "syslogd FAILED"
fi

# ---------- пользователи ----------
# Копии passwd/shadow/group в /tmp/etc + строки из etc/*.add, затем bind-mount поверх /etc.
# Повторный запуск start.sh не дописывает строки второй раз.
add_lines() {   # add_lines <файл в /tmp/etc> <файл .add>
    [ -f "$2" ] || return 0
    [ -n "$(tail -c1 "$1")" ] && echo >> "$1"        # последняя строка без \n
    tr -d '\r' < "$2" | grep -Ev '^[[:space:]]*(#|$)' >> "$1"
}
if [ -n "$BB" ] && [ ! -f /tmp/etc/.done ]; then
    mkdir -p /tmp/etc
    for f in passwd shadow group; do
        cp /etc/$f /tmp/etc/$f
        add_lines /tmp/etc/$f $CUSTOM/etc/$f.add
    done
    # Стоковый busybox часто собран без FEATURE_SHADOWPASSWDS: shadow он не читает и сравнивает
    # пароль с полем из passwd, где стоит "x". Поэтому хеш из shadow.add переносим в passwd
    # (только для пользователей из shadow.add). dropbear при поле не "x" тоже берёт хеш оттуда.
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

    # Домашние каталоги из passwd.add, если они в /tmp: .profile с PATH и ключи SSH.
    # Права 700/600 и владелец обязательны для dropbear; на FAT их нет, поэтому копируем.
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

# ---------- сеть ----------
# Настройки — в etc/net.conf; меняются и с web-страницы (вкладка «Сеть»).
if [ -n "$BB" ] && [ -f $SVC/eth.sh ] && [ -d /sys/class/net/eth0 ]; then
    if [ -f /tmp/udhcpc.eth0.pid ] && kill -0 "$(cat /tmp/udhcpc.eth0.pid)" 2>/dev/null; then
        log "eth0: udhcpc already running"
    else
        sh $SVC/eth.sh start < /dev/null || log "eth.sh FAILED"
    fi
fi

# WIFI_MODE в net.conf: off, sta или ap; WIFI_BACKUP=1 — только когда нет связи по кабелю.
if [ -n "$BB" ] && [ -f $SVC/wifi.sh ]; then
    sh $SVC/wifi.sh start < /dev/null > /dev/null 2>&1 \
        && log "wifi: mode ${WIFI_MODE:-off}$([ "$WIFI_BACKUP" = 0 ] || echo ', backup'), see syslog (tag wifi)" || log "wifi.sh FAILED"
fi

# ---------- время ----------
# TIME_MODE в net.conf: auto — NTP, а без интернета Date из HTTP-ответа роутера; manual — с web.
# RTC без батарейки: после отключения питания часы идут с 1970, пока не придёт время.
if [ -n "$BB" ] && [ -f $SVC/timesync.sh ]; then
    sh $SVC/timesync.sh start && log "time: $(date), TZ $TZ" || log "timesync FAILED"
fi

# ---------- HTTP API и страница ----------
# busybox httpd, корень app/www, API — cgi-bin/api. Порт — HTTP_PORT из net.conf.
# Доступ: etc/httpd.conf (формат busybox httpd), без него — Basic auth пользователем admin
# с тем же паролем, что для SSH (":*" — пароль из /etc/passwd, поэтому после блока пользователей).
if [ -n "$BB" ] && [ -n "$HTTP_PORT" ] && [ -d $CUSTOM/app/www ]; then
    if pidof httpd > /dev/null; then
        log "httpd already running"
    else
        if [ -f $CUSTOM/etc/httpd.conf ]; then
            tr -d '\r' < $CUSTOM/etc/httpd.conf > /tmp/httpd.conf
        else
            echo '/:admin:*' > /tmp/httpd.conf
        fi
        # httpd уходит в фон сам. Ошибки CGI отдаёт в ответе JSON, stderr не нужен.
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
# Ключ хоста — в каталоге, который переживает замену носителя (DROPBEAR_KEYDIR, обычно раздел
# во флеше); нет такого — рядом с bin/, тогда при замене карты ключ сменится.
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
        # Сообщения dropbear (входы, ошибки) — в syslog; в /tmp/dropbear.log только ошибки запуска.
        if /tmp/bin/dropbear -r $KEY -p 22 -P /tmp/dropbear.pid 2>> /tmp/dropbear.log; then
            log "dropbear on :22"
        else
            log "dropbear FAILED: $(tail -n3 /tmp/dropbear.log | tr '\n' ' ')"
        fi
    fi
fi

# telnetd — только если на носителе есть файл-флаг etc/telnet (вход открытым текстом, для отладки).
if [ -n "$BB" ] && [ -f $CUSTOM/etc/telnet ]; then
    if pidof telnetd > /dev/null; then
        log "telnetd already running"
    else
        /tmp/bin/telnetd -l /bin/login -p 23 && log "telnetd on :23" || log "telnetd FAILED"
    fi
fi

# ---------- службы поверх HTTP ----------
# HTTPS: lighttpd перед httpd. Нужен, если в браузере требуется микрофон (домофон): доступ к
# микрофону даётся только по HTTPS. HTTPS_PORT в net.conf (пусто или 0 — выключен).
if [ -n "$BB" ] && [ -f $SVC/https.sh ] && pidof httpd > /dev/null; then
    sh $SVC/https.sh start < /dev/null > /dev/null 2>&1 \
        && log "https: $(sh $SVC/https.sh status)" || log "https.sh FAILED, see syslog (tag https)"
fi

# mDNS — камера доступна как http://<HOSTNAME>.local/. После dropbear и httpd: объявляются
# только запущенные службы. MDNS=0 в net.conf — выключено.
if [ -n "$BB" ] && [ -f $SVC/mdns.sh ]; then
    sh $SVC/mdns.sh start < /dev/null > /dev/null 2>&1 \
        && log "mdns: $(sh $SVC/mdns.sh status)" || log "mdns.sh FAILED, see syslog (tag mdns)"
fi

# ONVIF: WS-Discovery и службы — камеру находят NVR, Home Assistant, Frigate. ONVIF=0 — выключено.
if [ -n "$BB" ] && [ -f $SVC/onvif.sh ]; then
    sh $SVC/onvif.sh start < /dev/null > /dev/null 2>&1 \
        && log "onvif: $(sh $SVC/onvif.sh status)" || log "onvif.sh FAILED, see syslog (tag onvif)"
fi

# MQTT: состояние, события зон и команды через брокер, автообнаружение в Home Assistant.
# MQTT=0 в net.conf (по умолчанию) — выключено. Подключается в фоне и сам переподключается.
if [ -n "$BB" ] && [ -f $SVC/mqtt.sh ]; then
    sh $SVC/mqtt.sh start < /dev/null > /dev/null 2>&1 \
        && log "mqtt: $(sh $SVC/mqtt.sh status)" || log "mqtt.sh FAILED, see syslog (tag mqtt)"
fi

# ---------- платформенное перед приложением ----------
# Раздел для записей, диагностика, всё, что должно быть готово к старту приложения.
local_hook late

# ---------- копия логов на носитель ----------
# Логи живут в tmpfs; logsd.sh переносит их на карту. Стартует до приложения: строки загрузки
# копятся в RAM и уходят на карту, когда раздел смонтирован.
if [ -n "$BB" ] && [ -f $SVC/logsd.sh ]; then
    if pgrep -f logsd.sh > /dev/null; then
        log "logsd already running"
    else
        setsid sh $SVC/logsd.sh < /dev/null > /dev/null 2>&1 &
        log "logsd: logs to card (etc/log.conf), see syslog (tag logsd)"
    fi
fi

# ---------- приложение ----------
# app/run.sh start|stop|restart|status; что запускать — app/app.conf.
if [ -n "$BB" ] && [ -f $CUSTOM/app/run.sh ]; then
    sh $CUSTOM/app/run.sh start
fi

# ---------- разовые команды ----------
# etc/cmd.sh выполняется один раз, вывод в etc/cmd.log, затем файл переименовывается в cmd.sh.done.
if [ -f $CUSTOM/etc/cmd.sh ]; then
    log "run $CUSTOM/etc/cmd.sh, output in $CUSTOM/etc/cmd.log"
    sh $CUSTOM/etc/cmd.sh > $CUSTOM/etc/cmd.log 2>&1
    mv $CUSTOM/etc/cmd.sh $CUSTOM/etc/cmd.sh.done
fi
sync

log "done"
