/* mbedtls_user_config.h — added to Mbed TLS's default configuration on the
 * desktop (cmake/mbedtls.cmake). The ESP32 build sets the same options through
 * sdkconfig: esp32/mbedtls.defaults. Keep the two in step.
 *
 * Already ON in the default configuration, and needed by us:
 *   MBEDTLS_SSL_PROTO_DTLS      DTLS                       (Step 20)
 *   MBEDTLS_X509_CREATE_C       create certificates        (Step 19)
 *   MBEDTLS_X509_CRT_WRITE_C
 *   MBEDTLS_SSL_ALPN            ALPN, for HTTP/2 over TLS  (CMAF recorder)
 *   MBEDTLS_SSL_PROTO_TLS1_3    TLS 1.3, for HTTP/2 uploads (CMAF recorder C1.19a)
 *   MBEDTLS_HAVE_TIME_DATE      certificate dates checked  (CMAF recorder C1.19a)
 */

/* RFC 5764: the use_srtp extension — the DTLS handshake also agrees on the
 * SRTP protection profile, and exports the SRTP keys (Step 21). */
#define MBEDTLS_SSL_DTLS_SRTP
