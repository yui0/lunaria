/* luna_ossl — the slice of the OpenSSL API Lunaria uses, implemented on Mbed TLS.
 *
 * Lunaria's Java/Android runtime (JCA, JSSE, BigInteger, X.509) was written
 * against OpenSSL.  This layer keeps those call sites unchanged while the
 * crypto itself comes from the vendored Mbed TLS (Apache-2.0), so no OpenSSL
 * library has to be installed, bundled or linked.  Names follow OpenSSL 3;
 * semantics follow what the call sites rely on, not the whole API.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef LUNA_OSSL_H
#define LUNA_OSSL_H

#include <stddef.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <time.h>

/* <windows.h>/<wincrypt.h> #define these names as ((LPCSTR)n) constants,
 * which breaks the OpenSSL-style declarations below. */
#ifdef _WIN32
#undef X509_NAME
#undef X509_EXTENSIONS
#undef PKCS7_SIGNER_INFO
#undef OCSP_REQUEST
#undef OCSP_RESPONSE
#undef X509_CERT_PAIR
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define OPENSSL_VERSION_NUMBER 0x30000000L
#ifndef OPENSSL_SUPPRESS_DEPRECATED
#define OPENSSL_SUPPRESS_DEPRECATED 1
#endif

/* ---- memory / errors / random ----------------------------------------- */
void OPENSSL_free(void *p);
void OPENSSL_clear_free(void *p, size_t n);
void OPENSSL_cleanse(void *p, size_t n);

#define ERR_LIB_NONE 1
#define ERR_LIB_SYS 2
#define ERR_LIB_X509 11
#define ERR_LIB_SSL 20
#define ERR_GET_LIB(e) ((int)(((e) >> 24) & 0xff))
#define ERR_GET_REASON(e) ((int)((e) & 0xffffff))
#define X509_R_CERT_ALREADY_IN_HASH_TABLE 101
void ERR_clear_error(void);
unsigned long ERR_get_error(void);
unsigned long ERR_peek_last_error(void);
void ERR_error_string_n(unsigned long e, char *buf, size_t len);
char *ERR_error_string(unsigned long e, char *buf);
/* Internal: queue an error for the calling thread.  lib/reason as above;
 * `mbed` is a negative Mbed TLS code or 0. */
void luna_ossl_err(int lib, int reason);
void luna_ossl_err_mbed(int lib, int mbed_code);
int luna_ossl_rng(void *ctx, unsigned char *out, size_t n);

int RAND_bytes(unsigned char *buf, int n);
void RAND_seed(const void *buf, int n);

/* ---- BIGNUM ------------------------------------------------------------- */
typedef struct bignum_st BIGNUM;
typedef struct bn_ctx_st BN_CTX;
typedef uint64_t BN_ULONG;
#define BN_prime_checks 64
BIGNUM *BN_new(void);
void BN_free(BIGNUM *a);
void BN_clear_free(BIGNUM *a);
BIGNUM *BN_dup(const BIGNUM *a);
BIGNUM *BN_copy(BIGNUM *to, const BIGNUM *from);
const BIGNUM *BN_value_one(void);
void BN_zero(BIGNUM *a);
int BN_set_word(BIGNUM *a, BN_ULONG w);
BN_ULONG BN_get_word(const BIGNUM *a);
int BN_add_word(BIGNUM *a, BN_ULONG w);
int BN_sub_word(BIGNUM *a, BN_ULONG w);
int BN_mul_word(BIGNUM *a, BN_ULONG w);
BN_ULONG BN_div_word(BIGNUM *a, BN_ULONG w);
BN_ULONG BN_mod_word(const BIGNUM *a, BN_ULONG w);
BIGNUM *BN_bin2bn(const unsigned char *s, int len, BIGNUM *ret);
int BN_bn2bin(const BIGNUM *a, unsigned char *to);
int BN_bn2binpad(const BIGNUM *a, unsigned char *to, int tolen);
int BN_dec2bn(BIGNUM **a, const char *str);
char *BN_bn2dec(const BIGNUM *a);
int BN_num_bits(const BIGNUM *a);
int BN_num_bytes(const BIGNUM *a);
int BN_is_zero(const BIGNUM *a);
int BN_is_one(const BIGNUM *a);
int BN_is_odd(const BIGNUM *a);
int BN_is_negative(const BIGNUM *a);
void BN_set_negative(BIGNUM *a, int neg);
int BN_is_bit_set(const BIGNUM *a, int n);
int BN_set_bit(BIGNUM *a, int n);
int BN_mask_bits(BIGNUM *a, int n);
int BN_cmp(const BIGNUM *a, const BIGNUM *b);
int BN_ucmp(const BIGNUM *a, const BIGNUM *b);
int BN_add(BIGNUM *r, const BIGNUM *a, const BIGNUM *b);
int BN_sub(BIGNUM *r, const BIGNUM *a, const BIGNUM *b);
int BN_mul(BIGNUM *r, const BIGNUM *a, const BIGNUM *b, BN_CTX *ctx);
int BN_div(BIGNUM *dv, BIGNUM *rem, const BIGNUM *a, const BIGNUM *d, BN_CTX *ctx);
int BN_mod(BIGNUM *rem, const BIGNUM *a, const BIGNUM *m, BN_CTX *ctx);
int BN_nnmod(BIGNUM *r, const BIGNUM *a, const BIGNUM *m, BN_CTX *ctx);
int BN_exp(BIGNUM *r, const BIGNUM *a, const BIGNUM *p, BN_CTX *ctx);
int BN_mod_exp(BIGNUM *r, const BIGNUM *a, const BIGNUM *p, const BIGNUM *m, BN_CTX *ctx);
BIGNUM *BN_mod_inverse(BIGNUM *r, const BIGNUM *a, const BIGNUM *n, BN_CTX *ctx);
int BN_gcd(BIGNUM *r, const BIGNUM *a, const BIGNUM *b, BN_CTX *ctx);
int BN_lshift(BIGNUM *r, const BIGNUM *a, int n);
int BN_lshift1(BIGNUM *r, const BIGNUM *a);
int BN_rshift(BIGNUM *r, const BIGNUM *a, int n);
int BN_rshift1(BIGNUM *r, const BIGNUM *a);
int BN_check_prime(const BIGNUM *p, BN_CTX *ctx, void *cb);
int BN_is_prime_ex(const BIGNUM *p, int checks, BN_CTX *ctx, void *cb);
BN_CTX *BN_CTX_new(void);
void BN_CTX_free(BN_CTX *c);

