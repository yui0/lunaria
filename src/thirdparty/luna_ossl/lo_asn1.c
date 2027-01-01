/* luna_ossl: ASN.1 strings, object identifiers, X.509 names, times.
 * SPDX-License-Identifier: Apache-2.0 */
#include "lo_internal.h"
#include <ctype.h>
#include <limits.h>
#include <pthread.h>
#include <strings.h>

/* ---- ASN1_STRING ------------------------------------------------------- */
ASN1_STRING *ASN1_STRING_type_new(int type)
{
  ASN1_STRING *s = calloc(1, sizeof *s);
  if (s) s->type = type;
  return s;
}
ASN1_STRING *ASN1_STRING_new(void) { return ASN1_STRING_type_new(V_ASN1_OCTET_STRING); }
void ASN1_STRING_free(ASN1_STRING *s)
{
  if (!s) return;
  free(s->data);
  free(s);
}
int ASN1_STRING_length(const ASN1_STRING *s) { return s ? s->length : 0; }
const unsigned char *ASN1_STRING_get0_data(const ASN1_STRING *s) { return s ? s->data : NULL; }
int ASN1_STRING_type(const ASN1_STRING *s) { return s ? s->type : V_ASN1_UNDEF; }
int ASN1_STRING_set(ASN1_STRING *s, const void *data, int len)
{
  if (!s) return 0;
  if (len < 0) {
    if (!data) return 0;
    len = (int)strlen(data);
  }
  unsigned char *p = malloc((size_t)len + 1);
  if (!p) return 0;
  if (data && len) memcpy(p, data, (size_t)len);
  p[len] = 0;
  free(s->data);
  s->data = p;
  s->length = len;
  return 1;
}
void ASN1_STRING_set0(ASN1_STRING *s, void *data, int len)
{
  free(s->data);
  s->data = data;
  s->length = len;
}
ASN1_STRING *ASN1_STRING_dup(const ASN1_STRING *s)
{
  if (!s) return NULL;
  ASN1_STRING *d = ASN1_STRING_type_new(s->type);
  if (!d || !ASN1_STRING_set(d, s->data, s->length)) {
    ASN1_STRING_free(d);
    return NULL;
  }
  d->flags = s->flags;
  return d;
}
ASN1_STRING *lo_asn1_string_new_data(int type, const void *d, size_t n)
{
  ASN1_STRING *s = ASN1_STRING_type_new(type);
  if (!s || n > 0x7fffffff || !ASN1_STRING_set(s, d, (int)n)) {
    ASN1_STRING_free(s);
    return NULL;
  }
  return s;
}
#define LO_NEG 0x100                                   /* ASN1_INTEGER sign flag in ->type */
int ASN1_BIT_STRING_get_bit(const ASN1_BIT_STRING *a, int n)
{
  if (!a || !a->data || n < 0 || n / 8 >= a->length) return 0;
  return (a->data[n / 8] >> (7 - n % 8)) & 1;
}
int lo_asn1_integer_set_bytes(ASN1_INTEGER *a, const unsigned char *c, size_t n)
{
  if (!n) return 0;
  int neg = c[0] & 0x80;
  unsigned char *m = malloc(n);
  if (!m) return 0;
  memcpy(m, c, n);
  if (neg) {                                           /* two's complement -> magnitude */
    int carry = 1;
    for (size_t i = n; i--;) {
      int v = (unsigned char)~m[i] + carry;
      m[i] = (unsigned char)v;
      carry = v >> 8;
    }
  }
  size_t skip = 0;
  while (skip + 1 < n && !m[skip]) ++skip;
  int r = ASN1_STRING_set(a, m + skip, (int)(n - skip));
  free(m);
  a->type = V_ASN1_INTEGER | (neg ? LO_NEG : 0);
  return r;
}
void lo_put_integer(struct lo_buf *b, const ASN1_INTEGER *a)
{
  unsigned char tmp[1 + 64];
  const unsigned char *d = a && a->data ? a->data : (const unsigned char *)"\0";
  size_t n = a && a->data && a->length ? (size_t)a->length : 1;
  int neg = a && (a->type & LO_NEG);
  unsigned char *m = n + 1 <= sizeof tmp ? tmp : malloc(n + 1);
  if (!m) {
    b->err = 1;
    return;
  }
  m[0] = 0;
  memcpy(m + 1, d, n);
  size_t len = n + 1;
  if (neg) {                                           /* magnitude -> two's complement */
    int carry = 1;
    for (size_t i = len; i--;) {
      int v = (unsigned char)~m[i] + carry;
      m[i] = (unsigned char)v;
      carry = v >> 8;
    }
  }
  size_t off = 0;                                      /* minimal form */
  while (off + 1 < len && ((m[off] == 0 && !(m[off + 1] & 0x80)) || (m[off] == 0xff && (m[off + 1] & 0x80)))) ++off;
  lo_buf_tlv(b, 0x02, m + off, len - off);
  if (m != tmp) free(m);
}
long ASN1_INTEGER_get(const ASN1_INTEGER *a)
{
  if (!a || !a->data) return 0;
  if (a->length > 8) return -1;
  const int neg = (a->type & LO_NEG) != 0;
  uint64_t v = 0;
  for (int i = 0; i < a->length; ++i) v = v << 8 | a->data[i];
  if (v > (neg ? (uint64_t)LONG_MAX + 1 : (uint64_t)LONG_MAX)) return -1;
  if (!neg) return (long)v;
  return v ? -(long)(v - 1) - 1 : 0;
}
int ASN1_INTEGER_set(ASN1_INTEGER *a, long v)
{
  uint64_t m = v < 0 ? 0ULL - (uint64_t)(int64_t)v : (uint64_t)v;
  unsigned char buf[8];
  int n = 0;
  for (int i = 7; i >= 0; --i) buf[7 - i] = (unsigned char)(m >> (8 * i));
  while (n < 7 && !buf[n]) ++n;
  if (!ASN1_STRING_set(a, buf + n, 8 - n)) return 0;
  a->type = V_ASN1_INTEGER | (v < 0 ? LO_NEG : 0);
  return 1;
}
BIGNUM *ASN1_INTEGER_to_BN(const ASN1_INTEGER *a, BIGNUM *bn)
{
  BIGNUM *r = BN_bin2bn(a->data, a->length, bn);
  if (r && (a->type & LO_NEG)) BN_set_negative(r, 1);
  return r;
}
int i2d_ASN1_OCTET_STRING(const ASN1_OCTET_STRING *a, unsigned char **pp)
{
  struct lo_buf b = { 0 };
  lo_buf_tlv(&b, 0x04, a ? a->data : NULL, a ? (size_t)a->length : 0);
  return lo_buf_emit(&b, pp);
}

