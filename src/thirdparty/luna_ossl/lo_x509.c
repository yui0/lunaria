/* luna_ossl: X.509 certificates, extensions, PEM, memory BIOs, PKCS#7 signers.
 * SPDX-License-Identifier: Apache-2.0 */
#include "lo_x509.h"
#include <mbedtls/base64.h>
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

/* ---- memory BIO ---------------------------------------------------------- */
const BIO_METHOD *BIO_s_mem(void) { return (const BIO_METHOD *)"mem"; }
BIO *BIO_new(const BIO_METHOD *m)
{
  (void)m;
  BIO *b = calloc(1, sizeof *b);
  if (b) b->eof_ret = -1;
  return b;
}
BIO *BIO_new_mem_buf(const void *buf, int len)
{
  if (!buf) return NULL;
  size_t n = len < 0 ? strlen(buf) : (size_t)len;
  BIO *b = BIO_new(NULL);
  if (!b) return NULL;
  b->buf = malloc(n + 1);
  if (!b->buf) {
    free(b);
    return NULL;
  }
  memcpy(b->buf, buf, n);
  b->len = n;
  b->readonly = 1;
  b->eof_ret = 0;
  return b;
}
int BIO_free(BIO *b)
{
  if (!b) return 0;
  free(b->buf);
  free(b);
  return 1;
}
int BIO_write(BIO *b, const void *d, int n)
{
  if (!b || n < 0 || b->readonly) return -1;
  if (!n) return 0;
  if (b->off == b->len) b->off = b->len = 0;
  if (b->len + (size_t)n + 1 > b->cap) {
    if (b->off) {
      memmove(b->buf, b->buf + b->off, b->len - b->off);
      b->len -= b->off;
      b->off = 0;
    }
    if (b->len + (size_t)n + 1 > b->cap) {
      size_t cap = b->cap ? b->cap : 256;
      while (cap < b->len + (size_t)n + 1) cap *= 2;
      unsigned char *p = realloc(b->buf, cap);
      if (!p) return -1;
      b->buf = p;
      b->cap = cap;
    }
  }
  memcpy(b->buf + b->len, d, (size_t)n);
  b->len += (size_t)n;
  b->buf[b->len] = 0;
  return n;
}
int BIO_read(BIO *b, void *d, int n)
{
  if (!b || n < 0) return -1;
  size_t have = b->len - b->off;
  if (!have) return b->eof_ret;
  size_t k = have < (size_t)n ? have : (size_t)n;
  memcpy(d, b->buf + b->off, k);
  b->off += k;
  return (int)k;
}
size_t BIO_ctrl_pending(BIO *b) { return b ? b->len - b->off : 0; }
long BIO_get_mem_data(BIO *b, char **pp)
{
  if (pp) *pp = b ? (char *)b->buf + b->off : NULL;
  return b ? (long)(b->len - b->off) : 0;
}
long BIO_set_mem_eof_return(BIO *b, int v)
{
  if (b) b->eof_ret = v;
  return 1;
}

/* ---- extensions -------------------------------------------------------------- */
void X509_EXTENSION_free(X509_EXTENSION *e)
{
  if (!e) return;
  ASN1_OBJECT_free(e->obj);
  ASN1_STRING_free(e->value);
  free(e);
}
ASN1_OCTET_STRING *X509_EXTENSION_get_data(X509_EXTENSION *e) { return e ? e->value : NULL; }
static X509_EXTENSION *ext_new(const ASN1_OBJECT *obj, int critical, const void *data, size_t n)
{
  X509_EXTENSION *e = calloc(1, sizeof *e);
  if (!e) return NULL;
  e->obj = OBJ_dup(obj);
  e->critical = critical;
  e->value = lo_asn1_string_new_data(V_ASN1_OCTET_STRING, data, n);
  if (!e->obj || !e->value) {
    X509_EXTENSION_free(e);
    return NULL;
  }
  return e;
}
int X509_get_ext_by_OBJ(const X509 *x, const ASN1_OBJECT *obj, int last)
{
  for (int i = last + 1; i < x->next; ++i)
    if (!OBJ_cmp(x->ext[i]->obj, obj)) return i;
  return -1;
}
X509_EXTENSION *X509_get_ext(const X509 *x, int loc) { return loc >= 0 && loc < x->next ? x->ext[loc] : NULL; }
int X509_add_ext(X509 *x, X509_EXTENSION *e, int loc)
{
  if (!x || !e) return 0;
  if (x->next == x->extcap) {
    int cap = x->extcap ? x->extcap * 2 : 8;
    X509_EXTENSION **p = realloc(x->ext, (size_t)cap * sizeof *p);
    if (!p) return 0;
    x->ext = p;
    x->extcap = cap;
  }
  X509_EXTENSION *c = ext_new(e->obj, e->critical, e->value->data, (size_t)e->value->length);
  if (!c) return 0;
  if (loc < 0 || loc > x->next) loc = x->next;
  memmove(x->ext + loc + 1, x->ext + loc, (size_t)(x->next - loc) * sizeof *x->ext);
  x->ext[loc] = c;
  ++x->next;
  return 1;
}
static const X509_EXTENSION *find_ext(const X509 *x, int nid)
{
  ASN1_OBJECT *o = OBJ_nid2obj(nid);
  int i = o ? X509_get_ext_by_OBJ(x, o, -1) : -1;
  return i >= 0 ? x->ext[i] : NULL;
}
void GENERAL_NAMES_free(GENERAL_NAMES *g)
{
  if (!g) return;
  for (int i = 0; i < g->n; ++i) {
    GENERAL_NAME *n = g->d[i];
    ASN1_STRING_free(n->d.other);
    free(n);
  }
  luna_sk_free(g);
}
void BASIC_CONSTRAINTS_free(BASIC_CONSTRAINTS *b)
{
  if (!b) return;
  ASN1_STRING_free(b->pathlen);
  free(b);
}
static void obj_free_cb(ASN1_OBJECT *o) { ASN1_OBJECT_free(o); }
void EXTENDED_KEY_USAGE_free(EXTENDED_KEY_USAGE *e) { sk_ASN1_OBJECT_pop_free(e, obj_free_cb); }

