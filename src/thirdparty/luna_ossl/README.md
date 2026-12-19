# luna_ossl

TLS and X.509 for Lunaria without OpenSSL.

Lunaria's runtime was written against OpenSSL's API (about a thousand call
sites: `SSL_*`, `X509_*`, `EVP_*`, `BN_*`, `EC_*`, `PKCS7_*`, …).  Rather than
rewrite them, this directory implements the slice of that API Lunaria uses,
shaped like OpenSSL 3 (`#include <openssl/ssl.h>` resolves to the headers in
`openssl/` here), on top of [Mbed TLS](../mbedtls) (Apache-2.0).

| file | what |
|------|------|
| `lo_core.c` | memory, error queue, RNG, BIGNUM, digests, HMAC, PBKDF2, PKCS#12 KDF |
| `lo_cipher.c` | AES (ECB/CBC/CTR/OFB/GCM, key wrap), DES/3DES, RC4 |
| `lo_der.c`, `lo_asn1.c` | DER reader/writer, ASN.1 strings/times/OIDs, X509_NAME |
| `lo_pkey.c`, `lo_ec.c`, `lo_ed25519.c` | EVP_PKEY (RSA, EC, Ed25519), key codecs, sign/verify, RSA padding, EC groups |
| `lo_x509.c`, `lo_verify.c` | X.509 parse/build/sign, PEM, PKCS#7, extensions, `X509_verify_cert` |
| `lo_ssl.c` | `SSL_CTX` / `SSL` (TLS 1.2 and 1.3, client and server, fd or memory BIOs) |

Certificate chains are not checked by Mbed TLS: the handshake runs with
verification off, then `lo_verify.c` checks the peer chain against the
context's `X509_STORE` (host name / IP, purpose, validity, path length, key
usage, security level), reporting the same `X509_V_ERR_*` codes OpenSSL does.

`mbedtls/include/mbedtls/mbedtls_config.h` is a hand-written minimal profile
(no DTLS, DHE, PSK, SHA-3, RIPEMD, CRL/CSR writing, PKCS#5/7/12 …).  Library
sources that compile to nothing under it have been removed.

## Differences from OpenSSL

* TLS 1.2 and 1.3 only (a minimum of 1.0 / 1.1 is raised to 1.2); no DHE suites.
* No session resumption: the session-cache calls are accepted and ignored.
* No SHA-3 / RIPEMD-160 digests; no seeds for named curves.
* Cipher names are IANA style (`TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256`) both
  when listed and when set with `SSL_set_cipher_list`.
* The error queue holds Mbed TLS codes; `ERR_error_string_n` renders them as
  `error:<lib>:<mbedtls message>`.

## Build

`make` builds `$(BUILD_DIR)/libluna_tls.a` (Mbed TLS + `lo_*.c`) and links it
wherever `HOST_CRYPTO_LIBS` was `-lssl -lcrypto`.  Windows additionally links
`-lbcrypt` (random bytes).  `luna-browser/Makefile` builds its own copy.
