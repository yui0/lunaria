/* luna_ossl: EVP_PKEY (RSA, EC, Ed25519, HMAC), DER key codecs, RSA padding,
 * ECDSA, and the EVP signing / encryption entry points.
 * SPDX-License-Identifier: Apache-2.0 */
#include "lo_internal.h"

/* ---- digest OIDs (for DigestInfo and OBJ_nid2obj) --------------------- */
static const unsigned char OID_MD5[] = { 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x02, 0x05 };
static const unsigned char OID_SHA1[] = { 0x2b, 0x0e, 0x03, 0x02, 0x1a };
static const unsigned char OID_SHA224[] = { 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x04 };
static const unsigned char OID_SHA256[] = { 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01 };
static const unsigned char OID_SHA384[] = { 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x02 };
static const unsigned char OID_SHA512[] = { 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x03 };
int lo_md_oid(const EVP_MD *md, const unsigned char **oid)
{
  switch (md->kind) {
  case LO_MD5: *oid = OID_MD5; return sizeof OID_MD5;
  case LO_SHA1: *oid = OID_SHA1; return sizeof OID_SHA1;
  case LO_SHA224: *oid = OID_SHA224; return sizeof OID_SHA224;
  case LO_SHA256: *oid = OID_SHA256; return sizeof OID_SHA256;
  case LO_SHA384: *oid = OID_SHA384; return sizeof OID_SHA384;
  default: *oid = OID_SHA512; return sizeof OID_SHA512;
  }
}

/* ---- key objects ---------------------------------------------------------- */
static EVP_PKEY *pkey_new(int type)
{
  EVP_PKEY *k = calloc(1, sizeof *k);
  if (!k) return NULL;
  k->refs = 1;
  k->type = type;
  mbedtls_rsa_init(&k->rsa);
  mbedtls_mpi_init(&k->d);
  mbedtls_ecp_point_init(&k->q);
  return k;
}
void EVP_PKEY_free(EVP_PKEY *k)
{
  if (!k || --k->refs > 0) return;
  mbedtls_rsa_free(&k->rsa);
  mbedtls_mpi_free(&k->d);
  mbedtls_ecp_point_free(&k->q);
  EC_GROUP_free(k->grp);
  if (k->raw) OPENSSL_clear_free(k->raw, k->rawlen);
  OPENSSL_cleanse(k->ed_seed, sizeof k->ed_seed);
  free(k);
}
int EVP_PKEY_up_ref(EVP_PKEY *k)
{
  if (!k) return 0;
  k->refs++;
  return 1;
}
int EVP_PKEY_base_id(const EVP_PKEY *k) { return k ? k->type : 0; }
int EVP_PKEY_is_a(const EVP_PKEY *k, const char *name)
{
  if (!k || !name) return 0;
  if (!strcasecmp(name, "RSA")) return k->type == EVP_PKEY_RSA && !k->pss;
  if (!strcasecmp(name, "RSA-PSS")) return k->type == EVP_PKEY_RSA && k->pss;
  if (!strcasecmp(name, "EC")) return k->type == EVP_PKEY_EC;
  if (!strcasecmp(name, "ED25519")) return k->type == EVP_PKEY_ED25519;
  if (!strcasecmp(name, "HMAC")) return k->type == EVP_PKEY_HMAC;
  return 0;
}
static size_t ec_order_bytes(const EVP_PKEY *k) { return (k->grp->g.nbits + 7) / 8; }
static int ec_sig_max(const EVP_PKEY *k)
{
  size_t ob = ec_order_bytes(k), inner = 2 * (2 + ob + 1);
  return (int)(inner + (inner < 128 ? 2 : 3));
}
int EVP_PKEY_get_size(const EVP_PKEY *k)
{
  if (!k) return 0;
  switch (k->type) {
  case EVP_PKEY_RSA: return (int)mbedtls_rsa_get_len(&k->rsa);
  case EVP_PKEY_EC: return k->grp ? ec_sig_max(k) : 0;
  case EVP_PKEY_ED25519: return 64;
  default: return 0;
  }
}
int EVP_PKEY_get_bn_param(const EVP_PKEY *k, const char *name, BIGNUM **bn)
{
  if (!k || !name || !bn) return 0;
  BIGNUM *r = BN_new();
  int ok = 0;
  if (!r) return 0;
  if (k->type == EVP_PKEY_RSA && !strcmp(name, "n")) ok = mbedtls_rsa_export(&k->rsa, &r->m, NULL, NULL, NULL, NULL) == 0;
  else if (k->type == EVP_PKEY_RSA && !strcmp(name, "e")) ok = mbedtls_rsa_export(&k->rsa, NULL, NULL, NULL, NULL, &r->m) == 0;
  else if (k->type == EVP_PKEY_RSA && !strcmp(name, "d") && k->has_priv)
    ok = mbedtls_rsa_export(&k->rsa, NULL, NULL, NULL, &r->m, NULL) == 0;
  else if (k->type == EVP_PKEY_EC && k->has_pub && !strcmp(name, "qx")) ok = mbedtls_mpi_copy(&r->m, &k->q.X) == 0;
  else if (k->type == EVP_PKEY_EC && k->has_pub && !strcmp(name, "qy")) ok = mbedtls_mpi_copy(&r->m, &k->q.Y) == 0;
  else if (k->type == EVP_PKEY_EC && k->has_priv && !strcmp(name, "priv")) ok = mbedtls_mpi_copy(&r->m, &k->d) == 0;
  if (!ok) {
    BN_free(r);
    return 0;
  }
  *bn = r;
  return 1;
}
EVP_PKEY *EVP_PKEY_new_raw_private_key(int type, void *e, const unsigned char *key, size_t len)
{
  (void)e;
  if (type != EVP_PKEY_HMAC && type != EVP_PKEY_ED25519) return NULL;
  EVP_PKEY *k = pkey_new(type);
  if (!k) return NULL;
  if (type == EVP_PKEY_HMAC) {
    k->raw = malloc(len ? len : 1);
    if (!k->raw) {
      EVP_PKEY_free(k);
      return NULL;
    }
    memcpy(k->raw, key, len);
    k->rawlen = len;
  } else {
    if (len != 32) {
      EVP_PKEY_free(k);
      return NULL;
    }
    memcpy(k->ed_seed, key, 32);
    lo_ed25519_pub(k->ed_seed, k->ed_pub);
    k->has_priv = k->has_pub = 1;
  }
  return k;
}

