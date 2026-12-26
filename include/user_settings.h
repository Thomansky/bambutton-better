#pragma once
// wolfSSL configuration for Bambutton (ESP32-C3, Arduino core).
// Used only by the Bambuddy https client (src/TlsClient.cpp). The online
// update keeps the core's mbedTLS (WiFiClientSecure).
//
// This file replaces the one shipped in the Arduino-wolfSSL package; the
// "-I include" build flag puts it first on the include path.

#define WOLFSSL_USER_SETTINGS_ID "Bambutton user_settings.h"
#undef  WOLFSSL_IGNORE_FILE_WARN
#define WOLFSSL_IGNORE_FILE_WARN
#undef  WOLFSSL_ESPIDF          // Arduino build, not ESP-IDF

// ---- What the board does with it ------------------------------------------
#define NO_WOLFSSL_SERVER       // client only
#define NO_FILESYSTEM
#define NO_WOLFSSL_DIR
#define WOLFSSL_NO_CURRDIR
#define WOLFSSL_USER_IO         // TlsClient provides the socket I/O callbacks
// Only the Bambuddy worker task uses wolfSSL, so no locking is needed.
#define SINGLE_THREADED
#define NO_SESSION_CACHE

// ---- Protocol: TLS 1.3 and 1.2, nothing older ------------------------------
#define WOLFSSL_TLS13
#define NO_OLD_TLS
#define HAVE_TLS_EXTENSIONS
#define HAVE_SUPPORTED_CURVES
#define HAVE_SNI
#define HAVE_HKDF
#define HAVE_AEAD
#define HAVE_ENCRYPT_THEN_MAC

// ---- Algorithms -------------------------------------------------------------
#define HAVE_AESGCM
#define HAVE_CHACHA
#define HAVE_POLY1305
#define HAVE_ECC
#define ECC_TIMING_RESISTANT
#define HAVE_CURVE25519
#define WOLFSSL_SHA384
#define WOLFSSL_SHA512
#define WC_RSA_PSS              // TLS 1.3 RSA signatures
#define WC_RSA_BLINDING
#define NO_DH                   // ECDHE covers TLS 1.2 key exchange
#define NO_DSA
#define NO_RC4
#define NO_MD4
#define NO_DES3
#define NO_PSK

// Math: one implementation for ECC and RSA. 4096 bits because several
// public roots (e.g. ISRG Root X1) are RSA-4096.
#undef  USE_FAST_MATH
#define WOLFSSL_SP_MATH_ALL
#define WOLFSSL_SP_SMALL
#define SP_INT_BITS 4096

// ---- Certificates -----------------------------------------------------------
// The board has no clock, so validity dates cannot be checked; chain, signature
// and host name are. Same rule as the mbedTLS code in OnlineUpdate.cpp.
#define NO_ASN_TIME
// Stop at the first certificate we trust, even when the server sends more of
// the chain (e.g. a cross-signed root).
#define WOLFSSL_ALT_CERT_CHAINS

// ---- Memory -----------------------------------------------------------------
#define WOLFSSL_SMALL_STACK     // large temporaries on the heap, not the task stack
#define RSA_LOW_MEM

// ---- Randomness -------------------------------------------------------------
// The ESP32 hardware RNG; it is a true RNG while the radio is on, which it
// always is when the board talks to Bambuddy. Defined in TlsClient.cpp.
#ifdef __cplusplus
extern "C" {
#endif
int bambutton_rng_block(unsigned char *out, unsigned int sz);
#ifdef __cplusplus
}
#endif
#define CUSTOM_RAND_GENERATE_BLOCK bambutton_rng_block