static GENERAL_NAMES *decode_san(const unsigned char *d, size_t n)
{
  struct lo_der r = { d, d + n }, seq;
  if (!lo_der_expect(&r, 0x30, &seq) || r.p != r.end) return NULL;
  GENERAL_NAMES *g = luna_sk_new();
  if (!g) return NULL;
  while (seq.p < seq.end) {
    int tag;
    struct lo_der body;
    if (!lo_der_next(&seq, &tag, &body)) goto bad;
    GENERAL_NAME *gn = calloc(1, sizeof *gn);
    if (!gn) goto bad;
    gn->type = tag & 0x1f;
    int ok = (tag & 0xc0) == 0x80;                            /* context-specific */
    if (ok) {
      const unsigned char *src = body.p;
      size_t len = (size_t)(body.end - body.p);
      if ((tag & 0x20) || gn->type == 0 || gn->type == 3 || gn->type == 4 || gn->type == 5) {
        /* constructed alternatives are kept in encoded form */
        gn->d.other = lo_asn1_string_new_data(V_ASN1_SEQUENCE, src, len);
      } else if (gn->type == GEN_IPADD) {
        gn->d.ip = lo_asn1_string_new_data(V_ASN1_OCTET_STRING, src, len);
      } else {
        gn->d.ia5 = lo_asn1_string_new_data(V_ASN1_IA5STRING, src, len);
      }
    }
    if (!ok || !gn->d.other || !luna_sk_push(g, gn)) {
      ASN1_STRING_free(gn->d.other);
      free(gn);
      goto bad;
    }
  }
  return g;
bad:
  GENERAL_NAMES_free(g);
  return NULL;
}
void *X509_get_ext_d2i(const X509 *x, int nid, int *crit, int *idx)
{
  (void)idx;
  const X509_EXTENSION *e = find_ext(x, nid);
  if (crit) *crit = e ? e->critical : -1;
  if (!e) return NULL;
  const unsigned char *d = e->value->data;
  size_t n = (size_t)e->value->length;
  struct lo_der r = { d, d + n }, body;
  switch (nid) {
  case NID_subject_alt_name:
  case 86:
    return decode_san(d, n);
  case NID_key_usage: {
    if (!lo_der_expect(&r, 0x03, &body) || body.p == body.end || r.p != r.end) break;
    unsigned unused = body.p[0];
    ASN1_BIT_STRING *b = lo_asn1_string_new_data(V_ASN1_BIT_STRING, body.p + 1, (size_t)(body.end - body.p - 1));
    if (b && b->length && unused < 8) b->data[b->length - 1] &= (unsigned char)(0xff << unused);
    return b;
  }
  case NID_basic_constraints: {
    struct lo_der seq;
    if (!lo_der_expect(&r, 0x30, &seq) || r.p != r.end) break;
    BASIC_CONSTRAINTS *bc = calloc(1, sizeof *bc);
    if (!bc) break;
    if (lo_der_expect(&seq, 0x01, &body)) bc->ca = body.p < body.end && body.p[0] != 0 ? 0xff : 0;
    if (lo_der_expect(&seq, 0x02, &body)) {
      bc->pathlen = ASN1_STRING_type_new(V_ASN1_INTEGER);
      if (!bc->pathlen || body.p == body.end || !lo_asn1_integer_set_bytes(bc->pathlen, body.p, (size_t)(body.end - body.p))) {
        BASIC_CONSTRAINTS_free(bc);
        break;
      }
    }
    if (seq.p != seq.end) {
      BASIC_CONSTRAINTS_free(bc);
      break;
    }
    return bc;
  }
  case NID_ext_key_usage: {
    struct lo_der seq;
    if (!lo_der_expect(&r, 0x30, &seq) || r.p != r.end) break;
    EXTENDED_KEY_USAGE *k = luna_sk_new();
    if (!k) break;
    while (seq.p < seq.end) {
      if (!lo_der_expect(&seq, 0x06, &body)) {
        EXTENDED_KEY_USAGE_free(k);
        return NULL;
      }
      ASN1_OBJECT *o = OBJ_dup(lo_obj_from_der(body.p, (size_t)(body.end - body.p)));
      if (!o || !luna_sk_push(k, o)) {
        EXTENDED_KEY_USAGE_free(k);
        return NULL;
      }
    }
    return k;
  }
  case NID_subject_key_identifier:
    if (!lo_der_expect(&r, 0x04, &body)) break;
    return lo_asn1_string_new_data(V_ASN1_OCTET_STRING, body.p, (size_t)(body.end - body.p));
  default: break;
  }
  if (crit) *crit = -2;
  return NULL;
}