/* ---- digests / HMAC / ciphers ------------------------------------------ */
typedef struct evp_md_st EVP_MD;
typedef struct evp_md_ctx_st EVP_MD_CTX;
typedef struct evp_cipher_st EVP_CIPHER;
typedef struct evp_cipher_ctx_st EVP_CIPHER_CTX;
typedef struct evp_pkey_st EVP_PKEY;
typedef struct evp_pkey_ctx_st EVP_PKEY_CTX;

#define EVP_MAX_MD_SIZE 64
#define EVP_MAX_BLOCK_LENGTH 32
#define EVP_CTRL_AEAD_SET_IVLEN 0x9
#define EVP_CTRL_AEAD_GET_TAG 0x10
#define EVP_CTRL_AEAD_SET_TAG 0x11
#define EVP_CIPHER_CTX_FLAG_WRAP_ALLOW 0x1

#define NID_undef 0
#define NID_md5 4
#define NID_sha1 64
#define NID_sha224 675
#define NID_sha256 672
#define NID_sha384 673
#define NID_sha512 674

const EVP_MD *EVP_md5(void);
const EVP_MD *EVP_sha1(void);
const EVP_MD *EVP_sha224(void);
const EVP_MD *EVP_sha256(void);
const EVP_MD *EVP_sha384(void);
const EVP_MD *EVP_sha512(void);
const EVP_MD *EVP_get_digestbyname(const char *name);
int EVP_MD_get_size(const EVP_MD *md);
int EVP_MD_get_type(const EVP_MD *md);
EVP_MD_CTX *EVP_MD_CTX_new(void);
void EVP_MD_CTX_free(EVP_MD_CTX *c);
int EVP_MD_CTX_copy_ex(EVP_MD_CTX *out, const EVP_MD_CTX *in);
int EVP_DigestInit_ex(EVP_MD_CTX *c, const EVP_MD *md, void *impl);
int EVP_DigestUpdate(EVP_MD_CTX *c, const void *d, size_t n);
int EVP_DigestFinal_ex(EVP_MD_CTX *c, unsigned char *md, unsigned int *s);
int EVP_Digest(const void *d, size_t n, unsigned char *md, unsigned int *s, const EVP_MD *t, void *impl);
unsigned char *SHA1(const unsigned char *d, size_t n, unsigned char *md);
unsigned char *SHA256(const unsigned char *d, size_t n, unsigned char *md);
int PKCS5_PBKDF2_HMAC(const char *pass, int passlen, const unsigned char *salt, int saltlen,
                      int iter, const EVP_MD *digest, int keylen, unsigned char *out);
int PKCS12_key_gen_uni(unsigned char *pass, int passlen, unsigned char *salt, int saltlen,
                       int id, int iter, int n, unsigned char *out, const EVP_MD *md);

const EVP_CIPHER *EVP_aes_128_ecb(void);
const EVP_CIPHER *EVP_aes_192_ecb(void);
const EVP_CIPHER *EVP_aes_256_ecb(void);
const EVP_CIPHER *EVP_aes_128_cbc(void);
const EVP_CIPHER *EVP_aes_192_cbc(void);
const EVP_CIPHER *EVP_aes_256_cbc(void);
const EVP_CIPHER *EVP_aes_128_ctr(void);
const EVP_CIPHER *EVP_aes_192_ctr(void);
const EVP_CIPHER *EVP_aes_256_ctr(void);
const EVP_CIPHER *EVP_aes_128_ofb(void);
const EVP_CIPHER *EVP_aes_192_ofb(void);
const EVP_CIPHER *EVP_aes_256_ofb(void);
const EVP_CIPHER *EVP_aes_128_gcm(void);
const EVP_CIPHER *EVP_aes_192_gcm(void);
const EVP_CIPHER *EVP_aes_256_gcm(void);
const EVP_CIPHER *EVP_aes_256_wrap(void);
const EVP_CIPHER *EVP_des_ecb(void);
const EVP_CIPHER *EVP_des_cbc(void);
const EVP_CIPHER *EVP_des_ede3_ecb(void);
const EVP_CIPHER *EVP_des_ede3_cbc(void);
const EVP_CIPHER *EVP_rc4(void);
EVP_CIPHER_CTX *EVP_CIPHER_CTX_new(void);
void EVP_CIPHER_CTX_free(EVP_CIPHER_CTX *c);
int EVP_CIPHER_CTX_copy(EVP_CIPHER_CTX *out, const EVP_CIPHER_CTX *in);
int EVP_CIPHER_CTX_ctrl(EVP_CIPHER_CTX *c, int type, int arg, void *ptr);
int EVP_CIPHER_CTX_set_padding(EVP_CIPHER_CTX *c, int pad);
void EVP_CIPHER_CTX_set_flags(EVP_CIPHER_CTX *c, int flags);
int EVP_CIPHER_CTX_get_iv_length(const EVP_CIPHER_CTX *c);
int EVP_CipherInit_ex(EVP_CIPHER_CTX *c, const EVP_CIPHER *t, void *impl,
                      const unsigned char *key, const unsigned char *iv, int enc);
int EVP_EncryptInit_ex(EVP_CIPHER_CTX *c, const EVP_CIPHER *t, void *impl,
                       const unsigned char *key, const unsigned char *iv);
int EVP_DecryptInit_ex(EVP_CIPHER_CTX *c, const EVP_CIPHER *t, void *impl,
                       const unsigned char *key, const unsigned char *iv);
int EVP_CipherUpdate(EVP_CIPHER_CTX *c, unsigned char *out, int *outl, const unsigned char *in, int inl);
int EVP_EncryptUpdate(EVP_CIPHER_CTX *c, unsigned char *out, int *outl, const unsigned char *in, int inl);
int EVP_DecryptUpdate(EVP_CIPHER_CTX *c, unsigned char *out, int *outl, const unsigned char *in, int inl);
int EVP_CipherFinal_ex(EVP_CIPHER_CTX *c, unsigned char *out, int *outl);
int EVP_EncryptFinal_ex(EVP_CIPHER_CTX *c, unsigned char *out, int *outl);
int EVP_DecryptFinal_ex(EVP_CIPHER_CTX *c, unsigned char *out, int *outl);

