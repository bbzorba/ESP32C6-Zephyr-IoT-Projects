/* Included at the end of Zephyr's mbedTLS config (prj.conf).
 * Inbound records must fit our retained history (~10 KB, src/mqtt_pub.c);
 * outbound writes are split into small records, so a 2 KB buffer is enough.
 */
#undef MBEDTLS_SSL_OUT_CONTENT_LEN
#define MBEDTLS_SSL_OUT_CONTENT_LEN 2048