/* ---- the certificate ---------------------------------------------------------- */
static int tlv(struct lo_der *r, int tag, struct lo_der *whole, struct lo_der *body)
{
  const unsigned char *start = r->p;
  if (!lo_der_expect(r, tag, body)) return 0;
  if (whole) {
    whole->p = start;
    whole->end = r->p;
  }
  return 1;
}
static void x509_clear(X509 *x)
{
  free(x->der);
  ASN1_STRING_free(x->serial);
  X509_NAME_free(x->issuer);
  X509_NAME_free(x->subject);
  ASN1_STRING_free(x->nb);
  ASN1_STRING_free(x->na);
  EVP_PKEY_free(x->pkey);
  free(x->spki);
  for (int i = 0; i < x->next; ++i) X509_EXTENSION_free(x->ext[i]);
  free(x->ext);
  free(x->sigalg);
  free(x->sig);
  free(x->pub.key);
  ASN1_OBJECT_free(x->pub.alg);
}
X509 *X509_new(void)
{
  X509 *x = calloc(1, sizeof *x);
  if (!x) return NULL;
  x->refs = 1;
  x->serial = ASN1_STRING_type_new(V_ASN1_INTEGER);
  x->subject = X509_NAME_new();
  x->issuer = X509_NAME_new();
  x->nb = ASN1_STRING_type_new(V_ASN1_UTCTIME);
  x->na = ASN1_STRING_type_new(V_ASN1_UTCTIME);
  if (!x->serial || !x->subject || !x->issuer || !x->nb || !x->na) {
    X509_free(x);
    return NULL;
  }
  ASN1_INTEGER_set(x->serial, 0);
  return x;
}
void X509_free(X509 *x)
{
  if (!x) return;
  if (__atomic_sub_fetch(&x->refs, 1, __ATOMIC_ACQ_REL) > 0) return;
  x509_clear(x);
  free(x);
}
int X509_up_ref(X509 *x)
{
  if (!x) return 0;
  __atomic_add_fetch(&x->refs, 1, __ATOMIC_RELAXED);
  return 1;
}
static ASN1_STRING *take_time(struct lo_der *body)
{
  int tag;
  struct lo_der t;
  if (!lo_der_next(body, &tag, &t) || (tag != 0x17 && tag != 0x18)) return NULL;
  ASN1_STRING *s = lo_asn1_string_new_data(tag == 0x17 ? V_ASN1_UTCTIME : V_ASN1_GENERALIZEDTIME, t.p, (size_t)(t.end - t.p));
  return s;
}
static int parse_extensions(X509 *x, struct lo_der exts)
{
  struct lo_der seq, e, body;
  if (!lo_der_expect(&exts, 0x30, &seq) || exts.p != exts.end) return 0;
  while (seq.p < seq.end) {
    if (!lo_der_expect(&seq, 0x30, &e) || !lo_der_expect(&e, 0x06, &body)) return 0;
    ASN1_OBJECT *o = lo_obj_from_der(body.p, (size_t)(body.end - body.p));
    int crit = 0;
    if (lo_der_expect(&e, 0x01, &body)) crit = body.p < body.end && body.p[0] != 0;
    if (!lo_der_expect(&e, 0x04, &body) || e.p != e.end || !o) {
      ASN1_OBJECT_free(o);
      return 0;
    }
    X509_EXTENSION *ex = ext_new(o, crit, body.p, (size_t)(body.end - body.p));
    ASN1_OBJECT_free(o);
    if (!ex) return 0;
    if (x->next == x->extcap) {
      int cap = x->extcap ? x->extcap * 2 : 8;
      X509_EXTENSION **p = realloc(x->ext, (size_t)cap * sizeof *p);
      if (!p) {
        X509_EXTENSION_free(ex);
        return 0;
      }
      x->ext = p;
      x->extcap = cap;
    }
    x->ext[x->next++] = ex;
  }
  return 1;
}
static int dup_bytes(unsigned char **dst, size_t *len, const unsigned char *s, size_t n)
{
  *dst = malloc(n + 1);
  if (!*dst) return 0;
  memcpy(*dst, s, n);
  if (len) *len = n;
  return 1;
}
static int parse_cert(X509 *x, const unsigned char *der, size_t n)
{
  struct lo_der r = { der, der + n }, c, tbs, w, body;
  if (!lo_der_expect(&r, 0x30, &c) || r.p != r.end) return 0;
  const unsigned char *tbs_start = c.p;
  if (!lo_der_expect(&c, 0x30, &tbs)) return 0;
  x->tbs_off = (size_t)(tbs_start - der);
  x->tbs_len = (size_t)(c.p - tbs_start);
  x->version = 0;
  if (tbs.p < tbs.end && *tbs.p == 0xa0) {
    struct lo_der v;
    if (!lo_der_expect(&tbs, 0xa0, &v) || !lo_der_expect(&v, 0x02, &body) || body.end - body.p != 1 || v.p != v.end) return 0;
    x->version = body.p[0];
    if (x->version > 2) return 0;
  }
  if (!lo_der_expect(&tbs, 0x02, &body) || body.p == body.end) return 0;
  if (!lo_asn1_integer_set_bytes(x->serial, body.p, (size_t)(body.end - body.p))) return 0;
  struct lo_der inner_alg;
  if (!tlv(&tbs, 0x30, &w, &inner_alg)) return 0;
  if (!tlv(&tbs, 0x30, &w, NULL)) return 0;                        /* issuer */
  {
    const unsigned char *p = w.p;
    X509_NAME_free(x->issuer);
    x->issuer = d2i_X509_NAME(NULL, &p, (long)(w.end - w.p));
    if (!x->issuer) return 0;
  }
  struct lo_der val;
  if (!lo_der_expect(&tbs, 0x30, &val)) return 0;
  ASN1_STRING_free(x->nb);
  ASN1_STRING_free(x->na);
  x->nb = take_time(&val);
  x->na = take_time(&val);
  if (!x->nb || !x->na || val.p != val.end) return 0;
  if (!tlv(&tbs, 0x30, &w, NULL)) return 0;                        /* subject */
  {
    const unsigned char *p = w.p;
    X509_NAME_free(x->subject);
    x->subject = d2i_X509_NAME(NULL, &p, (long)(w.end - w.p));
    if (!x->subject) return 0;
  }
  if (!tlv(&tbs, 0x30, &w, NULL)) return 0;                        /* subjectPublicKeyInfo */
  if (!dup_bytes(&x->spki, &x->spkilen, w.p, (size_t)(w.end - w.p))) return 0;
  {
    struct lo_der s = { w.p, w.end }, sb, alg, key;
    if (!lo_der_expect(&s, 0x30, &sb) || !tlv(&sb, 0x30, &alg, NULL) || !lo_der_expect(&sb, 0x03, &key) ||
        key.p == key.end)
      return 0;
    struct lo_der ab = { alg.p, alg.end }, oid, abody;
    lo_der_expect(&ab, 0x30, &abody);
    if (!lo_der_expect(&abody, 0x06, &oid)) return 0;
    x->pub.alg = OBJ_dup(lo_obj_from_der(oid.p, (size_t)(oid.end - oid.p)));
    x->pub.raw = x->spki;
    x->pub.rawlen = x->spkilen;
  }
  while (tbs.p < tbs.end) {
    int tag;
    struct lo_der b;
    if (!lo_der_next(&tbs, &tag, &b)) return 0;
    if (tag == 0xa3) {
      struct lo_der e = b;
      if (!parse_extensions(x, e)) return 0;
    } else if (tag != 0x81 && tag != 0x82) {
      return 0;
    }
  }
  if (!tlv(&c, 0x30, &w, NULL)) return 0;                          /* outer signatureAlgorithm */
  if (!dup_bytes(&x->sigalg, &x->sigalglen, w.p, (size_t)(w.end - w.p))) return 0;
  if (!lo_der_expect(&c, 0x03, &body) || body.p == body.end || c.p != c.end) return 0;
  if (!dup_bytes(&x->sig, &x->siglen, body.p + 1, (size_t)(body.end - body.p - 1))) return 0;
  free(x->der);
  if (!dup_bytes(&x->der, &x->derlen, der, n)) return 0;
  return 1;
}
X509 *luna_x509_from_der(const unsigned char *der, size_t len)
{
  X509 *x = X509_new();
  if (!x) return NULL;
  if (!parse_cert(x, der, len)) {
    X509_free(x);
    return NULL;
  }
  return x;
}
X509 *d2i_X509(X509 **a, const unsigned char **pp, long len)
{
  struct lo_der r = { *pp, *pp + len };
  if (len <= 0 || !lo_der_next(&r, NULL, NULL)) return NULL;
  size_t total = (size_t)(r.p - *pp);
  X509 *x = luna_x509_from_der(*pp, total);
  if (!x) return NULL;
  *pp += total;
  if (a) {
    X509_free(*a);
    *a = x;
  }
  return x;
}
int luna_x509_der(const X509 *x, const unsigned char **der, size_t *len)
{
  if (!x->der) return 0;
  *der = x->der;
  *len = x->derlen;
  return 1;
}
int i2d_X509(const X509 *x, unsigned char **pp)
{
  if (!x || !x->der) return -1;
  struct lo_buf b = { 0 };
  lo_buf_put(&b, x->der, x->derlen);
  return lo_buf_emit(&b, pp);
}
int X509_cmp(const X509 *a, const X509 *b)
{
  if (a == b) return 0;
  if (!a->der || !b->der) return a->der ? 1 : b->der ? -1 : 0;
  size_t n = a->derlen < b->derlen ? a->derlen : b->derlen;
  int c = memcmp(a->der, b->der, n);
  if (c) return c;
  return a->derlen == b->derlen ? 0 : a->derlen < b->derlen ? -1 : 1;
}
long X509_get_version(const X509 *x) { return x->version; }
int X509_set_version(X509 *x, long v)
{
  if (v < 0 || v > 2) return 0;
  x->version = v;
  return 1;
}
ASN1_INTEGER *X509_get_serialNumber(X509 *x) { return x->serial; }
const ASN1_TIME *X509_get0_notBefore(const X509 *x) { return x->nb; }
const ASN1_TIME *X509_get0_notAfter(const X509 *x) { return x->na; }
ASN1_TIME *X509_getm_notBefore(const X509 *x) { return x->nb; }
ASN1_TIME *X509_getm_notAfter(const X509 *x) { return x->na; }
X509_NAME *X509_get_subject_name(const X509 *x) { return x->subject; }
X509_NAME *X509_get_issuer_name(const X509 *x) { return x->issuer; }
int X509_set_issuer_name(X509 *x, const X509_NAME *n)
{
  X509_NAME *d = X509_NAME_dup(n);
  if (!d) return 0;
  X509_NAME_free(x->issuer);
  x->issuer = d;
  return 1;
}
unsigned long X509_subject_name_hash(X509 *x) { return X509_NAME_hash(x->subject); }
unsigned long X509_subject_name_hash_old(X509 *x)
{
  const unsigned char *d;
  size_t l;
  unsigned char md[16];
  if (!lo_name_der(x->subject, &d, &l) || !lo_md_oneshot(EVP_md5(), d, l, md)) return 0;
  return ((unsigned long)md[0] | (unsigned long)md[1] << 8 | (unsigned long)md[2] << 16 | (unsigned long)md[3] << 24) &
         0xffffffffUL;
}
EVP_PKEY *X509_get0_pubkey(const X509 *cx)
{
  X509 *x = (X509 *)cx;
  if (!x->pkey && x->spki) {
    const unsigned char *p = x->spki;
    x->pkey = d2i_PUBKEY(NULL, &p, (long)x->spkilen);
  }
  return x->pkey;
}
int X509_set_pubkey(X509 *x, EVP_PKEY *k)
{
  if (!x || !k || !EVP_PKEY_up_ref(k)) return 0;
  EVP_PKEY_free(x->pkey);
  x->pkey = k;
  free(x->spki);
  x->spki = NULL;
  return 1;
}
int X509_get_signature_nid(const X509 *x)
{
  struct lo_der r = { x->sigalg, x->sigalg + x->sigalglen }, b, oid;
  if (!x->sigalg || !lo_der_expect(&r, 0x30, &b) || !lo_der_expect(&b, 0x06, &oid)) return NID_undef;
  return lo_obj_nid_from_der(oid.p, (size_t)(oid.end - oid.p));
}
X509_PUBKEY *X509_get_X509_PUBKEY(const X509 *x) { return (X509_PUBKEY *)&x->pub; }
X509_PUBKEY *X509_PUBKEY_new(void) { return calloc(1, sizeof(X509_PUBKEY)); }
void X509_PUBKEY_free(X509_PUBKEY *p)
{
  if (!p) return;
  ASN1_OBJECT_free(p->alg);
  if (p->ptype == V_ASN1_OBJECT) ASN1_OBJECT_free(p->pval);
  else if (p->ptype == V_ASN1_SEQUENCE) ASN1_STRING_free(p->pval);
  free(p->key);
  free(p);
}
int X509_PUBKEY_set0_param(X509_PUBKEY *p, ASN1_OBJECT *aobj, int ptype, void *pval, unsigned char *penc, int penclen)
{
  if (!p || !aobj) return 0;
  ASN1_OBJECT_free(p->alg);
  if (p->ptype == V_ASN1_OBJECT) ASN1_OBJECT_free(p->pval);
  else if (p->ptype == V_ASN1_SEQUENCE) ASN1_STRING_free(p->pval);
  free(p->key);
  p->alg = aobj;
  p->ptype = ptype;
  p->pval = pval;
  p->key = penc;
  p->keylen = penclen;
  p->raw = NULL;
  return 1;
}
int i2d_X509_PUBKEY(const X509_PUBKEY *p, unsigned char **pp)
{
  struct lo_buf b = { 0 };
  if (!p) return -1;
  if (p->raw) {
    lo_buf_put(&b, p->raw, p->rawlen);
    return lo_buf_emit(&b, pp);
  }
  if (!p->alg) return -1;
  struct lo_buf alg = { 0 }, bits = { 0 }, all = { 0 };
  unsigned char zero = 0;
  lo_put_oid(&alg, p->alg);
  if (p->ptype == V_ASN1_OBJECT && p->pval) lo_put_oid(&alg, p->pval);
  else if (p->ptype == V_ASN1_SEQUENCE && p->pval) lo_buf_put(&alg, ((ASN1_STRING *)p->pval)->data, (size_t)((ASN1_STRING *)p->pval)->length);
  else if (p->ptype == V_ASN1_NULL) lo_buf_tlv(&alg, 0x05, NULL, 0);
  lo_buf_seq(&all, 0x30, &alg);
  lo_buf_put(&bits, &zero, 1);
  lo_buf_put(&bits, p->key, (size_t)p->keylen);
  lo_buf_tlv(&all, 0x03, bits.p, bits.n);
  lo_buf_free(&bits);
  lo_buf_seq(&b, 0x30, &all);
  return lo_buf_emit(&b, pp);
}