/* DES, the way luna_util.h parallelises CBC decryption. */
typedef unsigned char DES_cblock[8];
typedef struct des_ks_st DES_key_schedule;
#define DES_ENCRYPT 1
#define DES_DECRYPT 0
int DES_set_key(const DES_cblock *key, DES_key_schedule *ks);
#define DES_set_key_unchecked(k, ks) ((void)DES_set_key((k), (ks)))
void DES_ede3_cbc_encrypt(const unsigned char *in, unsigned char *out, long length, DES_key_schedule *k1,
                          DES_key_schedule *k2, DES_key_schedule *k3, DES_cblock *iv, int enc);
int CRYPTO_memcmp(const void *a, const void *b, size_t n);
void DES_ncbc_encrypt(const unsigned char *in, unsigned char *out, long length,
                      DES_key_schedule *ks, DES_cblock *iv, int enc);
/* The schedule is opaque; callers that stack-allocate one use this size. */
/* OpenSSL's layout: 16 round keys of two 32-bit words, so a schedule built by a guest's own DES_set_key
 * (arm_exec.cpp passes those through) is understood here. */
struct des_ks_st { uint32_t deslong[32]; };

/* ---- keys ---------------------------------------------------------------- */
#define EVP_PKEY_RSA 6
#define EVP_PKEY_RSA_PSS 912
#define EVP_PKEY_DSA 116
#define EVP_PKEY_EC 408
#define EVP_PKEY_HMAC 855
#define EVP_PKEY_ED25519 1087
#define EVP_PKEY_PUBLIC_KEY 0x86
#define EVP_PKEY_KEYPAIR 0x87
#define RSA_PKCS1_PADDING 1
#define RSA_NO_PADDING 3
#define RSA_PKCS1_OAEP_PADDING 4
#define RSA_PKCS1_PSS_PADDING 6

#define NID_X9_62_prime256v1 415
#define NID_X9_62_id_ecPublicKey 408
#define NID_secp224r1 713
#define NID_secp256k1 714
#define NID_secp384r1 715
#define NID_secp521r1 716
#define NID_brainpoolP256r1 927
#define NID_brainpoolP384r1 931
#define NID_brainpoolP512r1 933

#define OSSL_PKEY_PARAM_RSA_N "n"
#define OSSL_PKEY_PARAM_RSA_E "e"
#define OSSL_PKEY_PARAM_RSA_D "d"
#define OSSL_PKEY_PARAM_PRIV_KEY "priv"
#define OSSL_PKEY_PARAM_EC_PUB_X "qx"
#define OSSL_PKEY_PARAM_EC_PUB_Y "qy"
typedef struct ossl_param_bld_st OSSL_PARAM_BLD;
typedef struct ossl_param_st OSSL_PARAM;
OSSL_PARAM_BLD *OSSL_PARAM_BLD_new(void);
void OSSL_PARAM_BLD_free(OSSL_PARAM_BLD *b);
int OSSL_PARAM_BLD_push_BN(OSSL_PARAM_BLD *b, const char *key, const BIGNUM *bn);
OSSL_PARAM *OSSL_PARAM_BLD_to_param(OSSL_PARAM_BLD *b);
void OSSL_PARAM_free(OSSL_PARAM *p);

EVP_PKEY *d2i_PUBKEY(EVP_PKEY **a, const unsigned char **pp, long length);
EVP_PKEY *d2i_AutoPrivateKey(EVP_PKEY **a, const unsigned char **pp, long length);
EVP_PKEY *d2i_KeyParams(int type, EVP_PKEY **a, const unsigned char **pp, long length);
int i2d_PUBKEY(const EVP_PKEY *a, unsigned char **pp);
int i2d_KeyParams(const EVP_PKEY *a, unsigned char **pp);
typedef EVP_PKEY PKCS8_PRIV_KEY_INFO;
PKCS8_PRIV_KEY_INFO *EVP_PKEY2PKCS8(const EVP_PKEY *pkey);
int i2d_PKCS8_PRIV_KEY_INFO(const PKCS8_PRIV_KEY_INFO *p8, unsigned char **pp);
void PKCS8_PRIV_KEY_INFO_free(PKCS8_PRIV_KEY_INFO *p8);
PKCS8_PRIV_KEY_INFO *d2i_PKCS8_PRIV_KEY_INFO(PKCS8_PRIV_KEY_INFO **a, const unsigned char **pp, long len);
EVP_PKEY *EVP_PKCS82PKEY(const PKCS8_PRIV_KEY_INFO *p8);
int EVP_PKEY_eq(const EVP_PKEY *a, const EVP_PKEY *b);
int EVP_PKEY_private_check(EVP_PKEY_CTX *c);
void EVP_PKEY_free(EVP_PKEY *k);
int EVP_PKEY_up_ref(EVP_PKEY *k);
int EVP_PKEY_is_a(const EVP_PKEY *k, const char *name);
int EVP_PKEY_base_id(const EVP_PKEY *k);
int EVP_PKEY_get_size(const EVP_PKEY *k);
int EVP_PKEY_bits(const EVP_PKEY *k);
int EVP_PKEY_get_bn_param(const EVP_PKEY *k, const char *name, BIGNUM **bn);
EVP_PKEY *EVP_PKEY_new_raw_private_key(int type, void *e, const unsigned char *key, size_t len);

