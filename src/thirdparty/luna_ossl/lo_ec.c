/* luna_ossl: EC groups (named curves and explicit prime-field parameters).
 * SPDX-License-Identifier: Apache-2.0 */
#include "lo_internal.h"
#include <ctype.h>

const unsigned char LO_OID_RSA[9] = { 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01 };
const unsigned char LO_OID_RSAPSS[9] = { 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0a };
const unsigned char LO_OID_EC[7] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01 };
const unsigned char LO_OID_ED25519[3] = { 0x2b, 0x65, 0x70 };
static const unsigned char OID_PRIME_FIELD[7] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x01, 0x01 };

struct curve {
  int nid;
  mbedtls_ecp_group_id id;
  unsigned char oid[10];
  int oidlen;
  const char *names[4];
};
static const struct curve CURVES[] = {
  { NID_X9_62_prime256v1, MBEDTLS_ECP_DP_SECP256R1, { 0x2a, 0x86, 0x48, 0xce, 0x3d, 3, 1, 7 }, 8,
    { "prime256v1", "secp256r1", "P-256", NULL } },
  { NID_secp224r1, MBEDTLS_ECP_DP_SECP224R1, { 0x2b, 0x81, 0x04, 0x00, 0x21 }, 5,
    { "secp224r1", "P-224", NULL, NULL } },
  { NID_secp384r1, MBEDTLS_ECP_DP_SECP384R1, { 0x2b, 0x81, 0x04, 0x00, 0x22 }, 5,
    { "secp384r1", "P-384", NULL, NULL } },
  { NID_secp521r1, MBEDTLS_ECP_DP_SECP521R1, { 0x2b, 0x81, 0x04, 0x00, 0x23 }, 5,
    { "secp521r1", "P-521", NULL, NULL } },
  { NID_secp256k1, MBEDTLS_ECP_DP_SECP256K1, { 0x2b, 0x81, 0x04, 0x00, 0x0a }, 5,
    { "secp256k1", NULL, NULL, NULL } },
  { NID_brainpoolP256r1, MBEDTLS_ECP_DP_BP256R1, { 0x2b, 0x24, 3, 3, 2, 8, 1, 1, 7 }, 9,
    { "brainpoolP256r1", NULL, NULL, NULL } },
  { NID_brainpoolP384r1, MBEDTLS_ECP_DP_BP384R1, { 0x2b, 0x24, 3, 3, 2, 8, 1, 1, 11 }, 9,
    { "brainpoolP384r1", NULL, NULL, NULL } },
  { NID_brainpoolP512r1, MBEDTLS_ECP_DP_BP512R1, { 0x2b, 0x24, 3, 3, 2, 8, 1, 1, 13 }, 9,
    { "brainpoolP512r1", NULL, NULL, NULL } },
};

static const struct curve *curve_by_nid(int nid)
{
  for (size_t i = 0; i < LO_ARRAY(CURVES); ++i)
    if (CURVES[i].nid == nid) return &CURVES[i];
  return NULL;
}
int lo_curve_nid_from_id(mbedtls_ecp_group_id id)
{
  for (size_t i = 0; i < LO_ARRAY(CURVES); ++i)
    if (CURVES[i].id == id) return CURVES[i].nid;
  return 0;
}
int lo_curve_oid(int nid, const unsigned char **oid)
{
  const struct curve *c = curve_by_nid(nid);
  if (!c) return 0;
  *oid = c->oid;
  return c->oidlen;
}
int lo_curve_nid_from_oid(const unsigned char *oid, size_t len)
{
  for (size_t i = 0; i < LO_ARRAY(CURVES); ++i)
    if ((size_t)CURVES[i].oidlen == len && !memcmp(CURVES[i].oid, oid, len)) return CURVES[i].nid;
  return 0;
}
int OBJ_txt2nid(const char *s)
{
  if (!s) return NID_undef;
  for (size_t i = 0; i < LO_ARRAY(CURVES); ++i)
    for (int k = 0; k < 4 && CURVES[i].names[k]; ++k)
      if (!strcasecmp(s, CURVES[i].names[k])) return CURVES[i].nid;
  ASN1_OBJECT *o = OBJ_txt2obj(s, 0);                              /* dotted OIDs and other registered names */
  int nid = o ? OBJ_obj2nid(o) : NID_undef;
  ASN1_OBJECT_free(o);
  return nid;
}