/* ---- time ---------------------------------------------------------------- */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
  y -= m <= 2;
  int64_t era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = (unsigned)(y - era * 400);
  unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int64_t)doe - 719468;
}
void lo_time_tm(int64_t t, struct tm *tm)
{
  int64_t days = t / 86400, rem = t % 86400;
  if (rem < 0) {
    rem += 86400;
    --days;
  }
  int64_t z = days + 719468;
  int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  unsigned doe = (unsigned)(z - era * 146097);
  unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  int64_t y = (int64_t)yoe + era * 400;
  unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  unsigned mp = (5 * doy + 2) / 153;
  unsigned d = doy - (153 * mp + 2) / 5 + 1;
  unsigned m = mp < 10 ? mp + 3 : mp - 9;
  memset(tm, 0, sizeof *tm);
  tm->tm_year = (int)(y + (m <= 2) - 1900);
  tm->tm_mon = (int)m - 1;
  tm->tm_mday = (int)d;
  tm->tm_hour = (int)(rem / 3600);
  tm->tm_min = (int)(rem % 3600 / 60);
  tm->tm_sec = (int)(rem % 60);
  tm->tm_wday = (int)(((days % 7) + 11) % 7);
  tm->tm_yday = (int)(days - days_from_civil(tm->tm_year + 1900, 1, 1));
}
int64_t lo_time_now(void) { return (int64_t)time(NULL); }
static int digits(const unsigned char *p, int n, int *out)
{
  int v = 0;
  for (int i = 0; i < n; ++i) {
    if (p[i] < '0' || p[i] > '9') return 0;
    v = v * 10 + (p[i] - '0');
  }
  *out = v;
  return 1;
}
int lo_time_parse(const ASN1_STRING *s, int64_t *out)
{
  if (!s || !s->data) return 0;
  const unsigned char *p = s->data;
  int n = s->length, year, mon, day, hh, mm, ss = 0, used;
  if (s->type == V_ASN1_UTCTIME) {
    if (n < 11 || !digits(p, 2, &year)) return 0;
    year += year < 50 ? 2000 : 1900;
    used = 2;
  } else if (s->type == V_ASN1_GENERALIZEDTIME) {
    if (n < 13 || !digits(p, 4, &year)) return 0;
    used = 4;
  } else {
    return 0;
  }
  if (!digits(p + used, 2, &mon) || !digits(p + used + 2, 2, &day) || !digits(p + used + 4, 2, &hh) ||
      !digits(p + used + 6, 2, &mm))
    return 0;
  used += 8;
  if (used + 2 <= n && p[used] >= '0' && p[used] <= '9') {
    if (!digits(p + used, 2, &ss)) return 0;
    used += 2;
  }
  if (used < n && p[used] == '.' && s->type == V_ASN1_GENERALIZEDTIME) {        /* fractional seconds */
    ++used;
    while (used < n && p[used] >= '0' && p[used] <= '9') ++used;
  }
  int64_t off = 0;
  if (used == n - 1 && p[used] == 'Z') {
    used = n;
  } else if (used == n - 5 && (p[used] == '+' || p[used] == '-')) {
    int oh, om;
    if (!digits(p + used + 1, 2, &oh) || !digits(p + used + 3, 2, &om)) return 0;
    off = (oh * 3600 + om * 60) * (p[used] == '+' ? 1 : -1);
    used = n;
  }
  if (used != n || mon < 1 || mon > 12 || day < 1 || day > 31 || hh > 23 || mm > 59 || ss > 60) return 0;
  *out = days_from_civil(year, (unsigned)mon, (unsigned)day) * 86400 + hh * 3600 + mm * 60 + ss - off;
  return 1;
}
int ASN1_TIME_to_tm(const ASN1_TIME *s, struct tm *tm)
{
  int64_t t;
  if (!s) t = lo_time_now();
  else if (!lo_time_parse(s, &t)) return 0;
  if (tm) lo_time_tm(t, tm);
  return 1;
}
int lo_asn1_time_set(ASN1_TIME *t, int64_t secs)
{
  struct tm tm;
  char buf[48];
  lo_time_tm(secs, &tm);
  int y = tm.tm_year + 1900;
  if (y >= 1950 && y < 2050) {
    snprintf(buf, sizeof buf, "%02d%02d%02d%02d%02d%02dZ", y % 100, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
             tm.tm_min, tm.tm_sec);
    t->type = V_ASN1_UTCTIME;
  } else {
    snprintf(buf, sizeof buf, "%04d%02d%02d%02d%02d%02dZ", y, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
             tm.tm_sec);
    t->type = V_ASN1_GENERALIZEDTIME;
  }
  return ASN1_STRING_set(t, buf, -1);
}
ASN1_TIME *X509_gmtime_adj(ASN1_TIME *s, long adj)
{
  ASN1_TIME *t = s ? s : ASN1_STRING_type_new(V_ASN1_UTCTIME);
  if (!t) return NULL;
  if (!lo_asn1_time_set(t, lo_time_now() + adj)) {
    if (!s) ASN1_STRING_free(t);
    return NULL;
  }
  return t;
}
int X509_cmp_time(const ASN1_TIME *s, time_t *cmp)
{
  int64_t a, b = cmp ? (int64_t)*cmp : lo_time_now();
  if (!lo_time_parse(s, &a)) return 0;
  return b >= a ? -1 : 1;
}
void lo_put_time(struct lo_buf *b, const ASN1_TIME *t)
{
  lo_buf_tlv(b, t->type == V_ASN1_GENERALIZEDTIME ? 0x18 : 0x17, t->data, (size_t)t->length);
}

