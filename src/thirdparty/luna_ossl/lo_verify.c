/* luna_ossl: certificate stores, chain verification, host name checks.
 * The policy follows what OpenSSL's X509_verify_cert does for TLS server and
 * client purposes, including the verify callback protocol.
 * SPDX-License-Identifier: Apache-2.0 */
#include "lo_x509.h"
#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#ifdef X509_NAME
#undef X509_NAME
#endif
#else
#include <arpa/inet.h>
#endif
#include <ctype.h>
#include <dirent.h>

#ifdef _WIN32
#define strndup lo_strndup
static char *lo_strndup(const char *s, size_t n)
{
  size_t l = 0;
  while (l < n && s[l]) l++;
  char *r = (char *)malloc(l + 1);
  if (!r) return NULL;
  memcpy(r, s, l);
  r[l] = 0;
  return r;
}
#endif

/* ---- parameters --------------------------------------------------------------- */
void lo_param_clear(struct x509_verify_param_st *p)
{
  free(p->host);
  memset(p, 0, sizeof *p);
}
int lo_param_copy(struct x509_verify_param_st *d, const struct x509_verify_param_st *s)
{
  char *host = s->host ? strdup(s->host) : NULL;
  if (s->host && !host) return 0;
  free(d->host);
  *d = *s;
  d->host = host;
  return 1;
}
void X509_VERIFY_PARAM_set_auth_level(X509_VERIFY_PARAM *p, int level) { p->auth_level = level; }
void X509_VERIFY_PARAM_set_time(X509_VERIFY_PARAM *p, time_t t)
{
  p->time = (int64_t)t;
  p->has_time = 1;
}
void X509_VERIFY_PARAM_set_hostflags(X509_VERIFY_PARAM *p, unsigned flags) { p->hostflags = flags; }
int X509_VERIFY_PARAM_set1_host(X509_VERIFY_PARAM *p, const char *name, size_t len)
{
  char *h = name ? strndup(name, len ? len : strlen(name)) : NULL;
  if (name && !h) return 0;
  free(p->host);
  p->host = h;
  return 1;
}
int X509_VERIFY_PARAM_set1_ip_asc(X509_VERIFY_PARAM *p, const char *ipasc)
{
  unsigned char ip[16];
  int n = 0;
  if (inet_pton(AF_INET, ipasc, ip) == 1) n = 4;
  else if (inet_pton(AF_INET6, ipasc, ip) == 1) n = 16;
  if (!n) return 0;
  memcpy(p->ip, ip, (size_t)n);
  p->iplen = n;
  return 1;
}

