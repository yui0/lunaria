/* luna_ossl: errors, random, BIGNUM, digests, HMAC, KDFs.  SPDX-License-Identifier: Apache-2.0 */
#include "lo_internal.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>

#if defined(_WIN32)
#include <windows.h>
#include <bcrypt.h>
#elif defined(__linux__) || defined(__APPLE__)
#include <sys/random.h>
#include <unistd.h>
#else
#include <unistd.h>
#endif

/* ---- memory ------------------------------------------------------------- */
void OPENSSL_free(void *p) { free(p); }
void OPENSSL_cleanse(void *p, size_t n)
{
  if (p && n) mbedtls_platform_zeroize(p, n);
}
void OPENSSL_clear_free(void *p, size_t n)
{
  if (!p) return;
  OPENSSL_cleanse(p, n);
  free(p);
}

/* ---- errors --------------------------------------------------------------
 * A per-thread queue of codes: (lib << 24) | reason.  Reasons are Mbed TLS
 * error numbers (positive) or the small numbers below. */
#define ERRQ 16
static _Thread_local struct { unsigned long q[ERRQ]; int head, count; } g_err;

void luna_ossl_err(int lib, int reason)
{
  unsigned long code = ((unsigned long)lib << 24) | ((unsigned long)reason & 0xffffff);
  if (g_err.count == ERRQ) {
    g_err.head = (g_err.head + 1) % ERRQ;
    g_err.count--;
  }
  g_err.q[(g_err.head + g_err.count++) % ERRQ] = code;
}
void luna_ossl_err_mbed(int lib, int mbed_code)
{
  luna_ossl_err(lib, mbed_code < 0 ? -mbed_code : mbed_code);
}
void ERR_clear_error(void) { g_err.head = g_err.count = 0; }
unsigned long ERR_get_error(void)
{
  if (!g_err.count) return 0;
  unsigned long e = g_err.q[g_err.head];
  g_err.head = (g_err.head + 1) % ERRQ;
  g_err.count--;
  return e;
}
unsigned long ERR_peek_last_error(void)
{
  return g_err.count ? g_err.q[(g_err.head + g_err.count - 1) % ERRQ] : 0;
}
void ERR_error_string_n(unsigned long e, char *buf, size_t len)
{
  if (!buf || !len) return;
  int lib = ERR_GET_LIB(e), reason = ERR_GET_REASON(e);
  const char *where = lib == ERR_LIB_SSL ? "SSL" : lib == ERR_LIB_X509 ? "X509" : "crypto";
  if (!e) {
    snprintf(buf, len, "no error");
    return;
  }
  if (lib == ERR_LIB_SSL && reason == LO_R_CERT_VERIFY_FAILED) {
    snprintf(buf, len, "error:%s:certificate verify failed", where);
    return;
  }
  if (lib == ERR_LIB_X509 && reason == X509_R_CERT_ALREADY_IN_HASH_TABLE) {
    snprintf(buf, len, "error:%s:cert already in hash table", where);
    return;
  }
  char text[160] = "";
  mbedtls_strerror(-reason, text, sizeof text);
  snprintf(buf, len, "error:%s:%s", where, text[0] ? text : "unknown error");
}
char *ERR_error_string(unsigned long e, char *buf)
{
  static _Thread_local char tmp[200];
  if (!buf) buf = tmp;
  ERR_error_string_n(e, buf, sizeof tmp);
  return buf;
}