/* ---- object identifiers ----------------------------------------------- */
struct oid_row {
  int nid;
  const char *sn, *dotted;
};
static const struct oid_row OIDS[] = {
  { 4, "MD5", "1.2.840.113549.2.5" },
  { 6, "rsaEncryption", "1.2.840.113549.1.1.1" },
  { 8, "RSA-MD5", "1.2.840.113549.1.1.4" },
  { 13, "CN", "2.5.4.3" },
  { 14, "C", "2.5.4.6" },
  { 15, "L", "2.5.4.7" },
  { 16, "ST", "2.5.4.8" },
  { 17, "O", "2.5.4.10" },
  { 18, "OU", "2.5.4.11" },
  { 21, "pkcs7-data", "1.2.840.113549.1.7.1" },
  { 22, "pkcs7-signedData", "1.2.840.113549.1.7.2" },
  { 48, "emailAddress", "1.2.840.113549.1.9.1" },
  { 64, "SHA1", "1.3.14.3.2.26" },
  { 65, "RSA-SHA1", "1.2.840.113549.1.1.5" },
  { 82, "subjectKeyIdentifier", "2.5.29.14" },
  { 83, "keyUsage", "2.5.29.15" },
  { 85, "subjectAltName", "2.5.29.17" },
  { 86, "issuerAltName", "2.5.29.18" },
  { 87, "basicConstraints", "2.5.29.19" },
  { 89, "certificatePolicies", "2.5.29.32" },
  { 90, "authorityKeyIdentifier", "2.5.29.35" },
  { 99, "GN", "2.5.4.42" },
  { 100, "SN", "2.5.4.4" },
  { 101, "initials", "2.5.4.43" },
  { 103, "crlDistributionPoints", "2.5.29.31" },
  { 105, "serialNumber", "2.5.4.5" },
  { 106, "title", "2.5.4.12" },
  { 126, "extendedKeyUsage", "2.5.29.37" },
  { 129, "serverAuth", "1.3.6.1.5.5.7.3.1" },
  { 130, "clientAuth", "1.3.6.1.5.5.7.3.2" },
  { 131, "codeSigning", "1.3.6.1.5.5.7.3.3" },
  { 132, "emailProtection", "1.3.6.1.5.5.7.3.4" },
  { 133, "timeStamping", "1.3.6.1.5.5.7.3.8" },
  { 174, "dnQualifier", "2.5.4.46" },
  { 177, "authorityInfoAccess", "1.3.6.1.5.5.7.1.1" },
  { 180, "OCSPSigning", "1.3.6.1.5.5.7.3.9" },
  { 391, "DC", "0.9.2342.19200300.100.1.25" },
  { 408, "id-ecPublicKey", "1.2.840.10045.2.1" },
  { 415, "prime256v1", "1.2.840.10045.3.1.7" },
  { 416, "ecdsa-with-SHA1", "1.2.840.10045.4.1" },
  { 458, "UID", "0.9.2342.19200300.100.1.1" },
  { 509, "generationQualifier", "2.5.4.44" },
  { 660, "street", "2.5.4.9" },
  { 666, "nameConstraints", "2.5.29.30" },
  { 668, "RSA-SHA256", "1.2.840.113549.1.1.11" },
  { 669, "RSA-SHA384", "1.2.840.113549.1.1.12" },
  { 670, "RSA-SHA512", "1.2.840.113549.1.1.13" },
  { 671, "RSA-SHA224", "1.2.840.113549.1.1.14" },
  { 672, "SHA256", "2.16.840.1.101.3.4.2.1" },
  { 673, "SHA384", "2.16.840.1.101.3.4.2.2" },
  { 674, "SHA512", "2.16.840.1.101.3.4.2.3" },
  { 675, "SHA224", "2.16.840.1.101.3.4.2.4" },
  { 713, "secp224r1", "1.3.132.0.33" },
  { 714, "secp256k1", "1.3.132.0.10" },
  { 715, "secp384r1", "1.3.132.0.34" },
  { 716, "secp521r1", "1.3.132.0.35" },
  { 793, "ecdsa-with-SHA224", "1.2.840.10045.4.3.1" },
  { 794, "ecdsa-with-SHA256", "1.2.840.10045.4.3.2" },
  { 795, "ecdsa-with-SHA384", "1.2.840.10045.4.3.3" },
  { 796, "ecdsa-with-SHA512", "1.2.840.10045.4.3.4" },
  { 912, "RSASSA-PSS", "1.2.840.113549.1.1.10" },
  { 927, "brainpoolP256r1", "1.3.36.3.3.2.8.1.1.7" },
  { 931, "brainpoolP384r1", "1.3.36.3.3.2.8.1.1.11" },
  { 933, "brainpoolP512r1", "1.3.36.3.3.2.8.1.1.13" },
  { 1087, "ED25519", "1.3.101.112" },
};
#define NOIDS LO_ARRAY(OIDS)
static ASN1_OBJECT g_obj[NOIDS];
static int g_obj_ready;
static pthread_mutex_t g_obj_lock = PTHREAD_MUTEX_INITIALIZER;