/* ---- groups ------------------------------------------------------------ */
static void group_sync(EC_GROUP *g)
{
  mbedtls_mpi_copy(&g->field.m, &g->g.P);
  mbedtls_mpi_copy(&g->gen.p.X, &g->g.G.X);
  mbedtls_mpi_copy(&g->gen.p.Y, &g->g.G.Y);
  mbedtls_mpi_lset(&g->gen.p.Z, 1);
}
static EC_GROUP *group_alloc(void)
{
  EC_GROUP *g = calloc(1, sizeof *g);
  if (!g) return NULL;
  mbedtls_ecp_group_init(&g->g);
  mbedtls_mpi_init(&g->h);
  mbedtls_mpi_init(&g->field.m);
  mbedtls_ecp_point_init(&g->gen.p);
  return g;
}
void EC_GROUP_free(EC_GROUP *g)
{
  if (!g) return;
  mbedtls_ecp_group_free(&g->g);
  mbedtls_mpi_free(&g->h);
  mbedtls_mpi_free(&g->field.m);
  mbedtls_ecp_point_free(&g->gen.p);
  free(g->seed);
  free(g);
}
EC_GROUP *EC_GROUP_new_by_curve_name(int nid)
{
  const struct curve *c = curve_by_nid(nid);
  EC_GROUP *g = c ? group_alloc() : NULL;
  if (!g) return NULL;
  if (mbedtls_ecp_group_load(&g->g, c->id) != 0 || mbedtls_mpi_lset(&g->h, 1) != 0) {
    EC_GROUP_free(g);
    return NULL;
  }
  g->nid = nid;
  g->named = 1;
  group_sync(g);
  return g;
}
EC_GROUP *lo_ec_group_dup(const EC_GROUP *src)
{
  EC_GROUP *g = group_alloc();
  if (!g) return NULL;
  /* mbedtls_ecp_group_copy() reloads by id, which a group of explicit parameters has not got. */
  int copied;
  if (src->g.id != MBEDTLS_ECP_DP_NONE) copied = mbedtls_ecp_group_copy(&g->g, &src->g);
  else {
    g->g.id = MBEDTLS_ECP_DP_NONE;
    copied = mbedtls_mpi_copy(&g->g.P, &src->g.P) || mbedtls_mpi_copy(&g->g.A, &src->g.A) ||
             mbedtls_mpi_copy(&g->g.B, &src->g.B) || mbedtls_mpi_copy(&g->g.N, &src->g.N) ||
             mbedtls_ecp_copy(&g->g.G, &src->g.G);
    g->g.pbits = src->g.pbits;
    g->g.nbits = src->g.nbits;
  }
  if (copied != 0 || mbedtls_mpi_copy(&g->h, &src->h) != 0) {
    EC_GROUP_free(g);
    return NULL;
  }
  g->nid = src->nid;
  g->named = src->named;
  if (src->seed && src->seedlen && (g->seed = malloc(src->seedlen))) {
    memcpy(g->seed, src->seed, src->seedlen);
    g->seedlen = src->seedlen;
  }
  group_sync(g);
  return g;
}
EC_GROUP *EC_GROUP_new_curve_GFp(const BIGNUM *p, const BIGNUM *a, const BIGNUM *b, BN_CTX *ctx)
{
  (void)ctx;
  if (BN_is_negative(p) || BN_is_zero(p) || !BN_is_odd(p) || BN_num_bits(p) < 3 || BN_num_bits(p) > 1024)
    return NULL;
  EC_GROUP *g = group_alloc();
  if (!g) return NULL;
  g->g.id = MBEDTLS_ECP_DP_NONE;
  if (mbedtls_mpi_copy(&g->g.P, &p->m) != 0 || mbedtls_mpi_mod_mpi(&g->g.A, &a->m, &p->m) != 0 ||
      mbedtls_mpi_mod_mpi(&g->g.B, &b->m, &p->m) != 0) {
    EC_GROUP_free(g);
    return NULL;
  }
  /* A zero A still needs a limb so Mbed TLS does not read it as "A = -3". */
  if (!g->g.A.p) mbedtls_mpi_lset(&g->g.A, 0);
  g->g.pbits = mbedtls_mpi_bitlen(&g->g.P);
  mbedtls_mpi_lset(&g->h, 1);
  group_sync(g);
  return g;
}
EC_POINT *EC_POINT_new(const EC_GROUP *g)
{
  (void)g;
  EC_POINT *p = calloc(1, sizeof *p);
  if (p) mbedtls_ecp_point_init(&p->p);
  return p;
}
void EC_POINT_free(EC_POINT *p)
{
  if (!p) return;
  mbedtls_ecp_point_free(&p->p);
  free(p);
}
/* y^2 = x^3 + a*x + b (mod p), on our own: Mbed TLS decides a group's type from
 * its generator, which an explicit-parameter group does not have yet. */