/* ---- RSA key import/export ------------------------------------------- */
static int rsa_load_public(EVP_PKEY *k, const mbedtls_mpi *n, const mbedtls_mpi *e)
{
  if (mbedtls_rsa_import(&k->rsa, n, NULL, NULL, NULL, e) != 0 || mbedtls_rsa_complete(&k->rsa) != 0 ||
      mbedtls_rsa_check_pubkey(&k->rsa) != 0)
    return 0;
  k->has_pub = 1;
  return 1;
}
static int rsa_encode_public(const EVP_PKEY *k, struct lo_buf *out)
{
  mbedtls_mpi n, e;
  mbedtls_mpi_init(&n);
  mbedtls_mpi_init(&e);
  struct lo_buf in = { 0 };
  int ok = mbedtls_rsa_export(&k->rsa, &n, NULL, NULL, NULL, &e) == 0;
  if (ok) {
    lo_buf_mpi(&in, &n);
    lo_buf_mpi(&in, &e);
    lo_buf_seq(out, 0x30, &in);
  }
  mbedtls_mpi_free(&n);
  mbedtls_mpi_free(&e);
  return ok && !out->err;
}
static int rsa_encode_private(const EVP_PKEY *k, struct lo_buf *out)
{
  mbedtls_mpi n, p, q, d, e, dp, dq, qp;
  mbedtls_mpi *all[] = { &n, &p, &q, &d, &e, &dp, &dq, &qp };
  for (size_t i = 0; i < LO_ARRAY(all); ++i) mbedtls_mpi_init(all[i]);
  struct lo_buf in = { 0 };
  unsigned char zero = 0;
  int ok = mbedtls_rsa_export(&k->rsa, &n, &p, &q, &d, &e) == 0 &&
           mbedtls_rsa_export_crt(&k->rsa, &dp, &dq, &qp) == 0;
  if (ok) {
    lo_buf_tlv(&in, 0x02, &zero, 1);
    lo_buf_mpi(&in, &n);
    lo_buf_mpi(&in, &e);
    lo_buf_mpi(&in, &d);
    lo_buf_mpi(&in, &p);
    lo_buf_mpi(&in, &q);
    lo_buf_mpi(&in, &dp);
    lo_buf_mpi(&in, &dq);
    lo_buf_mpi(&in, &qp);
    lo_buf_seq(out, 0x30, &in);
  }
  for (size_t i = 0; i < LO_ARRAY(all); ++i) mbedtls_mpi_free(all[i]);
  return ok && !out->err;
}
static int rsa_decode_private(EVP_PKEY *k, struct lo_der body)
{
  mbedtls_mpi v[9];
  struct lo_der t;
  int ok = 1;
  for (int i = 0; i < 9; ++i) mbedtls_mpi_init(&v[i]);
  for (int i = 0; i < 9 && ok; ++i)
    ok = lo_der_expect(&body, 0x02, &t) && mbedtls_mpi_read_binary(&v[i], t.p, (size_t)(t.end - t.p)) == 0;
  ok = ok && mbedtls_mpi_cmp_int(&v[0], 0) == 0 &&
       mbedtls_rsa_import(&k->rsa, &v[1], &v[4], &v[5], &v[3], &v[2]) == 0 && mbedtls_rsa_complete(&k->rsa) == 0 &&
       mbedtls_rsa_check_privkey(&k->rsa) == 0;
  for (int i = 0; i < 9; ++i) mbedtls_mpi_free(&v[i]);
  if (ok) k->has_priv = k->has_pub = 1;
  return ok;
}

/* ---- EC key import/export --------------------------------------------- */
static int ec_set_pub_bytes(EVP_PKEY *k, const unsigned char *p, size_t n)
{
  if (!k->grp || mbedtls_ecp_point_read_binary(&k->grp->g, &k->q, p, n) != 0 ||
      mbedtls_ecp_check_pubkey(&k->grp->g, &k->q) != 0)
    return 0;
  k->has_pub = 1;
  return 1;
}
static int ec_derive_pub(EVP_PKEY *k)
{
  if (mbedtls_ecp_mul(&k->grp->g, &k->q, &k->d, &k->grp->g.G, luna_ossl_rng, NULL) != 0) return 0;
  k->has_pub = 1;
  return 1;
}
static int ec_encode_point(const EVP_PKEY *k, struct lo_buf *out, int tag)
{
  unsigned char pt[1 + 2 * 132];
  size_t n = 0;
  if (mbedtls_ecp_point_write_binary(&k->grp->g, &k->q, MBEDTLS_ECP_PF_UNCOMPRESSED, &n, pt, sizeof pt) != 0)
    return 0;
  unsigned char bits[sizeof pt + 1];
  bits[0] = 0;
  memcpy(bits + 1, pt, n);
  lo_buf_tlv(out, tag, bits, n + 1);
  return 1;
}
/* ECPrivateKey (RFC 5915); `group` supplies the curve when the key omits it. */
static int ec_decode_private(EVP_PKEY *k, struct lo_der body, EC_GROUP *group)
{
  struct lo_der t, ver, params, pubw;
  struct lo_der save;
  int tag;
  if (!lo_der_expect(&body, 0x02, &ver) || !lo_der_expect(&body, 0x04, &t)) return 0;
  EC_GROUP *g = group ? lo_ec_group_dup(group) : NULL;
  int have_pub = 0;
  const unsigned char *pubp = NULL;
  size_t publen = 0;
  while (body.p < body.end) {
    save = body;
    if (!lo_der_next(&body, &tag, &params)) break;
    if (tag == 0xa0) {
      struct lo_der inner = params;
      EC_GROUP *pg = lo_ec_group_decode(&inner);
      if (pg) {
        EC_GROUP_free(g);
        g = pg;
      }
    } else if (tag == 0xa1) {
      pubw = params;
      struct lo_der bits;
      if (lo_der_expect(&pubw, 0x03, &bits) && bits.end - bits.p > 1) {
        pubp = bits.p + 1;
        publen = (size_t)(bits.end - bits.p) - 1;
        have_pub = 1;
      }
    }
  }
  (void)save;
  if (!g) return 0;
  EC_GROUP_free(k->grp);
  k->grp = g;
  if (mbedtls_mpi_read_binary(&k->d, t.p, (size_t)(t.end - t.p)) != 0 || mbedtls_mpi_cmp_int(&k->d, 1) < 0 ||
      mbedtls_mpi_cmp_mpi(&k->d, &g->g.N) >= 0)
    return 0;
  k->has_priv = 1;
  if (have_pub && ec_set_pub_bytes(k, pubp, publen)) return 1;
  return ec_derive_pub(k);
}
static int ec_encode_private(const EVP_PKEY *k, struct lo_buf *out, int with_params)
{
  struct lo_buf in = { 0 }, params = { 0 };
  unsigned char one = 1;
  size_t ob = ec_order_bytes(k);
  unsigned char *dbuf = malloc(ob);
  if (!dbuf) return 0;
  if (mbedtls_mpi_write_binary(&k->d, dbuf, ob) != 0) {
    free(dbuf);
    return 0;
  }
  lo_buf_tlv(&in, 0x02, &one, 1);
  lo_buf_tlv(&in, 0x04, dbuf, ob);
  OPENSSL_clear_free(dbuf, ob);
  if (with_params) {
    lo_ec_group_encode(k->grp, &params);
    lo_buf_seq(&in, 0xa0, &params);
  }
  struct lo_buf pub = { 0 };
  ec_encode_point(k, &pub, 0x03);
  lo_buf_seq(&in, 0xa1, &pub);
  lo_buf_seq(out, 0x30, &in);
  return !out->err;
}