static int dotted_to_der(const char *s, unsigned char *out, size_t cap, size_t *len)
{
  unsigned long long arcs[40];
  int n = 0;
  if (!*s) return 0;
  while (*s) {
    if (*s < '0' || *s > '9' || n >= 40) return 0;
    unsigned long long v = 0;
    while (*s >= '0' && *s <= '9') {
      if (v > (~0ULL - 9) / 10) return 0;
      v = v * 10 + (unsigned)(*s++ - '0');
    }
    arcs[n++] = v;
    if (*s == '.') {
      if (!*++s) return 0;
    } else if (*s) {
      return 0;
    }
  }
  if (n < 2 || arcs[0] > 2 || (arcs[0] < 2 && arcs[1] > 39)) return 0;
  size_t o = 0;
  for (int i = 0; i < n; ++i) {
    unsigned long long v = i == 0 ? arcs[0] * 40 + arcs[1] : arcs[i];
    if (i == 1) continue;
    unsigned char tmp[10];
    int k = 0;
    do {
      tmp[k++] = (unsigned char)(v & 0x7f);
      v >>= 7;
    } while (v);
    if (o + (size_t)k > cap) return 0;
    while (k--) out[o++] = (unsigned char)(tmp[k] | (k ? 0x80 : 0));
  }
  *len = o;
  return 1;
}
static void objs_init(void)
{
  pthread_mutex_lock(&g_obj_lock);
  if (!g_obj_ready) {
    for (size_t i = 0; i < NOIDS; ++i) {
      unsigned char der[24];
      size_t n = 0;
      if (!dotted_to_der(OIDS[i].dotted, der, sizeof der, &n)) continue;
      g_obj[i].nid = OIDS[i].nid;
      g_obj[i].sn = g_obj[i].ln = OIDS[i].sn;
      g_obj[i].data = malloc(n);
      if (g_obj[i].data) memcpy(g_obj[i].data, der, n);
      g_obj[i].length = (int)n;
      g_obj[i].is_static = 1;
    }
    g_obj_ready = 1;
  }
  pthread_mutex_unlock(&g_obj_lock);
}
static ASN1_OBJECT *known_by_nid(int nid)
{
  objs_init();
  for (size_t i = 0; i < NOIDS; ++i)
    if (OIDS[i].nid == nid) return &g_obj[i];
  return NULL;
}
static ASN1_OBJECT *known_by_der(const unsigned char *c, size_t n)
{
  objs_init();
  for (size_t i = 0; i < NOIDS; ++i)
    if ((size_t)g_obj[i].length == n && !memcmp(g_obj[i].data, c, n)) return &g_obj[i];
  return NULL;
}
ASN1_OBJECT *OBJ_nid2obj(int nid) { return known_by_nid(nid); }
const char *OBJ_nid2sn(int nid)
{
  ASN1_OBJECT *o = known_by_nid(nid);
  return o ? o->sn : NULL;
}
int OBJ_length(const ASN1_OBJECT *o) { return o ? o->length : 0; }
const unsigned char *OBJ_get0_data(const ASN1_OBJECT *o) { return o ? o->data : NULL; }
void ASN1_OBJECT_free(ASN1_OBJECT *o)
{
  if (!o || o->is_static) return;
  free(o->data);
  free(o);
}
ASN1_OBJECT *OBJ_dup(const ASN1_OBJECT *o)
{
  if (!o) return NULL;
  if (o->is_static) return (ASN1_OBJECT *)o;                 /* shared, free is a no-op */
  ASN1_OBJECT *d = calloc(1, sizeof *d);
  if (!d) return NULL;
  d->data = malloc((size_t)o->length + 1);
  if (!d->data) {
    free(d);
    return NULL;
  }
  memcpy(d->data, o->data, (size_t)o->length);
  d->length = o->length;
  d->nid = o->nid;
  d->sn = o->sn;
  d->ln = o->ln;
  return d;
}
ASN1_OBJECT *lo_obj_from_der(const unsigned char *c, size_t n)
{
  ASN1_OBJECT *k = known_by_der(c, n);
  if (k) return k;
  ASN1_OBJECT *o = calloc(1, sizeof *o);
  if (!o) return NULL;
  o->data = malloc(n + 1);
  if (!o->data) {
    free(o);
    return NULL;
  }
  memcpy(o->data, c, n);
  o->length = (int)n;
  return o;
}
int lo_obj_nid_from_der(const unsigned char *c, size_t n)
{
  ASN1_OBJECT *k = known_by_der(c, n);
  return k ? k->nid : NID_undef;
}
int OBJ_obj2nid(const ASN1_OBJECT *o)
{
  if (!o) return NID_undef;
  if (o->nid) return o->nid;
  return lo_obj_nid_from_der(o->data, (size_t)o->length);
}
int OBJ_cmp(const ASN1_OBJECT *a, const ASN1_OBJECT *b)
{
  if (a->length != b->length) return a->length - b->length;
  return memcmp(a->data, b->data, (size_t)a->length);
}
ASN1_OBJECT *OBJ_txt2obj(const char *s, int no_name)
{
  if (!s) return NULL;
  if (!no_name) {
    objs_init();
    for (size_t i = 0; i < NOIDS; ++i)
      if (!strcasecmp(OIDS[i].sn, s)) return &g_obj[i];
  }
  unsigned char der[64];
  size_t n;
  if (!dotted_to_der(s, der, sizeof der, &n)) return NULL;
  ASN1_OBJECT *k = known_by_der(der, n);
  if (k) return k;
  return lo_obj_from_der(der, n);
}
int OBJ_obj2txt(char *buf, int buflen, const ASN1_OBJECT *o, int no_name)
{
  char text[256];
  size_t k = 0;
  if (!o) return 0;
  if (!no_name) {
    ASN1_OBJECT *kn = known_by_der(o->data, (size_t)o->length);
    if (kn && kn->sn) {
      snprintf(text, sizeof text, "%s", kn->sn);
      goto out;
    }
  }
  {
    unsigned long long v = 0;
    int first = 1;
    for (int i = 0; i < o->length && k + 24 < sizeof text; ++i) {
      v = v << 7 | (o->data[i] & 0x7f);
      if (o->data[i] & 0x80) continue;
      if (first) {
        unsigned long long a = v >= 80 ? 2 : v / 40;
        k += (size_t)snprintf(text + k, sizeof text - k, "%llu.%llu", a, v - a * 40);
        first = 0;
      } else {
        k += (size_t)snprintf(text + k, sizeof text - k, ".%llu", v);
      }
      v = 0;
    }
    text[k] = 0;
  }
out:
  if (buf && buflen > 0) {
    strncpy(buf, text, (size_t)buflen - 1);
    buf[buflen - 1] = 0;
  }
  return (int)strlen(text);
}
void lo_put_oid(struct lo_buf *b, const ASN1_OBJECT *o) { lo_buf_tlv(b, 0x06, o->data, (size_t)o->length); }

