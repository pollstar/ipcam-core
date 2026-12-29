#!/bin/sh
# mbedTLS and libsrtp — libraries for src/core/webrtc.c: static .a files and headers. Needed only if the
# board has FEAT_WEBRTC=1.
#
#   CROSS=<prefix> DL=<archive directory> DEST=<where to put> OPT=<flags> tools/build_webrtc.sh
#
# Variables are as in tools/build_live555.sh:
#   CROSS   toolchain prefix with "-" at the end
#   DL      directory with source archives (outside git, see below)
#   DEST    where to put lib/*.a, include/ and cppflags; recreated
#   OPT     compiler flags; no default: the float ABI must match vrec
#
# $DEST/cppflags — options for compiling webrtc.c, pass as @$DEST/cppflags. It also holds the define
# MBEDTLS_USER_CONFIG_FILE: the layout of mbedTLS structures in the headers depends on it.
#
# What is for what:
#   mbedTLS 3.6.4 — DTLS 1.2 with use_srtp, ECDSA certificate, HMAC-SHA1 for STUN;
#   libsrtp 2.6.0 — RTP/RTCP encryption, own cryptography, no OpenSSL.
# mbedTLS config — the standard one plus tools/webrtc/mbedtls_user_config.h.
#
# Sources:
#   https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.4/mbedtls-3.6.4.tar.bz2
#   https://github.com/cisco/libsrtp/archive/refs/tags/v2.6.0.tar.gz   (save as libsrtp-2.6.0.tar.gz)
#
# Run where the board toolchain is already in PATH: the board project's wrapper brings up the container.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
MBED=mbedtls-3.6.4
MBED_SHA=ec35b18a6c593cf98c3e30db8b98ff93e8940a8c4e690e66b41dfc011d678110
SRTP=libsrtp-2.6.0
SRTP_SHA=bf641aa654861be10570bfc137d1441283822418e9757dc71ebb69a6cf84ea6b

[ -n "${CROSS:-}" ] || { echo "CROSS is not set: toolchain prefix" >&2; exit 2; }
[ -n "${DL:-}" ]    || { echo "DL is not set: directory with the source archives" >&2; exit 2; }
[ -n "${DEST:-}" ]  || { echo "DEST is not set: where to put the libraries" >&2; exit 2; }
[ -n "${OPT:-}" ]   || { echo "OPT is not set: compiler flags (same float ABI as vrec)" >&2; exit 2; }
SRC=$DEST/src

command -v "${CROSS}gcc" > /dev/null || { echo "no ${CROSS}gcc in PATH" >&2; exit 1; }
for f in "$MBED.tar.bz2" "$SRTP.tar.gz"; do
    [ -f "$DL/$f" ] || { echo "no $DL/$f: download link is in the header of $0" >&2; exit 1; }
done
echo "$MBED_SHA  $DL/$MBED.tar.bz2" | sha256sum -c --quiet
echo "$SRTP_SHA  $DL/$SRTP.tar.gz" | sha256sum -c --quiet

rm -rf "$SRC" "$DEST/lib" "$DEST/include" "$DEST/cppflags"
mkdir -p "$SRC" "$DEST/lib" "$DEST/include/srtp2"

echo "=== mbedtls"
tar -xjf "$DL/$MBED.tar.bz2" -C "$SRC"
M=$SRC/$MBED
cp "$HERE/webrtc/mbedtls_user_config.h" "$M/include/mbedtls/"
# Do not regenerate files already present in the release archive (perl and python3-jsonschema are needed):
# GEN_FILES= removes the dependency for most, but the PSA wrappers depend on templates even without it, hence touch.
touch "$M/library"/psa_crypto_driver_wrappers*
make -C "$M/library" -j"$(nproc)" GEN_FILES= CC="${CROSS}gcc" AR="${CROSS}ar" \
    CFLAGS="$OPT -DMBEDTLS_USER_CONFIG_FILE='<mbedtls/mbedtls_user_config.h>'" \
    libmbedcrypto.a libmbedx509.a libmbedtls.a
cp "$M/library"/libmbed*.a "$DEST/lib/"
cp -a "$M/include/mbedtls" "$M/include/psa" "$DEST/include/"

echo "=== libsrtp"
tar -xzf "$DL/$SRTP.tar.gz" -C "$SRC"
S=$SRC/$SRTP
(cd "$S" && CFLAGS="$OPT" ./configure --host="${CROSS%-}" --disable-debug-logging --disable-log-stdout > /dev/null)
make -C "$S" -j"$(nproc)" libsrtp2.a
cp "$S/libsrtp2.a" "$DEST/lib/"
cp "$S/include/srtp.h" "$DEST/include/srtp2/"

cat > "$DEST/cppflags" <<END
-I$DEST/include
"-DMBEDTLS_USER_CONFIG_FILE=<mbedtls/mbedtls_user_config.h>"
END
echo "=== done: $DEST"
ls -l "$DEST/lib"