/* ---- SubjectPublicKeyInfo / PKCS#8 ------------------------------------ */
static int spki_encode(const EVP_PKEY *k, struct lo_buf *out)
{
  struct lo_buf alg = { 0 }, key = { 0 }, spki = { 0 };
  switch (k->type) {
  case EVP_PKEY_RSA:
    lo_buf_tlv(&alg, 0x06, k->pss ? LO_OID_RSAPSS : LO_OID_RSA, 9);
    if (!k->pss) lo_buf_tlv(&alg, 0x05, NULL, 0);
    if (!rsa_encode_public(k, &key)) goto bad;
    break;
  case EVP_PKEY_EC:
    if (!k->grp || !k->has_pub) goto bad;
    lo_buf_tlv(&alg, 0x06, LO_OID_EC, sizeof LO_OID_EC);
    lo_ec_group_encode(k->grp, &alg);
    break;
  case EVP_PKEY_ED25519:
    lo_buf_tlv(&alg, 0x06, LO_OID_ED25519, sizeof LO_OID_ED25519);
    break;
  default: goto bad;
  }
  lo_buf_seq(&spki, 0x30, &alg);
  if (k->type == EVP_PKEY_EC) {
    if (!ec_encode_point(k, &spki, 0x03)) goto bad;
  } else if (k->type == EVP_PKEY_ED25519) {
    unsigned char bits[33] = { 0 };
    memcpy(bits + 1, k->ed_pub, 32);
    lo_buf_tlv(&spki, 0x03, bits, 33);
  } else {
    unsigned char *bits = malloc(key.n + 1);
    if (!bits) goto bad;
    bits[0] = 0;
    memcpy(bits + 1, key.p, key.n);
    lo_buf_tlv(&spki, 0x03, bits, key.n + 1);
    free(bits);
  }
  lo_buf_free(&key);
  lo_buf_seq(out, 0x30, &spki);
  return !out->err;
bad:
  lo_buf_free(&alg);
  lo_buf_free(&key);
  lo_buf_free(&spki);
  return 0;
}
static EVP_PKEY *spki_decode(struct lo_der r, const unsigned char **end_out)
{
  struct lo_der spki, alg, oid, bits, params;
  int ptag = 0;
  if (!lo_der_expect(&r, 0x30, &spki)) return NULL;
  if (end_out) *end_out = r.p;
  if (!lo_der_expect(&spki, 0x30, &alg) || !lo_der_expect(&alg, 0x06, &oid) || !lo_der_expect(&spki, 0x03, &bits) ||
      bits.end - bits.p < 1)
    return NULL;
  size_t olen = (size_t)(oid.end - oid.p);
  const unsigned char *keyp = bits.p + 1;
  size_t keylen = (size_t)(bits.end - bits.p) - 1;
  EVP_PKEY *k = NULL;
  if ((olen == 9 && !memcmp(oid.p, LO_OID_RSA, 9)) || (olen == 9 && !memcmp(oid.p, LO_OID_RSAPSS, 9))) {
    k = pkey_new(EVP_PKEY_RSA);
    struct lo_der seq, a, b;
    struct lo_der kr = { keyp, keyp + keylen };
    mbedtls_mpi n, e;
    mbedtls_mpi_init(&n);
    mbedtls_mpi_init(&e);
    int ok = k && lo_der_expect(&kr, 0x30, &seq) && lo_der_expect(&seq, 0x02, &a) && lo_der_expect(&seq, 0x02, &b) &&
             mbedtls_mpi_read_binary(&n, a.p, (size_t)(a.end - a.p)) == 0 &&
             mbedtls_mpi_read_binary(&e, b.p, (size_t)(b.end - b.p)) == 0 && rsa_load_public(k, &n, &e);
    mbedtls_mpi_free(&n);
    mbedtls_mpi_free(&e);
    if (ok && !memcmp(oid.p, LO_OID_RSAPSS, 9)) k->pss = 1;
    if (!ok) {
      EVP_PKEY_free(k);
      return NULL;
    }
  } else if (olen == sizeof LO_OID_EC && !memcmp(oid.p, LO_OID_EC, olen)) {
    k = pkey_new(EVP_PKEY_EC);
    if (!k) return NULL;
    params = alg;
    (void)ptag;
    k->grp = lo_ec_group_decode(&params);
    if (!k->grp || !ec_set_pub_bytes(k, keyp, keylen)) {
      EVP_PKEY_free(k);
      return NULL;
    }
  } else if (olen == sizeof LO_OID_ED25519 && !memcmp(oid.p, LO_OID_ED25519, olen) && keylen == 32) {
    k = pkey_new(EVP_PKEY_ED25519);
    if (!k) return NULL;
    memcpy(k->ed_pub, keyp, 32);
    k->has_pub = 1;
  }
  return k;
}
static int store_key(EVP_PKEY **a, EVP_PKEY *k)
{
  if (a) {
    EVP_PKEY_free(*a);
    *a = k;
  }
  return k != NULL;
}
EVP_PKEY *d2i_PUBKEY(EVP_PKEY **a, const unsigned char **pp, long length)
{
  if (!pp || !*pp || length <= 0) return NULL;
  struct lo_der r = { *pp, *pp + length };
  const unsigned char *end = NULL;
  EVP_PKEY *k = spki_decode(r, &end);
  if (!k) {
    luna_ossl_err(ERR_LIB_NONE, 1);
    return NULL;
  }
  *pp = end;
  store_key(a, k);
  return k;
}

