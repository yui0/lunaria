/* luna_ossl internals shared by the implementation files. */
#ifndef LO_INTERNAL_H
#define LO_INTERNAL_H

#define MBEDTLS_ALLOW_PRIVATE_ACCESS
#include "luna_ossl.h"
#include <mbedtls/aes.h>
#include <mbedtls/asn1.h>
#include <mbedtls/bignum.h>
#include <mbedtls/des.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/ecp.h>
#include <mbedtls/error.h>
#include <mbedtls/gcm.h>
#include <mbedtls/md5.h>
#include <mbedtls/rsa.h>
#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>
#include <mbedtls/sha512.h>
#include <stdlib.h>
#include <string.h>

#define LO_ARRAY(a) (sizeof(a) / sizeof((a)[0]))

struct bignum_st { mbedtls_mpi m; };
struct bn_ctx_st { int unused; };

/* ---- digests ---------------------------------------------------------- */
enum { LO_MD5, LO_SHA1, LO_SHA224, LO_SHA256, LO_SHA384, LO_SHA512 };
struct evp_md_st { const char *name; int nid, kind, size, block; };

union lo_mdstate {
  mbedtls_md5_context md5;
  mbedtls_sha1_context sha1;
  mbedtls_sha256_context sha256;
  mbedtls_sha512_context sha512;
};
struct evp_md_ctx_st {
  const EVP_MD *md;
  union lo_mdstate st;
  int started;
  int mode;                      /* 0 digest, 1 HMAC, 2 sign, 3 verify */
  uint8_t opad[128];             /* HMAC: the outer key block */
  EVP_PKEY *pkey;
  EVP_PKEY_CTX *pctx;
};
void lo_md_init(union lo_mdstate *s, const EVP_MD *md);
void lo_md_update(union lo_mdstate *s, const EVP_MD *md, const void *d, size_t n);
void lo_md_final(union lo_mdstate *s, const EVP_MD *md, unsigned char *out);
int lo_md_oneshot(const EVP_MD *md, const void *d, size_t n, unsigned char *out);
int lo_hmac_begin(EVP_MD_CTX *c, const EVP_MD *md, const void *key, size_t klen);
int lo_hmac_end(EVP_MD_CTX *c, unsigned char *out, size_t *outlen);
int lo_hmac(const EVP_MD *md, const void *key, size_t klen, const void *d1, size_t n1,
            const void *d2, size_t n2, unsigned char *out);

/* ---- keys -------------------------------------------------------------- */
struct ec_point_st { mbedtls_ecp_point p; };
struct ec_group_st {
  mbedtls_ecp_group g;
  int nid;                       /* NID of the named curve, or 0 for explicit */
  int named;                     /* encode as an OID */
  mbedtls_mpi h;                 /* cofactor */
  uint8_t *seed;
  size_t seedlen;
  struct ec_point_st gen;        /* generator, for EC_GROUP_get0_generator */
  BIGNUM field;                  /* p, for EC_GROUP_get0_field */
};
struct evp_pkey_st {
  int refs;
  int type;                      /* EVP_PKEY_RSA, _EC, _ED25519, _HMAC */
  int pss;                       /* RSA key carried as RSASSA-PSS */
  int has_pub, has_priv;
  mbedtls_rsa_context rsa;
  EC_GROUP *grp;
  mbedtls_mpi d;
  mbedtls_ecp_point q;
  uint8_t ed_pub[32], ed_seed[32];
  uint8_t *raw;
  size_t rawlen;
};
enum { LO_OP_NONE, LO_OP_SIGN, LO_OP_VERIFY, LO_OP_ENCRYPT, LO_OP_DECRYPT, LO_OP_RECOVER,
       LO_OP_KEYGEN, LO_OP_FROMDATA };
struct evp_pkey_ctx_st {
  EVP_PKEY *pkey;
  int id;                        /* for keygen without a key */
  int op;
  int padding;                   /* RSA_*_PADDING; 0 = default for the op */
  const EVP_MD *oaep_md, *mgf1_md, *sig_md;
  int saltlen;                   /* -1 = digest length, -2 = max */
  int bits;
};
struct ossl_param_st { BIGNUM *n, *e, *d; };
struct ossl_param_bld_st { BIGNUM *n, *e, *d; };

