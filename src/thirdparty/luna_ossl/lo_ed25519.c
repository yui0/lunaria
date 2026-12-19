/* luna_ossl: Ed25519 (RFC 8032) on Mbed TLS bignums and SHA-512.
 * Written for correctness and small size, not speed: ~10 ms per signature.
 * SPDX-License-Identifier: Apache-2.0 */
#include "lo_internal.h"
#include <pthread.h>

struct pt { mbedtls_mpi X, Y, Z, T; };
static mbedtls_mpi P, D2, Dd, L, BX, BY;
static int ready;

#define OK(x) do { if ((rc = (x)) != 0) goto fail; } while (0)

static int mulmod(mbedtls_mpi *r, const mbedtls_mpi *a, const mbedtls_mpi *b)
{
  int rc = mbedtls_mpi_mul_mpi(r, a, b);
  return rc ? rc : mbedtls_mpi_mod_mpi(r, r, &P);
}
static int addmod(mbedtls_mpi *r, const mbedtls_mpi *a, const mbedtls_mpi *b)
{
  int rc = mbedtls_mpi_add_mpi(r, a, b);
  return rc ? rc : mbedtls_mpi_mod_mpi(r, r, &P);
}
static int submod(mbedtls_mpi *r, const mbedtls_mpi *a, const mbedtls_mpi *b)
{
  int rc = mbedtls_mpi_sub_mpi(r, a, b);
  return rc ? rc : mbedtls_mpi_mod_mpi(r, r, &P);
}
static void pt_init(struct pt *p)
{
  mbedtls_mpi_init(&p->X);
  mbedtls_mpi_init(&p->Y);
  mbedtls_mpi_init(&p->Z);
  mbedtls_mpi_init(&p->T);
}
static void pt_free(struct pt *p)
{
  mbedtls_mpi_free(&p->X);
  mbedtls_mpi_free(&p->Y);
  mbedtls_mpi_free(&p->Z);
  mbedtls_mpi_free(&p->T);
}
static int pt_set_identity(struct pt *p)
{
  int rc;
  OK(mbedtls_mpi_lset(&p->X, 0));
  OK(mbedtls_mpi_lset(&p->Y, 1));
  OK(mbedtls_mpi_lset(&p->Z, 1));
  OK(mbedtls_mpi_lset(&p->T, 0));
fail:
  return rc;
}
static int pt_copy(struct pt *d, const struct pt *s)
{
  int rc;
  OK(mbedtls_mpi_copy(&d->X, &s->X));
  OK(mbedtls_mpi_copy(&d->Y, &s->Y));
  OK(mbedtls_mpi_copy(&d->Z, &s->Z));
  OK(mbedtls_mpi_copy(&d->T, &s->T));
fail:
  return rc;
}
/* Unified addition for a = -1 twisted Edwards curves (complete for Ed25519). */
static int pt_add(struct pt *r, const struct pt *p, const struct pt *q)
{
  mbedtls_mpi A, B, C, Dm, E, F, G, H, t1, t2;
  mbedtls_mpi *all[] = { &A, &B, &C, &Dm, &E, &F, &G, &H, &t1, &t2 };
  for (size_t i = 0; i < LO_ARRAY(all); ++i) mbedtls_mpi_init(all[i]);
  int rc;
  OK(submod(&t1, &p->Y, &p->X));
  OK(submod(&t2, &q->Y, &q->X));
  OK(mulmod(&A, &t1, &t2));
  OK(addmod(&t1, &p->Y, &p->X));
  OK(addmod(&t2, &q->Y, &q->X));
  OK(mulmod(&B, &t1, &t2));
  OK(mulmod(&C, &p->T, &q->T));
  OK(mulmod(&C, &C, &D2));
  OK(mulmod(&Dm, &p->Z, &q->Z));
  OK(addmod(&Dm, &Dm, &Dm));
  OK(submod(&E, &B, &A));
  OK(submod(&F, &Dm, &C));
  OK(addmod(&G, &Dm, &C));
  OK(addmod(&H, &B, &A));
  OK(mulmod(&r->X, &E, &F));
  OK(mulmod(&r->Y, &G, &H));
  OK(mulmod(&r->T, &E, &H));
  OK(mulmod(&r->Z, &F, &G));
fail:
  for (size_t i = 0; i < LO_ARRAY(all); ++i) mbedtls_mpi_free(all[i]);
  return rc;
}
static int pt_mul(struct pt *r, const mbedtls_mpi *k, const struct pt *p)
{
  struct pt acc, base;
  pt_init(&acc);
  pt_init(&base);
  int rc;
  OK(pt_set_identity(&acc));
  OK(pt_copy(&base, p));
  for (size_t i = mbedtls_mpi_bitlen(k); i-- > 0;) {
    OK(pt_add(&acc, &acc, &acc));
    if (mbedtls_mpi_get_bit(k, i)) OK(pt_add(&acc, &acc, &base));
  }
  OK(pt_copy(r, &acc));
fail:
  pt_free(&acc);
  pt_free(&base);
  return rc;
}
static int pt_encode(unsigned char out[32], const struct pt *p)
{
  mbedtls_mpi zi, x, y, e;
  mbedtls_mpi_init(&zi);
  mbedtls_mpi_init(&x);
  mbedtls_mpi_init(&y);
  mbedtls_mpi_init(&e);
  int rc;
  unsigned char be[32];
  OK(mbedtls_mpi_lset(&e, 2));
  OK(mbedtls_mpi_sub_mpi(&e, &P, &e));                 /* p - 2 */
  OK(mbedtls_mpi_exp_mod(&zi, &p->Z, &e, &P, NULL));
  OK(mulmod(&x, &p->X, &zi));
  OK(mulmod(&y, &p->Y, &zi));
  OK(mbedtls_mpi_write_binary(&y, be, 32));
  for (int i = 0; i < 32; ++i) out[i] = be[31 - i];
  out[31] |= (unsigned char)(mbedtls_mpi_get_bit(&x, 0) << 7);
fail:
  mbedtls_mpi_free(&zi);
  mbedtls_mpi_free(&x);
  mbedtls_mpi_free(&y);
  mbedtls_mpi_free(&e);
  return rc;
}
static int pt_decode(struct pt *r, const unsigned char in[32])
{
  mbedtls_mpi y, u, v, x, t, e, c;
  mbedtls_mpi *all[] = { &y, &u, &v, &x, &t, &e, &c };
  for (size_t i = 0; i < LO_ARRAY(all); ++i) mbedtls_mpi_init(all[i]);
  int rc, sign = in[31] >> 7;
  unsigned char be[32];
  for (int i = 0; i < 32; ++i) be[i] = in[31 - i];
  be[0] &= 0x7f;
  OK(mbedtls_mpi_read_binary(&y, be, 32));
  if (mbedtls_mpi_cmp_mpi(&y, &P) >= 0) { rc = -1; goto fail; }
  OK(mulmod(&u, &y, &y));
  OK(mbedtls_mpi_lset(&t, 1));
  OK(mulmod(&v, &u, &Dd));
  OK(addmod(&v, &v, &t));                              /* v = d y^2 + 1 */
  OK(submod(&u, &u, &t));                              /* u = y^2 - 1 */
  /* x = (u/v)^((p+3)/8) */
  OK(mbedtls_mpi_lset(&e, 2));
  OK(mbedtls_mpi_sub_mpi(&e, &P, &e));
  OK(mbedtls_mpi_exp_mod(&c, &v, &e, &P, NULL));       /* 1/v */
  OK(mulmod(&u, &u, &c));                              /* u/v */
  OK(mbedtls_mpi_copy(&e, &P));
  OK(mbedtls_mpi_add_int(&e, &e, 3));
  OK(mbedtls_mpi_shift_r(&e, 3));
  OK(mbedtls_mpi_exp_mod(&x, &u, &e, &P, NULL));
  OK(mulmod(&t, &x, &x));
  if (mbedtls_mpi_cmp_mpi(&t, &u) != 0) {              /* multiply by sqrt(-1) = 2^((p-1)/4) */
    mbedtls_mpi two;
    mbedtls_mpi_init(&two);
    OK(mbedtls_mpi_lset(&two, 2));
    OK(mbedtls_mpi_sub_int(&e, &P, 1));
    OK(mbedtls_mpi_shift_r(&e, 2));
    OK(mbedtls_mpi_exp_mod(&c, &two, &e, &P, NULL));
    mbedtls_mpi_free(&two);
    OK(mulmod(&x, &x, &c));
    OK(mulmod(&t, &x, &x));
    if (mbedtls_mpi_cmp_mpi(&t, &u) != 0) { rc = -1; goto fail; }
  }
  if (mbedtls_mpi_cmp_int(&x, 0) == 0 && sign) { rc = -1; goto fail; }
  if ((int)mbedtls_mpi_get_bit(&x, 0) != sign) OK(mbedtls_mpi_sub_mpi(&x, &P, &x));
  OK(mbedtls_mpi_copy(&r->X, &x));
  OK(mbedtls_mpi_copy(&r->Y, &y));
  OK(mbedtls_mpi_lset(&r->Z, 1));
  OK(mulmod(&r->T, &x, &y));
fail:
  for (size_t i = 0; i < LO_ARRAY(all); ++i) mbedtls_mpi_free(all[i]);
  return rc;
}
static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;
static int init_consts_locked(void);
static int init_consts(void)
{
  pthread_mutex_lock(&init_lock);
  int rc = ready ? 0 : init_consts_locked();
  pthread_mutex_unlock(&init_lock);
  return rc;
}
static int init_consts_locked(void)
{
  static const char *p_hex = "7FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFED";
  static const char *l_hex = "1000000000000000000000000000000014DEF9DEA2F79CD65812631A5CF5D3ED";
  static const char *by_hex = "6666666666666666666666666666666666666666666666666666666666666658";
  static const char *bx_hex = "216936D3CD6E53FEC0A4E231FDD6DC5C692CC7609525A7B2C9562D608F25D51A";
  mbedtls_mpi t;
  mbedtls_mpi_init(&P);
  mbedtls_mpi_init(&D2);
  mbedtls_mpi_init(&Dd);
  mbedtls_mpi_init(&L);
  mbedtls_mpi_init(&BX);
  mbedtls_mpi_init(&BY);
  mbedtls_mpi_init(&t);
  int rc;
  OK(mbedtls_mpi_read_string(&P, 16, p_hex));
  OK(mbedtls_mpi_read_string(&L, 16, l_hex));
  OK(mbedtls_mpi_read_string(&BY, 16, by_hex));
  OK(mbedtls_mpi_read_string(&BX, 16, bx_hex));
  /* d = -121665 / 121666 mod p */
  {
    mbedtls_mpi e, inv;
    mbedtls_mpi_init(&e);
    mbedtls_mpi_init(&inv);
    rc = mbedtls_mpi_lset(&t, 121666);
    if (!rc) rc = mbedtls_mpi_copy(&e, &P);
    if (!rc) rc = mbedtls_mpi_sub_int(&e, &e, 2);
    if (!rc) rc = mbedtls_mpi_exp_mod(&inv, &t, &e, &P, NULL);   /* 1/121666 */
    if (!rc) rc = mbedtls_mpi_lset(&t, 121665);
    if (!rc) rc = mulmod(&Dd, &inv, &t);
    if (!rc) rc = mbedtls_mpi_sub_mpi(&Dd, &P, &Dd);             /* negate */
    mbedtls_mpi_free(&e);
    mbedtls_mpi_free(&inv);
    if (rc) goto fail;
  }
  OK(addmod(&D2, &Dd, &Dd));
  ready = 1;
fail:
  mbedtls_mpi_free(&t);
  return rc;
}
static int base_point(struct pt *b)
{
  int rc;
  OK(mbedtls_mpi_copy(&b->X, &BX));
  OK(mbedtls_mpi_copy(&b->Y, &BY));
  OK(mbedtls_mpi_lset(&b->Z, 1));
  OK(mulmod(&b->T, &BX, &BY));
fail:
  return rc;
}
/* Little-endian bytes -> integer, reduced mod L. */
static int le_mod_l(mbedtls_mpi *r, const unsigned char *le, size_t n)
{
  unsigned char be[64];
  for (size_t i = 0; i < n; ++i) be[i] = le[n - 1 - i];
  int rc = mbedtls_mpi_read_binary(r, be, n);
  return rc ? rc : mbedtls_mpi_mod_mpi(r, r, &L);
}
static void sha512_2(unsigned char out[64], const void *a, size_t an, const void *b, size_t bn,
                     const void *c, size_t cn)
{
  mbedtls_sha512_context s;
  mbedtls_sha512_init(&s);
  mbedtls_sha512_starts(&s, 0);
  if (an) mbedtls_sha512_update(&s, a, an);
  if (bn) mbedtls_sha512_update(&s, b, bn);
  if (cn) mbedtls_sha512_update(&s, c, cn);
  mbedtls_sha512_finish(&s, out);
  mbedtls_sha512_free(&s);
}
static int expand(const unsigned char seed[32], mbedtls_mpi *a, unsigned char prefix[32])
{
  unsigned char h[64];
  sha512_2(h, seed, 32, NULL, 0, NULL, 0);
  h[0] &= 248;
  h[31] &= 127;
  h[31] |= 64;
  memcpy(prefix, h + 32, 32);
  unsigned char be[32];
  for (int i = 0; i < 32; ++i) be[i] = h[31 - i];
  return mbedtls_mpi_read_binary(a, be, 32);
}
void lo_ed25519_pub(const unsigned char seed[32], unsigned char pub[32])
{
  struct pt B, A;
  mbedtls_mpi a;
  unsigned char prefix[32];
  pt_init(&B);
  pt_init(&A);
  mbedtls_mpi_init(&a);
  memset(pub, 0, 32);
  if (init_consts() == 0 && expand(seed, &a, prefix) == 0 && base_point(&B) == 0 &&
      pt_mul(&A, &a, &B) == 0)
    pt_encode(pub, &A);
  pt_free(&B);
  pt_free(&A);
  mbedtls_mpi_free(&a);
}
int lo_ed25519_sign(const unsigned char seed[32], const unsigned char pub[32], const unsigned char *m,
                    size_t n, unsigned char sig[64])
{
  struct pt B, R;
  mbedtls_mpi a, r, k, s;
  unsigned char prefix[32], h[64], be[32];
  pt_init(&B);
  pt_init(&R);
  mbedtls_mpi_init(&a);
  mbedtls_mpi_init(&r);
  mbedtls_mpi_init(&k);
  mbedtls_mpi_init(&s);
  int rc;
  OK(init_consts());
  OK(expand(seed, &a, prefix));
  OK(base_point(&B));
  sha512_2(h, prefix, 32, m, n, NULL, 0);
  OK(le_mod_l(&r, h, 64));
  OK(pt_mul(&R, &r, &B));
  OK(pt_encode(sig, &R));
  sha512_2(h, sig, 32, pub, 32, m, n);
  OK(le_mod_l(&k, h, 64));
  OK(mbedtls_mpi_mul_mpi(&s, &k, &a));
  OK(mbedtls_mpi_add_mpi(&s, &s, &r));
  OK(mbedtls_mpi_mod_mpi(&s, &s, &L));
  OK(mbedtls_mpi_write_binary(&s, be, 32));
  for (int i = 0; i < 32; ++i) sig[32 + i] = be[31 - i];
fail:
  pt_free(&B);
  pt_free(&R);
  mbedtls_mpi_free(&a);
  mbedtls_mpi_free(&r);
  mbedtls_mpi_free(&k);
  mbedtls_mpi_free(&s);
  return rc == 0;
}
int lo_ed25519_verify(const unsigned char pub[32], const unsigned char *m, size_t n,
                      const unsigned char sig[64])
{
  struct pt B, A, R, left, right, kA;
  mbedtls_mpi s, k;
  unsigned char h[64], be[32], e1[32], e2[32];
  pt_init(&B);
  pt_init(&A);
  pt_init(&R);
  pt_init(&left);
  pt_init(&right);
  pt_init(&kA);
  mbedtls_mpi_init(&s);
  mbedtls_mpi_init(&k);
  int rc;
  OK(init_consts());
  for (int i = 0; i < 32; ++i) be[i] = sig[63 - i];
  OK(mbedtls_mpi_read_binary(&s, be, 32));
  if (mbedtls_mpi_cmp_mpi(&s, &L) >= 0) { rc = -1; goto fail; }
  OK(pt_decode(&A, pub));
  OK(pt_decode(&R, sig));
  sha512_2(h, sig, 32, pub, 32, m, n);
  OK(le_mod_l(&k, h, 64));
  OK(base_point(&B));
  OK(pt_mul(&left, &s, &B));                           /* S*B */
  OK(pt_mul(&kA, &k, &A));
  OK(pt_add(&right, &R, &kA));                         /* R + k*A */
  OK(pt_encode(e1, &left));
  OK(pt_encode(e2, &right));
  rc = memcmp(e1, e2, 32) == 0 ? 0 : -1;
fail:
  pt_free(&B);
  pt_free(&A);
  pt_free(&R);
  pt_free(&left);
  pt_free(&right);
  pt_free(&kA);
  mbedtls_mpi_free(&s);
  mbedtls_mpi_free(&k);
  return rc == 0;
}
