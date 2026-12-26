/*
 * Поверх стандартного mbedtls_config.h 3.6 для WebRTC в vrec (ROADMAP_SD 5.16, tools/build_webrtc.sh).
 * Нужен DTLS 1.2 сервер с расширением use_srtp (RFC 5764) и ECDSA P-256: им подписан самоподписанный
 * сертификат vrec, его отпечаток идёт в SDP-ответ. Всё лишнее отрезает --gc-sections при линковке vrec.
 */
#define MBEDTLS_SSL_DTLS_SRTP

/* Буферы записи TLS на каждое соединение: по умолчанию 16 КБ на вход и выход. Самое длинное сообщение
 * DTLS-рукопожатия — сертификат браузера (ECDSA, < 1 КБ); медиа через TLS не идёт, только SRTP. */
#define MBEDTLS_SSL_IN_CONTENT_LEN  4096
#define MBEDTLS_SSL_OUT_CONTENT_LEN 4096

/* TLS 1.3 браузеры в DTLS не используют (DTLS 1.3 нет ни в Chrome, ни в Firefox). */
#undef MBEDTLS_SSL_PROTO_TLS1_3