EVP_PKEY_CTX *EVP_PKEY_CTX_new(EVP_PKEY *k, void *e);
EVP_PKEY_CTX *EVP_PKEY_CTX_new_id(int id, void *e);
EVP_PKEY_CTX *EVP_PKEY_CTX_new_from_name(void *libctx, const char *name, const char *propq);
void EVP_PKEY_CTX_free(EVP_PKEY_CTX *c);
int EVP_PKEY_fromdata_init(EVP_PKEY_CTX *c);
int EVP_PKEY_fromdata(EVP_PKEY_CTX *c, EVP_PKEY **pk, int sel, OSSL_PARAM *params);
int EVP_PKEY_public_check(EVP_PKEY_CTX *c);
int EVP_PKEY_keygen_init(EVP_PKEY_CTX *c);
int EVP_PKEY_keygen(EVP_PKEY_CTX *c, EVP_PKEY **pk);
int EVP_PKEY_CTX_set_rsa_keygen_bits(EVP_PKEY_CTX *c, int bits);
int EVP_PKEY_CTX_set_rsa_padding(EVP_PKEY_CTX *c, int pad);
int EVP_PKEY_CTX_set_rsa_oaep_md(EVP_PKEY_CTX *c, const EVP_MD *md);
int EVP_PKEY_CTX_set_rsa_mgf1_md(EVP_PKEY_CTX *c, const EVP_MD *md);
int EVP_PKEY_CTX_set_rsa_pss_saltlen(EVP_PKEY_CTX *c, int len);
int EVP_PKEY_encrypt_init(EVP_PKEY_CTX *c);
int EVP_PKEY_encrypt(EVP_PKEY_CTX *c, unsigned char *out, size_t *outlen, const unsigned char *in, size_t inlen);
int EVP_PKEY_decrypt_init(EVP_PKEY_CTX *c);
int EVP_PKEY_decrypt(EVP_PKEY_CTX *c, unsigned char *out, size_t *outlen, const unsigned char *in, size_t inlen);
int EVP_PKEY_sign_init(EVP_PKEY_CTX *c);
int EVP_PKEY_sign(EVP_PKEY_CTX *c, unsigned char *sig, size_t *siglen, const unsigned char *tbs, size_t tbslen);
int EVP_PKEY_verify_init(EVP_PKEY_CTX *c);
int EVP_PKEY_verify(EVP_PKEY_CTX *c, const unsigned char *sig, size_t siglen, const unsigned char *tbs, size_t tbslen);
int EVP_PKEY_verify_recover_init(EVP_PKEY_CTX *c);
int EVP_PKEY_verify_recover(EVP_PKEY_CTX *c, unsigned char *out, size_t *outlen, const unsigned char *sig, size_t siglen);

int EVP_DigestSignInit(EVP_MD_CTX *c, EVP_PKEY_CTX **pctx, const EVP_MD *t, void *e, EVP_PKEY *k);
int EVP_DigestSignUpdate(EVP_MD_CTX *c, const void *d, size_t n);
int EVP_DigestSignFinal(EVP_MD_CTX *c, unsigned char *sig, size_t *siglen);
int EVP_DigestSign(EVP_MD_CTX *c, unsigned char *sig, size_t *siglen, const unsigned char *tbs, size_t tbslen);
int EVP_DigestVerifyInit(EVP_MD_CTX *c, EVP_PKEY_CTX **pctx, const EVP_MD *t, void *e, EVP_PKEY *k);
int EVP_DigestVerify(EVP_MD_CTX *c, const unsigned char *sig, size_t siglen, const unsigned char *tbs, size_t tbslen);

/* EC groups (named, or explicit prime-field parameters). */
typedef struct ec_group_st EC_GROUP;
typedef struct ec_point_st EC_POINT;
#define POINT_CONVERSION_UNCOMPRESSED 4
int OBJ_txt2nid(const char *s);
EC_GROUP *EC_GROUP_new_by_curve_name(int nid);
EC_GROUP *EC_GROUP_new_curve_GFp(const BIGNUM *p, const BIGNUM *a, const BIGNUM *b, BN_CTX *ctx);
void EC_GROUP_free(EC_GROUP *g);
EC_POINT *EC_POINT_new(const EC_GROUP *g);
void EC_POINT_free(EC_POINT *p);
int EC_POINT_set_affine_coordinates(const EC_GROUP *g, EC_POINT *p, const BIGNUM *x, const BIGNUM *y, BN_CTX *ctx);
int EC_POINT_get_affine_coordinates(const EC_GROUP *g, const EC_POINT *p, BIGNUM *x, BIGNUM *y, BN_CTX *ctx);
size_t EC_POINT_point2buf(const EC_GROUP *g, const EC_POINT *p, int form, unsigned char **buf, BN_CTX *ctx);
int EC_GROUP_set_generator(EC_GROUP *g, const EC_POINT *gen, const BIGNUM *order, const BIGNUM *cofactor);
int EC_GROUP_check(const EC_GROUP *g, BN_CTX *ctx);
int EC_GROUP_check_named_curve(const EC_GROUP *g, int nist_only, BN_CTX *ctx);
const BIGNUM *EC_GROUP_get0_field(const EC_GROUP *g);
int EC_GROUP_get_curve(const EC_GROUP *g, BIGNUM *p, BIGNUM *a, BIGNUM *b, BN_CTX *ctx);
int EC_GROUP_get_order(const EC_GROUP *g, BIGNUM *order, BN_CTX *ctx);
int EC_GROUP_get_cofactor(const EC_GROUP *g, BIGNUM *cofactor, BN_CTX *ctx);
const EC_POINT *EC_GROUP_get0_generator(const EC_GROUP *g);
const unsigned char *EC_GROUP_get0_seed(const EC_GROUP *g);
size_t EC_GROUP_get_seed_len(const EC_GROUP *g);
int i2d_ECPKParameters(const EC_GROUP *g, unsigned char **pp);
EC_GROUP *d2i_ECPKParameters(EC_GROUP **g, const unsigned char **pp, long len);

/* ---- ASN.1 objects / X.509 --------------------------------------------- */
typedef struct asn1_object_st ASN1_OBJECT;
ASN1_OBJECT *OBJ_nid2obj(int nid);
int OBJ_length(const ASN1_OBJECT *o);
const unsigned char *OBJ_get0_data(const ASN1_OBJECT *o);
ASN1_OBJECT *OBJ_dup(const ASN1_OBJECT *o);
void ASN1_OBJECT_free(ASN1_OBJECT *o);

typedef struct x509_st X509;
typedef struct x509_store_st X509_STORE;
typedef struct x509_store_ctx_st X509_STORE_CTX;
typedef struct x509_verify_param_st X509_VERIFY_PARAM;
typedef struct bio_st BIO;
typedef struct bio_method_st BIO_METHOD;
typedef struct x509_name_st X509_NAME;