/* ---- character strings --------------------------------------------------- */
static int utf8_put(unsigned long c, unsigned char *o)
{
  if (c < 0x80) { o[0] = (unsigned char)c; return 1; }
  if (c < 0x800) { o[0] = (unsigned char)(0xc0 | c >> 6); o[1] = (unsigned char)(0x80 | (c & 0x3f)); return 2; }
  if (c < 0x10000) {
    o[0] = (unsigned char)(0xe0 | c >> 12);
    o[1] = (unsigned char)(0x80 | ((c >> 6) & 0x3f));
    o[2] = (unsigned char)(0x80 | (c & 0x3f));
    return 3;
  }
  o[0] = (unsigned char)(0xf0 | c >> 18);
  o[1] = (unsigned char)(0x80 | ((c >> 12) & 0x3f));
  o[2] = (unsigned char)(0x80 | ((c >> 6) & 0x3f));
  o[3] = (unsigned char)(0x80 | (c & 0x3f));
  return 4;
}
/* strict decode: rejects overlong forms, surrogates and values above U+10FFFF */
static int utf8_get(const unsigned char *p, size_t n, unsigned long *c)
{
  if (!n) return -1;
  unsigned char b = p[0];
  if (b < 0x80) { *c = b; return 1; }
  int len = b >= 0xf0 ? 4 : b >= 0xe0 ? 3 : b >= 0xc0 ? 2 : 0;
  if (!len || b >= 0xf8 || (size_t)len > n) return -1;
  unsigned long v = b & (0x3f >> (len - 1));
  for (int i = 1; i < len; ++i) {
    if ((p[i] & 0xc0) != 0x80) return -1;
    v = v << 6 | (p[i] & 0x3f);
  }
  if ((len == 2 && v < 0x80) || (len == 3 && v < 0x800) || (len == 4 && v < 0x10000) || v > 0x10ffff ||
      (v >= 0xd800 && v < 0xe000))
    return -1;
  *c = v;
  return len;
}
static int string_width(int tag)
{
  switch (tag) {
  case V_ASN1_UTF8STRING: return 0;
  case V_ASN1_NUMERICSTRING: case V_ASN1_PRINTABLESTRING: case V_ASN1_T61STRING: case V_ASN1_IA5STRING:
  case V_ASN1_VISIBLESTRING: return 1;
  case V_ASN1_BMPSTRING: return 2;
  case V_ASN1_UNIVERSALSTRING: return 4;
  default: return -1;
  }
}
/* next code point of a string of the given width; <0 on malformed input */
static int next_char(const unsigned char *p, size_t n, int width, unsigned long *c)
{
  switch (width) {
  case 0: return utf8_get(p, n, c);
  case 1: if (!n) return -1; *c = p[0]; return 1;
  case 2: if (n < 2) return -1; *c = (unsigned long)p[0] << 8 | p[1]; return 2;
  default:
    if (n < 4) return -1;
    *c = (unsigned long)p[0] << 24 | (unsigned long)p[1] << 16 | (unsigned long)p[2] << 8 | p[3];
    return *c > 0x10ffff ? -1 : 4;
  }
}
static int printable_char(unsigned long c)
{
  return c < 128 && (isalnum((int)c) || strchr(" '()+,-./:=?", (int)c));
}
int ASN1_mbstring_copy(ASN1_STRING **out, const unsigned char *in, int len, int inform, unsigned long mask)
{
  int width = inform == MBSTRING_UTF8 ? 0 : inform == MBSTRING_ASC ? 1 : inform == MBSTRING_BMP ? 2 : 4;
  if (len < 0) len = (int)strlen((const char *)in);
  if (inform != MBSTRING_UTF8 && inform != MBSTRING_ASC && inform != MBSTRING_BMP && inform != MBSTRING_UNIV)
    return -1;
  if (width == 2 && (len & 1)) return -1;
  if (width == 4 && (len & 3)) return -1;
  size_t i = 0, count = 0;
  unsigned long maxc = 0;
  int printable = 1, ia5 = 1;
  while (i < (size_t)len) {
    unsigned long c;
    int k = next_char(in + i, (size_t)len - i, width, &c);
    if (k < 0 || (c >= 0xd800 && c < 0xe000) || c > 0x10ffff) return -1;
    i += (size_t)k;
    ++count;
    if (c > maxc) maxc = c;
    if (!printable_char(c)) printable = 0;
    if (c > 127) ia5 = 0;
  }
  (void)count;
  int type;
  if ((mask & B_ASN1_PRINTABLESTRING) && printable) type = V_ASN1_PRINTABLESTRING;
  else if ((mask & B_ASN1_IA5STRING) && ia5) type = V_ASN1_IA5STRING;
  else if ((mask & B_ASN1_T61STRING) && maxc < 256) type = V_ASN1_T61STRING;
  else if ((mask & B_ASN1_BMPSTRING) && maxc < 0x10000) type = V_ASN1_BMPSTRING;
  else if (mask & B_ASN1_UNIVERSALSTRING) type = V_ASN1_UNIVERSALSTRING;
  else if (mask & B_ASN1_UTF8STRING) type = V_ASN1_UTF8STRING;
  else return -1;
  if (out) {
    struct lo_buf b = { 0 };
    for (i = 0; i < (size_t)len;) {
      unsigned long c;
      int k = next_char(in + i, (size_t)len - i, width, &c);
      i += (size_t)k;
      unsigned char u[4];
      if (type == V_ASN1_UTF8STRING) {
        lo_buf_put(&b, u, (size_t)utf8_put(c, u));
      } else if (type == V_ASN1_BMPSTRING) {
        u[0] = (unsigned char)(c >> 8), u[1] = (unsigned char)c;
        lo_buf_put(&b, u, 2);
      } else if (type == V_ASN1_UNIVERSALSTRING) {
        u[0] = (unsigned char)(c >> 24), u[1] = (unsigned char)(c >> 16), u[2] = (unsigned char)(c >> 8), u[3] = (unsigned char)c;
        lo_buf_put(&b, u, 4);
      } else {
        u[0] = (unsigned char)c;
        lo_buf_put(&b, u, 1);
      }
    }
    ASN1_STRING *s = b.err ? NULL : lo_asn1_string_new_data(type, b.p, b.n);
    lo_buf_free(&b);
    if (!s) return -1;
    if (*out) {
      ASN1_STRING_free(*out);
    }
    *out = s;
  }
  return type;
}

/* ---- ASN1_TYPE ---------------------------------------------------------------- */
ASN1_TYPE *d2i_ASN1_TYPE(ASN1_TYPE **a, const unsigned char **pp, long len)
{
  struct lo_der r = { *pp, *pp + len }, body;
  int tag;
  if (len <= 0 || !lo_der_next(&r, &tag, &body)) return NULL;
  ASN1_TYPE *t = calloc(1, sizeof *t);
  if (!t) return NULL;
  int universal = (tag & 0xc0) == 0, cls = tag & 0x1f;
  if (universal && !(tag & 0x20) && cls != 0x1f) {
    t->type = cls;
    if (cls == V_ASN1_BOOLEAN) {
      t->value.boolean = body.p < body.end && body.p[0] != 0;
    } else if (cls == V_ASN1_NULL) {
      /* nothing */
    } else if (cls == V_ASN1_OBJECT) {
      t->value.object = lo_obj_from_der(body.p, (size_t)(body.end - body.p));
    } else {
      size_t n = (size_t)(body.end - body.p);
      const unsigned char *d = body.p;
      if (cls == V_ASN1_BIT_STRING && n) { ++d; --n; }
      t->value.asn1_string = lo_asn1_string_new_data(cls, d, n);
      if (cls == V_ASN1_INTEGER && t->value.asn1_string && n) lo_asn1_integer_set_bytes(t->value.asn1_string, body.p, n);
      if (!t->value.asn1_string) {
        free(t);
        return NULL;
      }
    }
  } else {                                           /* SEQUENCE, SET, tagged: kept in encoded form */
    t->type = universal && cls == V_ASN1_SET ? V_ASN1_SET : universal && cls == V_ASN1_SEQUENCE ? V_ASN1_SEQUENCE : -2;
    t->value.sequence = lo_asn1_string_new_data(t->type, *pp, (size_t)(r.p - *pp));
    if (!t->value.sequence) {
      free(t);
      return NULL;
    }
  }
  *pp = r.p;
  if (a) {
    ASN1_TYPE_free(*a);
    *a = t;
  }
  return t;
}
void ASN1_TYPE_free(ASN1_TYPE *t)
{
  if (!t) return;
  if (t->type == V_ASN1_OBJECT) ASN1_OBJECT_free(t->value.object);
  else if (t->type != V_ASN1_BOOLEAN && t->type != V_ASN1_NULL) ASN1_STRING_free(t->value.asn1_string);
  free(t);
}