/* ---- host names ------------------------------------------------------------------ */
static int wildcard_match(const char *pat, size_t plen, const char *host, size_t hlen, unsigned flags)
{
  const char *star = memchr(pat, '*', plen);
  if (!star) return plen == hlen && !strncasecmp(pat, host, plen);
  /* only in the left-most label, and the pattern needs at least two further labels */
  const char *dot = memchr(pat, '.', plen);
  if (!dot || star > dot) return 0;
  if (!memchr(dot + 1, '.', plen - (size_t)(dot + 1 - pat))) return 0;
  if (memchr(star + 1, '*', plen - (size_t)(star + 1 - pat))) return 0;
  const char *hdot = memchr(host, '.', hlen);
  if (!hdot) return 0;
  size_t pre = (size_t)(star - pat), suf = (size_t)(dot - star) - 1;
  if ((flags & X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS) && (pre || suf)) return 0;
  if (hlen >= 4 && !strncasecmp(host, "xn--", 4) && (pre || suf)) return 0;
  size_t hlabel = (size_t)(hdot - host);
  if (hlabel < pre + suf || (!pre && !suf && !hlabel)) return 0;   /* a lone '*' needs a character */
  if (strncasecmp(pat, host, pre) || strncasecmp(star + 1, host + hlabel - suf, suf)) return 0;
  size_t prest = plen - (size_t)(dot - pat), hrest = hlen - hlabel;
  return prest == hrest && !strncasecmp(dot, hdot, prest);
}
static int cn_values(const X509 *x, int (*fn)(const ASN1_STRING *, void *), void *arg)
{
  const X509_NAME *n = x->subject;
  for (int i = n->n - 1; i >= 0; --i) {
    const X509_NAME_ENTRY *e = n->e[i];
    if (OBJ_obj2nid(e->obj) != NID_commonName) continue;
    int t = e->value->type;
    if (t != V_ASN1_UTF8STRING && t != V_ASN1_PRINTABLESTRING && t != V_ASN1_IA5STRING && t != V_ASN1_T61STRING &&
        t != V_ASN1_VISIBLESTRING)
      continue;
    int r = fn(e->value, arg);
    if (r) return r;
  }
  return 0;
}
struct host_arg { const char *host; size_t len; unsigned flags; };
static int cn_match(const ASN1_STRING *s, void *a)
{
  struct host_arg *h = a;
  return !memchr(s->data, 0, (size_t)s->length) && wildcard_match((const char *)s->data, (size_t)s->length, h->host, h->len, h->flags);
}
int X509_check_host(X509 *x, const char *name, size_t namelen, unsigned flags, char **peername)
{
  (void)peername;
  if (!name) return -2;
  if (!namelen) namelen = strlen(name);
  if (!namelen || memchr(name, 0, namelen)) return -2;
  int san_present = 0;
  GENERAL_NAMES *g = X509_get_ext_d2i(x, NID_subject_alt_name, NULL, NULL);
  for (int i = 0; g && i < g->n; ++i) {
    GENERAL_NAME *n = g->d[i];
    if (n->type != GEN_DNS) continue;
    san_present = 1;
    const char *p = (const char *)n->d.ia5->data;
    size_t pl = (size_t)n->d.ia5->length;
    if (!memchr(p, 0, pl) && wildcard_match(p, pl, name, namelen, flags)) {
      GENERAL_NAMES_free(g);
      return 1;
    }
  }
  GENERAL_NAMES_free(g);
  if (san_present || (flags & X509_CHECK_FLAG_NEVER_CHECK_SUBJECT)) return 0;
  struct host_arg a = { name, namelen, flags };
  return cn_values(x, cn_match, &a) ? 1 : 0;
}
static int check_ip(X509 *x, const unsigned char *ip, int n)
{
  GENERAL_NAMES *g = X509_get_ext_d2i(x, NID_subject_alt_name, NULL, NULL);
  int ok = 0;
  for (int i = 0; g && i < g->n && !ok; ++i) {
    GENERAL_NAME *gn = sk_GENERAL_NAME_value(g, i);
    if (gn->type == GEN_IPADD && gn->d.ip->length == n && !memcmp(gn->d.ip->data, ip, (size_t)n)) ok = 1;
  }
  GENERAL_NAMES_free(g);
  return ok;
}
int X509_check_ip_asc(X509 *x, const char *s, unsigned flags)
{
  (void)flags;
  unsigned char ip[16];
  int n = 0;
  if (inet_pton(AF_INET, s, ip) == 1) n = 4;
  else if (inet_pton(AF_INET6, s, ip) == 1) n = 16;
  if (!n) return -2;
  return check_ip(x, ip, n);
}

/* ---- the store ---------------------------------------------------------------------- */
X509_STORE *X509_STORE_new(void)
{
  X509_STORE *s = calloc(1, sizeof *s);
  if (!s) return NULL;
  s->certs = luna_sk_new();
  if (!s->certs) {
    free(s);
    return NULL;
  }
  return s;
}
void X509_STORE_free(X509_STORE *s)
{
  if (!s) return;
  sk_X509_pop_free(s->certs, X509_free);
  lo_param_clear(&s->param);
  free(s);
}
int X509_STORE_add_cert(X509_STORE *s, X509 *x)
{
  if (!s || !x) return 0;
  for (int i = 0; i < s->certs->n; ++i)
    if (!X509_cmp(s->certs->d[i], x)) return 1;                  /* already there */
  if (!X509_up_ref(x)) return 0;
  if (!luna_sk_push(s->certs, x)) {
    X509_free(x);
    return 0;
  }
  return 1;
}
int luna_x509_load_pem(X509_STORE *s, const char *pem, size_t len)
{
  BIO *b = BIO_new_mem_buf(pem, (int)len);
  int added = 0;
  X509 *x;
  while (b && (x = PEM_read_bio_X509(b, NULL, NULL, NULL))) {
    if (X509_STORE_add_cert(s, x)) ++added;
    X509_free(x);
  }
  BIO_free(b);
  ERR_clear_error();
  return added;
}