static EVP_PKEY *private_decode(struct lo_der r, const unsigned char **end_out)
{
  struct lo_der top, ver, alg, oid, key;
  if (!lo_der_expect(&r, 0x30, &top)) return NULL;
  if (end_out) *end_out = r.p;
  struct lo_der probe = top;
  struct lo_der a1, a2;
  if (!lo_der_expect(&probe, 0x02, &a1)) return NULL;
  int tag;
  struct lo_der peek = probe;
  if (!lo_der_next(&peek, &tag, &a2)) return NULL;
  EVP_PKEY *k = NULL;
  if (tag == 0x30) {                                       /* PKCS#8 */
    struct lo_der t = top;
    if (!lo_der_expect(&t, 0x02, &ver) || !lo_der_expect(&t, 0x30, &alg) || !lo_der_expect(&alg, 0x06, &oid) ||
        !lo_der_expect(&t, 0x04, &key))
      return NULL;
    size_t olen = (size_t)(oid.end - oid.p);
    if (olen == 9 && (!memcmp(oid.p, LO_OID_RSA, 9) || !memcmp(oid.p, LO_OID_RSAPSS, 9))) {
      k = pkey_new(EVP_PKEY_RSA);
      struct lo_der kr = key, body;
      if (!k || !lo_der_expect(&kr, 0x30, &body) || !rsa_decode_private(k, body)) {
        EVP_PKEY_free(k);
        return NULL;
      }
      k->pss = !memcmp(oid.p, LO_OID_RSAPSS, 9);
    } else if (olen == sizeof LO_OID_EC && !memcmp(oid.p, LO_OID_EC, olen)) {
      struct lo_der params = alg, kr = key, body;
      EC_GROUP *g = lo_ec_group_decode(&params);
      k = pkey_new(EVP_PKEY_EC);
      if (!g || !k || !lo_der_expect(&kr, 0x30, &body) || !ec_decode_private(k, body, g)) {
        EC_GROUP_free(g);
        EVP_PKEY_free(k);
        return NULL;
      }
      EC_GROUP_free(g);
    } else if (olen == sizeof LO_OID_ED25519 && !memcmp(oid.p, LO_OID_ED25519, olen)) {
      struct lo_der kr = key, seed;
      k = pkey_new(EVP_PKEY_ED25519);
      if (!k || !lo_der_expect(&kr, 0x04, &seed) || seed.end - seed.p != 32) {
        EVP_PKEY_free(k);
        return NULL;
      }
      memcpy(k->ed_seed, seed.p, 32);
      lo_ed25519_pub(k->ed_seed, k->ed_pub);
      k->has_priv = k->has_pub = 1;
    }
    return k;
  }
  if (tag == 0x02) {                                       /* PKCS#1 RSAPrivateKey */
    k = pkey_new(EVP_PKEY_RSA);
    if (!k || !rsa_decode_private(k, top)) {
      EVP_PKEY_free(k);
      return NULL;
    }
    return k;
  }
  if (tag == 0x04) {                                       /* SEC1 ECPrivateKey */
    k = pkey_new(EVP_PKEY_EC);
    if (!k || !ec_decode_private(k, top, NULL)) {
      EVP_PKEY_free(k);
      return NULL;
    }
    return k;
  }
  return NULL;
}
EVP_PKEY *d2i_AutoPrivateKey(EVP_PKEY **a, const unsigned char **pp, long length)
{
  if (!pp || !*pp || length <= 0) return NULL;
  struct lo_der r = { *pp, *pp + length };
  const unsigned char *end = NULL;
  EVP_PKEY *k = private_decode(r, &end);
  if (!k) {
    luna_ossl_err(ERR_LIB_NONE, 2);
    return NULL;
  }
  *pp = end;
  store_key(a, k);
  return k;
}
EVP_PKEY *d2i_KeyParams(int type, EVP_PKEY **a, const unsigned char **pp, long length)
{
  if (type != EVP_PKEY_EC || !pp || !*pp || length <= 0) return NULL;
  struct lo_der r = { *pp, *pp + length };
  EVP_PKEY *k = pkey_new(EVP_PKEY_EC);
  if (!k) return NULL;
  k->grp = lo_ec_group_decode(&r);
  if (!k->grp) {
    EVP_PKEY_free(k);
    return NULL;
  }
  *pp = r.p;
  store_key(a, k);
  return k;
}
static int emit(struct lo_buf *b, unsigned char **pp)
{
  if (b->err) {
    lo_buf_free(b);
    return 0;
  }
  int n = (int)b->n;
  if (pp && *pp) {
    memcpy(*pp, b->p, b->n);
    *pp += b->n;
    lo_buf_free(b);
  } else if (pp) {
    *pp = b->p;
  } else {
    lo_buf_free(b);
  }
  return n;
}
int lo_buf_emit(struct lo_buf *b, unsigned char **pp) { return emit(b, pp); }
int i2d_PUBKEY(const EVP_PKEY *a, unsigned char **pp)
{
  struct lo_buf b = { 0 };
  if (!a || !spki_encode(a, &b)) {
    lo_buf_free(&b);
    return 0;
  }
  return emit(&b, pp);
}
int i2d_KeyParams(const EVP_PKEY *a, unsigned char **pp)
{
  struct lo_buf b = { 0 };
  if (!a || a->type != EVP_PKEY_EC || !a->grp || !lo_ec_group_encode(a->grp, &b)) {
    lo_buf_free(&b);
    return 0;
  }
  return emit(&b, pp);
}
PKCS8_PRIV_KEY_INFO *EVP_PKEY2PKCS8(const EVP_PKEY *pkey)
{
  if (!pkey || !pkey->has_priv) return NULL;
  EVP_PKEY_up_ref((EVP_PKEY *)pkey);
  return (PKCS8_PRIV_KEY_INFO *)pkey;
}
void PKCS8_PRIV_KEY_INFO_free(PKCS8_PRIV_KEY_INFO *p8) { EVP_PKEY_free(p8); }
int i2d_PKCS8_PRIV_KEY_INFO(const PKCS8_PRIV_KEY_INFO *k, unsigned char **pp)
{
  struct lo_buf alg = { 0 }, inner = { 0 }, top = { 0 };
  unsigned char zero = 0;
  if (!k) return 0;
  switch (k->type) {
  case EVP_PKEY_RSA:
    lo_buf_tlv(&alg, 0x06, k->pss ? LO_OID_RSAPSS : LO_OID_RSA, 9);
    if (!k->pss) lo_buf_tlv(&alg, 0x05, NULL, 0);
    if (!rsa_encode_private(k, &inner)) goto bad;
    break;
  case EVP_PKEY_EC:
    lo_buf_tlv(&alg, 0x06, LO_OID_EC, sizeof LO_OID_EC);
    lo_ec_group_encode(k->grp, &alg);
    if (!ec_encode_private(k, &inner, 0)) goto bad;
    break;
  case EVP_PKEY_ED25519: {
    lo_buf_tlv(&alg, 0x06, LO_OID_ED25519, sizeof LO_OID_ED25519);
    lo_buf_tlv(&inner, 0x04, k->ed_seed, 32);
    break;
  }
  default: goto bad;
  }
  lo_buf_tlv(&top, 0x02, &zero, 1);
  lo_buf_seq(&top, 0x30, &alg);
  lo_buf_tlv(&top, 0x04, inner.p, inner.n);
  OPENSSL_cleanse(inner.p, inner.n);
  lo_buf_free(&inner);
  struct lo_buf out = { 0 };
  lo_buf_seq(&out, 0x30, &top);
  return emit(&out, pp);
bad:
  lo_buf_free(&alg);
  lo_buf_free(&inner);
  return 0;
}

/* ---- OSSL_PARAM (just enough for RSA public keys) ----------------------- */
OSSL_PARAM_BLD *OSSL_PARAM_BLD_new(void) { return calloc(1, sizeof(struct ossl_param_bld_st)); }
void OSSL_PARAM_BLD_free(OSSL_PARAM_BLD *b)
{
  if (!b) return;
  BN_free(b->n);
  BN_free(b->e);
  BN_free(b->d);
  free(b);
}
int OSSL_PARAM_BLD_push_BN(OSSL_PARAM_BLD *b, const char *key, const BIGNUM *bn)
{
  BIGNUM **slot = !strcmp(key, "n") ? &b->n : !strcmp(key, "e") ? &b->e : !strcmp(key, "d") ? &b->d : NULL;
  if (!slot) return 0;
  BN_free(*slot);
  *slot = BN_dup(bn);
  return *slot != NULL;
}
OSSL_PARAM *OSSL_PARAM_BLD_to_param(OSSL_PARAM_BLD *b)
{
  OSSL_PARAM *p = calloc(1, sizeof *p);
  if (!p) return NULL;
  p->n = BN_dup(b->n);
  p->e = BN_dup(b->e);
  p->d = BN_dup(b->d);
  return p;
}
void OSSL_PARAM_free(OSSL_PARAM *p)
{
  if (!p) return;
  BN_free(p->n);
  BN_free(p->e);
  BN_free(p->d);
  free(p);
}