struct stack_st {
  void **d;
  int n, cap;
};
#define STACK_OF(T) struct stack_st
struct stack_st *luna_sk_new(void);
int luna_sk_push(struct stack_st *s, void *p);
void luna_sk_free(struct stack_st *s);
void luna_sk_pop_free(struct stack_st *s, void (*f)(void *));
#define LUNA_SK(T)                                                                 \
  static inline STACK_OF(T) *sk_##T##_new_null(void) { return luna_sk_new(); }     \
  static inline int sk_##T##_push(STACK_OF(T) *s, T *p) { return luna_sk_push(s, p); } \
  static inline int sk_##T##_num(const STACK_OF(T) *s) { return s ? s->n : -1; }   \
  static inline T *sk_##T##_value(const STACK_OF(T) *s, int i)                     \
  { return s && i >= 0 && i < s->n ? (T *)s->d[i] : NULL; }                        \
  static inline void sk_##T##_free(STACK_OF(T) *s) { luna_sk_free(s); }            \
  static inline void sk_##T##_pop_free(STACK_OF(T) *s, void (*f)(T *))             \
  { luna_sk_pop_free(s, (void (*)(void *))f); }
LUNA_SK(X509)

X509 *d2i_X509(X509 **a, const unsigned char **pp, long len);
int i2d_X509(const X509 *x, unsigned char **pp);
void X509_free(X509 *x);
int X509_up_ref(X509 *x);
int X509_cmp(const X509 *a, const X509 *b);
EVP_PKEY *X509_get0_pubkey(const X509 *x);
int X509_verify(X509 *x, EVP_PKEY *pkey);
X509_NAME *X509_get_subject_name(const X509 *x);
X509_NAME *X509_get_issuer_name(const X509 *x);
unsigned long X509_subject_name_hash(X509 *x);
unsigned long X509_subject_name_hash_old(X509 *x);
typedef struct x509_pubkey_st X509_PUBKEY;
X509_PUBKEY *X509_get_X509_PUBKEY(const X509 *x);
int i2d_X509_PUBKEY(const X509_PUBKEY *p, unsigned char **pp);

X509 *PEM_read_X509(FILE *fp, X509 **x, void *cb, void *u);
X509 *PEM_read_bio_X509(BIO *bp, X509 **x, void *cb, void *u);
int PEM_write_X509(FILE *fp, const X509 *x);
BIO *BIO_new_mem_buf(const void *buf, int len);
int BIO_free(BIO *b);
const char *X509_get_default_cert_file_env(void);
const char *X509_get_default_cert_file(void);

typedef struct pkcs7_st PKCS7;
PKCS7 *d2i_PKCS7(PKCS7 **a, const unsigned char **pp, long len);
void PKCS7_free(PKCS7 *p7);
STACK_OF(X509) *PKCS7_get0_signers(PKCS7 *p7, STACK_OF(X509) *certs, int flags);
int i2d_PKCS7(PKCS7 *p7, unsigned char **pp);
int i2d_PKCS7_fp(FILE *fp, PKCS7 *p7);
#define PKCS7_DETACHED 0x40
#define PKCS7_BINARY 0x80
#define PKCS7_NOATTR 0x100
PKCS7 *PKCS7_sign(X509 *signcert, EVP_PKEY *pkey, STACK_OF(X509) *certs, BIO *data, int flags);
int X509_STORE_load_locations(X509_STORE *store, const char *file, const char *dir);


/* ---- ASN.1 values ------------------------------------------------------- */
typedef struct asn1_string_st {
  int length;
  int type;
  unsigned char *data;
  long flags;
} ASN1_STRING;
typedef ASN1_STRING ASN1_INTEGER;
typedef ASN1_STRING ASN1_BIT_STRING;
typedef ASN1_STRING ASN1_OCTET_STRING;
typedef ASN1_STRING ASN1_TIME;
typedef ASN1_STRING ASN1_IA5STRING;
typedef ASN1_STRING ASN1_UTF8STRING;
typedef ASN1_STRING ASN1_UTCTIME;
typedef ASN1_STRING ASN1_GENERALIZEDTIME;

#define V_ASN1_UNDEF (-1)
#define V_ASN1_BOOLEAN 1
#define V_ASN1_INTEGER 2
#define V_ASN1_BIT_STRING 3
#define V_ASN1_OCTET_STRING 4
#define V_ASN1_NULL 5
#define V_ASN1_OBJECT 6
#define V_ASN1_UTF8STRING 12
#define V_ASN1_SEQUENCE 16
#define V_ASN1_SET 17
#define V_ASN1_NUMERICSTRING 18
#define V_ASN1_PRINTABLESTRING 19
#define V_ASN1_T61STRING 20
#define V_ASN1_IA5STRING 22
#define V_ASN1_UTCTIME 23
#define V_ASN1_GENERALIZEDTIME 24
#define V_ASN1_VISIBLESTRING 26
#define V_ASN1_UNIVERSALSTRING 28
#define V_ASN1_BMPSTRING 30
#define B_ASN1_PRINTABLESTRING 0x0002
#define B_ASN1_T61STRING 0x0004
#define B_ASN1_IA5STRING 0x0010
#define B_ASN1_UNIVERSALSTRING 0x0100
#define B_ASN1_BMPSTRING 0x0800
#define B_ASN1_UTF8STRING 0x2000
#define MBSTRING_FLAG 0x1000
#define MBSTRING_UTF8 (MBSTRING_FLAG)
#define MBSTRING_ASC (MBSTRING_FLAG | 1)
#define MBSTRING_BMP (MBSTRING_FLAG | 2)
#define MBSTRING_UNIV (MBSTRING_FLAG | 4)
#define ASN1_STRFLGS_ESC_2253 1
#define ASN1_STRFLGS_ESC_CTRL 2
#define ASN1_STRFLGS_ESC_MSB 4
#define ASN1_STRFLGS_UTF8_CONVERT 0x10
#define ASN1_STRFLGS_DUMP_UNKNOWN 0x100
#define ASN1_STRFLGS_DUMP_DER 0x200
#define ASN1_STRFLGS_RFC2253 (ASN1_STRFLGS_ESC_2253 | ASN1_STRFLGS_ESC_CTRL | ASN1_STRFLGS_ESC_MSB | \
                              ASN1_STRFLGS_UTF8_CONVERT | ASN1_STRFLGS_DUMP_UNKNOWN | ASN1_STRFLGS_DUMP_DER)