/* A bundle file and/or a directory of PEM files (hashed names included), read now rather than on demand. */
int X509_STORE_load_locations(X509_STORE *s, const char *file, const char *dir)
{
  int ok = 1;
  if (file) {
    FILE *f = fopen(file, "rb");
    X509 *x;
    int n = 0;
    while (f && (x = PEM_read_X509(f, NULL, NULL, NULL))) {
      if (X509_STORE_add_cert(s, x)) ++n;
      X509_free(x);
    }
    if (f) fclose(f);
    ERR_clear_error();
    ok = n > 0;
  }
  if (dir) {
    DIR *d = opendir(dir);
    struct dirent *e;
    if (!d) return 0;
    while ((e = readdir(d))) {
      char path[2048];
      if (e->d_name[0] == '.') continue;
      snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
      FILE *f = fopen(path, "rb");
      X509 *x;
      while (f && (x = PEM_read_X509(f, NULL, NULL, NULL))) {
        X509_STORE_add_cert(s, x);
        X509_free(x);
      }
      if (f) fclose(f);
    }
    closedir(d);
    ERR_clear_error();
  }
  return ok;
}

/* ---- context --------------------------------------------------------------------------- */
X509_STORE_CTX *X509_STORE_CTX_new(void) { return calloc(1, sizeof(X509_STORE_CTX)); }
static void ctx_reset(X509_STORE_CTX *c)
{
  sk_X509_pop_free(c->chain, X509_free);
  c->chain = NULL;
}
void X509_STORE_CTX_free(X509_STORE_CTX *c)
{
  if (!c) return;
  ctx_reset(c);
  lo_param_clear(&c->param);
  free(c);
}
int X509_STORE_CTX_init(X509_STORE_CTX *c, X509_STORE *s, X509 *leaf, STACK_OF(X509) *untrusted)
{
  if (!c) return 0;
  ctx_reset(c);
  c->store = s;
  c->leaf = leaf;
  c->untrusted = untrusted;
  c->error = X509_V_OK;
  if (s) lo_param_copy(&c->param, &s->param);
  return 1;
}
void X509_STORE_CTX_set_flags(X509_STORE_CTX *c, unsigned long f) { c->param.flags |= f; }
int X509_STORE_CTX_set_purpose(X509_STORE_CTX *c, int purpose)
{
  c->param.purpose = purpose;
  return 1;
}
void X509_STORE_CTX_set_verify_cb(X509_STORE_CTX *c, int (*cb)(int, X509_STORE_CTX *)) { c->cb = cb; }
X509_VERIFY_PARAM *X509_STORE_CTX_get0_param(X509_STORE_CTX *c) { return &c->param; }
int X509_STORE_CTX_get_error(const X509_STORE_CTX *c) { return c->error; }
int X509_STORE_CTX_get_error_depth(const X509_STORE_CTX *c) { return c->depth; }
int X509_STORE_CTX_get_num_untrusted(const X509_STORE_CTX *c) { return c->num_untrusted; }
STACK_OF(X509) *X509_STORE_CTX_get1_chain(const X509_STORE_CTX *c)
{
  if (!c->chain) return NULL;
  STACK_OF(X509) *r = luna_sk_new();
  for (int i = 0; r && i < c->chain->n; ++i) {
    X509 *x = c->chain->d[i];
    X509_up_ref(x);
    if (!luna_sk_push(r, x)) {
      sk_X509_pop_free(r, X509_free);
      return NULL;
    }
  }
  return r;
}
const char *X509_verify_cert_error_string(long n)
{
  switch (n) {
  case 0: return "ok";
  case 2: return "unable to get issuer certificate";
  case 7: return "certificate signature failure";
  case 9: return "certificate is not yet valid";
  case 10: return "certificate has expired";
  case 18: return "self-signed certificate";
  case 19: return "self-signed certificate in certificate chain";
  case 20: return "unable to get local issuer certificate";
  case 21: return "unable to verify the first certificate";
  case 22: return "certificate chain too long";
  case 24: return "invalid CA certificate";
  case 25: return "path length constraint exceeded";
  case 26: return "unsupported certificate purpose";
  case 32: return "key usage does not include certificate signing";
  case 34: return "unhandled critical extension";
  case 62: return "hostname mismatch";
  case 64: return "IP address mismatch";
  case 66: return "EE certificate key too weak";
  case 67: return "CA certificate key too weak";
  case 68: return "CA signature digest algorithm too weak";
  default: return "unknown certificate verification error";
  }
}

