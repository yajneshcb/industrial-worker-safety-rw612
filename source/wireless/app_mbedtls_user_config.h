/* Copyright 2026. Application-level mbedTLS overrides for FRDM-RW612 HTTPS client. */
#ifndef APP_MBEDTLS_USER_CONFIG_H
#define APP_MBEDTLS_USER_CONFIG_H

/*
 * Disable MBEDTLS_USE_PSA_CRYPTO so mbedTLS 3.x TLS 1.2 handshake uses
 * standard software PK/ECDH/GCM instead of PSA Crypto hooks that return
 * MBEDTLS_ERR_SSL_HW_ACCEL_FAILED (-0x7F80) when psa_crypto_config=n.
 */
#undef MBEDTLS_USE_PSA_CRYPTO

#endif /* APP_MBEDTLS_USER_CONFIG_H */