#define XN_FLAG_SEP_COMMA_PLUS (1 << 16)
#define XN_FLAG_DN_REV (1 << 20)
#define XN_FLAG_FN_SN 0
#define XN_FLAG_DUMP_UNKNOWN_FIELDS (1 << 24)
#define XN_FLAG_RFC2253 (ASN1_STRFLGS_RFC2253 | XN_FLAG_SEP_COMMA_PLUS | XN_FLAG_DN_REV | XN_FLAG_FN_SN | \
                         XN_FLAG_DUMP_UNKNOWN_FIELDS)

ASN1_STRING *ASN1_STRING_new(void);
ASN1_STRING *ASN1_STRING_type_new(int type);
void ASN1_STRING_free(ASN1_STRING *s);
int ASN1_STRING_length(const ASN1_STRING *s);
const unsigned char *ASN1_STRING_get0_data(const ASN1_STRING *s);
int ASN1_STRING_type(const ASN1_STRING *s);
int ASN1_STRING_set(ASN1_STRING *s, const void *data, int len);
void ASN1_STRING_set0(ASN1_STRING *s, void *data, int len);
ASN1_STRING *ASN1_STRING_dup(const ASN1_STRING *s);
#define ASN1_BIT_STRING_free ASN1_STRING_free
#define ASN1_OCTET_STRING_free ASN1_STRING_free
#define ASN1_INTEGER_free ASN1_STRING_free
#define ASN1_TIME_free ASN1_STRING_free
int ASN1_BIT_STRING_get_bit(const ASN1_BIT_STRING *a, int n);
long ASN1_INTEGER_get(const ASN1_INTEGER *a);
int ASN1_INTEGER_set(ASN1_INTEGER *a, long v);
BIGNUM *ASN1_INTEGER_to_BN(const ASN1_INTEGER *a, BIGNUM *bn);
int ASN1_TIME_to_tm(const ASN1_TIME *s, struct tm *tm);
int i2d_ASN1_OCTET_STRING(const ASN1_OCTET_STRING *a, unsigned char **pp);
int ASN1_mbstring_copy(ASN1_STRING **out, const unsigned char *in, int len, int inform, unsigned long mask);

typedef struct asn1_type_st {
  int type;
  union {
    ASN1_STRING *asn1_string;
    ASN1_OBJECT *object;
    ASN1_STRING *sequence;
    int boolean;
  } value;
} ASN1_TYPE;
ASN1_TYPE *d2i_ASN1_TYPE(ASN1_TYPE **a, const unsigned char **pp, long len);
void ASN1_TYPE_free(ASN1_TYPE *t);

const char *OBJ_nid2sn(int nid);
int OBJ_obj2nid(const ASN1_OBJECT *o);
ASN1_OBJECT *OBJ_txt2obj(const char *s, int no_name);
int OBJ_obj2txt(char *buf, int buflen, const ASN1_OBJECT *o, int no_name);
int OBJ_cmp(const ASN1_OBJECT *a, const ASN1_OBJECT *b);
LUNA_SK(ASN1_OBJECT)

/* NIDs (values as in OpenSSL) */
#define NID_commonName 13
#define NID_countryName 14
#define NID_localityName 15
#define NID_stateOrProvinceName 16
#define NID_organizationName 17
#define NID_organizationalUnitName 18
#define NID_pkcs9_emailAddress 48
#define NID_subject_key_identifier 82
#define NID_key_usage 83
#define NID_subject_alt_name 85
#define NID_basic_constraints 87
#define NID_authority_key_identifier 90
#define NID_ext_key_usage 126
#define NID_domainComponent 391
#define NID_rsaEncryption 6
#define NID_sha256WithRSAEncryption 668
#define NID_kx_rsa 1037
#define NID_kx_ecdhe 1038
#define NID_kx_dhe 1039
#define NID_kx_psk 1040
#define NID_kx_any 1063
#define NID_auth_rsa 1046
#define NID_auth_ecdsa 1047
#define NID_auth_psk 1048
#define NID_auth_any 1064

/* ---- X.509 names -------------------------------------------------------- */
typedef struct x509_name_entry_st X509_NAME_ENTRY;
X509_NAME *X509_NAME_new(void);
void X509_NAME_free(X509_NAME *n);
X509_NAME *X509_NAME_dup(const X509_NAME *n);
X509_NAME_ENTRY *X509_NAME_ENTRY_create_by_OBJ(X509_NAME_ENTRY **ne, const ASN1_OBJECT *obj, int type,
                                               const unsigned char *bytes, int len);
void X509_NAME_ENTRY_free(X509_NAME_ENTRY *e);
int X509_NAME_add_entry(X509_NAME *n, const X509_NAME_ENTRY *e, int loc, int set);
int X509_NAME_add_entry_by_txt(X509_NAME *n, const char *field, int type, const unsigned char *bytes, int len,
                               int loc, int set);
int i2d_X509_NAME(const X509_NAME *n, unsigned char **pp);
X509_NAME *d2i_X509_NAME(X509_NAME **a, const unsigned char **pp, long len);
int X509_NAME_cmp(const X509_NAME *a, const X509_NAME *b);
unsigned long X509_NAME_hash(X509_NAME *n);
int X509_NAME_print_ex(BIO *out, const X509_NAME *n, int indent, unsigned long flags);

/* ---- X.509 certificates, extensions, verification ------------------------ */
typedef struct x509_extension_st X509_EXTENSION;
typedef struct {
  X509 *issuer_cert, *subject_cert;
} X509V3_CTX;
typedef struct general_name_st {
  int type;
  union {
    ASN1_IA5STRING *ia5;
    ASN1_OCTET_STRING *ip;
    ASN1_STRING *other;
  } d;
} GENERAL_NAME;
#define GEN_EMAIL 1
#define GEN_DNS 2
#define GEN_DIRNAME 4
#define GEN_URI 6
#define GEN_IPADD 7
LUNA_SK(GENERAL_NAME)
typedef STACK_OF(GENERAL_NAME) GENERAL_NAMES;
typedef STACK_OF(ASN1_OBJECT) EXTENDED_KEY_USAGE;
typedef struct {
  int ca;
  ASN1_INTEGER *pathlen;
} BASIC_CONSTRAINTS;
void GENERAL_NAMES_free(GENERAL_NAMES *g);
void BASIC_CONSTRAINTS_free(BASIC_CONSTRAINTS *b);
void EXTENDED_KEY_USAGE_free(EXTENDED_KEY_USAGE *e);