/* ---- contexts ------------------------------------------------------------- */
EVP_PKEY_CTX *EVP_PKEY_CTX_new(EVP_PKEY *k, void *e)
{
  (void)e;
  EVP_PKEY_CTX *c = k ? calloc(1, sizeof *c) : NULL;
  if (!c) return NULL;
  EVP_PKEY_up_ref(k);
  c->pkey = k;
  c->id = k->type;
  c->saltlen = -1;
  c->padding = 0;
  return c;
}
EVP_PKEY_CTX *EVP_PKEY_CTX_new_id(int id, void *e)
{
  (void)e;
  if (id != EVP_PKEY_RSA && id != EVP_PKEY_EC) return NULL;
  EVP_PKEY_CTX *c = calloc(1, sizeof *c);
  if (c) {
    c->id = id;
    c->saltlen = -1;
  }
  return c;
}
EVP_PKEY_CTX *EVP_PKEY_CTX_new_from_name(void *libctx, const char *name, const char *propq)
{
  (void)libctx;
  (void)propq;
  if (name && !strcasecmp(name, "RSA")) return EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
  if (name && !strcasecmp(name, "EC")) return EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
  return NULL;
}
void EVP_PKEY_CTX_free(EVP_PKEY_CTX *c)
{
  if (!c) return;
  EVP_PKEY_free(c->pkey);
  free(c);
}
int EVP_PKEY_CTX_set_rsa_padding(EVP_PKEY_CTX *c, int pad)
{
  if (!c || (pad != RSA_PKCS1_PADDING && pad != RSA_NO_PADDING && pad != RSA_PKCS1_OAEP_PADDING &&
             pad != RSA_PKCS1_PSS_PADDING))
    return 0;
  c->padding = pad;
  return 1;
}
int EVP_PKEY_CTX_set_rsa_oaep_md(EVP_PKEY_CTX *c, const EVP_MD *md)
{
  if (!c || !md) return 0;
  c->oaep_md = md;
  return 1;
}
int EVP_PKEY_CTX_set_rsa_mgf1_md(EVP_PKEY_CTX *c, const EVP_MD *md)
{
  if (!c || !md) return 0;
  c->mgf1_md = md;
  return 1;
}
int EVP_PKEY_CTX_set_rsa_pss_saltlen(EVP_PKEY_CTX *c, int len)
{
  if (!c) return 0;
  c->saltlen = len;
  return 1;
}
int EVP_PKEY_CTX_set_rsa_keygen_bits(EVP_PKEY_CTX *c, int bits)
{
  if (!c || bits < 512 || bits > 16384) return 0;
  c->bits = bits;
  return 1;
}
int EVP_PKEY_fromdata_init(EVP_PKEY_CTX *c)
{
  if (!c) return 0;
  c->op = LO_OP_FROMDATA;
  return 1;
}
int EVP_PKEY_fromdata(EVP_PKEY_CTX *c, EVP_PKEY **pk, int sel, OSSL_PARAM *params)
{
  (void)sel;
  if (!c || c->op != LO_OP_FROMDATA || c->id != EVP_PKEY_RSA || !params || !params->n || !params->e) return 0;
  EVP_PKEY *k = pkey_new(EVP_PKEY_RSA);
  if (!k || !rsa_load_public(k, &params->n->m, &params->e->m)) {
    EVP_PKEY_free(k);
    return 0;
  }
  *pk = k;
  return 1;
}
int EVP_PKEY_public_check(EVP_PKEY_CTX *c)
{
  EVP_PKEY *k = c ? c->pkey : NULL;
  if (!k || !k->has_pub) return 0;
  if (k->type == EVP_PKEY_RSA) return mbedtls_rsa_check_pubkey(&k->rsa) == 0;
  if (k->type != EVP_PKEY_EC || !k->grp) return 0;
  return mbedtls_ecp_check_pubkey(&k->grp->g, &k->q) == 0;
}
int EVP_PKEY_private_check(EVP_PKEY_CTX *c)
{
  EVP_PKEY *k = c ? c->pkey : NULL;
  if (!k || !k->has_priv) return 0;
  if (k->type == EVP_PKEY_RSA) return mbedtls_rsa_check_privkey(&k->rsa) == 0;
  if (k->type == EVP_PKEY_ED25519) return 1;
  if (k->type != EVP_PKEY_EC || !k->grp) return 0;
  if (mbedtls_ecp_check_privkey(&k->grp->g, &k->d)) return 0;
  if (!k->has_pub) return 1;
  mbedtls_ecp_point t;
  mbedtls_ecp_point_init(&t);
  int ok = mbedtls_ecp_mul(&k->grp->g, &t, &k->d, &k->grp->g.G, luna_ossl_rng, NULL) == 0 &&
           mbedtls_ecp_point_cmp(&t, &k->q) == 0;
  mbedtls_ecp_point_free(&t);
  return ok;
}
int EVP_PKEY_eq(const EVP_PKEY *a, const EVP_PKEY *b)
{
  unsigned char *x = NULL, *y = NULL;
  if (!a || !b) return 0;
  if (a == b) return 1;
  int la = i2d_PUBKEY((EVP_PKEY *)a, &x), lb = i2d_PUBKEY((EVP_PKEY *)b, &y);
  int same = la > 0 && la == lb && !memcmp(x, y, (size_t)la);
  OPENSSL_free(x);
  OPENSSL_free(y);
  return same ? 1 : 0;
}
PKCS8_PRIV_KEY_INFO *d2i_PKCS8_PRIV_KEY_INFO(PKCS8_PRIV_KEY_INFO **a, const unsigned char **pp, long len)
{
  EVP_PKEY *k = d2i_AutoPrivateKey(NULL, pp, len);
  if (k && a) {
    EVP_PKEY_free(*a);
    *a = k;
  }
  return k;
}
EVP_PKEY *EVP_PKCS82PKEY(const PKCS8_PRIV_KEY_INFO *p8)
{
  if (!p8 || !EVP_PKEY_up_ref((EVP_PKEY *)p8)) return NULL;
  return (EVP_PKEY *)p8;
}
int EVP_PKEY_keygen_init(EVP_PKEY_CTX *c)
{
  if (!c) return 0;
  c->op = LO_OP_KEYGEN;
  if (!c->bits) c->bits = 2048;
  return 1;
}
int EVP_PKEY_keygen(EVP_PKEY_CTX *c, EVP_PKEY **pk)
{
  if (!c || c->op != LO_OP_KEYGEN || !pk) return 0;
  EVP_PKEY *k = NULL;
  if (c->id == EVP_PKEY_RSA) {
    k = pkey_new(EVP_PKEY_RSA);
    if (!k || mbedtls_rsa_gen_key(&k->rsa, luna_ossl_rng, NULL, (unsigned)c->bits, 65537) != 0) {
      EVP_PKEY_free(k);
      return 0;
    }
    k->has_priv = k->has_pub = 1;
  } else if (c->id == EVP_PKEY_EC && c->pkey && c->pkey->grp) {
    k = pkey_new(EVP_PKEY_EC);
    if (!k) return 0;
    k->grp = lo_ec_group_dup(c->pkey->grp);
    if (!k->grp || mbedtls_ecp_gen_keypair(&k->grp->g, &k->d, &k->q, luna_ossl_rng, NULL) != 0) {
      EVP_PKEY_free(k);
      return 0;
    }
    k->has_priv = k->has_pub = 1;
  } else {
    return 0;
  }
  *pk = k;
  return 1;
}