/* ---- X509_NAME ------------------------------------------------------------ */
X509_NAME *X509_NAME_new(void) { return calloc(1, sizeof(X509_NAME)); }
void X509_NAME_ENTRY_free(X509_NAME_ENTRY *e)
{
  if (!e) return;
  ASN1_OBJECT_free(e->obj);
  ASN1_STRING_free(e->value);
  free(e);
}
static void name_stale(X509_NAME *n)
{
  free(n->der);
  free(n->canon);
  n->der = n->canon = NULL;
  n->derlen = n->canonlen = 0;
}
void X509_NAME_free(X509_NAME *n)
{
  if (!n) return;
  for (int i = 0; i < n->n; ++i) X509_NAME_ENTRY_free(n->e[i]);
  free(n->e);
  name_stale(n);
  free(n);
}
static X509_NAME_ENTRY *entry_copy(const X509_NAME_ENTRY *s)
{
  X509_NAME_ENTRY *e = calloc(1, sizeof *e);
  if (!e) return NULL;
  e->obj = OBJ_dup(s->obj);
  e->value = ASN1_STRING_dup(s->value);
  e->set = s->set;
  if (!e->obj || !e->value) {
    X509_NAME_ENTRY_free(e);
    return NULL;
  }
  return e;
}
X509_NAME_ENTRY *X509_NAME_ENTRY_create_by_OBJ(X509_NAME_ENTRY **ne, const ASN1_OBJECT *obj, int type,
                                               const unsigned char *bytes, int len)
{
  if (!obj || (!bytes && len)) return NULL;
  if (len < 0) len = (int)strlen((const char *)bytes);
  X509_NAME_ENTRY *e = calloc(1, sizeof *e);
  if (!e) return NULL;
  e->obj = OBJ_dup(obj);
  if (type & MBSTRING_FLAG) {
    int nid = OBJ_obj2nid(obj);
    unsigned long mask = B_ASN1_UTF8STRING;
    long minsize = 1, maxsize = -1;
    switch (nid) {
    case NID_countryName: mask = B_ASN1_PRINTABLESTRING; minsize = maxsize = 2; break;
    case 105: case 174: mask = B_ASN1_PRINTABLESTRING; maxsize = 64; break;           /* serialNumber, dnQualifier */
    case NID_pkcs9_emailAddress: mask = B_ASN1_IA5STRING; maxsize = 128; break;
    case NID_domainComponent: mask = B_ASN1_IA5STRING; break;
    case NID_commonName: case NID_organizationName: case NID_organizationalUnitName: maxsize = 64; break;
    case NID_localityName: case NID_stateOrProvinceName: maxsize = 128; break;
    default: break;
    }
    ASN1_STRING *v = NULL;
    int t = ASN1_mbstring_copy(&v, bytes, len, type, mask);
    if (t < 0) {
      ASN1_STRING_free(v);
      X509_NAME_ENTRY_free(e);
      return NULL;
    }
    /* sizes are in characters, which for the types chosen are the code points of the input */
    size_t chars = 0;
    int width = type == MBSTRING_UTF8 ? 0 : type == MBSTRING_ASC ? 1 : type == MBSTRING_BMP ? 2 : 4;
    for (int i = 0; i < len;) {
      unsigned long c;
      int k = next_char(bytes + i, (size_t)(len - i), width, &c);
      if (k < 0) break;
      i += k;
      ++chars;
    }
    if ((long)chars < minsize || (maxsize >= 0 && (long)chars > maxsize)) {
      ASN1_STRING_free(v);
      X509_NAME_ENTRY_free(e);
      return NULL;
    }
    e->value = v;
  } else {
    e->value = lo_asn1_string_new_data(type, bytes, (size_t)len);
  }
  if (!e->obj || !e->value) {
    X509_NAME_ENTRY_free(e);
    return NULL;
  }
  if (ne) {
    X509_NAME_ENTRY_free(*ne);
    *ne = e;
  }
  return e;
}
int X509_NAME_add_entry(X509_NAME *n, const X509_NAME_ENTRY *src, int loc, int set)
{
  if (!n || !src) return 0;
  if (loc < 0 || loc > n->n) loc = n->n;
  int newset;
  if (set == -1) newset = loc == 0 ? 0 : n->e[loc - 1]->set;
  else newset = loc == 0 ? 0 : loc >= n->n ? n->e[loc - 1]->set + 1 : n->e[loc]->set;
  X509_NAME_ENTRY *e = entry_copy(src);
  if (!e) return 0;
  e->set = newset;
  if (n->n == n->cap) {
    int cap = n->cap ? n->cap * 2 : 8;
    X509_NAME_ENTRY **p = realloc(n->e, (size_t)cap * sizeof *p);
    if (!p) {
      X509_NAME_ENTRY_free(e);
      return 0;
    }
    n->e = p;
    n->cap = cap;
  }
  memmove(n->e + loc + 1, n->e + loc, (size_t)(n->n - loc) * sizeof *n->e);
  n->e[loc] = e;
  ++n->n;
  if (set != -1 && loc < n->n - 1 && n->e[loc + 1]->set == newset)
    for (int i = loc + 1; i < n->n; ++i) n->e[i]->set++;
  name_stale(n);
  return 1;
}
int X509_NAME_add_entry_by_txt(X509_NAME *n, const char *field, int type, const unsigned char *bytes, int len,
                               int loc, int set)
{
  ASN1_OBJECT *o = OBJ_txt2obj(field, 0);
  if (!o) return 0;
  X509_NAME_ENTRY *e = X509_NAME_ENTRY_create_by_OBJ(NULL, o, type, bytes, len);
  ASN1_OBJECT_free(o);
  if (!e) return 0;
  int ok = X509_NAME_add_entry(n, e, loc, set);
  X509_NAME_ENTRY_free(e);
  return ok;
}
X509_NAME *X509_NAME_dup(const X509_NAME *s)
{
  X509_NAME *n = X509_NAME_new();
  if (!n) return NULL;
  for (int i = 0; i < s->n; ++i) {
    X509_NAME_ENTRY *e = entry_copy(s->e[i]);
    if (!e || (n->n == n->cap && !(n->e = realloc(n->e, (size_t)(n->cap = n->cap ? n->cap * 2 : 8) * sizeof *n->e)))) {
      X509_NAME_ENTRY_free(e);
      X509_NAME_free(n);
      return NULL;
    }
    n->e[n->n++] = e;
  }
  if (s->der) {
    n->der = malloc(s->derlen);
    if (n->der) {
      memcpy(n->der, s->der, s->derlen);
      n->derlen = s->derlen;
    }
  }
  return n;
}
static int cmp_buf(const void *a, const void *b)
{
  const struct lo_buf *x = a, *y = b;
  size_t n = x->n < y->n ? x->n : y->n;
  int c = memcmp(x->p, y->p, n);
  return c ? c : (x->n > y->n) - (x->n < y->n);
}
static void put_value(struct lo_buf *b, const ASN1_STRING *v)
{
  int tag = v->type & 0xff;
  if (v->type == V_ASN1_BIT_STRING) {
    struct lo_buf t = { 0 };
    unsigned char z = 0;
    lo_buf_put(&t, &z, 1);
    lo_buf_put(&t, v->data, (size_t)v->length);
    lo_buf_tlv(b, 0x03, t.p, t.n);
    lo_buf_free(&t);
  } else if (v->type == V_ASN1_INTEGER) {
    lo_put_integer(b, v);
  } else if (v->type == V_ASN1_SEQUENCE || v->type == V_ASN1_SET) {
    lo_buf_tlv(b, tag | 0x20, v->data, (size_t)v->length);
  } else {
    lo_buf_tlv(b, tag, v->data, (size_t)v->length);
  }
}
/* the RDN sets of a name; each RDN is DER set-of sorted.  When canon is set,
 * string values are folded (X509_NAME_hash) and the outer SEQUENCE is omitted. */