/* ---- signature check / creation ------------------------------------------------ */
static const EVP_MD *md_for_nid(int nid)
{
  switch (nid) {
  case 4: return EVP_md5();
  case 64: return EVP_sha1();
  case 675: return EVP_sha224();
  case 672: return EVP_sha256();
  case 673: return EVP_sha384();
  case 674: return EVP_sha512();
  default: return NULL;
  }
}
/* nid of the signature algorithm -> digest NID and key family: 'r' RSA PKCS#1, 'e' ECDSA, 'E' Ed25519, 'p' PSS */
int lo_sigalg_info(int nid, int *md_nid, char *kind)
{
  switch (nid) {
  case 8: *md_nid = 4; *kind = 'r'; return 1;
  case 65: *md_nid = 64; *kind = 'r'; return 1;
  case 671: *md_nid = 675; *kind = 'r'; return 1;
  case 668: *md_nid = 672; *kind = 'r'; return 1;
  case 669: *md_nid = 673; *kind = 'r'; return 1;
  case 670: *md_nid = 674; *kind = 'r'; return 1;
  case 416: *md_nid = 64; *kind = 'e'; return 1;
  case 793: *md_nid = 675; *kind = 'e'; return 1;
  case 794: *md_nid = 672; *kind = 'e'; return 1;
  case 795: *md_nid = 673; *kind = 'e'; return 1;
  case 796: *md_nid = 674; *kind = 'e'; return 1;
  case 912: *md_nid = 0; *kind = 'p'; return 1;
  case 1087: *md_nid = 0; *kind = 'E'; return 1;
  default: return 0;
  }
}
static int pss_params(const unsigned char *alg, size_t n, const EVP_MD **md, const EVP_MD **mgf, int *salt)
{
  struct lo_der r = { alg, alg + n }, a, oid, p;
  *md = *mgf = EVP_sha1();
  *salt = 20;
  if (!lo_der_expect(&r, 0x30, &a) || !lo_der_expect(&a, 0x06, &oid)) return 0;
  if (a.p == a.end || *a.p == 0x05) return 1;
  if (!lo_der_expect(&a, 0x30, &p)) return 0;
  struct lo_der v, q, o2;
  if (lo_der_expect(&p, 0xa0, &v)) {
    if (!lo_der_expect(&v, 0x30, &q) || !lo_der_expect(&q, 0x06, &o2)) return 0;
    *md = md_for_nid(lo_obj_nid_from_der(o2.p, (size_t)(o2.end - o2.p)));
    if (!*md) return 0;
  }
  if (lo_der_expect(&p, 0xa1, &v)) {
    struct lo_der mg, h, ho;
    if (!lo_der_expect(&v, 0x30, &q) || !lo_der_expect(&q, 0x06, &o2) || !lo_der_expect(&q, 0x30, &h) ||
        !lo_der_expect(&h, 0x06, &ho))
      return 0;
    (void)mg;
    *mgf = md_for_nid(lo_obj_nid_from_der(ho.p, (size_t)(ho.end - ho.p)));
    if (!*mgf) return 0;
  }
  if (lo_der_expect(&p, 0xa2, &v)) {
    struct lo_der iv;
    if (!lo_der_expect(&v, 0x02, &iv) || iv.end - iv.p != 1) return 0;
    *salt = iv.p[0];
  }
  return 1;
}
int X509_verify(X509 *x, EVP_PKEY *pkey)
{
  int mdn, ok = 0;
  char kind;
  if (!x || !pkey || !x->der || !x->sigalg) return -1;
  if (!lo_sigalg_info(X509_get_signature_nid(x), &mdn, &kind)) return 0;
  int keytype = EVP_PKEY_base_id(pkey);
  const EVP_MD *md = mdn ? md_for_nid(mdn) : NULL;
  EVP_MD_CTX *c = EVP_MD_CTX_new();
  EVP_PKEY_CTX *pc = NULL;
  if (!c) return -1;
  if (kind == 'r' && keytype != EVP_PKEY_RSA) goto done;
  if (kind == 'e' && keytype != EVP_PKEY_EC) goto done;
  if (kind == 'E' && keytype != EVP_PKEY_ED25519) goto done;
  if (kind == 'p' && keytype != EVP_PKEY_RSA) goto done;
  if (kind == 'p') {
    const EVP_MD *pmd, *mgf;
    int salt;
    if (!pss_params(x->sigalg, x->sigalglen, &pmd, &mgf, &salt)) goto done;
    if (EVP_DigestVerifyInit(c, &pc, pmd, NULL, pkey) <= 0 || EVP_PKEY_CTX_set_rsa_padding(pc, RSA_PKCS1_PSS_PADDING) <= 0 ||
        EVP_PKEY_CTX_set_rsa_pss_saltlen(pc, salt) <= 0 || EVP_PKEY_CTX_set_rsa_mgf1_md(pc, mgf) <= 0)
      goto done;
  } else if (EVP_DigestVerifyInit(c, NULL, md, NULL, pkey) <= 0) {
    goto done;
  }
  ok = EVP_DigestVerify(c, x->sig, x->siglen, x->der + x->tbs_off, x->tbs_len) == 1;
done:
  EVP_MD_CTX_free(c);
  if (!ok) luna_ossl_err(ERR_LIB_X509, 7);
  return ok;
}
static int sig_alg_for(EVP_PKEY *k, const EVP_MD *md, struct lo_buf *alg)
{
  int nid = 0, params = 0;
  int kt = EVP_PKEY_base_id(k);
  int mn = md ? EVP_MD_get_type(md) : 0;
  if (kt == EVP_PKEY_RSA) {
    params = 1;
    nid = mn == 4 ? 8 : mn == 64 ? 65 : mn == 675 ? 671 : mn == 672 ? 668 : mn == 673 ? 669 : mn == 674 ? 670 : 0;
  } else if (kt == EVP_PKEY_EC) {
    nid = mn == 64 ? 416 : mn == 675 ? 793 : mn == 672 ? 794 : mn == 673 ? 795 : mn == 674 ? 796 : 0;
  } else if (kt == EVP_PKEY_ED25519) {
    nid = 1087;
  }
  ASN1_OBJECT *o = nid ? OBJ_nid2obj(nid) : NULL;
  if (!o) return 0;
  lo_put_oid(alg, o);
  if (params) lo_buf_tlv(alg, 0x05, NULL, 0);
  return !alg->err;
}
int X509_sign(X509 *x, EVP_PKEY *k, const EVP_MD *md)
{
  if (!x || !k || !x->pkey) return 0;
  struct lo_buf alg_in = { 0 }, alg = { 0 };
  if (!sig_alg_for(k, EVP_PKEY_base_id(k) == EVP_PKEY_ED25519 ? NULL : md, &alg_in)) {
    lo_buf_free(&alg_in);
    return 0;
  }
  lo_buf_seq(&alg, 0x30, &alg_in);
  /* TBSCertificate */
  struct lo_buf t = { 0 }, tbs = { 0 };
  if (x->version) {
    struct lo_buf v = { 0 };
    unsigned char ver = (unsigned char)x->version;
    lo_buf_tlv(&v, 0x02, &ver, 1);
    lo_buf_seq(&t, 0xa0, &v);
  }
  lo_put_integer(&t, x->serial);
  lo_buf_put(&t, alg.p, alg.n);
  lo_put_name(&t, x->issuer);
  {
    struct lo_buf v = { 0 };
    lo_put_time(&v, x->nb);
    lo_put_time(&v, x->na);
    lo_buf_seq(&t, 0x30, &v);
  }
  lo_put_name(&t, x->subject);
  {
    unsigned char *spki = NULL;
    int n = i2d_PUBKEY(x->pkey, &spki);
    if (n <= 0) {
      lo_buf_free(&t);
      lo_buf_free(&alg);
      return 0;
    }
    lo_buf_put(&t, spki, (size_t)n);
    OPENSSL_free(spki);
  }
  if (x->next) {
    struct lo_buf list = { 0 }, wrap = { 0 };
    for (int i = 0; i < x->next; ++i) {
      struct lo_buf e = { 0 };
      lo_put_oid(&e, x->ext[i]->obj);
      if (x->ext[i]->critical) {
        unsigned char tr = 0xff;
        lo_buf_tlv(&e, 0x01, &tr, 1);
      }
      lo_buf_tlv(&e, 0x04, x->ext[i]->value->data, (size_t)x->ext[i]->value->length);
      lo_buf_seq(&list, 0x30, &e);
    }
    lo_buf_seq(&wrap, 0x30, &list);
    lo_buf_seq(&t, 0xa3, &wrap);
  }
  lo_buf_seq(&tbs, 0x30, &t);
  if (tbs.err) {
    lo_buf_free(&tbs);
    lo_buf_free(&alg);
    return 0;
  }
  unsigned char *sig = NULL;
  size_t siglen = 0;
  EVP_MD_CTX *c = EVP_MD_CTX_new();
  int ok = c && EVP_DigestSignInit(c, NULL, EVP_PKEY_base_id(k) == EVP_PKEY_ED25519 ? NULL : md, NULL, k) > 0 &&
           EVP_DigestSign(c, NULL, &siglen, tbs.p, tbs.n) > 0 && (sig = malloc(siglen)) &&
           EVP_DigestSign(c, sig, &siglen, tbs.p, tbs.n) > 0;
  EVP_MD_CTX_free(c);
  if (!ok) {
    free(sig);
    lo_buf_free(&tbs);
    lo_buf_free(&alg);
    return 0;
  }
  struct lo_buf bits = { 0 }, cert = { 0 }, body = { 0 };
  unsigned char zero = 0;
  lo_buf_put(&bits, &zero, 1);
  lo_buf_put(&bits, sig, siglen);
  lo_buf_put(&body, tbs.p, tbs.n);
  lo_buf_put(&body, alg.p, alg.n);
  lo_buf_tlv(&body, 0x03, bits.p, bits.n);
  lo_buf_seq(&cert, 0x30, &body);
  lo_buf_free(&bits);
  if (cert.err) {
    free(sig);
    lo_buf_free(&cert);
    lo_buf_free(&tbs);
    lo_buf_free(&alg);
    return 0;
  }
  free(x->der);
  free(x->sigalg);
  free(x->sig);
  x->der = cert.p;
  x->derlen = cert.n;
  {
    struct lo_der r = { x->der, x->der + x->derlen }, c2, tb;
    lo_der_expect(&r, 0x30, &c2);
    const unsigned char *start = c2.p;
    lo_der_expect(&c2, 0x30, &tb);
    x->tbs_off = (size_t)(start - x->der);
    x->tbs_len = (size_t)(c2.p - start);
  }
  x->sigalg = alg.p;
  x->sigalglen = alg.n;
  x->sig = sig;
  x->siglen = siglen;
  lo_buf_free(&tbs);
  free(x->spki);
  x->spki = NULL;
  {
    unsigned char *spki = NULL;
    int n = i2d_PUBKEY(x->pkey, &spki);
    if (n > 0) {
      x->spki = spki;
      x->spkilen = (size_t)n;
      x->pub.raw = x->spki;
      x->pub.rawlen = x->spkilen;
    }
  }
  return (int)siglen;
}

