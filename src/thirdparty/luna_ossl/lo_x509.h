/* luna_ossl: structures shared by lo_x509.c, lo_verify.c and lo_ssl.c. */
#ifndef LO_X509_H
#define LO_X509_H
#include "lo_internal.h"
#include <strings.h>

struct bio_st {
  unsigned char *buf;
  size_t len, off, cap;
  int readonly, eof_ret;
};
struct x509_extension_st {
  ASN1_OBJECT *obj;
  int critical;
  ASN1_OCTET_STRING *value;
};
struct x509_pubkey_st {
  ASN1_OBJECT *alg;
  int ptype;
  void *pval;
  unsigned char *key;
  int keylen;
  const unsigned char *raw;      /* the encoding of a parsed certificate's key, when kept */
  size_t rawlen;
};
struct x509_st {
  int refs;
  long version;
  ASN1_INTEGER *serial;
  X509_NAME *issuer, *subject;
  ASN1_TIME *nb, *na;
  EVP_PKEY *pkey;
  unsigned char *spki;
  size_t spkilen;
  struct x509_pubkey_st pub;
  X509_EXTENSION **ext;
  int next, extcap;
  unsigned char *der;            /* the certificate, as parsed or signed */
  size_t derlen;
  size_t tbs_off, tbs_len;
  unsigned char *sigalg;         /* full AlgorithmIdentifier TLV */
  size_t sigalglen;
  unsigned char *sig;
  size_t siglen;
};
int lo_sigalg_info(int nid, int *md_nid, char *kind);
struct x509_verify_param_st {
  int auth_level;
  unsigned long flags;
  int64_t time;
  int has_time;
  char *host;
  unsigned hostflags;
  unsigned char ip[16];
  int iplen;
  int purpose;
};
struct x509_store_st {
  STACK_OF(X509) *certs;
  struct x509_verify_param_st param;
};
struct x509_store_ctx_st {
  X509_STORE *store;
  X509 *leaf;
  STACK_OF(X509) *untrusted;
  STACK_OF(X509) *chain;
  int error, depth, num_untrusted;
  int (*cb)(int, X509_STORE_CTX *);
  X509 *current;
  struct x509_verify_param_st param;
};
void lo_param_clear(struct x509_verify_param_st *p);
int lo_param_copy(struct x509_verify_param_st *dst, const struct x509_verify_param_st *src);
#endif