static int build(const X509_NAME *n, int canon, struct lo_buf *out);
static void canon_value(const ASN1_STRING *v, struct lo_buf *b)
{
  int w = string_width(v->type);
  if (w < 0 || v->type == V_ASN1_NUMERICSTRING) {
    put_value(b, v);
    return;
  }
  struct lo_buf u = { 0 };
  for (size_t i = 0; i < (size_t)v->length;) {
    unsigned long c;
    int k = next_char(v->data + i, (size_t)v->length - i, w, &c);
    if (k < 0) break;
    i += (size_t)k;
    unsigned char t[4];
    lo_buf_put(&u, t, (size_t)utf8_put(c, t));
  }
  size_t s = 0, e = u.n;
  while (s < e && isspace(u.p[s])) ++s;
  while (e > s && isspace(u.p[e - 1])) --e;
  struct lo_buf o = { 0 };
  for (size_t i = s; i < e;) {
    if (isspace(u.p[i])) {
      unsigned char sp = ' ';
      lo_buf_put(&o, &sp, 1);
      while (i < e && isspace(u.p[i])) ++i;
    } else {
      unsigned char ch = u.p[i] < 128 ? (unsigned char)tolower(u.p[i]) : u.p[i];
      lo_buf_put(&o, &ch, 1);
      ++i;
    }
  }
  lo_buf_tlv(b, 0x0c, o.p, o.n);
  lo_buf_free(&o);
  lo_buf_free(&u);
}
static int build(const X509_NAME *n, int canon, struct lo_buf *out)
{
  struct lo_buf all = { 0 };
  for (int i = 0; i < n->n;) {
    int j = i, set = n->e[i]->set;
    while (j < n->n && n->e[j]->set == set) ++j;
    int cnt = j - i;
    struct lo_buf *atv = calloc((size_t)cnt, sizeof *atv);
    if (!atv) {
      lo_buf_free(&all);
      return 0;
    }
    for (int k = 0; k < cnt; ++k) {
      struct lo_buf in = { 0 };
      lo_put_oid(&in, n->e[i + k]->obj);
      if (canon) canon_value(n->e[i + k]->value, &in);
      else put_value(&in, n->e[i + k]->value);
      lo_buf_seq(&atv[k], 0x30, &in);
    }
    if (cnt > 1) qsort(atv, (size_t)cnt, sizeof *atv, cmp_buf);
    struct lo_buf rdn = { 0 };
    for (int k = 0; k < cnt; ++k) {
      lo_buf_put(&rdn, atv[k].p, atv[k].n);
      lo_buf_free(&atv[k]);
    }
    free(atv);
    lo_buf_seq(&all, 0x31, &rdn);
    i = j;
  }
  if (all.err) {
    lo_buf_free(&all);
    return 0;
  }
  if (canon) {
    *out = all;
  } else {
    lo_buf_seq(out, 0x30, &all);
  }
  return !out->err;
}
int lo_name_der(X509_NAME *n, const unsigned char **der, size_t *len)
{
  if (!n->der) {
    struct lo_buf b = { 0 };
    if (!build(n, 0, &b)) {
      lo_buf_free(&b);
      return 0;
    }
    n->der = b.p;
    n->derlen = b.n;
  }
  *der = n->der;
  *len = n->derlen;
  return 1;
}
void lo_put_name(struct lo_buf *b, X509_NAME *n)
{
  const unsigned char *d;
  size_t l;
  if (!lo_name_der(n, &d, &l)) {
    b->err = 1;
    return;
  }
  lo_buf_put(b, d, l);
}
int i2d_X509_NAME(const X509_NAME *cn, unsigned char **pp)
{
  X509_NAME *n = (X509_NAME *)cn;
  const unsigned char *d;
  size_t l;
  if (!n || !lo_name_der(n, &d, &l)) return -1;
  if (pp) {
    if (*pp) {
      memcpy(*pp, d, l);
      *pp += l;
    } else {
      *pp = malloc(l);
      if (!*pp) return -1;
      memcpy(*pp, d, l);
    }
  }
  return (int)l;
}
X509_NAME *d2i_X509_NAME(X509_NAME **a, const unsigned char **pp, long len)
{
  struct lo_der r = { *pp, *pp + len }, seq, rdn, atv;
  const unsigned char *start = *pp;
  if (len <= 0 || !lo_der_expect(&r, 0x30, &seq)) return NULL;
  size_t total = (size_t)(r.p - start);
  X509_NAME *n = X509_NAME_new();
  if (!n) return NULL;
  int set = 0;
  while (seq.p < seq.end) {
    if (!lo_der_expect(&seq, 0x31, &rdn) || rdn.p == rdn.end) goto bad;
    while (rdn.p < rdn.end) {
      struct lo_der oid, val;
      int vt;
      if (!lo_der_expect(&rdn, 0x30, &atv) || !lo_der_expect(&atv, 0x06, &oid) || !lo_der_next(&atv, &vt, &val) ||
          atv.p != atv.end)
        goto bad;
      X509_NAME_ENTRY *e = calloc(1, sizeof *e);
      if (!e) goto bad;
      e->obj = lo_obj_from_der(oid.p, (size_t)(oid.end - oid.p));
      int cls = vt & 0x1f;
      if ((vt & 0xc0) || cls == 0x1f) cls = -2;
      e->value = lo_asn1_string_new_data(cls, val.p, (size_t)(val.end - val.p));
      if (e->value && cls == V_ASN1_BIT_STRING && val.end > val.p) {
        free(e->value->data);
        e->value->data = NULL;
        ASN1_STRING_set(e->value, val.p + 1, (int)(val.end - val.p - 1));
      }
      if (e->value && cls == V_ASN1_INTEGER && val.end > val.p) lo_asn1_integer_set_bytes(e->value, val.p, (size_t)(val.end - val.p));
      e->set = set;
      if (!e->obj || !e->value || (n->n == n->cap && !(n->e = realloc(n->e, (size_t)(n->cap = n->cap ? n->cap * 2 : 8) * sizeof *n->e)))) {
        X509_NAME_ENTRY_free(e);
        goto bad;
      }
      n->e[n->n++] = e;
    }
    ++set;
  }
  n->der = malloc(total);
  if (!n->der) goto bad;
  memcpy(n->der, start, total);
  n->derlen = total;
  *pp = r.p;
  if (a) {
    X509_NAME_free(*a);
    *a = n;
  }
  return n;
bad:
  X509_NAME_free(n);
  return NULL;
}
static int name_canon(X509_NAME *n)
{
  if (n->canon) return 1;
  const unsigned char *d;
  size_t l;
  if (!lo_name_der(n, &d, &l)) return 0;
  struct lo_buf b = { 0 };
  if (!build(n, 1, &b)) {
    lo_buf_free(&b);
    return 0;
  }
  n->canon = b.p ? b.p : malloc(1);
  n->canonlen = b.n;
  return n->canon != NULL;
}
int X509_NAME_cmp(const X509_NAME *ca, const X509_NAME *cb)
{
  X509_NAME *a = (X509_NAME *)ca, *b = (X509_NAME *)cb;
  if (!name_canon(a) || !name_canon(b)) return -2;
  if (a->canonlen != b->canonlen) return a->canonlen < b->canonlen ? -1 : 1;
  if (!a->canonlen) return 0;
  return memcmp(a->canon, b->canon, a->canonlen);
}
unsigned long X509_NAME_hash(X509_NAME *n)
{
  unsigned char md[20];
  if (!name_canon(n) || !lo_md_oneshot(EVP_sha1(), n->canon, n->canonlen, md)) return 0;
  return ((unsigned long)md[0] | (unsigned long)md[1] << 8 | (unsigned long)md[2] << 16 | (unsigned long)md[3] << 24) &
         0xffffffffUL;
}