/* ---- RSA padding ---------------------------------------------------------- */
static void mgf1(const EVP_MD *md, const uint8_t *seed, size_t slen, uint8_t *out, size_t olen)
{
  uint8_t h[64];
  for (uint32_t i = 0; (size_t)i * (size_t)md->size < olen; ++i) {
    uint8_t ctr[4] = { (uint8_t)(i >> 24), (uint8_t)(i >> 16), (uint8_t)(i >> 8), (uint8_t)i };
    union lo_mdstate s;
    lo_md_init(&s, md);
    lo_md_update(&s, md, seed, slen);
    lo_md_update(&s, md, ctr, 4);
    lo_md_final(&s, md, h);
    size_t off = (size_t)i * (size_t)md->size, take = olen - off < (size_t)md->size ? olen - off : (size_t)md->size;
    memcpy(out + off, h, take);
  }
}
static int rsa_pub_op(EVP_PKEY *k, const uint8_t *in, uint8_t *out)
{
  return mbedtls_rsa_public(&k->rsa, in, out) == 0;
}
static int rsa_priv_op(EVP_PKEY *k, const uint8_t *in, uint8_t *out)
{
  return k->has_priv && mbedtls_rsa_private(&k->rsa, luna_ossl_rng, NULL, in, out) == 0;
}
static int rsa_pad_type1(const uint8_t *t, size_t tl, uint8_t *em, size_t k)
{
  if (tl + 11 > k) return 0;
  em[0] = 0;
  em[1] = 1;
  memset(em + 2, 0xff, k - tl - 3);
  em[k - tl - 1] = 0;
  memcpy(em + k - tl, t, tl);
  return 1;
}
static int rsa_unpad_type1(const uint8_t *em, size_t k, const uint8_t **t, size_t *tl)
{
  if (k < 11 || em[0] != 0 || em[1] != 1) return 0;
  size_t i = 2;
  while (i < k && em[i] == 0xff) ++i;
  if (i < 10 || i >= k || em[i] != 0) return 0;
  *t = em + i + 1;
  *tl = k - i - 1;
  return 1;
}
static int digest_info(const EVP_MD *md, const uint8_t *h, size_t hl, struct lo_buf *out)
{
  const unsigned char *oid;
  int ol = lo_md_oid(md, &oid);
  struct lo_buf alg = { 0 }, top = { 0 };
  lo_buf_tlv(&alg, 0x06, oid, (size_t)ol);
  lo_buf_tlv(&alg, 0x05, NULL, 0);
  lo_buf_seq(&top, 0x30, &alg);
  lo_buf_tlv(&top, 0x04, h, hl);
  lo_buf_seq(out, 0x30, &top);
  return !out->err;
}
static int pss_salt_len(int opt, size_t hl, size_t emlen)
{
  if (opt == -1) return (int)hl;
  if (opt == -2 || opt == -3) return emlen >= hl + 2 ? (int)(emlen - hl - 2) : -1;
  return opt;
}
static int pss_encode(const EVP_MD *md, const EVP_MD *mgfmd, const uint8_t *mh, int saltopt, size_t nbits,
                      uint8_t *out, size_t k)
{
  size_t hl = (size_t)md->size, embits = nbits - 1, emlen = (embits + 7) / 8;
  int sl = pss_salt_len(saltopt, hl, emlen);
  if (sl < 0 || emlen < hl + (size_t)sl + 2) return 0;
  uint8_t salt[256], m1[8 + 64 + 256], h[64];
  if ((size_t)sl > sizeof salt) return 0;
  luna_ossl_rng(NULL, salt, (size_t)sl);
  memset(m1, 0, 8);
  memcpy(m1 + 8, mh, hl);
  memcpy(m1 + 8 + hl, salt, (size_t)sl);
  lo_md_oneshot(md, m1, 8 + hl + (size_t)sl, h);
  size_t dblen = emlen - hl - 1;
  uint8_t *db = malloc(dblen), *mask = malloc(dblen);
  if (!db || !mask) {
    free(db);
    free(mask);
    return 0;
  }
  memset(db, 0, dblen);
  db[dblen - (size_t)sl - 1] = 1;
  memcpy(db + dblen - (size_t)sl, salt, (size_t)sl);
  mgf1(mgfmd, h, hl, mask, dblen);
  for (size_t i = 0; i < dblen; ++i) db[i] ^= mask[i];
  db[0] &= (uint8_t)(0xff >> (8 * emlen - embits));
  memset(out, 0, k);
  memcpy(out + k - emlen, db, dblen);
  memcpy(out + k - emlen + dblen, h, hl);
  out[k - 1] = 0xbc;
  free(db);
  free(mask);
  return 1;
}
static int pss_verify(const EVP_MD *md, const EVP_MD *mgfmd, const uint8_t *mh, int saltopt, size_t nbits,
                      const uint8_t *em, size_t k)
{
  size_t hl = (size_t)md->size, embits = nbits - 1, emlen = (embits + 7) / 8;
  if (emlen > k || emlen < hl + 2 || em[k - 1] != 0xbc) return 0;
  for (size_t i = 0; i < k - emlen; ++i)
    if (em[i]) return 0;
  const uint8_t *mdb = em + k - emlen, *h = mdb + emlen - hl - 1;
  size_t dblen = emlen - hl - 1;
  if (mdb[0] & (uint8_t)~(0xff >> (8 * emlen - embits))) return 0;
  uint8_t *db = malloc(dblen), *mask = malloc(dblen);
  if (!db || !mask) {
    free(db);
    free(mask);
    return 0;
  }
  mgf1(mgfmd, h, hl, mask, dblen);
  for (size_t i = 0; i < dblen; ++i) db[i] = mdb[i] ^ mask[i];
  db[0] &= (uint8_t)(0xff >> (8 * emlen - embits));
  size_t i = 0;
  while (i < dblen && db[i] == 0) ++i;
  int ok = i < dblen && db[i] == 1;
  size_t sl = ok ? dblen - i - 1 : 0;
  if (ok && saltopt >= 0) ok = sl == (size_t)saltopt;
  else if (ok && saltopt == -1) ok = sl == hl;
  uint8_t m1[8 + 64 + 512], h2[64];
  if (ok && sl <= 512) {
    memset(m1, 0, 8);
    memcpy(m1 + 8, mh, hl);
    memcpy(m1 + 8 + hl, db + dblen - sl, sl);
    lo_md_oneshot(md, m1, 8 + hl + sl, h2);
    ok = memcmp(h, h2, hl) == 0;
  } else {
    ok = 0;
  }
  free(db);
  free(mask);
  return ok;
}

/* ---- ECDSA DER -------------------------------------------------------------- */
static int ecdsa_sign_hash(EVP_PKEY *k, const uint8_t *h, size_t hl, uint8_t *sig, size_t *siglen)
{
  mbedtls_mpi r, s;
  mbedtls_mpi_init(&r);
  mbedtls_mpi_init(&s);
  int ok = k->has_priv &&
           mbedtls_ecdsa_sign(&k->grp->g, &r, &s, &k->d, h, hl, luna_ossl_rng, NULL) == 0;
  if (ok) {
    struct lo_buf in = { 0 }, out = { 0 };
    lo_buf_mpi(&in, &r);
    lo_buf_mpi(&in, &s);
    lo_buf_seq(&out, 0x30, &in);
    ok = !out.err && out.n <= *siglen;
    if (ok) {
      memcpy(sig, out.p, out.n);
      *siglen = out.n;
    }
    lo_buf_free(&out);
  }
  mbedtls_mpi_free(&r);
  mbedtls_mpi_free(&s);
  return ok;
}
static int ecdsa_verify_hash(EVP_PKEY *k, const uint8_t *h, size_t hl, const uint8_t *sig, size_t siglen)
{
  struct lo_der r = { sig, sig + siglen }, seq, a, b;
  mbedtls_mpi rr, ss;
  mbedtls_mpi_init(&rr);
  mbedtls_mpi_init(&ss);
  int ok = k->has_pub && lo_der_expect(&r, 0x30, &seq) && r.p == r.end && lo_der_expect(&seq, 0x02, &a) &&
           lo_der_expect(&seq, 0x02, &b) && seq.p == seq.end &&
           mbedtls_mpi_read_binary(&rr, a.p, (size_t)(a.end - a.p)) == 0 &&
           mbedtls_mpi_read_binary(&ss, b.p, (size_t)(b.end - b.p)) == 0 &&
           mbedtls_ecdsa_verify(&k->grp->g, h, hl, &k->q, &rr, &ss) == 0;
  mbedtls_mpi_free(&rr);
  mbedtls_mpi_free(&ss);
  return ok;
}

/* ---- sign / verify a digest ----------------------------------------------- */
static int ctx_padding(EVP_PKEY_CTX *c)
{
  if (c->padding) return c->padding;
  return c->pkey && c->pkey->pss ? RSA_PKCS1_PSS_PADDING : RSA_PKCS1_PADDING;
}
int lo_pkey_sign_hash(EVP_PKEY_CTX *c, const EVP_MD *md, const unsigned char *h, size_t hl, unsigned char *sig,
                      size_t *siglen)
{
  EVP_PKEY *k = c->pkey;
  if (k->type == EVP_PKEY_EC) return ecdsa_sign_hash(k, h, hl, sig, siglen);
  if (k->type != EVP_PKEY_RSA || !md) return 0;
  size_t kl = mbedtls_rsa_get_len(&k->rsa);
  if (*siglen < kl) return 0;
  uint8_t *em = malloc(kl);
  if (!em) return 0;
  int ok;
  if (ctx_padding(c) == RSA_PKCS1_PSS_PADDING) {
    ok = pss_encode(md, c->mgf1_md ? c->mgf1_md : md, h, c->saltlen, mbedtls_rsa_get_bitlen(&k->rsa), em, kl);
  } else {
    struct lo_buf di = { 0 };
    ok = digest_info(md, h, hl, &di) && rsa_pad_type1(di.p, di.n, em, kl);
    lo_buf_free(&di);
  }
  ok = ok && rsa_priv_op(k, em, sig);
  if (ok) *siglen = kl;
  free(em);
  return ok;
}
int lo_pkey_verify_hash(EVP_PKEY_CTX *c, const EVP_MD *md, const unsigned char *h, size_t hl,
                        const unsigned char *sig, size_t siglen)
{
  EVP_PKEY *k = c->pkey;
  if (k->type == EVP_PKEY_EC) return ecdsa_verify_hash(k, h, hl, sig, siglen);
  if (k->type != EVP_PKEY_RSA || !md || !k->has_pub) return 0;
  size_t kl = mbedtls_rsa_get_len(&k->rsa);
  if (siglen != kl) return 0;
  uint8_t *em = malloc(kl), *want = malloc(kl);
  int ok = em && want && rsa_pub_op(k, sig, em);
  if (ok && ctx_padding(c) == RSA_PKCS1_PSS_PADDING) {
    ok = pss_verify(md, c->mgf1_md ? c->mgf1_md : md, h, c->saltlen, mbedtls_rsa_get_bitlen(&k->rsa), em, kl);
  } else if (ok) {
    struct lo_buf di = { 0 };
    ok = digest_info(md, h, hl, &di) && rsa_pad_type1(di.p, di.n, want, kl) && !memcmp(em, want, kl);
    lo_buf_free(&di);
  }
  free(em);
  free(want);
  return ok;
}