int lo_pkey_sign_hash(EVP_PKEY_CTX *c, const EVP_MD *md, const unsigned char *h, size_t hl,
                      unsigned char *sig, size_t *siglen);
int lo_pkey_verify_hash(EVP_PKEY_CTX *c, const EVP_MD *md, const unsigned char *h, size_t hl,
                        const unsigned char *sig, size_t siglen);
int lo_ed25519_sign(const unsigned char seed[32], const unsigned char pub[32],
                    const unsigned char *m, size_t n, unsigned char sig[64]);
int lo_ed25519_verify(const unsigned char pub[32], const unsigned char *m, size_t n,
                      const unsigned char sig[64]);
void lo_ed25519_pub(const unsigned char seed[32], unsigned char pub[32]);

/* DER helpers (lo_der.c) */
struct lo_der { const unsigned char *p, *end; };
int lo_der_next(struct lo_der *r, int *tag, struct lo_der *body);       /* 1 ok */
int lo_der_expect(struct lo_der *r, int tag, struct lo_der *body);
int lo_der_len(struct lo_der *r);
struct lo_buf { unsigned char *p; size_t n, cap; int err; };
void lo_buf_put(struct lo_buf *b, const void *d, size_t n);
void lo_buf_tlv(struct lo_buf *b, int tag, const void *d, size_t n);    /* appends tag+len+d */
void lo_buf_seq(struct lo_buf *b, int tag, struct lo_buf *inner);       /* tag+len+inner, frees inner */
void lo_buf_mpi(struct lo_buf *b, const mbedtls_mpi *m);                /* INTEGER */
void lo_buf_free(struct lo_buf *b);

/* EC groups (lo_pkey.c) */
EC_GROUP *lo_ec_group_dup(const EC_GROUP *g);
int lo_ec_group_encode(const EC_GROUP *g, struct lo_buf *out);
EC_GROUP *lo_ec_group_decode(struct lo_der *r);
int lo_curve_nid_from_id(mbedtls_ecp_group_id id);
int lo_md_oid(const EVP_MD *md, const unsigned char **oid);
int lo_buf_emit(struct lo_buf *b, unsigned char **pp);
int lo_curve_oid(int nid, const unsigned char **oid);
int lo_curve_nid_from_oid(const unsigned char *oid, size_t len);

/* Names of the OIDs we handle */
extern const unsigned char LO_OID_RSA[9], LO_OID_RSAPSS[9], LO_OID_EC[7], LO_OID_ED25519[3];

/* ---- ASN.1 objects, names, X.509 (lo_asn1.c / lo_x509.c) ---------------- */
struct asn1_object_st {
  const char *sn, *ln;
  int nid;
  int length;
  unsigned char *data;           /* DER content of the OID */
  int is_static;                 /* table entries are shared and never freed */
};
struct x509_name_entry_st {
  ASN1_OBJECT *obj;
  ASN1_STRING *value;            /* type = ASN.1 tag, data = content */
  int set;                       /* index of the RDN this attribute belongs to */
};
struct x509_name_st {
  X509_NAME_ENTRY **e;
  int n, cap;
  unsigned char *der;            /* encoding as parsed or last built; NULL when stale */
  size_t derlen;
  unsigned char *canon;          /* canonical encoding, for comparison and hashing */
  size_t canonlen;
};
ASN1_OBJECT *lo_obj_from_der(const unsigned char *content, size_t len);   /* static if known, else new */
int lo_obj_nid_from_der(const unsigned char *content, size_t len);
int lo_name_der(X509_NAME *n, const unsigned char **der, size_t *len);
int lo_time_parse(const ASN1_STRING *s, int64_t *out);                     /* seconds since the epoch */
void lo_time_tm(int64_t t, struct tm *tm);
int64_t lo_time_now(void);
ASN1_STRING *lo_asn1_string_new_data(int type, const void *d, size_t n);
int lo_asn1_integer_set_bytes(ASN1_INTEGER *a, const unsigned char *content, size_t n);
int lo_asn1_time_set(ASN1_TIME *t, int64_t secs);
void lo_put_integer(struct lo_buf *b, const ASN1_INTEGER *a);
void lo_put_oid(struct lo_buf *b, const ASN1_OBJECT *o);
void lo_put_name(struct lo_buf *b, X509_NAME *n);
void lo_put_time(struct lo_buf *b, const ASN1_TIME *t);
void luna_ossl_err(int lib, int reason);

#endif