/* ---- extension facts about one certificate ---------------------------------------------- */
#define KU_DIGITAL_SIGNATURE 0x0080
#define KU_KEY_ENCIPHERMENT 0x0020
#define KU_KEY_CERT_SIGN 0x0004
#define KU_KEY_AGREEMENT 0x0008
struct facts {
  int has_ku, has_bc, ca, has_eku;
  long pathlen;
  unsigned ku;
  int eku_server, eku_client;
};
static void facts_of(const X509 *x, struct facts *f)
{
  memset(f, 0, sizeof *f);
  f->pathlen = -1;
  int crit;
  ASN1_BIT_STRING *ku = X509_get_ext_d2i(x, NID_key_usage, &crit, NULL);
  if (ku) {
    f->has_ku = 1;
    if (ku->length > 0) f->ku = ku->data[0];
    if (ku->length > 1) f->ku |= (unsigned)ku->data[1] << 8;
    ASN1_STRING_free(ku);
  }
  BASIC_CONSTRAINTS *bc = X509_get_ext_d2i(x, NID_basic_constraints, &crit, NULL);
  if (bc) {
    f->has_bc = 1;
    f->ca = bc->ca;
    if (bc->pathlen) f->pathlen = ASN1_INTEGER_get(bc->pathlen);
    BASIC_CONSTRAINTS_free(bc);
  }
  EXTENDED_KEY_USAGE *eku = X509_get_ext_d2i(x, NID_ext_key_usage, &crit, NULL);
  if (eku) {
    f->has_eku = 1;
    for (int i = 0; i < eku->n; ++i) {
      int nid = OBJ_obj2nid(eku->d[i]);
      char text[80];
      OBJ_obj2txt(text, sizeof text, eku->d[i], 1);
      if (nid == 129 || !strcmp(text, "2.5.29.37.0") || !strcmp(text, "2.16.840.1.113730.4.1") ||
          !strcmp(text, "1.3.6.1.4.1.311.10.3.3"))
        f->eku_server = 1;
      if (nid == 130 || !strcmp(text, "2.5.29.37.0")) f->eku_client = 1;
    }
    EXTENDED_KEY_USAGE_free(eku);
  }
}
static int self_issued(const X509 *x) { return X509_NAME_cmp(x->subject, x->issuer) == 0; }
static int handled_critical(const ASN1_OBJECT *o)
{
  char t[80];
  OBJ_obj2txt(t, sizeof t, o, 1);
  static const char *const ok[] = { "2.5.29.15", "2.5.29.17", "2.5.29.19", "2.5.29.32", "2.5.29.37", "2.5.29.36",
                                    "2.5.29.30", "2.5.29.33", "2.5.29.54", "2.16.840.1.113730.1.1", "2.5.29.14",
                                    "2.5.29.35", "2.5.29.31", "1.3.6.1.5.5.7.1.1" };
  for (size_t i = 0; i < LO_ARRAY(ok); ++i)
    if (!strcmp(t, ok[i])) return 1;
  return 0;
}
static int key_secbits(EVP_PKEY *k)
{
  if (!k) return 0;
  int bits = EVP_PKEY_bits(k), t = EVP_PKEY_base_id(k);
  if (t == EVP_PKEY_RSA) return bits >= 15360 ? 256 : bits >= 7680 ? 192 : bits >= 3072 ? 128 : bits >= 2048 ? 112 : bits >= 1024 ? 80 : bits >= 512 ? 56 : 0;
  if (t == EVP_PKEY_EC) return bits / 2;
  return 128;
}
static int level_bits(int level)
{
  static const int b[] = { 0, 80, 112, 128, 192, 256 };
  return level < 0 ? 0 : level > 5 ? 256 : b[level];
}
static int md_secbits(int md_nid)
{
  switch (md_nid) {
  case 4: return 64;
  case 64: return 80;
  case 675: return 112;
  case 672: return 128;
  case 673: return 192;
  case 674: return 256;
  default: return 128;
  }
}

