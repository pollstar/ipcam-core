/*
 * On top of the standard mbedtls_config.h 3.6 for WebRTC in vrec (ROADMAP_SD 5.16, tools/build_webrtc.sh).
 * A DTLS 1.2 server with the use_srtp extension (RFC 5764) and ECDSA P-256 is needed: it signs the self-signed
 * vrec certificate whose fingerprint goes into the SDP answer. --gc-sections cuts everything extra when linking vrec.
 */
#define MBEDTLS_SSL_DTLS_SRTP

/* TLS record buffers per connection: 16 KB for input and output by default. The longest DTLS
 * handshake message is the browser certificate (ECDSA, < 1 KB); media does not go through TLS, only SRTP. */
#define MBEDTLS_SSL_IN_CONTENT_LEN  4096
#define MBEDTLS_SSL_OUT_CONTENT_LEN 4096

/* Browsers do not use TLS 1.3 in DTLS (neither Chrome nor Firefox has DTLS 1.3). */
#undef MBEDTLS_SSL_PROTO_TLS1_3