/* ---- EVP_PKEY_sign / verify / encrypt / decrypt on raw data ----------- */
int EVP_PKEY_sign_init(EVP_PKEY_CTX *c)
{
  if (!c || !c->pkey) return 0;
  c->op = LO_OP_SIGN;
  return 1;
}
int EVP_PKEY_verify_init(EVP_PKEY_CTX *c)
{
  if (!c || !c->pkey) return 0;
  c->op = LO_OP_VERIFY;
  return 1;
}
int EVP_PKEY_verify_recover_init(EVP_PKEY_CTX *c)
{
  if (!c || !c->pkey) return 0;
  c->op = LO_OP_RECOVER;
  return 1;
}
int EVP_PKEY_encrypt_init(EVP_PKEY_CTX *c)
{
  if (!c || !c->pkey) return 0;
  c->op = LO_OP_ENCRYPT;
  return 1;
}
int EVP_PKEY_decrypt_init(EVP_PKEY_CTX *c)
{
  if (!c || !c->pkey) return 0;
  c->op = LO_OP_DECRYPT;
  return 1;
}
int EVP_PKEY_sign(EVP_PKEY_CTX *c, unsigned char *sig, size_t *siglen, const unsigned char *tbs, size_t tbslen)
{
  if (!c || c->op != LO_OP_SIGN || !siglen) return 0;
  EVP_PKEY *k = c->pkey;
  if (k->type == EVP_PKEY_EC) {
    if (!sig) {
      *siglen = (size_t)ec_sig_max(k);
      return 1;
    }
    return ecdsa_sign_hash(k, tbs, tbslen, sig, siglen);
  }
  if (k->type != EVP_PKEY_RSA) return 0;
  size_t kl = mbedtls_rsa_get_len(&k->rsa);
  if (!sig) {
    *siglen = kl;
    return 1;
  }
  uint8_t *em = malloc(kl);
  int ok = em && *siglen >= kl;
  if (ok) {
    if (c->padding == RSA_NO_PADDING) {
      ok = tbslen == kl;
      if (ok) memcpy(em, tbs, kl);
    } else {
      ok = rsa_pad_type1(tbs, tbslen, em, kl);
    }
  }
  ok = ok && rsa_priv_op(k, em, sig);
  if (ok) *siglen = kl;
  free(em);
  return ok;
}
int EVP_PKEY_verify(EVP_PKEY_CTX *c, const unsigned char *sig, size_t siglen, const unsigned char *tbs, size_t tbslen)
{
  if (!c || c->op != LO_OP_VERIFY) return 0;
  EVP_PKEY *k = c->pkey;
  if (k->type == EVP_PKEY_EC) return ecdsa_verify_hash(k, tbs, tbslen, sig, siglen);
  if (k->type != EVP_PKEY_RSA) return 0;
  size_t kl = mbedtls_rsa_get_len(&k->rsa);
  if (siglen != kl) return 0;
  uint8_t *em = malloc(kl), *want = malloc(kl);
  int ok = em && want && rsa_pub_op(k, sig, em) && rsa_pad_type1(tbs, tbslen, want, kl) && !memcmp(em, want, kl);
  free(em);
  free(want);
  return ok;
}
int EVP_PKEY_verify_recover(EVP_PKEY_CTX *c, unsigned char *out, size_t *outlen, const unsigned char *sig, size_t siglen)
{
  if (!c || c->op != LO_OP_RECOVER || c->pkey->type != EVP_PKEY_RSA) return 0;
  size_t kl = mbedtls_rsa_get_len(&c->pkey->rsa);
  if (!out) {
    *outlen = kl;
    return 1;
  }
  if (siglen != kl) return 0;
  uint8_t *em = malloc(kl);
  const uint8_t *t = NULL;
  size_t tl = 0;
  int ok = em && rsa_pub_op(c->pkey, sig, em) && rsa_unpad_type1(em, kl, &t, &tl) && tl <= *outlen;
  if (ok) {
    memcpy(out, t, tl);
    *outlen = tl;
  }
  free(em);
  return ok;
}
int EVP_PKEY_encrypt(EVP_PKEY_CTX *c, unsigned char *out, size_t *outlen, const unsigned char *in, size_t inlen)
{
  if (!c || c->op != LO_OP_ENCRYPT || c->pkey->type != EVP_PKEY_RSA || !c->pkey->has_pub) return 0;
  EVP_PKEY *k = c->pkey;
  size_t kl = mbedtls_rsa_get_len(&k->rsa);
  if (!out) {
    *outlen = kl;
    return 1;
  }
  if (*outlen < kl) return 0;
  uint8_t *em = malloc(kl);
  int ok = em != NULL;
  int pad = c->padding ? c->padding : RSA_PKCS1_PADDING;
  if (ok && pad == RSA_NO_PADDING) {
    ok = inlen == kl;
    if (ok) memcpy(em, in, kl);
  } else if (ok && pad == RSA_PKCS1_PADDING) {
    ok = inlen + 11 <= kl;
    if (ok) {
      em[0] = 0;
      em[1] = 2;
      size_t pl = kl - inlen - 3;
      luna_ossl_rng(NULL, em + 2, pl);
      for (size_t i = 0; i < pl; ++i)
        while (em[2 + i] == 0) luna_ossl_rng(NULL, em + 2 + i, 1);
      em[2 + pl] = 0;
      memcpy(em + 3 + pl, in, inlen);
    }
  } else if (ok && pad == RSA_PKCS1_OAEP_PADDING) {
    const EVP_MD *md = c->oaep_md ? c->oaep_md : EVP_sha1(), *mg = c->mgf1_md ? c->mgf1_md : md;
    size_t hl = (size_t)md->size, dbl = kl - hl - 1;
    ok = kl >= 2 * hl + 2 && inlen <= kl - 2 * hl - 2;
    if (ok) {
      uint8_t *mask = malloc(dbl);
      ok = mask != NULL;
      if (ok) {
        uint8_t *seed = em + 1, *db = em + 1 + hl;
        em[0] = 0;
        luna_ossl_rng(NULL, seed, hl);
        lo_md_oneshot(md, "", 0, db);
        memset(db + hl, 0, dbl - hl - inlen - 1);
        db[dbl - inlen - 1] = 1;
        memcpy(db + dbl - inlen, in, inlen);
        mgf1(mg, seed, hl, mask, dbl);
        for (size_t i = 0; i < dbl; ++i) db[i] ^= mask[i];
        mgf1(mg, db, dbl, mask, hl);
        for (size_t i = 0; i < hl; ++i) seed[i] ^= mask[i];
        free(mask);
      }
    }
  } else if (ok) {
    ok = 0;
  }
  ok = ok && rsa_pub_op(k, em, out);
  if (ok) *outlen = kl;
  free(em);
  return ok;
}
int EVP_PKEY_decrypt(EVP_PKEY_CTX *c, unsigned char *out, size_t *outlen, const unsigned char *in, size_t inlen)
{
  if (!c || c->op != LO_OP_DECRYPT || c->pkey->type != EVP_PKEY_RSA || !c->pkey->has_priv) return 0;
  EVP_PKEY *k = c->pkey;
  size_t kl = mbedtls_rsa_get_len(&k->rsa);
  if (!out) {
    *outlen = kl;
    return 1;
  }
  if (inlen != kl) return 0;
  uint8_t *em = malloc(kl);
  if (!em) return 0;
  int ok = rsa_priv_op(k, in, em), pad = c->padding ? c->padding : RSA_PKCS1_PADDING;
  const uint8_t *msg = NULL;
  size_t ml = 0;
  if (ok && pad == RSA_NO_PADDING) {
    msg = em;
    ml = kl;
  } else if (ok && pad == RSA_PKCS1_PADDING) {
    size_t i = 2;
    ok = kl >= 11 && em[0] == 0 && em[1] == 2;
    while (ok && i < kl && em[i] != 0) ++i;
    ok = ok && i < kl && i >= 10;
    if (ok) {
      msg = em + i + 1;
      ml = kl - i - 1;
    }
  } else if (ok && pad == RSA_PKCS1_OAEP_PADDING) {
    const EVP_MD *md = c->oaep_md ? c->oaep_md : EVP_sha1(), *mg = c->mgf1_md ? c->mgf1_md : md;
    size_t hl = (size_t)md->size, dbl = kl - hl - 1;
    ok = kl >= 2 * hl + 2 && em[0] == 0;
    uint8_t *mask = ok ? malloc(dbl) : NULL;
    if (ok && !mask) ok = 0;
    if (ok) {
      uint8_t *seed = em + 1, *db = em + 1 + hl, lh[64];
      mgf1(mg, db, dbl, mask, hl);
      for (size_t i = 0; i < hl; ++i) seed[i] ^= mask[i];
      mgf1(mg, seed, hl, mask, dbl);
      for (size_t i = 0; i < dbl; ++i) db[i] ^= mask[i];
      lo_md_oneshot(md, "", 0, lh);
      uint8_t bad = 0;
      for (size_t i = 0; i < hl; ++i) bad |= db[i] ^ lh[i];
      size_t i = hl;
      while (i < dbl && db[i] == 0) ++i;
      ok = !bad && i < dbl && db[i] == 1;
      if (ok) {
        msg = db + i + 1;
        ml = dbl - i - 1;
      }
    }
    free(mask);
  } else {
    ok = 0;
  }
  if (ok && ml <= *outlen) {
    memcpy(out, msg, ml);
    *outlen = ml;
  } else {
    ok = 0;
  }
  OPENSSL_cleanse(em, kl);
  free(em);
  return ok;
}