X509 *X509_new(void);
long X509_get_version(const X509 *x);
int X509_set_version(X509 *x, long v);
ASN1_INTEGER *X509_get_serialNumber(X509 *x);
const ASN1_TIME *X509_get0_notBefore(const X509 *x);
const ASN1_TIME *X509_get0_notAfter(const X509 *x);
ASN1_TIME *X509_getm_notBefore(const X509 *x);
ASN1_TIME *X509_getm_notAfter(const X509 *x);
ASN1_TIME *X509_gmtime_adj(ASN1_TIME *s, long adj);
int X509_cmp_time(const ASN1_TIME *s, time_t *t);
int X509_get_signature_nid(const X509 *x);
void *X509_get_ext_d2i(const X509 *x, int nid, int *crit, int *idx);
int X509_get_ext_by_OBJ(const X509 *x, const ASN1_OBJECT *obj, int lastpos);
X509_EXTENSION *X509_get_ext(const X509 *x, int loc);
ASN1_OCTET_STRING *X509_EXTENSION_get_data(X509_EXTENSION *e);
void X509_EXTENSION_free(X509_EXTENSION *e);
int X509_add_ext(X509 *x, X509_EXTENSION *e, int loc);
int X509_set_pubkey(X509 *x, EVP_PKEY *k);
int X509_set_issuer_name(X509 *x, const X509_NAME *n);
int X509_sign(X509 *x, EVP_PKEY *k, const EVP_MD *md);
void X509V3_set_ctx(X509V3_CTX *c, X509 *issuer, X509 *subject, void *req, void *crl, int flags);
X509_EXTENSION *X509V3_EXT_conf_nid(void *conf, X509V3_CTX *c, int nid, const char *value);
#define X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS 0x4
#define X509_CHECK_FLAG_NEVER_CHECK_SUBJECT 0x20
int X509_check_host(X509 *x, const char *name, size_t namelen, unsigned int flags, char **peername);
int X509_check_ip_asc(X509 *x, const char *ip, unsigned int flags);

X509_PUBKEY *X509_PUBKEY_new(void);
void X509_PUBKEY_free(X509_PUBKEY *p);
int X509_PUBKEY_set0_param(X509_PUBKEY *p, ASN1_OBJECT *aobj, int ptype, void *pval, unsigned char *penc,
                           int penclen);

#define X509_V_OK 0
#define X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT 2
#define X509_V_ERR_CERT_SIGNATURE_FAILURE 7
#define X509_V_ERR_CERT_NOT_YET_VALID 9
#define X509_V_ERR_CERT_HAS_EXPIRED 10
#define X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT 18
#define X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN 19
#define X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY 20
#define X509_V_ERR_UNABLE_TO_VERIFY_LEAF_SIGNATURE 21
#define X509_V_ERR_CERT_CHAIN_TOO_LONG 22
#define X509_V_ERR_INVALID_CA 24
#define X509_V_ERR_PATH_LENGTH_EXCEEDED 25
#define X509_V_ERR_INVALID_PURPOSE 26
#define X509_V_ERR_KEYUSAGE_NO_CERTSIGN 32
#define X509_V_ERR_UNHANDLED_CRITICAL_EXTENSION 34
#define X509_V_ERR_EE_KEY_TOO_SMALL 66
#define X509_V_ERR_CA_KEY_TOO_SMALL 67
#define X509_V_ERR_CA_MD_TOO_WEAK 68
#define X509_V_ERR_HOSTNAME_MISMATCH 62
#define X509_V_ERR_IP_ADDRESS_MISMATCH 64
#define X509_V_FLAG_PARTIAL_CHAIN 0x80000
#define X509_V_FLAG_TRUSTED_FIRST 0x8000
#define X509_PURPOSE_SSL_CLIENT 1
#define X509_PURPOSE_SSL_SERVER 2
const char *X509_verify_cert_error_string(long n);

X509_STORE *X509_STORE_new(void);
void X509_STORE_free(X509_STORE *s);
int X509_STORE_add_cert(X509_STORE *s, X509 *x);
X509_STORE_CTX *X509_STORE_CTX_new(void);
void X509_STORE_CTX_free(X509_STORE_CTX *c);
int X509_STORE_CTX_init(X509_STORE_CTX *c, X509_STORE *s, X509 *leaf, STACK_OF(X509) *untrusted);
void X509_STORE_CTX_set_flags(X509_STORE_CTX *c, unsigned long flags);
int X509_STORE_CTX_set_purpose(X509_STORE_CTX *c, int purpose);
void X509_STORE_CTX_set_verify_cb(X509_STORE_CTX *c, int (*cb)(int, X509_STORE_CTX *));
X509_VERIFY_PARAM *X509_STORE_CTX_get0_param(X509_STORE_CTX *c);
int X509_STORE_CTX_get_error(const X509_STORE_CTX *c);
int X509_STORE_CTX_get_error_depth(const X509_STORE_CTX *c);
int X509_STORE_CTX_get_num_untrusted(const X509_STORE_CTX *c);
STACK_OF(X509) *X509_STORE_CTX_get1_chain(const X509_STORE_CTX *c);
int X509_verify_cert(X509_STORE_CTX *c);
void X509_VERIFY_PARAM_set_auth_level(X509_VERIFY_PARAM *p, int level);
int X509_VERIFY_PARAM_set1_ip_asc(X509_VERIFY_PARAM *p, const char *ipasc);
void X509_VERIFY_PARAM_set_time(X509_VERIFY_PARAM *p, time_t t);
int X509_VERIFY_PARAM_set1_host(X509_VERIFY_PARAM *p, const char *name, size_t namelen);
void X509_VERIFY_PARAM_set_hostflags(X509_VERIFY_PARAM *p, unsigned int flags);

/* BIO: memory buffers only */
const BIO_METHOD *BIO_s_mem(void);
BIO *BIO_new(const BIO_METHOD *m);
int BIO_write(BIO *b, const void *d, int n);
int BIO_read(BIO *b, void *d, int n);
size_t BIO_ctrl_pending(BIO *b);
long BIO_get_mem_data(BIO *b, char **pp);
long BIO_set_mem_eof_return(BIO *b, int v);
int PEM_write_bio_X509(BIO *b, const X509 *x);

