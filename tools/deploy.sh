#!/bin/sh
# Upload custom/ to the camera's SD card over SSH, without removing the card.
#
#   deploy.sh [-r] <host> [file ...]
#
# Called from a board project (each has its own directories and path on the camera), so settings come
# through the environment; it is convenient to set them in the project's tools/deploy.sh wrapper:
#
#   SD_SRC    source directories separated by spaces, merged in the given order (later ones on top):
#             usually "<project>/sd/custom <project>/out/sd/custom <core>/www ..."
#   SD_DEST   directory on the camera where everything goes (default /mnt/sdcard/custom)
#   SD_USER   default SSH user (default admin)
#   SD_MOUNT  SD card mount point, its presence is checked before uploading
#             (default is the top-level directory of SD_DEST)
#   SD_KEEP   space-separated files that are specific to each camera (etc/net.conf ...): if such a file is already
#             on the camera, it stays as it was. To replace it, name the file in the command explicitly
#   SSH_OPTS  ssh options
#
# Files are given relative to the custom/ root: start.sh etc/net.conf app/run.sh ...
# Without a file list everything is uploaded except SD_KEEP files already present on the camera.
# -r — restart the application after uploading (app/run.sh restart). Before that
# ~/.profile is read: it has the TZ set at boot; without it the ssh command would start the application
# in UTC and recording file names would be offset.
# Host — an address or user@address. ssh options — via SSH_OPTS.
#
# A single ssh call: files go as a tar stream straight to the SD card, into <SD_DEST>/.deploy, and from there
# are renamed into place (mv within one filesystem — no copying). This also replaces
# binaries currently running from the card (busybox, dropbear): writing over a running
# file would give "Text file busy". sync at the end.
# Not via /tmp: it is a tmpfs in RAM, a full upload (~8 MB) with the application running led
# to OOM.
set -eu

DEST=${SD_DEST:-/mnt/sdcard/custom}
USER_DEF=${SD_USER:-admin}
# Mount point: the first directory of the path (/mnt/sdcard/custom → /mnt/sdcard) unless set.
MOUNT=${SD_MOUNT:-$(dirname "$DEST")}

restart=
if [ "${1:-}" = -r ]; then restart=1; shift; fi
[ $# -ge 1 ] || { sed -n '2,26p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
host=$1; shift
case "$host" in *@*) ;; *) host=$USER_DEF@$host ;; esac

[ -n "${SD_SRC:-}" ] || { echo "SD_SRC is not set: source directories separated by spaces" >&2; exit 2; }

# Files named explicitly in the command are removed from SD_KEEP: replacing them is what was asked.
keep=
for k in ${SD_KEEP:-}; do
    for f in "$@"; do [ "${f#./}" = "$k" ] && continue 2; done
    keep="$keep $k"
done

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT

# Sources are merged in the order listed: what comes later overrides what came before.
for d in $SD_SRC; do
    [ -d "$d" ] || { echo "no source directory $d" >&2; exit 1; }
    cp -a "$d/." "$stage/"
done

# api expects jsonfilter with the tools/jsonfilter-patches patches (output without spaces):
# the build mark is in the file itself. Also checked on a full upload: without the utility or with an old
# build, api on the card does not work.
jf_check() {
    [ -f "$stage/bin/jsonfilter" ] || { echo "no bin/jsonfilter in the sources: first run tools/build_jsonfilter.sh" >&2; return 1; }
    grep -aq 'compact-2' "$stage/bin/jsonfilter" ||
        { echo "bin/jsonfilter is built without the patches (no compact-2 mark): rebuild with tools/build_jsonfilter.sh" >&2; return 1; }
}
if [ $# -eq 0 ]; then jf_check; fi
if [ $# -gt 0 ]; then
    sel=$(mktemp -d)
    # api handlers are in app/api.d (loaded by request path): api does not work without them,
    # nor they without api
    for f in "$@"; do
        case "$f" in app/www/cgi-bin/api|app/api.d|app/api.d/*) set -- "$@" app/www/cgi-bin/api $(cd "$stage" && ls app/api.d/*.sh); break ;; esac
    done
    # lib/json.sh is needed by all scripts (js, jsn): it goes with any of them, otherwise on a card without it
    # they write empty strings
    for f in "$@"; do
        case "$f" in *.sh|app/www/cgi-bin/api) set -- "$@" lib/json.sh; break ;; esac
    done
    # these scripts parse JSON with the bin/jsonfilter utility (jf in lib/json.sh), api without it
    # answers 500: it goes together with any of them. The other scripts do not need it — they can be
    # uploaded without the build too.
    for f in "$@"; do
        case "$f" in app/www/cgi-bin/api|mqtt.sh|app/onvif-ptz.sh|start.sh) set -- "$@" bin/jsonfilter; break ;; esac
    done
    for f in "$@"; do
        case "$f" in bin/jsonfilter) jf_check || { rm -rf "$sel"; exit 1; }; break ;; esac
    done
    for f in "$@"; do
        [ -e "$stage/$f" ] || { echo "no $f in any SD_SRC directory" >&2; rm -rf "$sel"; exit 1; }
        mkdir -p "$sel/$(dirname "$f")"
        cp -a "$stage/$f" "$sel/$f"
    done
    rm -rf "$stage"; stage=$sel
fi

echo "→ $host:$DEST/"
(cd "$stage" && find . -type f | sed 's|^\./|  |')

# On the camera: the session PATH starts with /tmp/bin (own busybox from the card).
tar -C "$stage" --owner=0 --group=0 -cf - . | ssh ${SSH_OPTS:-} "$host" '
set -e
grep -q " '"$MOUNT"' " /proc/mounts || { echo "the card is not mounted on '"$MOUNT"'" >&2; exit 1; }
d='"$DEST"'/.deploy
rm -rf "$d"; mkdir -p "$d"; cd "$d"
tar -xof -
find . -type f | while read -r f; do
    f=${f#./}
    case " '"$keep"' " in *" $f "*)
        if [ -e "'"$DEST"'/$f" ]; then
            echo "kept as is: $f (to replace it, name it in the command)"
            continue
        fi ;;
    esac
    mkdir -p "'"$DEST"'/$(dirname "$f")"
    mv -f "$f" "'"$DEST"'/$f"
done
cd /; rm -rf "$d"; sync
echo "done, synced"
'"${restart:+. ~/.profile 2>/dev/null; sh $DEST/app/run.sh restart}"