/* ---- X509_NAME_print_ex (the RFC 2253 family of flags) ------------------------ */
static int hexdig(struct lo_buf *b, const unsigned char *d, size_t n)
{
  static const char H[] = "0123456789ABCDEF";
  for (size_t i = 0; i < n; ++i) {
    unsigned char t[2] = { (unsigned char)H[d[i] >> 4], (unsigned char)H[d[i] & 15] };
    lo_buf_put(b, t, 2);
  }
  return (int)(2 * n);
}
static void esc_byte(struct lo_buf *b, unsigned char c, unsigned long flags, int first, int last)
{
  int bs = 0, hex = 0;
  if (c > 0x7f) {
    hex = (flags & ASN1_STRFLGS_ESC_MSB) != 0;
  } else {
    if ((flags & ASN1_STRFLGS_ESC_2253) && c && strchr("\\,+\"<>;", c)) bs = 1;
    if ((flags & ASN1_STRFLGS_ESC_2253) && ((c == ' ' && (first || last)) || (c == '#' && first))) bs = 1;
    if ((flags & ASN1_STRFLGS_ESC_CTRL) && (c < 0x20 || c == 0x7f)) hex = 1;
  }
  if (bs) {
    unsigned char t[2] = { '\\', c };
    lo_buf_put(b, t, 2);
  } else if (hex) {
    unsigned char t = '\\';
    lo_buf_put(b, &t, 1);
    hexdig(b, &c, 1);
  } else {
    lo_buf_put(b, &c, 1);
  }
}
static int print_value(struct lo_buf *b, const ASN1_STRING *v, unsigned long flags)
{
  int w = string_width(v->type);
  if (w < 0) {                                                 /* not a character string: dump it */
    if (!(flags & ASN1_STRFLGS_DUMP_UNKNOWN)) w = 1;
    else {
      unsigned char hash = '#';
      lo_buf_put(b, &hash, 1);
      struct lo_buf t = { 0 };
      if (flags & ASN1_STRFLGS_DUMP_DER) put_value(&t, v);
      else lo_buf_put(&t, v->data, (size_t)v->length);
      hexdig(b, t.p, t.n);
      lo_buf_free(&t);
      return 1;
    }
  }
  size_t i = 0, n = (size_t)v->length;
  while (i < n) {
    unsigned long c;
    int k = next_char(v->data + i, n - i, w, &c);
    if (k < 0) return 0;
    i += (size_t)k;
    unsigned char u[4];
    int ul = utf8_put(c, u);
    for (int j = 0; j < ul; ++j) esc_byte(b, u[j], flags, i == (size_t)k && j == 0, i == n && j == ul - 1);
  }
  return 1;
}
int X509_NAME_print_ex(BIO *out, const X509_NAME *n, int indent, unsigned long flags)
{
  (void)indent;
  struct lo_buf b = { 0 };
  int prev = -1;
  for (int i = 0; i < n->n; ++i) {
    const X509_NAME_ENTRY *e = n->e[(flags & XN_FLAG_DN_REV) ? n->n - 1 - i : i];
    if (prev != -1) lo_buf_put(&b, prev == e->set ? "+" : ",", 1);
    char name[128];
    OBJ_obj2txt(name, sizeof name, e->obj, 0);
    lo_buf_put(&b, name, strlen(name));
    lo_buf_put(&b, "=", 1);
    if (!print_value(&b, e->value, flags)) {
      lo_buf_free(&b);
      return -1;
    }
    prev = e->set;
  }
  int r = b.err ? -1 : (int)b.n;
  if (r > 0 && BIO_write(out, b.p, r) != r) r = -1;
  lo_buf_free(&b);
  return r;
}