/* ---- X509V3 extension construction (the forms the fixtures use) ------------------ */
void X509V3_set_ctx(X509V3_CTX *c, X509 *issuer, X509 *subject, void *req, void *crl, int flags)
{
  (void)req;
  (void)crl;
  (void)flags;
  c->issuer_cert = issuer;
  c->subject_cert = subject;
}
static int key_hash(const X509 *x, unsigned char out[20])
{
  EVP_PKEY *k = X509_get0_pubkey(x);
  if (!k) return 0;
  unsigned char *spki = NULL;
  int n = i2d_PUBKEY(k, &spki);
  if (n <= 0) return 0;
  struct lo_der r = { spki, spki + n }, s, alg, bits;
  int ok = lo_der_expect(&r, 0x30, &s) && lo_der_expect(&s, 0x30, &alg) && lo_der_expect(&s, 0x03, &bits) &&
           bits.p < bits.end && lo_md_oneshot(EVP_sha1(), bits.p + 1, (size_t)(bits.end - bits.p - 1), out);
  OPENSSL_free(spki);
  return ok;
}
static int ip_text_to_bytes(const char *s, unsigned char *out)
{
  if (inet_pton(AF_INET, s, out) == 1) return 4;
  if (inet_pton(AF_INET6, s, out) == 1) return 16;
  return 0;
}
static char *trim(char *s)
{
  while (*s == ' ') ++s;
  size_t n = strlen(s);
  while (n && s[n - 1] == ' ') s[--n] = 0;
  return s;
}
X509_EXTENSION *X509V3_EXT_conf_nid(void *conf, X509V3_CTX *ctx, int nid, const char *value)
{
  (void)conf;
  ASN1_OBJECT *o = OBJ_nid2obj(nid);
  char *v = value ? strdup(value) : NULL;
  if (!o || !v) {
    free(v);
    return NULL;
  }
  struct lo_buf body = { 0 };
  int critical = 0;
  X509_EXTENSION *ext = NULL;
  char *save = NULL;
  if (strstr(value, "critical")) critical = 1;
  free(v);
  v = strdup(value);
  if (!v) return NULL;
  switch (nid) {
  case NID_basic_constraints: {
    int ca = 0;
    long pathlen = -1;
    for (char *tok = strtok_r(v, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
      tok = trim(tok);
      if (!strncasecmp(tok, "CA:", 3)) ca = !strcasecmp(tok + 3, "TRUE");
      else if (!strncasecmp(tok, "pathlen:", 8)) pathlen = atol(tok + 8);
    }
    struct lo_buf in = { 0 };
    if (ca) {
      unsigned char tr = 0xff;
      lo_buf_tlv(&in, 0x01, &tr, 1);
    }
    if (pathlen >= 0) {
      ASN1_INTEGER *pl = ASN1_STRING_type_new(V_ASN1_INTEGER);
      ASN1_INTEGER_set(pl, pathlen);
      lo_put_integer(&in, pl);
      ASN1_STRING_free(pl);
    }
    lo_buf_seq(&body, 0x30, &in);
    break;
  }
  case NID_subject_key_identifier: {
    unsigned char h[20];
    const X509 *s = ctx ? ctx->subject_cert : NULL;
    if (!s || !key_hash(s, h)) goto done;
    lo_buf_tlv(&body, 0x04, h, 20);
    break;
  }
  case NID_authority_key_identifier: {
    unsigned char h[20];
    const X509 *i = ctx ? ctx->issuer_cert : NULL;
    if (!i) goto done;
    const X509_EXTENSION *ski = find_ext(i, NID_subject_key_identifier);
    struct lo_buf in = { 0 };
    if (ski) {
      struct lo_der r = { ski->value->data, ski->value->data + ski->value->length }, b;
      if (!lo_der_expect(&r, 0x04, &b)) goto done;
      lo_buf_tlv(&in, 0x80, b.p, (size_t)(b.end - b.p));
    } else if (key_hash(i, h)) {
      lo_buf_tlv(&in, 0x80, h, 20);
    } else {
      goto done;
    }
    lo_buf_seq(&body, 0x30, &in);
    break;
  }
  case NID_subject_alt_name: {
    struct lo_buf in = { 0 };
    for (char *tok = strtok_r(v, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
      tok = trim(tok);
      if (!strcasecmp(tok, "critical")) continue;
      char *colon = strchr(tok, ':');
      if (!colon) goto done;
      *colon++ = 0;
      if (!strcasecmp(tok, "DNS")) lo_buf_tlv(&in, 0x82, colon, strlen(colon));
      else if (!strcasecmp(tok, "email")) lo_buf_tlv(&in, 0x81, colon, strlen(colon));
      else if (!strcasecmp(tok, "URI")) lo_buf_tlv(&in, 0x86, colon, strlen(colon));
      else if (!strcasecmp(tok, "IP")) {
        unsigned char ip[16];
        int n = ip_text_to_bytes(colon, ip);
        if (!n) {
          lo_buf_free(&in);
          goto done;
        }
        lo_buf_tlv(&in, 0x87, ip, (size_t)n);
      } else {
        lo_buf_free(&in);
        goto done;
      }
    }
    lo_buf_seq(&body, 0x30, &in);
    break;
  }
  case NID_key_usage: {
    static const char *const names[] = { "digitalSignature", "nonRepudiation", "keyEncipherment", "dataEncipherment",
                                         "keyAgreement", "keyCertSign", "cRLSign", "encipherOnly", "decipherOnly" };
    unsigned bits = 0;
    for (char *tok = strtok_r(v, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
      tok = trim(tok);
      if (!strcasecmp(tok, "critical")) continue;
      int hit = 0;
      for (int i = 0; i < 9; ++i)
        if (!strcasecmp(tok, names[i])) {
          bits |= 1u << i;
          hit = 1;
        }
      if (!hit) goto done;
    }
    unsigned char bs[3] = { 0, 0, 0 };
    for (int i = 0; i < 9; ++i)
      if ((bits >> i) & 1) bs[1 + i / 8] |= (unsigned char)(0x80 >> (i % 8));
    size_t len = (bits >> 8) & 1 ? 2 : 1;
    unsigned char last = bs[len];
    int unused = 0;
    while (unused < 8 && last && !((last >> unused) & 1)) ++unused;
    bs[0] = (unsigned char)unused;
    struct lo_buf in = { 0 };
    lo_buf_tlv(&in, 0x03, bs, len + 1);
    lo_buf_put(&body, in.p, in.n);
    lo_buf_free(&in);
    break;
  }
  case NID_ext_key_usage: {
    struct lo_buf in = { 0 };
    for (char *tok = strtok_r(v, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
      tok = trim(tok);
      if (!strcasecmp(tok, "critical")) continue;
      ASN1_OBJECT *p = OBJ_txt2obj(tok, 0);
      if (!p) {
        lo_buf_free(&in);
        goto done;
      }
      lo_put_oid(&in, p);
      ASN1_OBJECT_free(p);
    }
    lo_buf_seq(&body, 0x30, &in);
    break;
  }
  default: goto done;
  }
  if (!body.err) ext = ext_new(o, critical, body.p, body.n);
done:
  lo_buf_free(&body);
  free(v);
  return ext;
}

/* ---- PEM ------------------------------------------------------------------------- */
static X509 *pem_decode_block(const char *b64, size_t n)
{
  unsigned char *der = malloc(n / 4 * 3 + 4);
  size_t len = 0;
  if (!der) return NULL;
  if (mbedtls_base64_decode(der, n / 4 * 3 + 4, &len, (const unsigned char *)b64, n) != 0) {
    free(der);
    return NULL;
  }
  /* OpenSSL's "TRUSTED CERTIFICATE" blocks carry the certificate followed by
   * auxiliary trust data.  Keep only the certificate itself. */
  struct lo_der r = { der, der + len };
  if (!lo_der_next(&r, NULL, NULL)) {
    free(der);
    return NULL;
  }
  X509 *x = luna_x509_from_der(der, (size_t)(r.p - der));
  free(der);
  return x;
}
/* read the next BEGIN CERTIFICATE ... END CERTIFICATE block through a line source */
typedef char *(*line_fn)(void *src, char *buf, int cap);
static X509 *pem_read(line_fn next, void *src)
{
  char line[1024];
  struct lo_buf data = { 0 };
  int in = 0;
  X509 *x = NULL;
  while (next(src, line, sizeof line)) {
    char *p = line;
    while (*p == ' ' || *p == '\t') ++p;
    if (!in) {
      if (!strncmp(p, "-----BEGIN ", 11) && (strstr(p, "CERTIFICATE-----"))) {
        in = 1;
        data.n = 0;
      }
      continue;
    }
    if (!strncmp(p, "-----END ", 9)) {
      x = pem_decode_block((const char *)data.p, data.n);
      break;
    }
    for (; *p && *p != '\r' && *p != '\n'; ++p)
      if (*p != ' ' && *p != '\t') lo_buf_put(&data, p, 1);
  }
  lo_buf_free(&data);
  return x;
}
static char *file_line(void *src, char *buf, int cap) { return fgets(buf, cap, src); }
static char *bio_line(void *src, char *buf, int cap)
{
  BIO *b = src;
  size_t have = b->len - b->off;
  if (!have) return NULL;
  size_t i = 0;
  while (i + 1 < (size_t)cap && b->off + i < b->len) {
    buf[i] = (char)b->buf[b->off + i];
    ++i;
    if (buf[i - 1] == '\n') break;
  }
  buf[i] = 0;
  b->off += i;
  return buf;
}
X509 *PEM_read_X509(FILE *fp, X509 **a, void *cb, void *u)
{
  (void)cb;
  (void)u;
  X509 *x = fp ? pem_read(file_line, fp) : NULL;
  if (x && a) {
    X509_free(*a);
    *a = x;
  }
  return x;
}
X509 *PEM_read_bio_X509(BIO *bp, X509 **a, void *cb, void *u)
{
  (void)cb;
  (void)u;
  X509 *x = bp ? pem_read(bio_line, bp) : NULL;
  if (x && a) {
    X509_free(*a);
    *a = x;
  }
  return x;
}
static int pem_text(const X509 *x, struct lo_buf *out)
{
  if (!x || !x->der) return 0;
  size_t cap = x->derlen * 4 / 3 + 8, len = 0;
  unsigned char *b64 = malloc(cap);
  if (!b64) return 0;
  if (mbedtls_base64_encode(b64, cap, &len, x->der, x->derlen) != 0) {
    free(b64);
    return 0;
  }
  lo_buf_put(out, "-----BEGIN CERTIFICATE-----\n", 28);
  for (size_t i = 0; i < len; i += 64) {
    size_t k = len - i < 64 ? len - i : 64;
    lo_buf_put(out, b64 + i, k);
    lo_buf_put(out, "\n", 1);
  }
  lo_buf_put(out, "-----END CERTIFICATE-----\n", 26);
  free(b64);
  return !out->err;
}
int PEM_write_X509(FILE *fp, const X509 *x)
{
  struct lo_buf b = { 0 };
  int ok = pem_text(x, &b) && fwrite(b.p, 1, b.n, fp) == b.n;
  lo_buf_free(&b);
  return ok;
}
int PEM_write_bio_X509(BIO *bio, const X509 *x)
{
  struct lo_buf b = { 0 };
  int ok = pem_text(x, &b) && BIO_write(bio, b.p, (int)b.n) == (int)b.n;
  lo_buf_free(&b);
  return ok;
}

/* ---- PKCS#7 SignedData: the signer certificates -------------------------------------- */
/* BER reader: like lo_der_next, but also takes indefinite lengths */
static int ber_next(struct lo_der *r, int *tag, struct lo_der *body)
{
  const unsigned char *p = r->p;
  if (r->end - p >= 2 && p[1] == 0x80 && (p[0] & 0x20)) {
    struct lo_der in = { p + 2, r->end };
    while (1) {
      if (in.end - in.p >= 2 && !in.p[0] && !in.p[1]) break;
      if (!ber_next(&in, NULL, NULL)) return 0;
    }
    if (tag) *tag = p[0];
    if (body) {
      body->p = p + 2;
      body->end = in.p;
    }
    r->p = in.p + 2;
    return 1;
  }
  return lo_der_next(r, tag, body);
}
static int ber_expect(struct lo_der *r, int tag, struct lo_der *body)
{
  struct lo_der save = *r;
  int t;
  if (!ber_next(r, &t, body) || t != tag) {
    *r = save;
    return 0;
  }
  return 1;
}
struct pkcs7_st {
  STACK_OF(X509) *certs;
  struct { X509_NAME *issuer; ASN1_INTEGER *serial; } *signers;
  int nsigners;
  unsigned char *der;
  size_t derlen;
};
void PKCS7_free(PKCS7 *p)
{
  if (!p) return;
  for (int i = 0; p->certs && i < p->certs->n; ++i) X509_free(p->certs->d[i]);
  luna_sk_free(p->certs);
  for (int i = 0; i < p->nsigners; ++i) {
    X509_NAME_free(p->signers[i].issuer);
    ASN1_STRING_free(p->signers[i].serial);
  }
  free(p->signers);
  free(p->der);
  free(p);
}
PKCS7 *d2i_PKCS7(PKCS7 **a, const unsigned char **pp, long len)
{
  struct lo_der all = { *pp, *pp + len }, ci, body, sd, sdb, x, set;
  if (len <= 0 || !ber_expect(&all, 0x30, &ci)) return NULL;
  const unsigned char *consumed = all.p;
  if (!ber_expect(&ci, 0x06, &body) || (size_t)(body.end - body.p) != 9 ||
      lo_obj_nid_from_der(body.p, 9) != 22 || !ber_expect(&ci, 0xa0, &sd) || !ber_expect(&sd, 0x30, &sdb))
    return NULL;
  PKCS7 *p = calloc(1, sizeof *p);
  if (!p) return NULL;
  p->certs = luna_sk_new();
  if (!p->certs || !ber_expect(&sdb, 0x02, &x) || !ber_expect(&sdb, 0x31, &x) || !ber_expect(&sdb, 0x30, &x)) goto bad;
  if (ber_expect(&sdb, 0xa0, &set)) {
    while (set.p < set.end) {
      int tag;
      struct lo_der c;
      const unsigned char *start = set.p;
      if (!ber_next(&set, &tag, &c)) goto bad;
      if (tag != 0x30) continue;                                  /* other certificate formats are ignored */
      X509 *cert = luna_x509_from_der(start, (size_t)(set.p - start));
      if (cert && !luna_sk_push(p->certs, cert)) {
        X509_free(cert);
        goto bad;
      }
    }
  }
  if (ber_expect(&sdb, 0xa1, &x)) { /* CRLs: skipped */ }
  if (!ber_expect(&sdb, 0x31, &set)) goto bad;
  while (set.p < set.end) {
    struct lo_der si, ias, nm;
    if (!ber_expect(&set, 0x30, &si) || !ber_expect(&si, 0x02, &x)) goto bad;
    const unsigned char *nstart = si.p;
    if (!ber_expect(&si, 0x30, &ias)) goto bad;
    struct lo_der in = ias;
    const unsigned char *name_start = in.p;
    if (!ber_expect(&in, 0x30, &nm)) goto bad;
    X509_NAME *issuer = NULL;
    {
      const unsigned char *q = name_start;
      issuer = d2i_X509_NAME(NULL, &q, (long)(in.p - name_start));
    }
    ASN1_INTEGER *serial = ASN1_STRING_type_new(V_ASN1_INTEGER);
    struct lo_der sn;
    (void)nstart;
    if (!issuer || !serial || !ber_expect(&in, 0x02, &sn) || sn.p == sn.end ||
        !lo_asn1_integer_set_bytes(serial, sn.p, (size_t)(sn.end - sn.p))) {
      X509_NAME_free(issuer);
      ASN1_STRING_free(serial);
      goto bad;
    }
    void *grown = realloc(p->signers, (size_t)(p->nsigners + 1) * sizeof *p->signers);
    if (!grown) {
      X509_NAME_free(issuer);
      ASN1_STRING_free(serial);
      goto bad;
    }
    p->signers = grown;
    p->signers[p->nsigners].issuer = issuer;
    p->signers[p->nsigners].serial = serial;
    ++p->nsigners;
  }
  p->der = malloc((size_t)(consumed - *pp));
  if (!p->der) goto bad;
  memcpy(p->der, *pp, (size_t)(consumed - *pp));
  p->derlen = (size_t)(consumed - *pp);
  *pp = consumed;
  if (a) {
    PKCS7_free(*a);
    *a = p;
  }
  return p;
bad:
  PKCS7_free(p);
  return NULL;
}
STACK_OF(X509) *PKCS7_get0_signers(PKCS7 *p, STACK_OF(X509) *extra, int flags)
{
  (void)flags;
  if (!p || !p->nsigners) return NULL;
  STACK_OF(X509) *out = luna_sk_new();
  if (!out) return NULL;
  for (int i = 0; i < p->nsigners; ++i) {
    X509 *found = NULL;
    STACK_OF(X509) *sets[2] = { extra, p->certs };
    for (int s = 0; s < 2 && !found; ++s)
      for (int k = 0; sets[s] && k < sets[s]->n; ++k) {
        X509 *c = sets[s]->d[k];
        if (!X509_NAME_cmp(c->issuer, p->signers[i].issuer) && c->serial->length == p->signers[i].serial->length &&
            !memcmp(c->serial->data, p->signers[i].serial->data, (size_t)c->serial->length) &&
            ((c->serial->type ^ p->signers[i].serial->type) & 0x100) == 0) {
          found = c;
          break;
        }
      }
    if (!found || !luna_sk_push(out, found)) {
      luna_sk_free(out);
      return NULL;
    }
  }
  return out;
}

int i2d_PKCS7(PKCS7 *p, unsigned char **pp)
{
  if (!p || !p->der) return -1;
  if (pp) {
    if (!*pp) {
      *pp = malloc(p->derlen);
      if (!*pp) return -1;
      memcpy(*pp, p->der, p->derlen);
      return (int)p->derlen;
    }
    memcpy(*pp, p->der, p->derlen);
    *pp += p->derlen;
  }
  return (int)p->derlen;
}
int i2d_PKCS7_fp(FILE *fp, PKCS7 *p)
{
  if (!fp || !p || !p->der) return 0;
  return fwrite(p->der, 1, p->derlen, fp) == p->derlen;
}
/* A SignedData with one signer: the certificate, the content unless PKCS7_DETACHED, and a signature over
 * the content's SHA-256.  Enough to carry a signer certificate the way a JAR block does. */
PKCS7 *PKCS7_sign(X509 *signcert, EVP_PKEY *pkey, STACK_OF(X509) *certs, BIO *data, int flags)
{
  static const unsigned char oid_signed[] = { 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x07, 0x02 };
  static const unsigned char oid_data[] = { 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x07, 0x01 };
  static const unsigned char oid_sha256[] = { 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01 };
  static const unsigned char oid_rsa[] = { 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01 };
  static const unsigned char oid_ecdsa[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02 };
  if (!signcert || !pkey || !data) return NULL;
  unsigned char *content = NULL, chunk[4096];
  size_t clen = 0;
  int n;
  while ((n = BIO_read(data, chunk, sizeof chunk)) > 0) {
    unsigned char *g = realloc(content, clen + (size_t)n + 1);
    if (!g) {
      free(content);
      return NULL;
    }
    content = g;
    memcpy(content + clen, chunk, (size_t)n);
    clen += (size_t)n;
  }
  size_t slen = (size_t)EVP_PKEY_get_size(pkey) + 16;
  unsigned char *sig = malloc(slen);
  EVP_MD_CTX *mc = EVP_MD_CTX_new();
  unsigned char *cert = NULL;
  int certlen = i2d_X509(signcert, &cert);
  PKCS7 *out = NULL;
  struct lo_buf b = { 0 }, digalg = { 0 }, ci = { 0 }, sigalg = { 0 }, si = { 0 }, ias = { 0 }, sd = { 0 }, top = { 0 }, tmp = { 0 };
  if (!sig || !mc || certlen <= 0 || EVP_DigestSignInit(mc, NULL, EVP_sha256(), NULL, pkey) != 1 ||
      EVP_DigestSign(mc, sig, &slen, content ? content : (const unsigned char *)"", clen) != 1)
    goto done;
  int ec = EVP_PKEY_base_id(pkey) == EVP_PKEY_EC;
  lo_buf_tlv(&digalg, 0x06, oid_sha256, sizeof oid_sha256);
  lo_buf_tlv(&digalg, 0x05, NULL, 0);
  lo_buf_seq(&tmp, 0x30, &digalg);
  /* contentInfo */
  lo_buf_tlv(&ci, 0x06, oid_data, sizeof oid_data);
  if (!(flags & 0x40)) {
    struct lo_buf oct = { 0 }, ex = { 0 };
    lo_buf_tlv(&oct, 0x04, content, clen);
    lo_buf_seq(&ex, 0xa0, &oct);
    lo_buf_put(&ci, ex.p, ex.n);
    lo_buf_free(&ex);
  }
  /* signer info */
  lo_buf_tlv(&si, 0x02, "\x01", 1);
  lo_put_name(&ias, X509_get_issuer_name(signcert));
  lo_put_integer(&ias, X509_get_serialNumber(signcert));
  lo_buf_seq(&si, 0x30, &ias);
  lo_buf_put(&si, tmp.p, tmp.n);
  lo_buf_tlv(&sigalg, 0x06, ec ? oid_ecdsa : oid_rsa, ec ? sizeof oid_ecdsa : sizeof oid_rsa);
  if (!ec) lo_buf_tlv(&sigalg, 0x05, NULL, 0);
  lo_buf_seq(&si, 0x30, &sigalg);
  lo_buf_tlv(&si, 0x04, sig, slen);
  struct lo_buf siseq = { 0 }, sis = { 0 }, certs_b = { 0 }, certs_set = { 0 }, dset = { 0 };
  lo_buf_seq(&siseq, 0x30, &si);
  lo_buf_seq(&sis, 0x31, &siseq);
  lo_buf_put(&certs_b, cert, (size_t)certlen);
  for (int i = 0; certs && i < certs->n; ++i) {
    unsigned char *c2 = NULL;
    int l2 = i2d_X509(certs->d[i], &c2);
    if (l2 > 0) lo_buf_put(&certs_b, c2, (size_t)l2);
    free(c2);
  }
  lo_buf_seq(&certs_set, 0xa0, &certs_b);
  lo_buf_put(&dset, tmp.p, tmp.n);
  struct lo_buf dalgs = { 0 };
  lo_buf_seq(&dalgs, 0x31, &dset);
  lo_buf_tlv(&sd, 0x02, "\x01", 1);
  lo_buf_put(&sd, dalgs.p, dalgs.n);
  struct lo_buf cis = { 0 };
  lo_buf_seq(&cis, 0x30, &ci);
  lo_buf_put(&sd, cis.p, cis.n);
  lo_buf_put(&sd, certs_set.p, certs_set.n);
  lo_buf_put(&sd, sis.p, sis.n);
  struct lo_buf sdseq = { 0 }, ex2 = { 0 };
  lo_buf_seq(&sdseq, 0x30, &sd);
  lo_buf_seq(&ex2, 0xa0, &sdseq);
  lo_buf_tlv(&top, 0x06, oid_signed, sizeof oid_signed);
  lo_buf_put(&top, ex2.p, ex2.n);
  struct lo_buf all = { 0 };
  lo_buf_seq(&all, 0x30, &top);
  if (!all.err && all.p) {
    const unsigned char *q = all.p;
    out = d2i_PKCS7(NULL, &q, (long)all.n);
  }
  lo_buf_free(&all); lo_buf_free(&dalgs); lo_buf_free(&cis); lo_buf_free(&dset); lo_buf_free(&certs_set);
  lo_buf_free(&certs_b); lo_buf_free(&sis); lo_buf_free(&siseq); lo_buf_free(&ex2); lo_buf_free(&sdseq);
done:
  lo_buf_free(&b); lo_buf_free(&tmp); lo_buf_free(&sigalg); lo_buf_free(&ias); lo_buf_free(&ci);
  lo_buf_free(&digalg); lo_buf_free(&si); lo_buf_free(&sd); lo_buf_free(&top);
  EVP_MD_CTX_free(mc);
  free(sig); free(content); free(cert);
  return out;
}

/* ---- the system CA bundle ----------------------------------------------------------- */
const char *X509_get_default_cert_file_env(void) { return "SSL_CERT_FILE"; }
const char *X509_get_default_cert_file(void) { return "/etc/ssl/cert.pem"; }