static int effective_a(const EC_GROUP *g, mbedtls_mpi *a);
static int on_curve(const EC_GROUP *g, const mbedtls_mpi *x, const mbedtls_mpi *y)
{
  const mbedtls_mpi *P = &g->g.P;
  mbedtls_mpi a, l, r;
  mbedtls_mpi_init(&a);
  mbedtls_mpi_init(&l);
  mbedtls_mpi_init(&r);
  int ok = mbedtls_mpi_cmp_int(x, 0) >= 0 && mbedtls_mpi_cmp_int(y, 0) >= 0 && mbedtls_mpi_cmp_mpi(x, P) < 0 &&
           mbedtls_mpi_cmp_mpi(y, P) < 0 && effective_a(g, &a) && mbedtls_mpi_mul_mpi(&l, y, y) == 0 &&
           mbedtls_mpi_mod_mpi(&l, &l, P) == 0 && mbedtls_mpi_mul_mpi(&r, x, x) == 0 &&
           mbedtls_mpi_mod_mpi(&r, &r, P) == 0 && mbedtls_mpi_add_mpi(&r, &r, &a) == 0 &&
           mbedtls_mpi_mul_mpi(&r, &r, x) == 0 && mbedtls_mpi_add_mpi(&r, &r, &g->g.B) == 0 &&
           mbedtls_mpi_mod_mpi(&r, &r, P) == 0 && mbedtls_mpi_cmp_mpi(&l, &r) == 0;
  mbedtls_mpi_free(&a);
  mbedtls_mpi_free(&l);
  mbedtls_mpi_free(&r);
  return ok;
}
int EC_POINT_set_affine_coordinates(const EC_GROUP *g, EC_POINT *p, const BIGNUM *x, const BIGNUM *y,
                                    BN_CTX *ctx)
{
  (void)ctx;
  if (BN_is_negative(x) || BN_is_negative(y) || !on_curve(g, &x->m, &y->m)) return 0;
  return mbedtls_mpi_copy(&p->p.X, &x->m) == 0 && mbedtls_mpi_copy(&p->p.Y, &y->m) == 0 &&
         mbedtls_mpi_lset(&p->p.Z, 1) == 0;
}
int EC_POINT_get_affine_coordinates(const EC_GROUP *g, const EC_POINT *p, BIGNUM *x, BIGNUM *y, BN_CTX *ctx)
{
  (void)g;
  (void)ctx;
  if (mbedtls_ecp_is_zero((mbedtls_ecp_point *)&p->p)) return 0;
  return (!x || mbedtls_mpi_copy(&x->m, &p->p.X) == 0) && (!y || mbedtls_mpi_copy(&y->m, &p->p.Y) == 0);
}
size_t EC_POINT_point2buf(const EC_GROUP *g, const EC_POINT *p, int form, unsigned char **buf, BN_CTX *ctx)
{
  (void)ctx;
  (void)form;
  size_t plen = mbedtls_mpi_size(&g->g.P), olen = 0;
  unsigned char *out = malloc(1 + 2 * plen);
  if (!out) return 0;
  if (mbedtls_ecp_point_write_binary(&g->g, &p->p, MBEDTLS_ECP_PF_UNCOMPRESSED, &olen, out, 1 + 2 * plen) != 0) {
    free(out);
    return 0;
  }
  *buf = out;
  return olen;
}
int EC_GROUP_set_generator(EC_GROUP *g, const EC_POINT *gen, const BIGNUM *order, const BIGNUM *cofactor)
{
  if (BN_is_negative(order) || BN_is_zero(order)) return 0;
  if (mbedtls_ecp_copy(&g->g.G, &gen->p) || mbedtls_mpi_copy(&g->g.N, &order->m) ||
      mbedtls_mpi_copy(&g->h, cofactor ? &cofactor->m : &g->h))
    return 0;
  g->g.nbits = mbedtls_mpi_bitlen(&g->g.N);
  g->nid = 0;
  g->named = 0;
  group_sync(g);
  return 1;
}
/* The curve is a_eff = A, or p - 3 when Mbed TLS stores "A = -3" implicitly. */
static int effective_a(const EC_GROUP *g, mbedtls_mpi *a)
{
  if (g->g.A.p) return mbedtls_mpi_copy(a, &g->g.A) == 0;
  return mbedtls_mpi_copy(a, &g->g.P) == 0 && mbedtls_mpi_sub_int(a, a, 3) == 0;
}
int EC_GROUP_check(const EC_GROUP *g, BN_CTX *ctx)
{
  (void)ctx;
  int ok = 0;
  mbedtls_ecp_point r;
  mbedtls_ecp_point_init(&r);
  if (mbedtls_mpi_cmp_int(&g->g.N, 1) <= 0 || !on_curve(g, &g->g.G.X, &g->g.G.Y)) goto done;
  if (mbedtls_mpi_is_prime_ext(&g->g.P, 32, luna_ossl_rng, NULL) != 0) goto done;
  if (mbedtls_mpi_is_prime_ext(&g->g.N, 32, luna_ossl_rng, NULL) != 0) goto done;
  /* non-singular: 4a^3 + 27b^2 != 0 (mod p) */
  {
    mbedtls_mpi a, t, u;
    mbedtls_mpi_init(&a);
    mbedtls_mpi_init(&t);
    mbedtls_mpi_init(&u);
    int good = effective_a(g, &a) == 1 && mbedtls_mpi_mul_mpi(&t, &a, &a) == 0 &&
               mbedtls_mpi_mod_mpi(&t, &t, &g->g.P) == 0 && mbedtls_mpi_mul_mpi(&t, &t, &a) == 0 &&
               mbedtls_mpi_mul_int(&t, &t, 4) == 0 && mbedtls_mpi_mul_mpi(&u, &g->g.B, &g->g.B) == 0 &&
               mbedtls_mpi_mul_int(&u, &u, 27) == 0 && mbedtls_mpi_add_mpi(&t, &t, &u) == 0 &&
               mbedtls_mpi_mod_mpi(&t, &t, &g->g.P) == 0 && mbedtls_mpi_cmp_int(&t, 0) != 0;
    mbedtls_mpi_free(&a);
    mbedtls_mpi_free(&t);
    mbedtls_mpi_free(&u);
    if (!good) goto done;
  }
  /* n * G must be the point at infinity, i.e. (n-1) * G == -G (Mbed TLS keeps
   * scalars below the order). */
  {
    mbedtls_mpi nm1, neg;
    mbedtls_mpi_init(&nm1);
    mbedtls_mpi_init(&neg);
    int good = mbedtls_mpi_sub_int(&nm1, &g->g.N, 1) == 0 &&
               mbedtls_ecp_mul(&((EC_GROUP *)g)->g, &r, &nm1, &g->g.G, luna_ossl_rng, NULL) == 0 &&
               mbedtls_mpi_sub_mpi(&neg, &g->g.P, &g->g.G.Y) == 0 &&
               mbedtls_mpi_cmp_mpi(&r.X, &g->g.G.X) == 0 && mbedtls_mpi_cmp_mpi(&r.Y, &neg) == 0;
    mbedtls_mpi_free(&nm1);
    mbedtls_mpi_free(&neg);
    if (!good) goto done;
  }
  ok = 1;
done:
  mbedtls_ecp_point_free(&r);
  return ok;
}
int EC_GROUP_check_named_curve(const EC_GROUP *g, int nist_only, BN_CTX *ctx)
{
  (void)ctx;
  (void)nist_only;
  if (g->nid) return g->nid;
  mbedtls_mpi a, ca;
  mbedtls_mpi_init(&a);
  mbedtls_mpi_init(&ca);
  int found = 0;
  if (effective_a(g, &a)) {
    for (size_t i = 0; i < LO_ARRAY(CURVES) && !found; ++i) {
      mbedtls_ecp_group c;
      mbedtls_ecp_group_init(&c);
      if (mbedtls_ecp_group_load(&c, CURVES[i].id) == 0 && mbedtls_mpi_cmp_mpi(&c.P, &g->g.P) == 0 &&
          mbedtls_mpi_cmp_mpi(&c.B, &g->g.B) == 0 && mbedtls_mpi_cmp_mpi(&c.N, &g->g.N) == 0 &&
          mbedtls_mpi_cmp_mpi(&c.G.X, &g->g.G.X) == 0 && mbedtls_mpi_cmp_mpi(&c.G.Y, &g->g.G.Y) == 0) {
        EC_GROUP tmp = { .g = c };
        if (effective_a(&tmp, &ca) && mbedtls_mpi_cmp_mpi(&ca, &a) == 0) found = CURVES[i].nid;
      }
      mbedtls_ecp_group_free(&c);
    }
  }
  mbedtls_mpi_free(&a);
  mbedtls_mpi_free(&ca);
  return found;
}
const BIGNUM *EC_GROUP_get0_field(const EC_GROUP *g) { return &g->field; }
int EC_GROUP_get_curve(const EC_GROUP *g, BIGNUM *p, BIGNUM *a, BIGNUM *b, BN_CTX *ctx)
{
  (void)ctx;
  return (!p || mbedtls_mpi_copy(&p->m, &g->g.P) == 0) && (!a || effective_a(g, &a->m)) &&
         (!b || mbedtls_mpi_copy(&b->m, &g->g.B) == 0);
}
int EC_GROUP_get_order(const EC_GROUP *g, BIGNUM *order, BN_CTX *ctx)
{
  (void)ctx;
  return mbedtls_mpi_copy(&order->m, &g->g.N) == 0;
}
int EC_GROUP_get_cofactor(const EC_GROUP *g, BIGNUM *cofactor, BN_CTX *ctx)
{
  (void)ctx;
  return mbedtls_mpi_copy(&cofactor->m, &g->h) == 0;
}
const EC_POINT *EC_GROUP_get0_generator(const EC_GROUP *g) { return &g->gen; }
const unsigned char *EC_GROUP_get0_seed(const EC_GROUP *g) { return g->seed; }
size_t EC_GROUP_get_seed_len(const EC_GROUP *g) { return g->seedlen; }

