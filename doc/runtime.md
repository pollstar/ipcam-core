**English** | [Русский](runtime.ru.md)

# runtime — running the application on the camera

The common part of the environment: what is brought up on the camera around the application, and in what order.
Like the code, it is divided by the rule "common code asks *is there such a feature*, not *which platform is this*".

Split out of `openipc_v851se` (Allwinner V851SE) while porting to `openipc_st426_8m`
(Fullhan FH8852V201). On the V851SE all of this works; on the second board it is verified as its
video pipeline gets ready, so not everything was moved out at once — see "Order of moving things out".

## Layout on the camera

```
<CUSTOM>/                 root of our own files on the storage (SD or partition)
  start.sh                startup order (this repository)
  start.local.sh          platform steps: modules, partitions, diagnostics (board project)
  etc/net.conf            settings: network, time, ports, Wi-Fi, ONVIF, MQTT
  etc/log.conf            settings for copying logs to the card
  etc/passwd.add etc/shadow.add etc/group.add etc/authorized_keys
  etc/httpd.conf          HTTP access (busybox httpd format); if absent, Basic auth admin
  etc/telnet              flag file: start telnetd (debugging, password in clear text)
  etc/cmd.sh              one-off commands as root, executed once
  bin/                    static utilities: busybox, dropbear, jsonfilter, mdnsd, ...
  svc/*.sh                services: eth, wifi, timesync, mdns, https, onvif, mqtt, logsd
  app/run.sh app/app.conf application startup (this repository / board settings)
  app/www/ app/api.d/     page and HTTP API (this repository)
  lib/json.sh             writing and parsing JSON in scripts (this repository)
```

`CUSTOM` is determined from the path of `start.sh` and can be overridden by an environment variable.

## Startup order

The entry point is platform-specific: each camera has its own way of hooking into the stock boot, and there is
no common code there (see "Entry point"). Its only job is to mount the storage and
run `start.sh` in the background, redirecting the output to a file.

```
<board entry point>
  └─ sh <CUSTOM>/start.sh > /tmp/custom.log 2>&1 &
       ├─ busybox --install -s /tmp/bin        our busybox on top of the stock one (PATH)
       ├─ local_early                          platform: modules, debugfs, partitions
       ├─ etc/net.conf                         settings, export TZ, hostname
       ├─ syslogd + klogd                      logs in RAM (/var/log/messages)
       ├─ users                                /tmp/etc/{passwd,shadow,group} → bind onto /etc
       ├─ svc/eth.sh, svc/wifi.sh              network
       ├─ svc/timesync.sh                      clock
       ├─ httpd                                page and API (cgi-bin/api)
       ├─ dropbear :22                         SSH; telnetd only by flag file
       ├─ svc/https.sh, mdns.sh, onvif.sh, mqtt.sh
       ├─ local_late                           platform: recordings partition, diagnostics
       ├─ svc/logsd.sh                         copy of logs to the card
       ├─ app/run.sh start                     application
       └─ etc/cmd.sh                           one-off commands
```

Why this order and not another:

- **busybox first.** The stock busybox is usually a stripped-down build, and without our own, half of the steps
  simply would not run. If there is no working `bin/busybox`, all steps that need it are skipped,
  but `start.sh` still runs to the end.
- **Users before httpd.** Basic auth by default takes the password from `/etc/passwd` (`/:admin:*`),
  so `/etc` must already be replaced.
- **mDNS and ONVIF after dropbear and httpd.** They announce on the network only the services that
  are actually running.
- **logsd before the application.** Boot lines accumulate in RAM and go to the card once its partition
  is mounted; start it later and they are lost.
- **The application last.** By this point there is network, time, the card and logs.

## How a service is turned off

A service is brought up only if its script is on the storage. No `svc/onvif.sh` — ONVIF does not
start, and nothing needs editing in `start.sh`. It is the same discipline as with the HTTP API
handlers (`www/README.md`): the handler of a group the board does not have is simply not copied.

The second level is the keys in `etc/net.conf` (`ONVIF=0`, `MQTT=0`, `MDNS=0`, `HTTPS_PORT=`): the service
is on the storage but turned off, and can be turned on from the web page without re-uploading.

## Platform-specific: start.local.sh

`start.sh` calls `local_early` (before the network) and `local_late` (before the application) if the board project
has defined them in `start.local.sh`. Everything another camera does not have goes there: loading and unloading
kernel modules, mounting storage partitions, `fsck`, a diagnostic dump, workarounds for vendor
quirks.

```sh
# <CUSTOM>/start.local.sh — example
local_early() {
    grep -q " /sys/kernel/debug " /proc/mounts || mount -t debugfs none /sys/kernel/debug
    insmod /lib/modules/$(uname -r)/bgm.ko        # motion detection, stock does not load it
    return 0
}
local_late() {
    # recordings partition: fsck is slow, so in the background; the application waits for /tmp/rec.ready
    rec_mount > /dev/null 2>&1 &
    return 0
}
```