/* the OpenSSL-ish extras luna needs between the .c files */
X509 *luna_x509_from_der(const unsigned char *der, size_t len);
int luna_x509_der(const X509 *x, const unsigned char **der, size_t *len);
int luna_x509_load_pem(X509_STORE *s, const char *pem, size_t len);   /* number of certificates added */


/* ---- TLS ----------------------------------------------------------------- */
typedef struct ssl_ctx_st SSL_CTX;
typedef struct ssl_st SSL;
typedef struct ssl_method_st SSL_METHOD;
typedef struct ssl_cipher_st SSL_CIPHER;
typedef struct ssl_session_st SSL_SESSION;
LUNA_SK(SSL_CIPHER)

#define TLS1_VERSION 0x0301
#define TLS1_1_VERSION 0x0302
#define TLS1_2_VERSION 0x0303
#define TLS1_3_VERSION 0x0304
#define SSL_VERIFY_NONE 0
#define SSL_VERIFY_PEER 1
#define SSL_OP_NO_SSLv3 0x02000000UL
#define SSL_MODE_ENABLE_PARTIAL_WRITE 0x1
#define SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER 0x2
#define SSL_ERROR_NONE 0
#define SSL_ERROR_SSL 1
#define SSL_ERROR_WANT_READ 2
#define SSL_ERROR_WANT_WRITE 3
#define SSL_ERROR_SYSCALL 5
#define SSL_ERROR_ZERO_RETURN 6
#define SSL_SENT_SHUTDOWN 1
#define SSL_RECEIVED_SHUTDOWN 2
/* reasons the call sites compare against; the rest are Mbed TLS codes, negated */
#define LO_R_CERT_VERIFY_FAILED 0x10001

const SSL_METHOD *TLS_client_method(void);
const SSL_METHOD *TLS_server_method(void);
SSL_CTX *SSL_CTX_new(const SSL_METHOD *m);
void SSL_CTX_free(SSL_CTX *c);
uint64_t SSL_CTX_set_options(SSL_CTX *c, uint64_t o);
void SSL_CTX_set_verify(SSL_CTX *c, int mode, int (*cb)(int, X509_STORE_CTX *));
int SSL_CTX_set_default_verify_paths(SSL_CTX *c);
int SSL_CTX_set_min_proto_version(SSL_CTX *c, int v);
int SSL_CTX_set_max_proto_version(SSL_CTX *c, int v);
int SSL_CTX_use_certificate(SSL_CTX *c, X509 *x);
int SSL_CTX_use_PrivateKey(SSL_CTX *c, EVP_PKEY *k);
X509_STORE *SSL_CTX_get_cert_store(const SSL_CTX *c);

SSL *SSL_new(SSL_CTX *c);
void SSL_free(SSL *s);
int SSL_set_fd(SSL *s, int fd);
void SSL_set_bio(SSL *s, BIO *rbio, BIO *wbio);
void SSL_set_connect_state(SSL *s);
void SSL_set_accept_state(SSL *s);
int SSL_connect(SSL *s);
int SSL_accept(SSL *s);
int SSL_do_handshake(SSL *s);
int SSL_read(SSL *s, void *buf, int n);
int SSL_write(SSL *s, const void *buf, int n);
int SSL_pending(const SSL *s);
int SSL_shutdown(SSL *s);
int SSL_get_shutdown(const SSL *s);
int SSL_get_error(const SSL *s, int ret);
int SSL_is_init_finished(const SSL *s);
const char *SSL_get_version(const SSL *s);
const SSL_CIPHER *SSL_get_current_cipher(const SSL *s);
const char *SSL_CIPHER_get_name(const SSL_CIPHER *c);
const char *SSL_CIPHER_standard_name(const SSL_CIPHER *c);
int SSL_CIPHER_get_kx_nid(const SSL_CIPHER *c);
int SSL_CIPHER_get_auth_nid(const SSL_CIPHER *c);
STACK_OF(SSL_CIPHER) *SSL_get_ciphers(const SSL *s);
STACK_OF(SSL_CIPHER) *SSL_get1_supported_ciphers(SSL *s);
int SSL_set_cipher_list(SSL *s, const char *l);
int SSL_set_ciphersuites(SSL *s, const char *l);
int SSL_set_alpn_protos(SSL *s, const unsigned char *p, unsigned len);
void SSL_get0_alpn_selected(const SSL *s, const unsigned char **data, unsigned *len);
long SSL_set_tlsext_host_name_fn(SSL *s, const char *name);
#define SSL_set_tlsext_host_name(s, n) SSL_set_tlsext_host_name_fn((s), (n))
int SSL_set1_host(SSL *s, const char *name);
X509_VERIFY_PARAM *SSL_get0_param(SSL *s);
long SSL_get_verify_result(const SSL *s);
long SSL_set_mode(SSL *s, long m);
STACK_OF(X509) *SSL_get_peer_cert_chain(const SSL *s);
X509 *SSL_get1_peer_certificate(const SSL *s);
#define SSL_get_peer_certificate SSL_get1_peer_certificate
SSL_SESSION *SSL_get_session(const SSL *s);
#define TLSEXT_NAMETYPE_host_name 0
#define SSL_SESS_CACHE_OFF 0
#define SSL_SESS_CACHE_CLIENT 1
#define SSL_SESS_CACHE_SERVER 2
#define SSL_SESS_CACHE_BOTH 3
#define SSL_SESS_CACHE_NO_INTERNAL_STORE 0x200
/* Resumption is not offered: these accept the calls and do nothing, so a handshake is always a full one. */
const char *SSL_get_servername(const SSL *s, int type);
long SSL_CTX_set_session_cache_mode(SSL_CTX *c, long mode);
void SSL_CTX_sess_set_new_cb(SSL_CTX *c, int (*cb)(SSL *, SSL_SESSION *));
void SSL_SESSION_free(SSL_SESSION *s);
int SSL_SESSION_up_ref(SSL_SESSION *s);
int SSL_set_session(SSL *s, SSL_SESSION *sess);
const unsigned char *SSL_SESSION_get_id(const SSL_SESSION *s, unsigned *len);

#ifdef __cplusplus
}
#endif
#endif