/* ---- random ------------------------------------------------------------- */
int luna_ossl_rng(void *ctx, unsigned char *out, size_t n)
{
  (void)ctx;
  size_t done = 0;
#if defined(_WIN32)
  while (done < n) {
    ULONG chunk = (ULONG)(n - done > 0x10000 ? 0x10000 : n - done);
    if (BCryptGenRandom(NULL, out + done, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return -1;
    done += chunk;
  }
#else
  while (done < n) {
    size_t chunk = n - done > 256 ? 256 : n - done;
#if defined(__linux__)
    ssize_t r = getrandom(out + done, chunk, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      r = -1;
    }
    if (r > 0) {
      done += (size_t)r;
      continue;
    }
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    if (getentropy(out + done, chunk) == 0) {
      done += chunk;
      continue;
    }
#endif
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f) return -1;
    size_t got = fread(out + done, 1, n - done, f);
    fclose(f);
    if (!got) return -1;
    done += got;
  }
#endif
  return 0;
}
int RAND_bytes(unsigned char *buf, int n)
{
  return n >= 0 && luna_ossl_rng(NULL, buf, (size_t)n) == 0 ? 1 : 0;
}
void RAND_seed(const void *buf, int n) { (void)buf; (void)n; }

/* ---- BIGNUM ------------------------------------------------------------- */
#define M(a) (&(a)->m)
#define CM(a) (&(a)->m)

BIGNUM *BN_new(void)
{
  BIGNUM *b = malloc(sizeof *b);
  if (b) mbedtls_mpi_init(&b->m);
  return b;
}
void BN_free(BIGNUM *a)
{
  if (!a) return;
  mbedtls_mpi_free(&a->m);
  free(a);
}
void BN_clear_free(BIGNUM *a) { BN_free(a); }  /* mbedtls_mpi_free zeroizes */
BIGNUM *BN_copy(BIGNUM *to, const BIGNUM *from)
{
  return to && from && mbedtls_mpi_copy(M(to), CM(from)) == 0 ? to : NULL;
}
BIGNUM *BN_dup(const BIGNUM *a)
{
  BIGNUM *b = a ? BN_new() : NULL;
  if (b && mbedtls_mpi_copy(M(b), CM(a)) != 0) {
    BN_free(b);
    b = NULL;
  }
  return b;
}
const BIGNUM *BN_value_one(void)
{
  static BIGNUM one;
  static int ready;
  if (!ready) {
    mbedtls_mpi_init(&one.m);
    mbedtls_mpi_lset(&one.m, 1);
    ready = 1;
  }
  return &one;
}
static void bn_fixzero(BIGNUM *a)
{
  if (mbedtls_mpi_cmp_int(M(a), 0) == 0) a->m.MBEDTLS_PRIVATE(s) = 1;
}
void BN_zero(BIGNUM *a) { mbedtls_mpi_lset(M(a), 0); }
int BN_is_zero(const BIGNUM *a) { return mbedtls_mpi_cmp_int(CM(a), 0) == 0; }
int BN_is_one(const BIGNUM *a) { return mbedtls_mpi_cmp_int(CM(a), 1) == 0; }
int BN_is_negative(const BIGNUM *a)
{
  return a->m.MBEDTLS_PRIVATE(s) < 0 && !BN_is_zero(a);
}
void BN_set_negative(BIGNUM *a, int neg)
{
  a->m.MBEDTLS_PRIVATE(s) = neg && !BN_is_zero(a) ? -1 : 1;
}
int BN_is_odd(const BIGNUM *a) { return mbedtls_mpi_get_bit(CM(a), 0) == 1; }
int BN_num_bits(const BIGNUM *a) { return (int)mbedtls_mpi_bitlen(CM(a)); }
int BN_num_bytes(const BIGNUM *a) { return (int)mbedtls_mpi_size(CM(a)); }
int BN_is_bit_set(const BIGNUM *a, int n)
{
  return n >= 0 && mbedtls_mpi_get_bit(CM(a), (size_t)n) == 1;
}
int BN_set_bit(BIGNUM *a, int n)
{
  return n >= 0 && mbedtls_mpi_set_bit(M(a), (size_t)n, 1) == 0;
}
int BN_mask_bits(BIGNUM *a, int n)
{
  if (n < 0) return 0;
  size_t bits = mbedtls_mpi_bitlen(CM(a));
  for (size_t i = (size_t)n; i < bits; ++i)
    if (mbedtls_mpi_set_bit(M(a), i, 0) != 0) return 0;
  bn_fixzero(a);
  return 1;
}
int BN_cmp(const BIGNUM *a, const BIGNUM *b)
{
  int c = mbedtls_mpi_cmp_mpi(CM(a), CM(b));
  return c < 0 ? -1 : c > 0 ? 1 : 0;
}
int BN_ucmp(const BIGNUM *a, const BIGNUM *b)
{
  int c = mbedtls_mpi_cmp_abs(CM(a), CM(b));
  return c < 0 ? -1 : c > 0 ? 1 : 0;
}

/* Word values may use the whole 64 bits; go through bytes when they do. */
static int bn_from_u64(BIGNUM *a, BN_ULONG w)
{
  unsigned char b[8];
  for (int i = 0; i < 8; ++i) b[i] = (unsigned char)(w >> (56 - 8 * i));
  return mbedtls_mpi_read_binary(M(a), b, 8) == 0;
}
int BN_set_word(BIGNUM *a, BN_ULONG w)
{
  if (w <= (BN_ULONG)INT64_MAX) return mbedtls_mpi_lset(M(a), (mbedtls_mpi_sint)w) == 0;
  return bn_from_u64(a, w);
}
BN_ULONG BN_get_word(const BIGNUM *a)
{
  if (mbedtls_mpi_size(CM(a)) > 8) return (BN_ULONG)-1;
  unsigned char b[8];
  if (mbedtls_mpi_write_binary(CM(a), b, 8) != 0) return (BN_ULONG)-1;
  BN_ULONG w = 0;
  for (int i = 0; i < 8; ++i) w = w << 8 | b[i];
  return w;
}
static int bn_word_bn(BN_ULONG w, BIGNUM *tmp) { return bn_from_u64(tmp, w); }
int BN_add_word(BIGNUM *a, BN_ULONG w)
{
  BIGNUM t;
  mbedtls_mpi_init(&t.m);
  int ok = bn_word_bn(w, &t) && mbedtls_mpi_add_mpi(M(a), CM(a), CM(&t)) == 0;
  mbedtls_mpi_free(&t.m);
  if (ok) bn_fixzero(a);
  return ok;
}
int BN_sub_word(BIGNUM *a, BN_ULONG w)
{
  BIGNUM t;
  mbedtls_mpi_init(&t.m);
  int ok = bn_word_bn(w, &t) && mbedtls_mpi_sub_mpi(M(a), CM(a), CM(&t)) == 0;
  mbedtls_mpi_free(&t.m);
  if (ok) bn_fixzero(a);
  return ok;
}
int BN_mul_word(BIGNUM *a, BN_ULONG w)
{
  BIGNUM t;
  mbedtls_mpi_init(&t.m);
  int ok = bn_word_bn(w, &t) && mbedtls_mpi_mul_mpi(M(a), CM(a), CM(&t)) == 0;
  mbedtls_mpi_free(&t.m);
  if (ok) bn_fixzero(a);
  return ok;
}
BN_ULONG BN_div_word(BIGNUM *a, BN_ULONG w)
{
  if (!w) return (BN_ULONG)-1;
  BIGNUM d, q, r;
  mbedtls_mpi_init(&d.m);
  mbedtls_mpi_init(&q.m);
  mbedtls_mpi_init(&r.m);
  BN_ULONG rem = (BN_ULONG)-1;
  if (bn_word_bn(w, &d) && mbedtls_mpi_div_mpi(M(&q), M(&r), CM(a), CM(&d)) == 0) {
    rem = BN_get_word(&r);
    mbedtls_mpi_copy(M(a), CM(&q));
    bn_fixzero(a);
  }
  mbedtls_mpi_free(&d.m);
  mbedtls_mpi_free(&q.m);
  mbedtls_mpi_free(&r.m);
  return rem;
}
BN_ULONG BN_mod_word(const BIGNUM *a, BN_ULONG w)
{
  BIGNUM *t = BN_dup(a);
  BN_ULONG r = t ? BN_div_word(t, w) : (BN_ULONG)-1;
  BN_free(t);
  return r;
}

BIGNUM *BN_bin2bn(const unsigned char *s, int len, BIGNUM *ret)
{
  BIGNUM *b = ret ? ret : BN_new();
  if (!b || len < 0 || mbedtls_mpi_read_binary(M(b), s, (size_t)len) != 0) {
    if (!ret) BN_free(b);
    return NULL;
  }
  return b;
}
int BN_bn2bin(const BIGNUM *a, unsigned char *to)
{
  size_t n = mbedtls_mpi_size(CM(a));
  return mbedtls_mpi_write_binary(CM(a), to, n) == 0 ? (int)n : -1;
}
int BN_bn2binpad(const BIGNUM *a, unsigned char *to, int tolen)
{
  if (tolen < 0 || mbedtls_mpi_size(CM(a)) > (size_t)tolen) return -1;
  return mbedtls_mpi_write_binary(CM(a), to, (size_t)tolen) == 0 ? tolen : -1;
}
int BN_dec2bn(BIGNUM **a, const char *str)
{
  if (!str || !*str) return 0;
  BIGNUM *b = *a ? *a : BN_new();
  if (!b) return 0;
  const char *digits = str + (*str == '-');
  size_t n = strspn(digits, "0123456789");            /* OpenSSL stops at the first non-digit */
  char *copy = n ? malloc(n + 2) : NULL;
  if (!copy) {
    if (!*a) BN_free(b);
    return 0;
  }
  snprintf(copy, n + 2, "%s%.*s", *str == '-' ? "-" : "", (int)n, digits);
  int rc = mbedtls_mpi_read_string(M(b), 10, copy);
  free(copy);
  if (rc != 0) {
    if (!*a) BN_free(b);
    return 0;
  }
  bn_fixzero(b);
  *a = b;
  return (int)(n + (*str == '-'));
}
char *BN_bn2dec(const BIGNUM *a)
{
  size_t need = 0;
  mbedtls_mpi_write_string(CM(a), 10, NULL, 0, &need);   /* sets need, returns BUFFER_TOO_SMALL */
  char *s = malloc(need + 2);
  if (!s) return NULL;
  if (mbedtls_mpi_write_string(CM(a), 10, s, need + 1, &need) != 0) {
    free(s);
    return NULL;
  }
  return s;
}

static int bn_ok(int r) { return r == 0; }
int BN_add(BIGNUM *r, const BIGNUM *a, const BIGNUM *b)
{
  int ok = bn_ok(mbedtls_mpi_add_mpi(M(r), CM(a), CM(b)));
  if (ok) bn_fixzero(r);
  return ok;
}
int BN_sub(BIGNUM *r, const BIGNUM *a, const BIGNUM *b)
{
  int ok = bn_ok(mbedtls_mpi_sub_mpi(M(r), CM(a), CM(b)));
  if (ok) bn_fixzero(r);
  return ok;
}
int BN_mul(BIGNUM *r, const BIGNUM *a, const BIGNUM *b, BN_CTX *ctx)
{
  (void)ctx;
  int ok = bn_ok(mbedtls_mpi_mul_mpi(M(r), CM(a), CM(b)));
  if (ok) bn_fixzero(r);
  return ok;
}
/* Truncating division, remainder takes the dividend's sign — as OpenSSL. */
int BN_div(BIGNUM *dv, BIGNUM *rem, const BIGNUM *a, const BIGNUM *d, BN_CTX *ctx)
{
  (void)ctx;
  if (BN_is_zero(d)) return 0;
  BIGNUM *q = dv ? BN_new() : NULL, *r = rem ? BN_new() : NULL;
  int ok = (!dv || q) && (!rem || r) &&
           bn_ok(mbedtls_mpi_div_mpi(q ? M(q) : NULL, r ? M(r) : NULL, CM(a), CM(d)));
  if (ok && dv) {
    mbedtls_mpi_copy(M(dv), CM(q));
    bn_fixzero(dv);
  }
  if (ok && rem) {
    mbedtls_mpi_copy(M(rem), CM(r));
    bn_fixzero(rem);
  }
  BN_free(q);
  BN_free(r);
  return ok;
}
int BN_mod(BIGNUM *rem, const BIGNUM *a, const BIGNUM *m, BN_CTX *ctx)
{
  return BN_div(NULL, rem, a, m, ctx);
}
int BN_nnmod(BIGNUM *r, const BIGNUM *a, const BIGNUM *m, BN_CTX *ctx)
{
  (void)ctx;
  if (BN_is_zero(m)) return 0;
  BIGNUM *t = BN_new();
  BIGNUM *mm = BN_dup(m);
  int ok = t && mm;
  if (ok) {
    BN_set_negative(mm, 0);
    ok = BN_div(NULL, t, a, mm, NULL);
  }
  if (ok && BN_is_negative(t)) ok = BN_add(t, t, mm);
  if (ok) ok = BN_copy(r, t) != NULL;
  BN_free(t);
  BN_free(mm);
  return ok;
}
int BN_exp(BIGNUM *r, const BIGNUM *a, const BIGNUM *p, BN_CTX *ctx)
{
  (void)ctx;
  if (BN_is_negative(p)) return 0;
  BIGNUM *res = BN_new(), *base = BN_dup(a);
  int ok = res && base && mbedtls_mpi_lset(M(res), 1) == 0;
  for (int i = BN_num_bits(p) - 1; ok && i >= 0; --i) {
    ok = BN_mul(res, res, res, NULL);
    if (ok && BN_is_bit_set(p, i)) ok = BN_mul(res, res, base, NULL);
  }
  if (ok) ok = BN_copy(r, res) != NULL;
  BN_free(res);
  BN_free(base);
  return ok;
}
int BN_mod_exp(BIGNUM *r, const BIGNUM *a, const BIGNUM *p, const BIGNUM *m, BN_CTX *ctx)
{
  (void)ctx;
  if (BN_is_zero(m) || BN_is_negative(m) || BN_is_negative(p)) return 0;
  BIGNUM *res = BN_new(), *base = BN_new();
  int ok = res && base && BN_nnmod(base, a, m, NULL);
  if (ok && BN_is_odd(m)) {
    mbedtls_mpi tm, tp;                  /* tight copies, see BN_check_prime */
    mbedtls_mpi_init(&tm);
    mbedtls_mpi_init(&tp);
    ok = mbedtls_mpi_copy(&tm, CM(m)) == 0 && mbedtls_mpi_copy(&tp, CM(p)) == 0 &&
         bn_ok(mbedtls_mpi_exp_mod(M(res), CM(base), &tp, &tm, NULL));
    mbedtls_mpi_free(&tm);
    mbedtls_mpi_free(&tp);
  } else if (ok) {                       /* Montgomery needs an odd modulus */
    ok = mbedtls_mpi_lset(M(res), 1) == 0 && BN_nnmod(res, res, m, NULL);
    for (int i = BN_num_bits(p) - 1; ok && i >= 0; --i) {
      ok = BN_mul(res, res, res, NULL) && BN_nnmod(res, res, m, NULL);
      if (ok && BN_is_bit_set(p, i)) ok = BN_mul(res, res, base, NULL) && BN_nnmod(res, res, m, NULL);
    }
  }
  if (ok) ok = BN_copy(r, res) != NULL;
  BN_free(res);
  BN_free(base);
  return ok;
}
BIGNUM *BN_mod_inverse(BIGNUM *r, const BIGNUM *a, const BIGNUM *n, BN_CTX *ctx)
{
  (void)ctx;
  if (BN_is_zero(n) || BN_is_negative(n)) return NULL;
  /* Extended Euclid on (a mod n, n). */
  BIGNUM *t0 = BN_new(), *t1 = BN_new(), *r0 = BN_new(), *r1 = BN_new();
  BIGNUM *q = BN_new(), *tmp = BN_new(), *prod = BN_new();
  BIGNUM *out = NULL;
  int ok = t0 && t1 && r0 && r1 && q && tmp && prod && BN_nnmod(r1, a, n, NULL) && BN_copy(r0, n) &&
           mbedtls_mpi_lset(M(t0), 0) == 0 && mbedtls_mpi_lset(M(t1), 1) == 0;
  while (ok && !BN_is_zero(r1)) {
    ok = BN_div(q, tmp, r0, r1, NULL);             /* tmp = r0 mod r1 */
    if (!ok) break;
    BN_copy(r0, r1);
    BN_copy(r1, tmp);
    ok = BN_mul(prod, q, t1, NULL) && BN_sub(tmp, t0, prod);
    BN_copy(t0, t1);
    BN_copy(t1, tmp);
  }
  if (ok && BN_is_one(r0)) {
    if (BN_is_negative(t0)) BN_add(t0, t0, n);
    out = r ? r : BN_new();
    if (out && !BN_copy(out, t0)) {
      if (!r) BN_free(out);
      out = NULL;
    }
  }
  BN_free(t0);
  BN_free(t1);
  BN_free(r0);
  BN_free(r1);
  BN_free(q);
  BN_free(tmp);
  BN_free(prod);
  return out;
}
int BN_gcd(BIGNUM *r, const BIGNUM *a, const BIGNUM *b, BN_CTX *ctx)
{
  (void)ctx;
  BIGNUM *x = BN_dup(a), *y = BN_dup(b);
  int ok = x && y;
  if (ok) {
    BN_set_negative(x, 0);
    BN_set_negative(y, 0);
  }
  while (ok && !BN_is_zero(y)) {
    BIGNUM *t = BN_new();
    ok = t && BN_div(NULL, t, x, y, NULL);
    if (ok) {
      BN_copy(x, y);
      BN_copy(y, t);
    }
    BN_free(t);
  }
  if (ok) ok = BN_copy(r, x) != NULL;
  BN_free(x);
  BN_free(y);
  return ok;
}
int BN_lshift(BIGNUM *r, const BIGNUM *a, int n)
{
  if (n < 0) return 0;
  if (r != a && mbedtls_mpi_copy(M(r), CM(a)) != 0) return 0;
  return bn_ok(mbedtls_mpi_shift_l(M(r), (size_t)n));
}
int BN_lshift1(BIGNUM *r, const BIGNUM *a) { return BN_lshift(r, a, 1); }
int BN_rshift(BIGNUM *r, const BIGNUM *a, int n)
{
  if (n < 0) return 0;
  if (r != a && mbedtls_mpi_copy(M(r), CM(a)) != 0) return 0;
  int neg = BN_is_negative(r);
  BN_set_negative(r, 0);
  int ok = bn_ok(mbedtls_mpi_shift_r(M(r), (size_t)n));
  if (ok) BN_set_negative(r, neg);
  return ok;
}
int BN_rshift1(BIGNUM *r, const BIGNUM *a) { return BN_rshift(r, a, 1); }
int BN_check_prime(const BIGNUM *p, BN_CTX *ctx, void *cb)
{
  (void)ctx;
  (void)cb;
  if (BN_is_negative(p) || BN_cmp(p, BN_value_one()) <= 0) return 0;
  /* Mbed TLS' primality test and Montgomery code want a tight limb count; a
   * BIGNUM that once held something larger keeps spare zero limbs. */
  mbedtls_mpi tight;
  mbedtls_mpi_init(&tight);
  int ok = mbedtls_mpi_copy(&tight, CM(p)) == 0 &&
           mbedtls_mpi_is_prime_ext(&tight, 64, luna_ossl_rng, NULL) == 0;
  mbedtls_mpi_free(&tight);
  return ok ? 1 : 0;
}
int BN_is_prime_ex(const BIGNUM *p, int checks, BN_CTX *ctx, void *cb)
{
  (void)checks;
  return BN_check_prime(p, ctx, cb);
}
BN_CTX *BN_CTX_new(void) { return calloc(1, sizeof(struct bn_ctx_st)); }
void BN_CTX_free(BN_CTX *c) { free(c); }

/* ---- stacks ------------------------------------------------------------- */
struct stack_st *luna_sk_new(void) { return calloc(1, sizeof(struct stack_st)); }
int luna_sk_push(struct stack_st *s, void *p)
{
  if (!s) return 0;
  if (s->n == s->cap) {
    int cap = s->cap ? s->cap * 2 : 4;
    void **d = realloc(s->d, (size_t)cap * sizeof *d);
    if (!d) return 0;
    s->d = d;
    s->cap = cap;
  }
  s->d[s->n++] = p;
  return s->n;
}
void luna_sk_free(struct stack_st *s)
{
  if (!s) return;
  free(s->d);
  free(s);
}
void luna_sk_pop_free(struct stack_st *s, void (*f)(void *))
{
  if (!s) return;
  for (int i = 0; i < s->n; ++i)
    if (f) f(s->d[i]);
  luna_sk_free(s);
}

/* ---- digests ------------------------------------------------------------ */
static const struct evp_md_st g_md[] = {
  { "MD5", NID_md5, LO_MD5, 16, 64 },        { "SHA1", NID_sha1, LO_SHA1, 20, 64 },
  { "SHA224", NID_sha224, LO_SHA224, 28, 64 }, { "SHA256", NID_sha256, LO_SHA256, 32, 64 },
  { "SHA384", NID_sha384, LO_SHA384, 48, 128 }, { "SHA512", NID_sha512, LO_SHA512, 64, 128 },
};
const EVP_MD *EVP_md5(void) { return &g_md[LO_MD5]; }
const EVP_MD *EVP_sha1(void) { return &g_md[LO_SHA1]; }
const EVP_MD *EVP_sha224(void) { return &g_md[LO_SHA224]; }
const EVP_MD *EVP_sha256(void) { return &g_md[LO_SHA256]; }
const EVP_MD *EVP_sha384(void) { return &g_md[LO_SHA384]; }
const EVP_MD *EVP_sha512(void) { return &g_md[LO_SHA512]; }
/* Java and OpenSSL spell digests several ways: SHA-256, SHA256, sha2-256. */
const EVP_MD *EVP_get_digestbyname(const char *name)
{
  char norm[16];
  size_t n = 0;
  if (!name) return NULL;
  if (!strncasecmp(name, "SHA2-", 5)) name += 3;      /* SHA2-256 -> SHA-256 */
  for (; *name; ++name) {
    if (*name == '-' || *name == '_') continue;
    if (n + 1 >= sizeof norm) return NULL;
    norm[n++] = (char)toupper((unsigned char)*name);
  }
  norm[n] = 0;
  if (!strcmp(norm, "SHA")) strcpy(norm, "SHA1");
  for (size_t i = 0; i < LO_ARRAY(g_md); ++i)
    if (!strcmp(norm, g_md[i].name)) return &g_md[i];
  return NULL;
}
int EVP_MD_get_size(const EVP_MD *md) { return md ? md->size : 0; }
int EVP_MD_get_type(const EVP_MD *md) { return md ? md->nid : NID_undef; }

void lo_md_init(union lo_mdstate *s, const EVP_MD *md)
{
  switch (md->kind) {
  case LO_MD5: mbedtls_md5_init(&s->md5); mbedtls_md5_starts(&s->md5); break;
  case LO_SHA1: mbedtls_sha1_init(&s->sha1); mbedtls_sha1_starts(&s->sha1); break;
  case LO_SHA224: mbedtls_sha256_init(&s->sha256); mbedtls_sha256_starts(&s->sha256, 1); break;
  case LO_SHA256: mbedtls_sha256_init(&s->sha256); mbedtls_sha256_starts(&s->sha256, 0); break;
  case LO_SHA384: mbedtls_sha512_init(&s->sha512); mbedtls_sha512_starts(&s->sha512, 1); break;
  default: mbedtls_sha512_init(&s->sha512); mbedtls_sha512_starts(&s->sha512, 0); break;
  }
}
void lo_md_update(union lo_mdstate *s, const EVP_MD *md, const void *d, size_t n)
{
  if (!n) return;
  switch (md->kind) {
  case LO_MD5: mbedtls_md5_update(&s->md5, d, n); break;
  case LO_SHA1: mbedtls_sha1_update(&s->sha1, d, n); break;
  case LO_SHA224: case LO_SHA256: mbedtls_sha256_update(&s->sha256, d, n); break;
  default: mbedtls_sha512_update(&s->sha512, d, n); break;
  }
}
void lo_md_final(union lo_mdstate *s, const EVP_MD *md, unsigned char *out)
{
  unsigned char full[64];
  switch (md->kind) {
  case LO_MD5: mbedtls_md5_finish(&s->md5, full); break;
  case LO_SHA1: mbedtls_sha1_finish(&s->sha1, full); break;
  case LO_SHA224: case LO_SHA256: mbedtls_sha256_finish(&s->sha256, full); break;
  default: mbedtls_sha512_finish(&s->sha512, full); break;
  }
  memcpy(out, full, (size_t)md->size);
}
int lo_md_oneshot(const EVP_MD *md, const void *d, size_t n, unsigned char *out)
{
  union lo_mdstate s;
  lo_md_init(&s, md);
  lo_md_update(&s, md, d, n);
  lo_md_final(&s, md, out);
  return 1;
}
unsigned char *SHA1(const unsigned char *d, size_t n, unsigned char *md)
{
  static unsigned char tmp[20];
  if (!md) md = tmp;
  lo_md_oneshot(EVP_sha1(), d, n, md);
  return md;
}
unsigned char *SHA256(const unsigned char *d, size_t n, unsigned char *md)
{
  static unsigned char tmp[32];
  if (!md) md = tmp;
  lo_md_oneshot(EVP_sha256(), d, n, md);
  return md;
}

EVP_MD_CTX *EVP_MD_CTX_new(void) { return calloc(1, sizeof(struct evp_md_ctx_st)); }
void EVP_MD_CTX_free(EVP_MD_CTX *c)
{
  if (!c) return;
  EVP_PKEY_free(c->pkey);
  EVP_PKEY_CTX_free(c->pctx);
  OPENSSL_cleanse(c, sizeof *c);
  free(c);
}
int EVP_MD_CTX_copy_ex(EVP_MD_CTX *out, const EVP_MD_CTX *in)
{
  if (!out || !in) return 0;
  EVP_PKEY_free(out->pkey);
  EVP_PKEY_CTX_free(out->pctx);
  *out = *in;
  out->pctx = NULL;
  if (out->pkey) EVP_PKEY_up_ref(out->pkey);
  return 1;
}
int EVP_DigestInit_ex(EVP_MD_CTX *c, const EVP_MD *md, void *impl)
{
  (void)impl;
  if (!c || !md) return 0;
  c->md = md;
  c->mode = 0;
  lo_md_init(&c->st, md);
  c->started = 1;
  return 1;
}
int EVP_DigestUpdate(EVP_MD_CTX *c, const void *d, size_t n)
{
  if (!c || !c->md || !c->started) return 0;
  lo_md_update(&c->st, c->md, d, n);
  return 1;
}
int EVP_DigestFinal_ex(EVP_MD_CTX *c, unsigned char *md, unsigned int *s)
{
  if (!c || !c->md || !c->started) return 0;
  lo_md_final(&c->st, c->md, md);
  if (s) *s = (unsigned)c->md->size;
  c->started = 0;
  return 1;
}
int EVP_Digest(const void *d, size_t n, unsigned char *md, unsigned int *s, const EVP_MD *t, void *impl)
{
  (void)impl;
  if (!t) return 0;
  lo_md_oneshot(t, d, n, md);
  if (s) *s = (unsigned)t->size;
  return 1;
}

/* ---- HMAC and key derivation ------------------------------------------- */
/* Inner state after the ipad block, plus the opad block for the outer hash. */
static void hmac_start(const EVP_MD *md, const void *key, size_t klen, union lo_mdstate *st,
                       uint8_t opad[128])
{
  uint8_t block[128] = { 0 }, ipad[128];
  if (klen > (size_t)md->block) {
    lo_md_oneshot(md, key, klen, block);
  } else if (klen) {
    memcpy(block, key, klen);
  }
  for (int i = 0; i < md->block; ++i) {
    ipad[i] = block[i] ^ 0x36;
    opad[i] = block[i] ^ 0x5c;
  }
  lo_md_init(st, md);
  lo_md_update(st, md, ipad, (size_t)md->block);
  OPENSSL_cleanse(block, sizeof block);
  OPENSSL_cleanse(ipad, sizeof ipad);
}
static void hmac_finish(const EVP_MD *md, union lo_mdstate *inner, const uint8_t opad[128],
                        unsigned char *out)
{
  uint8_t ih[64];
  lo_md_final(inner, md, ih);
  union lo_mdstate o;
  lo_md_init(&o, md);
  lo_md_update(&o, md, opad, (size_t)md->block);
  lo_md_update(&o, md, ih, (size_t)md->size);
  lo_md_final(&o, md, out);
}
int lo_hmac(const EVP_MD *md, const void *key, size_t klen, const void *d1, size_t n1,
            const void *d2, size_t n2, unsigned char *out)
{
  union lo_mdstate st;
  uint8_t opad[128];
  hmac_start(md, key, klen, &st, opad);
  lo_md_update(&st, md, d1, n1);
  lo_md_update(&st, md, d2, n2);
  hmac_finish(md, &st, opad, out);
  return 1;
}
/* HMAC through EVP_DigestSign with an HMAC "key" — see lo_pkey.c. */
int lo_hmac_begin(EVP_MD_CTX *c, const EVP_MD *md, const void *key, size_t klen)
{
  c->md = md;
  c->mode = 1;
  c->started = 1;
  hmac_start(md, key, klen, &c->st, c->opad);
  return 1;
}
int lo_hmac_end(EVP_MD_CTX *c, unsigned char *out, size_t *outlen)
{
  if (!out) {
    *outlen = (size_t)c->md->size;
    return 1;
  }
  hmac_finish(c->md, &c->st, c->opad, out);
  *outlen = (size_t)c->md->size;
  c->started = 0;
  return 1;
}

int PKCS5_PBKDF2_HMAC(const char *pass, int passlen, const unsigned char *salt, int saltlen,
                      int iter, const EVP_MD *md, int keylen, unsigned char *out)
{
  if (!md || iter < 1 || keylen < 0 || saltlen < 0) return 0;
  if (passlen < 0) passlen = pass ? (int)strlen(pass) : 0;
  union lo_mdstate base;
  uint8_t opad[128];
  hmac_start(md, pass, (size_t)passlen, &base, opad);
  const size_t hl = (size_t)md->size;
  for (uint32_t block = 1; (size_t)(block - 1) * hl < (size_t)keylen; ++block) {
    uint8_t ctr[4] = { (uint8_t)(block >> 24), (uint8_t)(block >> 16), (uint8_t)(block >> 8),
                       (uint8_t)block };
    uint8_t u[64], t[64];
    union lo_mdstate s = base;
    lo_md_update(&s, md, salt, (size_t)saltlen);
    lo_md_update(&s, md, ctr, 4);
    hmac_finish(md, &s, opad, u);
    memcpy(t, u, hl);
    for (int i = 1; i < iter; ++i) {
      s = base;
      lo_md_update(&s, md, u, hl);
      hmac_finish(md, &s, opad, u);
      for (size_t j = 0; j < hl; ++j) t[j] ^= u[j];
    }
    size_t off = (size_t)(block - 1) * hl, take = (size_t)keylen - off < hl ? (size_t)keylen - off : hl;
    memcpy(out + off, t, take);
  }
  return 1;
}

/* RFC 7292 appendix B.2 — the PKCS#12 key derivation (ID 1 key, 2 IV, 3 MAC). */
int PKCS12_key_gen_uni(unsigned char *pass, int passlen, unsigned char *salt, int saltlen,
                       int id, int iter, int n, unsigned char *out, const EVP_MD *md)
{
  if (!md || iter < 1 || n < 0 || passlen < 0 || saltlen < 0) return 0;
  const size_t u = (size_t)md->size, v = (size_t)md->block;
  const size_t slen = saltlen ? v * (((size_t)saltlen + v - 1) / v) : 0;
  const size_t plen = passlen ? v * (((size_t)passlen + v - 1) / v) : 0;
  const size_t ilen = slen + plen;
  uint8_t *I = malloc(ilen ? ilen : 1), D[128], A[64], B[128];
  if (!I) return 0;
  memset(D, id, v);
  for (size_t i = 0; i < slen; ++i) I[i] = salt[i % (size_t)saltlen];
  for (size_t i = 0; i < plen; ++i) I[slen + i] = pass[i % (size_t)passlen];
  size_t done = 0;
  while (1) {
    union lo_mdstate s;
    lo_md_init(&s, md);
    lo_md_update(&s, md, D, v);
    lo_md_update(&s, md, I, ilen);
    lo_md_final(&s, md, A);
    for (int i = 1; i < iter; ++i) lo_md_oneshot(md, A, u, A);
    size_t take = (size_t)n - done < u ? (size_t)n - done : u;
    memcpy(out + done, A, take);
    done += take;
    if (done >= (size_t)n) break;
    for (size_t i = 0; i < v; ++i) B[i] = A[i % u];
    for (size_t j = 0; j < ilen / v; ++j) {            /* I_j = I_j + B + 1 (mod 2^v) */
      unsigned carry = 1;
      for (size_t k = v; k-- > 0;) {
        carry += I[j * v + k] + B[k];
        I[j * v + k] = (uint8_t)carry;
        carry >>= 8;
      }
    }
  }
  OPENSSL_cleanse(I, ilen);
  free(I);
  return 1;
}