A hook whose return code matters must end with an explicit `return` — otherwise the code comes
from the last command, and `log` almost always succeeds.

## Entry point — not moved out

Each camera has its own way of getting into the stock boot, and there is no common code here:

| | V851SE | ST426-8M |
|---|---|---|
| Hook | `/config/debug.sh`, the stock `run.sh` does `source` | spliced into `run.sh` of the rebuilt appfs |
| Where it lives | `config` partition (jffs2), edited without reflashing | `config/init` in jffs2, the hook is in squashfs |
| Code comes from | SD | SD |
| Rollback | pull out the card, or the file `custom/disable` | remove `config/init` |

Only the intent is common here: **a minimal hook in flash, all the logic on removable storage**,
and a mandatory rollback path that does not require a soldering iron. This is worth observing on every board, but
it cannot be expressed in code.

## Tools

Building static utilities is in `tools/`. Each board sets up its toolchain its own way (Docker, vendor
SDK), so the build scripts keep no container of their own: the board project's wrapper sets
`CROSS`, `DL`, `DEST`, `OPT` and calls the script.

| Utility | What for | Script |
|---|---|---|
| `jsonfilter` | parsing JSON in scripts; **without it `cgi-bin/api` answers 500** | `tools/build_jsonfilter.sh` |
| `busybox`, `dropbear` | full set of applets, SSH | not moved out (see the order) |
| `lighttpd`, `mbedtls` | HTTPS | not moved out |
| `onvif_simple_server` | ONVIF | not moved out |
| `mosquitto_pub/sub` | MQTT | not moved out |

`jsonfilter` is built with the patches from `tools/jsonfilter-patches/`: compact output, the build
marker `compact-2`, the `-j` option. The camera scripts depend on the first and third; `tools/deploy.sh`
looks for the marker in the binary and refuses to upload an unpatched build.

## Upload

`tools/deploy.sh [-r] <host> [file ...]` — over SSH, without pulling the card out. Settings come from the
environment (`SD_SRC`, `SD_DEST`, `SD_USER`, `SD_MOUNT`, `SD_KEEP`), convenient to set in the board project's wrapper.

The decisions in it that matter and were expensive to discover:

- files go **as a tar stream in a single ssh call**, into `<SD_DEST>/.deploy`, and are renamed from there
  into place: this way even binaries running straight from the card (`busybox`, `dropbear`) get replaced — writing
  over a running file would give `Text file busy`;
- **not via `/tmp`**: it is a tmpfs in RAM, and a full upload with the application running drove it to OOM;
- **dependencies are added automatically**: `lib/json.sh` always goes along with a script, `bin/jsonfilter`
  too with those that parse JSON, and `cgi-bin/api` only together with its `api.d/*`;
- **a check for the `compact-2` marker** in `jsonfilter`: otherwise the API on the card silently does not work;
- **files from `SD_KEEP` on the camera are not overwritten** (`etc/net.conf`, `etc/authorized_keys`: each camera has
  its own MAC and key); if missing on the camera they are installed, if named explicitly in the command they are replaced;
- `-r` reads `~/.profile` before the restart — otherwise the application starts in UTC and the recording file
  names are off by the time zone.

## Order of moving things out

Moved here (verified on the V851SE, contains no platform code):

- `runtime/app/run.sh` — supervisor, restart policy, `oom_score_adj`, `RMMOD`; `/tmp/app.want` exists while the
  application is supposed to be running (for the board's watchdog);
- `runtime/start.sh` — the skeleton of the startup order;
- `runtime/etc/*.sample` — settings templates;
- `tools/deploy.sh`, `tools/build_jsonfilter.sh` + patches.

`tools/build_live555.sh` + patches were taken from the V851SE project, but so far built and verified only on the ST426.

Waiting for a second working platform — for now lives in the board project:

| What | Why it waits |
|---|---|
| `svc/timesync.sh`, `svc/mdns.sh`, `svc/logsd.sh`, `svc/https.sh` | there is almost nothing platform-specific (model name, RTC name, paths) — move out once they work on the second board; solved by substituting `BOARD_NAME` |
| `svc/onvif.sh`, `svc/mqtt.sh` | the same, plus a dependency on the set of streams and presets |
| `svc/eth.sh` | looks portable, but the second board has a different MAC driver |
| `svc/wifi.sh` | hard-wired to a particular radio module (`insmod`/`rmmod`, power via GPIO). Needs a "radio on/off" layer modelled on the HAL |
| `tools/build_static.sh` and other builds | depend on how a board sets up its toolchain, and on the float ABI decision |
| Ready-made `bin/*` binaries | the boards have different libc and ABI; the **build scripts** are moved out, not the artifacts |

The rule is the same as for code: do not move into the common part what has a single user. A copy is more honest
than common code with a single consumer and one board's assumptions baked into it.