/* ---- EVP_DigestSign / EVP_DigestVerify ----------------------------------- */
static int sign_init(EVP_MD_CTX *c, EVP_PKEY_CTX **pctx, const EVP_MD *md, EVP_PKEY *k, int mode)
{
  if (!c || !k) return 0;
  if (pctx) *pctx = NULL;
  EVP_PKEY_up_ref(k);
  EVP_PKEY_free(c->pkey);
  c->pkey = k;
  EVP_PKEY_CTX_free(c->pctx);
  c->pctx = NULL;
  c->mode = mode;
  if (k->type == EVP_PKEY_HMAC) {
    if (!md || mode != 2) return 0;
    return lo_hmac_begin(c, md, k->raw, k->rawlen);
  }
  c->pctx = EVP_PKEY_CTX_new(k, NULL);
  if (!c->pctx) return 0;
  c->pctx->op = mode == 2 ? LO_OP_SIGN : LO_OP_VERIFY;
  if (k->type == EVP_PKEY_ED25519) {
    c->md = NULL;
    return 1;
  }
  if (!md) return 0;
  c->pctx->sig_md = md;
  c->md = md;
  lo_md_init(&c->st, md);
  c->started = 1;
  if (pctx) *pctx = c->pctx;
  return 1;
}
int EVP_DigestSignInit(EVP_MD_CTX *c, EVP_PKEY_CTX **pctx, const EVP_MD *t, void *e, EVP_PKEY *k)
{
  (void)e;
  return sign_init(c, pctx, t, k, 2);
}
int EVP_DigestVerifyInit(EVP_MD_CTX *c, EVP_PKEY_CTX **pctx, const EVP_MD *t, void *e, EVP_PKEY *k)
{
  (void)e;
  return sign_init(c, pctx, t, k, 3);
}
int EVP_DigestSignUpdate(EVP_MD_CTX *c, const void *d, size_t n)
{
  if (!c || !c->md || !c->started) return 0;
  lo_md_update(&c->st, c->md, d, n);
  return 1;
}
int EVP_DigestSignFinal(EVP_MD_CTX *c, unsigned char *sig, size_t *siglen)
{
  if (!c || !c->started || (c->mode != 1 && c->mode != 2) || !siglen) return 0;
  if (c->mode == 1) {
    if (sig && *siglen < (size_t)c->md->size) return 0;
    return lo_hmac_end(c, sig, siglen);
  }
  if (!sig) {
    *siglen = (size_t)EVP_PKEY_get_size(c->pkey);
    return 1;
  }
  union lo_mdstate copy = c->st;
  uint8_t h[64];
  lo_md_final(&copy, c->md, h);
  return lo_pkey_sign_hash(c->pctx, c->md, h, (size_t)c->md->size, sig, siglen);
}
int EVP_DigestSign(EVP_MD_CTX *c, unsigned char *sig, size_t *siglen, const unsigned char *tbs, size_t tbslen)
{
  if (!c || !c->pkey || c->mode != 2 || !siglen) return 0;
  if (c->pkey->type == EVP_PKEY_ED25519) {
    if (!sig) {
      *siglen = 64;
      return 1;
    }
    return *siglen >= 64 && c->pkey->has_priv &&
           lo_ed25519_sign(c->pkey->ed_seed, c->pkey->ed_pub, tbs, tbslen, sig) && ((*siglen = 64), 1);
  }
  if (!sig) {
    *siglen = (size_t)EVP_PKEY_get_size(c->pkey);
    return 1;
  }
  return EVP_DigestSignUpdate(c, tbs, tbslen) && EVP_DigestSignFinal(c, sig, siglen);
}
int EVP_DigestVerify(EVP_MD_CTX *c, const unsigned char *sig, size_t siglen, const unsigned char *tbs, size_t tbslen)
{
  if (!c || !c->pkey || c->mode != 3) return 0;
  if (c->pkey->type == EVP_PKEY_ED25519)
    return siglen == 64 && lo_ed25519_verify(c->pkey->ed_pub, tbs, tbslen, sig);
  if (!c->started) return 0;
  union lo_mdstate copy = c->st;
  uint8_t h[64];
  lo_md_update(&copy, c->md, tbs, tbslen);
  lo_md_final(&copy, c->md, h);
  return lo_pkey_verify_hash(c->pctx, c->md, h, (size_t)c->md->size, sig, siglen);
}

int EVP_PKEY_bits(const EVP_PKEY *k)
{
  if (!k) return 0;
  if (k->type == EVP_PKEY_RSA) return (int)mbedtls_mpi_bitlen(&k->rsa.N);
  if (k->type == EVP_PKEY_EC && k->grp) return (int)mbedtls_mpi_bitlen(&k->grp->g.N);
  if (k->type == EVP_PKEY_ED25519) return 256;
  return 0;
}