/* ---- verification ------------------------------------------------------------------------ */
static int fail(X509_STORE_CTX *c, int err, int depth)
{
  c->error = err;
  c->depth = depth;
  c->current = depth >= 0 && c->chain && depth < c->chain->n ? c->chain->d[depth] : NULL;
  return c->cb ? c->cb(0, c) : 0;
}
static int akid_matches(const X509 *subject, const X509 *issuer)
{
  int crit;
  const unsigned char *d = NULL;
  size_t n = 0;
  ASN1_OBJECT *o = OBJ_nid2obj(NID_authority_key_identifier);
  int i = X509_get_ext_by_OBJ(subject, o, -1);
  if (i < 0) return 1;
  d = subject->ext[i]->value->data;
  n = (size_t)subject->ext[i]->value->length;
  struct lo_der r = { d, d + n }, seq, kid;
  if (!lo_der_expect(&r, 0x30, &seq) || !lo_der_expect(&seq, 0x80, &kid)) return 1;
  ASN1_OCTET_STRING *ski = X509_get_ext_d2i(issuer, NID_subject_key_identifier, &crit, NULL);
  if (!ski) return 1;
  int same = ski->length == kid.end - kid.p && !memcmp(ski->data, kid.p, (size_t)ski->length);
  ASN1_STRING_free(ski);
  return same;
}
static int issued_by(const X509 *subject, const X509 *issuer)
{
  if (X509_NAME_cmp(subject->issuer, issuer->subject)) return 0;
  if (!akid_matches(subject, issuer)) return 0;
  struct facts f;
  facts_of(issuer, &f);
  if (f.has_ku && !(f.ku & KU_KEY_CERT_SIGN)) return 0;
  return 1;
}
static X509 *find_issuer(STACK_OF(X509) *set, const X509 *cur, STACK_OF(X509) *chain)
{
  X509 *first = NULL;
  for (int i = 0; set && i < set->n; ++i) {
    X509 *c = set->d[i];
    if (!issued_by(cur, c)) continue;
    int dup = 0;
    for (int k = 0; chain && k < chain->n; ++k)
      if (!X509_cmp(chain->d[k], c)) dup = 1;
    if (dup) continue;
    EVP_PKEY *key = X509_get0_pubkey(c);
    if (key && X509_verify((X509 *)cur, key) == 1) return c;      /* the signing one, if there are several */
    if (!first) first = c;
  }
  return first;
}
static int64_t verify_time(const X509_STORE_CTX *c) { return c->param.has_time ? c->param.time : lo_time_now(); }