/* ---- ECParameters DER -------------------------------------------------- */
static void put_fixed(struct lo_buf *b, int tag, const mbedtls_mpi *m, size_t len)
{
  unsigned char *t = malloc(len ? len : 1);
  if (!t) {
    b->err = 1;
    return;
  }
  if (mbedtls_mpi_write_binary(m, t, len) != 0) b->err = 1;
  lo_buf_tlv(b, tag, t, len);
  free(t);
}
int lo_ec_group_encode(const EC_GROUP *g, struct lo_buf *out)
{
  const struct curve *c = g->named ? curve_by_nid(g->nid) : NULL;
  if (c) {
    lo_buf_tlv(out, 0x06, c->oid, (size_t)c->oidlen);
    return !out->err;
  }
  size_t plen = mbedtls_mpi_size(&g->g.P);
  struct lo_buf seq = { 0 }, field = { 0 }, curve = { 0 };
  unsigned char one = 1;
  lo_buf_tlv(&seq, 0x02, &one, 1);
  lo_buf_tlv(&field, 0x06, OID_PRIME_FIELD, sizeof OID_PRIME_FIELD);
  lo_buf_mpi(&field, &g->g.P);
  lo_buf_seq(&seq, 0x30, &field);
  mbedtls_mpi a;
  mbedtls_mpi_init(&a);
  effective_a(g, &a);
  put_fixed(&curve, 0x04, &a, plen);
  put_fixed(&curve, 0x04, &g->g.B, plen);
  mbedtls_mpi_free(&a);
  if (g->seed && g->seedlen) {
    unsigned char *bits = malloc(g->seedlen + 1);
    if (bits) {
      bits[0] = 0;
      memcpy(bits + 1, g->seed, g->seedlen);
      lo_buf_tlv(&curve, 0x03, bits, g->seedlen + 1);
      free(bits);
    }
  }
  lo_buf_seq(&seq, 0x30, &curve);
  unsigned char base[1 + 2 * 132];
  size_t blen = 0;
  if (plen > 132 ||
      mbedtls_ecp_point_write_binary(&g->g, &g->g.G, MBEDTLS_ECP_PF_UNCOMPRESSED, &blen, base, sizeof base) != 0)
    seq.err = 1;
  lo_buf_tlv(&seq, 0x04, base, blen);
  lo_buf_mpi(&seq, &g->g.N);
  lo_buf_mpi(&seq, &g->h);
  lo_buf_seq(out, 0x30, &seq);
  return !out->err;
}
int i2d_ECPKParameters(const EC_GROUP *g, unsigned char **pp)
{
  struct lo_buf b = { 0 };
  if (!lo_ec_group_encode(g, &b)) {
    lo_buf_free(&b);
    return 0;
  }
  int n = (int)b.n;
  if (pp) {
    if (*pp) {
      memcpy(*pp, b.p, b.n);
      *pp += b.n;
      lo_buf_free(&b);
    } else {
      *pp = b.p;
    }
  } else {
    lo_buf_free(&b);
  }
  return n;
}
static int read_int(struct lo_der *r, BIGNUM *out)
{
  struct lo_der body;
  if (!lo_der_expect(r, 0x02, &body)) return 0;
  return BN_bin2bn(body.p, (int)(body.end - body.p), out) != NULL;
}
EC_GROUP *lo_ec_group_decode(struct lo_der *r)
{
  struct lo_der body, save = *r;
  int tag;
  if (!lo_der_next(r, &tag, &body)) return NULL;
  if (tag == 0x06) {
    int nid = lo_curve_nid_from_oid(body.p, (size_t)(body.end - body.p));
    return nid ? EC_GROUP_new_by_curve_name(nid) : NULL;
  }
  if (tag != 0x30) {
    *r = save;
    return NULL;
  }
  struct lo_der field, fbody, curve, cbody, t;
  BIGNUM *p = BN_new(), *a = BN_new(), *b = BN_new(), *n = BN_new(), *h = BN_new(), *ver = BN_new();
  EC_GROUP *g = NULL;
  EC_POINT *gen = NULL;
  unsigned char *seed = NULL;
  size_t seedlen = 0;
  if (!p || !a || !b || !n || !h || !ver) goto done;
  if (!read_int(&body, ver) || !BN_is_one(ver)) goto done;
  if (!lo_der_expect(&body, 0x30, &field) || !lo_der_expect(&field, 0x06, &fbody) ||
      (size_t)(fbody.end - fbody.p) != sizeof OID_PRIME_FIELD ||
      memcmp(fbody.p, OID_PRIME_FIELD, sizeof OID_PRIME_FIELD) || !read_int(&field, p))
    goto done;
  if (!lo_der_expect(&body, 0x30, &curve) || !lo_der_expect(&curve, 0x04, &cbody) ||
      !BN_bin2bn(cbody.p, (int)(cbody.end - cbody.p), a) || !lo_der_expect(&curve, 0x04, &cbody) ||
      !BN_bin2bn(cbody.p, (int)(cbody.end - cbody.p), b))
    goto done;
  if (lo_der_expect(&curve, 0x03, &cbody) && cbody.end - cbody.p > 1 && (seed = malloc((size_t)(cbody.end - cbody.p)))) {
    seedlen = (size_t)(cbody.end - cbody.p) - 1;
    memcpy(seed, cbody.p + 1, seedlen);
  }
  struct lo_der base;
  if (!lo_der_expect(&body, 0x04, &base) || !read_int(&body, n)) goto done;
  if (lo_der_expect(&body, 0x02, &t)) BN_bin2bn(t.p, (int)(t.end - t.p), h);
  else BN_set_word(h, 1);
  g = EC_GROUP_new_curve_GFp(p, a, b, NULL);
  if (!g) goto done;
  gen = EC_POINT_new(g);
  {
    size_t plen = mbedtls_mpi_size(&g->g.P), blen = (size_t)(base.end - base.p);
    BIGNUM *gx = BN_new(), *gy = BN_new();
    int good = gx && gy && gen && blen == 1 + 2 * plen && base.p[0] == 4 &&
               BN_bin2bn(base.p + 1, (int)plen, gx) && BN_bin2bn(base.p + 1 + plen, (int)plen, gy) &&
               EC_POINT_set_affine_coordinates(g, gen, gx, gy, NULL) && EC_GROUP_set_generator(g, gen, n, h);
    BN_free(gx);
    BN_free(gy);
    if (!good) {
      EC_GROUP_free(g);
      g = NULL;
      goto done;
    }
  }
  g->seed = seed;
  g->seedlen = seedlen;
  seed = NULL;
done:
  free(seed);
  EC_POINT_free(gen);
  BN_free(p);
  BN_free(a);
  BN_free(b);
  BN_free(n);
  BN_free(h);
  BN_free(ver);
  return g;
}
EC_GROUP *d2i_ECPKParameters(EC_GROUP **g, const unsigned char **pp, long len)
{
  if (!pp || !*pp || len <= 0) return NULL;
  struct lo_der r = { *pp, *pp + len };
  EC_GROUP *out = lo_ec_group_decode(&r);
  if (!out) return NULL;
  *pp = r.p;
  if (g) {
    EC_GROUP_free(*g);
    *g = out;
  }
  return out;
}