static int check_chain(X509_STORE_CTX *c, int anchored)
{
  int n = c->chain->n, server = c->param.purpose != X509_PURPOSE_SSL_CLIENT;
  long plen = 0;
  for (int i = 0; i < n; ++i) {
    X509 *x = c->chain->d[i];
    struct facts f;
    facts_of(x, &f);
    for (int k = 0; k < x->next; ++k)
      if (x->ext[k]->critical && !handled_critical(x->ext[k]->obj) && !fail(c, X509_V_ERR_UNHANDLED_CRITICAL_EXTENSION, i))
        return 0;
    if (i > 0) {                                                  /* a CA */
      int ca = f.has_ku && !(f.ku & KU_KEY_CERT_SIGN) ? 0 : f.has_bc ? f.ca : (x->version == 0 && self_issued(x)) ? 3 : f.has_ku ? 4 : 0;
      if (f.has_ku && !(f.ku & KU_KEY_CERT_SIGN)) {
        if (!fail(c, X509_V_ERR_KEYUSAGE_NO_CERTSIGN, i)) return 0;
      } else if (!ca && !fail(c, X509_V_ERR_INVALID_CA, i)) {
        return 0;
      }
      if (i > 1 && f.pathlen != -1 && plen > f.pathlen && !fail(c, X509_V_ERR_PATH_LENGTH_EXCEEDED, i)) return 0;
      if (i > 0 && !self_issued(x)) ++plen;
      if (f.has_eku && !(server ? f.eku_server : f.eku_client) && !fail(c, X509_V_ERR_INVALID_PURPOSE, i)) return 0;
    } else {
      int bad = f.has_eku && !(server ? f.eku_server : f.eku_client);
      if (!bad && f.has_ku) bad = !(f.ku & (server ? (KU_DIGITAL_SIGNATURE | KU_KEY_ENCIPHERMENT | KU_KEY_AGREEMENT)
                                                   : (KU_DIGITAL_SIGNATURE | KU_KEY_AGREEMENT)));
      if (bad && !fail(c, X509_V_ERR_INVALID_PURPOSE, 0)) return 0;
    }
  }
  (void)anchored;
  return 1;
}
static X509 *store_same(STACK_OF(X509) *trusted, const X509 *cur)
{
  for (int i = 0; trusted && i < trusted->n; ++i)
    if (!X509_cmp(trusted->d[i], cur)) return trusted->d[i];
  return NULL;
}
static int ok_cb(X509_STORE_CTX *c, int depth)
{
  c->depth = depth;
  c->current = c->chain->d[depth];
  return c->cb ? c->cb(1, c) : 1;
}
int X509_verify_cert(X509_STORE_CTX *c)
{
  if (!c || !c->leaf) return 0;
  ctx_reset(c);
  c->error = X509_V_OK;
  c->chain = luna_sk_new();
  if (!c->chain) return 0;
  X509_up_ref(c->leaf);
  luna_sk_push(c->chain, c->leaf);
  STACK_OF(X509) *trusted = c->store ? c->store->certs : NULL;
  int need = level_bits(c->param.auth_level);
  int first_trusted = -1;
  c->num_untrusted = 1;
  if (need && key_secbits(X509_get0_pubkey(c->leaf)) < need && !fail(c, X509_V_ERR_EE_KEY_TOO_SMALL, 0)) return 0;
  for (;;) {
    int last = c->chain->n - 1;
    X509 *cur = c->chain->d[last];
    c->num_untrusted = first_trusted >= 0 ? first_trusted : c->chain->n;
    if (c->chain->n > 100) {
      if (!fail(c, X509_V_ERR_CERT_CHAIN_TOO_LONG, last)) return 0;
      break;
    }
    if (first_trusted >= 0) {                                     /* cur came from the store: keep climbing */
      if (self_issued(cur)) break;
      X509 *iss = find_issuer(trusted, cur, c->chain);
      if (iss) {
        X509_up_ref(iss);
        luna_sk_push(c->chain, iss);
        continue;
      }
      if (!(c->param.flags & X509_V_FLAG_PARTIAL_CHAIN) && !fail(c, X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT, last)) return 0;
      break;
    }
    X509 *same = store_same(trusted, cur);
    if (same && ((c->param.flags & X509_V_FLAG_PARTIAL_CHAIN) || self_issued(cur))) {
      X509_up_ref(same);
      X509_free(cur);
      c->chain->d[last] = same;
      first_trusted = last;
      break;
    }
    X509 *iss = find_issuer(trusted, cur, c->chain);
    if (iss) {
      X509_up_ref(iss);
      luna_sk_push(c->chain, iss);
      first_trusted = last + 1;
      continue;
    }
    if (self_issued(cur)) {
      if (!fail(c, c->chain->n == 1 ? X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT : X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN, last))
        return 0;
      break;
    }
    iss = find_issuer(c->untrusted, cur, c->chain);
    if (iss) {
      X509_up_ref(iss);
      luna_sk_push(c->chain, iss);
      continue;
    }
    if (!fail(c, X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY, last)) return 0;
    break;
  }
  int n = c->chain->n;
  c->num_untrusted = first_trusted >= 0 ? first_trusted : n;
  if (!check_chain(c, first_trusted >= 0)) return 0;
  if (need) {
    for (int i = 0; i < n; ++i) {
      X509 *x = c->chain->d[i];
      if (i && key_secbits(X509_get0_pubkey(x)) < need && !fail(c, X509_V_ERR_CA_KEY_TOO_SMALL, i)) return 0;
      int mdn;
      char kind;
      if (!(i == n - 1 && self_issued(x)) && lo_sigalg_info(X509_get_signature_nid(x), &mdn, &kind) && mdn &&
          md_secbits(mdn) < need && !fail(c, X509_V_ERR_CA_MD_TOO_WEAK, i))
        return 0;
    }
  }
  if (c->param.host && X509_check_host(c->chain->d[0], c->param.host, 0, c->param.hostflags, NULL) != 1 &&
      !fail(c, X509_V_ERR_HOSTNAME_MISMATCH, 0))
    return 0;
  if (c->param.iplen && !check_ip(c->chain->d[0], c->param.ip, c->param.iplen) &&
      !fail(c, X509_V_ERR_IP_ADDRESS_MISMATCH, 0))
    return 0;
  int64_t now = verify_time(c);
  for (int i = n - 1; i >= 0; --i) {
    X509 *x = c->chain->d[i];
    int64_t t;
    if (i + 1 < n) {                                              /* signed by the next certificate up */
      EVP_PKEY *k = X509_get0_pubkey(c->chain->d[i + 1]);
      if ((!k || X509_verify(x, k) != 1) && !fail(c, X509_V_ERR_CERT_SIGNATURE_FAILURE, i)) return 0;
    }
    if (lo_time_parse(x->nb, &t) && t > now && !fail(c, X509_V_ERR_CERT_NOT_YET_VALID, i)) return 0;
    if (lo_time_parse(x->na, &t) && t < now && !fail(c, X509_V_ERR_CERT_HAS_EXPIRED, i)) return 0;
    if (!ok_cb(c, i)) return 0;
  }
  return 1;
}
