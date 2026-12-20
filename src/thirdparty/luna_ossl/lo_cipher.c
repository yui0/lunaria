/* luna_ossl: EVP_CIPHER (AES, DES, 3DES, RC4, AES key wrap) and DES_*.
 * SPDX-License-Identifier: Apache-2.0 */
#include "lo_internal.h"

enum { K_AES, K_DES, K_DES3, K_RC4 };
enum { M_ECB, M_CBC, M_CTR, M_OFB, M_GCM, M_WRAP, M_STREAM };
struct evp_cipher_st { int kind, mode, keylen, ivlen, block; };

static const struct evp_cipher_st C_AES_ECB[3] = { { K_AES, M_ECB, 16, 0, 16 }, { K_AES, M_ECB, 24, 0, 16 }, { K_AES, M_ECB, 32, 0, 16 } };
static const struct evp_cipher_st C_AES_CBC[3] = { { K_AES, M_CBC, 16, 16, 16 }, { K_AES, M_CBC, 24, 16, 16 }, { K_AES, M_CBC, 32, 16, 16 } };
static const struct evp_cipher_st C_AES_CTR[3] = { { K_AES, M_CTR, 16, 16, 1 }, { K_AES, M_CTR, 24, 16, 1 }, { K_AES, M_CTR, 32, 16, 1 } };
static const struct evp_cipher_st C_AES_OFB[3] = { { K_AES, M_OFB, 16, 16, 1 }, { K_AES, M_OFB, 24, 16, 1 }, { K_AES, M_OFB, 32, 16, 1 } };
static const struct evp_cipher_st C_AES_GCM[3] = { { K_AES, M_GCM, 16, 12, 1 }, { K_AES, M_GCM, 24, 12, 1 }, { K_AES, M_GCM, 32, 12, 1 } };
static const struct evp_cipher_st C_WRAP = { K_AES, M_WRAP, 32, 8, 8 };
static const struct evp_cipher_st C_DES_ECB = { K_DES, M_ECB, 8, 0, 8 }, C_DES_CBC = { K_DES, M_CBC, 8, 8, 8 };
static const struct evp_cipher_st C_DES3_ECB = { K_DES3, M_ECB, 24, 0, 8 }, C_DES3_CBC = { K_DES3, M_CBC, 24, 8, 8 };
static const struct evp_cipher_st C_RC4 = { K_RC4, M_STREAM, 16, 0, 1 };

const EVP_CIPHER *EVP_aes_128_ecb(void) { return &C_AES_ECB[0]; }
const EVP_CIPHER *EVP_aes_192_ecb(void) { return &C_AES_ECB[1]; }
const EVP_CIPHER *EVP_aes_256_ecb(void) { return &C_AES_ECB[2]; }
const EVP_CIPHER *EVP_aes_128_cbc(void) { return &C_AES_CBC[0]; }
const EVP_CIPHER *EVP_aes_192_cbc(void) { return &C_AES_CBC[1]; }
const EVP_CIPHER *EVP_aes_256_cbc(void) { return &C_AES_CBC[2]; }
const EVP_CIPHER *EVP_aes_128_ctr(void) { return &C_AES_CTR[0]; }
const EVP_CIPHER *EVP_aes_192_ctr(void) { return &C_AES_CTR[1]; }
const EVP_CIPHER *EVP_aes_256_ctr(void) { return &C_AES_CTR[2]; }
const EVP_CIPHER *EVP_aes_128_ofb(void) { return &C_AES_OFB[0]; }
const EVP_CIPHER *EVP_aes_192_ofb(void) { return &C_AES_OFB[1]; }
const EVP_CIPHER *EVP_aes_256_ofb(void) { return &C_AES_OFB[2]; }
const EVP_CIPHER *EVP_aes_128_gcm(void) { return &C_AES_GCM[0]; }
const EVP_CIPHER *EVP_aes_192_gcm(void) { return &C_AES_GCM[1]; }
const EVP_CIPHER *EVP_aes_256_gcm(void) { return &C_AES_GCM[2]; }
const EVP_CIPHER *EVP_aes_256_wrap(void) { return &C_WRAP; }
const EVP_CIPHER *EVP_des_ecb(void) { return &C_DES_ECB; }
const EVP_CIPHER *EVP_des_cbc(void) { return &C_DES_CBC; }
const EVP_CIPHER *EVP_des_ede3_ecb(void) { return &C_DES3_ECB; }
const EVP_CIPHER *EVP_des_ede3_cbc(void) { return &C_DES3_CBC; }
const EVP_CIPHER *EVP_rc4(void) { return &C_RC4; }

struct rc4_state { uint8_t s[256]; uint8_t i, j; };

struct evp_cipher_ctx_st {
  const EVP_CIPHER *c;
  int enc, padding, flags;
  int have_key, started;
  /* GCM takes an arbitrary IV length (JCE callers may use more than one
   * block, e.g. a 36-byte identifier); the other modes stay within 16. */
  uint8_t iv[128];
  int ivlen;
  union {
    mbedtls_aes_context aes;
    mbedtls_des_context des;
    mbedtls_des3_context des3;
    mbedtls_gcm_context gcm;
    struct rc4_state rc4;
  } k;
  uint8_t buf[32];
  int buflen;
  size_t off;                     /* CTR / OFB position inside the block */
  uint8_t stream[16];             /* CTR keystream block */
  uint8_t tag[16];
  int have_tag;                   /* GCM decrypt: tag supplied */
  uint8_t want_tag[16];
};

EVP_CIPHER_CTX *EVP_CIPHER_CTX_new(void)
{
  EVP_CIPHER_CTX *c = calloc(1, sizeof *c);
  if (c) c->padding = 1;
  return c;
}
static void ctx_wipe(EVP_CIPHER_CTX *c)
{
  if (c->c && c->c->kind == K_AES && c->c->mode == M_GCM) mbedtls_gcm_free(&c->k.gcm);
}
void EVP_CIPHER_CTX_free(EVP_CIPHER_CTX *c)
{
  if (!c) return;
  ctx_wipe(c);
  OPENSSL_cleanse(c, sizeof *c);
  free(c);
}
int EVP_CIPHER_CTX_copy(EVP_CIPHER_CTX *out, const EVP_CIPHER_CTX *in)
{
  if (!out || !in) return 0;
  ctx_wipe(out);
  *out = *in;                    /* every state here is a plain struct */
  return 1;
}
void EVP_CIPHER_CTX_set_flags(EVP_CIPHER_CTX *c, int flags) { c->flags |= flags; }
int EVP_CIPHER_CTX_set_padding(EVP_CIPHER_CTX *c, int pad)
{
  c->padding = pad != 0;
  return 1;
}
int EVP_CIPHER_CTX_get_iv_length(const EVP_CIPHER_CTX *c)
{
  return c && c->c ? (c->c->mode == M_GCM ? c->ivlen : c->c->ivlen) : 0;
}

static int gcm_begin(EVP_CIPHER_CTX *c)
{
  if (!c->have_key || !c->started) return 1;
  return mbedtls_gcm_starts(&c->k.gcm, c->enc ? MBEDTLS_GCM_ENCRYPT : MBEDTLS_GCM_DECRYPT, c->iv,
                            (size_t)c->ivlen) == 0;
}

int EVP_CIPHER_CTX_ctrl(EVP_CIPHER_CTX *c, int type, int arg, void *ptr)
{
  if (!c || !c->c || c->c->mode != M_GCM) return 0;
  switch (type) {
  case EVP_CTRL_AEAD_SET_IVLEN:
    if (arg < 1 || arg > (int)sizeof(c->iv)) return 0;
    c->ivlen = arg;
    return 1;
  case EVP_CTRL_AEAD_SET_TAG:
    if (c->enc || arg != 16 || !ptr) return 0;
    memcpy(c->want_tag, ptr, 16);
    c->have_tag = 1;
    return 1;
  case EVP_CTRL_AEAD_GET_TAG:
    if (!c->enc || arg < 1 || arg > 16 || !ptr) return 0;
    memcpy(ptr, c->tag, (size_t)arg);
    return 1;
  }
  return 0;
}

static void rc4_setkey(struct rc4_state *r, const uint8_t *key, int len)
{
  for (int i = 0; i < 256; ++i) r->s[i] = (uint8_t)i;
  int j = 0;
  for (int i = 0; i < 256; ++i) {
    j = (j + r->s[i] + key[i % len]) & 255;
    uint8_t t = r->s[i];
    r->s[i] = r->s[j];
    r->s[j] = t;
  }
  r->i = r->j = 0;
}

int EVP_CipherInit_ex(EVP_CIPHER_CTX *c, const EVP_CIPHER *type, void *impl, const unsigned char *key,
                      const unsigned char *iv, int enc)
{
  (void)impl;
  if (!c) return 0;
  if (type) {
    ctx_wipe(c);
    int pad = c->padding, flags = c->flags;
    memset(c, 0, sizeof *c);
    c->padding = pad;
    c->flags = flags;
    c->c = type;
    c->ivlen = type->ivlen;
    c->enc = 1;
  }
  if (!c->c) return 0;
  if (enc >= 0) c->enc = enc != 0;
  const EVP_CIPHER *t = c->c;
  if (iv && t->mode != M_ECB && t->mode != M_STREAM) memcpy(c->iv, iv, (size_t)(t->mode == M_GCM ? c->ivlen : t->ivlen));
  if (iv && t->mode == M_CTR) {
    c->off = 0;
  }
  if (key) {
    int ok = 1;
    switch (t->kind) {
    case K_AES:
      if (t->mode == M_GCM) {
        mbedtls_gcm_init(&c->k.gcm);
        ok = mbedtls_gcm_setkey(&c->k.gcm, MBEDTLS_CIPHER_ID_AES, key, (unsigned)t->keylen * 8) == 0;
      } else {
        mbedtls_aes_init(&c->k.aes);
        int dec = (t->mode == M_ECB || t->mode == M_CBC || t->mode == M_WRAP) && !c->enc;
        ok = (dec ? mbedtls_aes_setkey_dec(&c->k.aes, key, (unsigned)t->keylen * 8)
                  : mbedtls_aes_setkey_enc(&c->k.aes, key, (unsigned)t->keylen * 8)) == 0;
      }
      break;
    case K_DES:
      mbedtls_des_init(&c->k.des);
      ok = (c->enc ? mbedtls_des_setkey_enc(&c->k.des, key) : mbedtls_des_setkey_dec(&c->k.des, key)) == 0;
      break;
    case K_DES3:
      mbedtls_des3_init(&c->k.des3);
      ok = (c->enc ? mbedtls_des3_set3key_enc(&c->k.des3, key) : mbedtls_des3_set3key_dec(&c->k.des3, key)) == 0;
      break;
    case K_RC4: rc4_setkey(&c->k.rc4, key, t->keylen); break;
    }
    if (!ok) return 0;
    c->have_key = 1;
    c->started = 1;
    c->buflen = 0;
    if (t->mode == M_WRAP && !iv) memset(c->iv, 0xA6, 8);
  }
  if (t->mode == M_GCM && c->have_key && (key || iv)) return gcm_begin(c);
  return 1;
}
int EVP_EncryptInit_ex(EVP_CIPHER_CTX *c, const EVP_CIPHER *t, void *impl, const unsigned char *key,
                       const unsigned char *iv)
{
  return EVP_CipherInit_ex(c, t, impl, key, iv, 1);
}
int EVP_DecryptInit_ex(EVP_CIPHER_CTX *c, const EVP_CIPHER *t, void *impl, const unsigned char *key,
                       const unsigned char *iv)
{
  return EVP_CipherInit_ex(c, t, impl, key, iv, 0);
}

static void blocks(EVP_CIPHER_CTX *c, const uint8_t *in, uint8_t *out, size_t n)
{
  const EVP_CIPHER *t = c->c;
  const int bs = t->block;
  if (t->mode == M_CBC) {
    int mode = c->enc ? 1 : 0;
    if (t->kind == K_AES) mbedtls_aes_crypt_cbc(&c->k.aes, mode, n * 16, c->iv, in, out);
    else if (t->kind == K_DES) mbedtls_des_crypt_cbc(&c->k.des, mode, n * 8, c->iv, in, out);
    else mbedtls_des3_crypt_cbc(&c->k.des3, mode, n * 8, c->iv, in, out);
    return;
  }
  for (size_t i = 0; i < n; ++i) {                   /* ECB */
    if (t->kind == K_AES) mbedtls_aes_crypt_ecb(&c->k.aes, c->enc ? 1 : 0, in + i * 16, out + i * 16);
    else if (t->kind == K_DES) mbedtls_des_crypt_ecb(&c->k.des, in + i * 8, out + i * 8);
    else mbedtls_des3_crypt_ecb(&c->k.des3, in + i * 8, out + i * 8);
  }
  (void)bs;
}

static int wrap_run(EVP_CIPHER_CTX *c, uint8_t *out, int *outl, const uint8_t *in, int inl)
{
  if (!(c->flags & EVP_CIPHER_CTX_FLAG_WRAP_ALLOW) || inl < 16 || (inl & 7)) return 0;
  uint8_t a[8], b[16];
  if (c->enc) {
    int n = inl / 8;
    memcpy(a, c->iv, 8);
    memmove(out + 8, in, (size_t)inl);
    for (int j = 0; j < 6; ++j)
      for (int i = 1; i <= n; ++i) {
        memcpy(b, a, 8);
        memcpy(b + 8, out + 8 * i, 8);
        mbedtls_aes_crypt_ecb(&c->k.aes, 1, b, b);
        uint64_t t = (uint64_t)n * (uint64_t)j + (uint64_t)i;
        for (int k = 0; k < 8; ++k) a[k] = b[k] ^ (uint8_t)(t >> (56 - 8 * k));
        memcpy(out + 8 * i, b + 8, 8);
      }
    memcpy(out, a, 8);
    *outl = inl + 8;
    return 1;
  }
  int n = inl / 8 - 1;
  memcpy(a, in, 8);
  memmove(out, in + 8, (size_t)(inl - 8));
  for (int j = 5; j >= 0; --j)
    for (int i = n; i >= 1; --i) {
      uint64_t t = (uint64_t)n * (uint64_t)j + (uint64_t)i;
      for (int k = 0; k < 8; ++k) b[k] = a[k] ^ (uint8_t)(t >> (56 - 8 * k));
      memcpy(b + 8, out + 8 * (i - 1), 8);
      mbedtls_aes_crypt_ecb(&c->k.aes, 0, b, b);
      memcpy(a, b, 8);
      memcpy(out + 8 * (i - 1), b + 8, 8);
    }
  *outl = inl - 8;
  uint8_t diff = 0;
  for (int k = 0; k < 8; ++k) diff |= a[k] ^ c->iv[k];
  return diff == 0;
}

int EVP_CipherUpdate(EVP_CIPHER_CTX *c, unsigned char *out, int *outl, const unsigned char *in, int inl)
{
  if (!c || !c->c || !c->have_key || inl < 0) return 0;
  const EVP_CIPHER *t = c->c;
  *outl = 0;
  switch (t->mode) {
  case M_GCM: {
    if (!out) {                                      /* AAD */
      return inl == 0 || mbedtls_gcm_update_ad(&c->k.gcm, in, (size_t)inl) == 0;
    }
    size_t n = 0;
    if (inl && mbedtls_gcm_update(&c->k.gcm, in, (size_t)inl, out, (size_t)inl, &n) != 0) return 0;
    *outl = (int)n;
    return 1;
  }
  case M_CTR:
    if (inl && mbedtls_aes_crypt_ctr(&c->k.aes, (size_t)inl, &c->off, c->iv, c->stream, in, out) != 0) return 0;
    *outl = inl;
    return 1;
  case M_OFB:
    if (inl && mbedtls_aes_crypt_ofb(&c->k.aes, (size_t)inl, &c->off, c->iv, in, out) != 0) return 0;
    *outl = inl;
    return 1;
  case M_STREAM: {
    struct rc4_state *r = &c->k.rc4;
    for (int i = 0; i < inl; ++i) {
      r->i++;
      r->j = (uint8_t)(r->j + r->s[r->i]);
      uint8_t tmp = r->s[r->i];
      r->s[r->i] = r->s[r->j];
      r->s[r->j] = tmp;
      out[i] = in[i] ^ r->s[(uint8_t)(r->s[r->i] + r->s[r->j])];
    }
    *outl = inl;
    return 1;
  }
  case M_WRAP:
    return wrap_run(c, out, outl, in, inl);
  }
  /* ECB / CBC with a partial-block buffer, OpenSSL's rules. */
  const int bs = t->block;
  const int hold_last = !c->enc && c->padding;       /* keep a block back for unpadding */
  uint8_t *dst = out;
  const uint8_t *src = in;
  int left = inl;
  if (c->buflen) {
    int take = bs - c->buflen < left ? bs - c->buflen : left;
    memcpy(c->buf + c->buflen, src, (size_t)take);
    c->buflen += take;
    src += take;
    left -= take;
    if (c->buflen == bs && (!hold_last || left > 0)) {
      blocks(c, c->buf, dst, 1);
      dst += bs;
      c->buflen = 0;
    } else {
      return 1;
    }
  }
  int whole = left / bs;
  if (hold_last && whole > 0 && left % bs == 0) whole--;     /* leave the final block */
  if (whole) {
    blocks(c, src, dst, (size_t)whole);
    dst += whole * bs;
    src += whole * bs;
    left -= whole * bs;
  }
  if (left) {
    memcpy(c->buf, src, (size_t)left);
    c->buflen = left;
  }
  *outl = (int)(dst - out);
  return 1;
}
int EVP_EncryptUpdate(EVP_CIPHER_CTX *c, unsigned char *out, int *outl, const unsigned char *in, int inl)
{
  return EVP_CipherUpdate(c, out, outl, in, inl);
}
int EVP_DecryptUpdate(EVP_CIPHER_CTX *c, unsigned char *out, int *outl, const unsigned char *in, int inl)
{
  return EVP_CipherUpdate(c, out, outl, in, inl);
}

int EVP_CipherFinal_ex(EVP_CIPHER_CTX *c, unsigned char *out, int *outl)
{
  if (!c || !c->c || !c->have_key) return 0;
  const EVP_CIPHER *t = c->c;
  *outl = 0;
  if (t->mode == M_GCM) {
    uint8_t tag[16];
    size_t n = 0;
    if (mbedtls_gcm_finish(&c->k.gcm, NULL, 0, &n, tag, 16) != 0) return 0;
    if (c->enc) {
      memcpy(c->tag, tag, 16);
      return 1;
    }
    if (!c->have_tag) return 0;
    uint8_t diff = 0;
    for (int i = 0; i < 16; ++i) diff |= tag[i] ^ c->want_tag[i];
    return diff == 0;
  }
  if (t->mode != M_ECB && t->mode != M_CBC) return 1;
  const int bs = t->block;
  if (c->enc) {
    if (!c->padding) return c->buflen == 0;
    int pad = bs - c->buflen;
    memset(c->buf + c->buflen, pad, (size_t)pad);
    blocks(c, c->buf, out, 1);
    *outl = bs;
    c->buflen = 0;
    return 1;
  }
  if (!c->padding) return c->buflen == 0;
  if (c->buflen != bs) return 0;
  uint8_t plain[16];
  blocks(c, c->buf, plain, 1);
  int pad = plain[bs - 1];
  if (pad < 1 || pad > bs) return 0;
  uint8_t bad = 0;
  for (int i = bs - pad; i < bs; ++i) bad |= plain[i] ^ (uint8_t)pad;
  if (bad) return 0;
  memcpy(out, plain, (size_t)(bs - pad));
  *outl = bs - pad;
  c->buflen = 0;
  return 1;
}
int EVP_EncryptFinal_ex(EVP_CIPHER_CTX *c, unsigned char *out, int *outl) { return EVP_CipherFinal_ex(c, out, outl); }
int EVP_DecryptFinal_ex(EVP_CIPHER_CTX *c, unsigned char *out, int *outl) { return EVP_CipherFinal_ex(c, out, outl); }

/* ---- DES_* -------------------------------------------------------------- */
/* The schedule is OpenSSL's: round key r is (a, b) with the S-box 1/3/5/7 windows of the key in `a` at bits
 * 2, 10, 18, 26 and the 2/4/6/8 windows in `b` (rotated left by 4).  Mbed TLS keeps the same windows in
 * bit-reversed form at bytes 0..3 of two words, so converting is a rearrangement and the cipher itself
 * stays Mbed TLS's. */
static uint32_t rev6(uint32_t v)
{
  uint32_t r = 0;
  for (int i = 0; i < 6; ++i) r |= ((v >> i) & 1u) << (5 - i);
  return r;
}
static void ks_from_mbed(DES_key_schedule *ks, const uint32_t sk[32])
{
  for (int r = 0; r < 16; ++r) {
    uint32_t w0 = sk[2 * r], w1 = sk[2 * r + 1], c[8];
    c[7] = rev6(w0 & 63), c[5] = rev6((w0 >> 8) & 63), c[3] = rev6((w0 >> 16) & 63), c[1] = rev6((w0 >> 24) & 63);
    c[6] = rev6(w1 & 63), c[4] = rev6((w1 >> 8) & 63), c[2] = rev6((w1 >> 16) & 63), c[0] = rev6((w1 >> 24) & 63);
    uint32_t a = c[0] << 2 | c[2] << 10 | c[4] << 18 | c[6] << 26;
    uint32_t t = c[1] << 2 | c[3] << 10 | c[5] << 18 | c[7] << 26;
    ks->deslong[2 * r] = a;
    ks->deslong[2 * r + 1] = (t << 4) | (t >> 28);
  }
}
static void ks_to_mbed(const DES_key_schedule *ks, uint32_t sk[32], int decrypt)
{
  for (int r = 0; r < 16; ++r) {
    uint32_t a = ks->deslong[2 * r], b = ks->deslong[2 * r + 1], t = (b >> 4) | (b << 28), c[8];
    c[0] = rev6((a >> 2) & 63), c[2] = rev6((a >> 10) & 63), c[4] = rev6((a >> 18) & 63), c[6] = rev6((a >> 26) & 63);
    c[1] = rev6((t >> 2) & 63), c[3] = rev6((t >> 10) & 63), c[5] = rev6((t >> 18) & 63), c[7] = rev6((t >> 26) & 63);
    int d = decrypt ? 15 - r : r;
    sk[2 * d] = c[7] | c[5] << 8 | c[3] << 16 | c[1] << 24;
    sk[2 * d + 1] = c[6] | c[4] << 8 | c[2] << 16 | c[0] << 24;
  }
}
int DES_set_key(const DES_cblock *key, DES_key_schedule *ks)
{
  mbedtls_des_context d;
  mbedtls_des_init(&d);
  int rc = mbedtls_des_setkey_enc(&d, *key);
  if (rc == 0) ks_from_mbed(ks, d.MBEDTLS_PRIVATE(sk));
  mbedtls_des_free(&d);
  return rc == 0 ? 0 : -1;
}
/* A trailing partial block is zero-padded when encrypting and read whole when decrypting, as OpenSSL does;
 * the schedule is only read, so it may be shared between threads (luna_util.h does). */
static void des_cbc(const DES_key_schedule *ks, const unsigned char *in, unsigned char *out, long length,
                    unsigned char iv[8], int enc)
{
  mbedtls_des_context d;
  mbedtls_des_init(&d);
  ks_to_mbed(ks, d.MBEDTLS_PRIVATE(sk), !enc);
  long whole = length - length % 8, rest = length - whole;
  if (whole > 0) mbedtls_des_crypt_cbc(&d, enc ? MBEDTLS_DES_ENCRYPT : MBEDTLS_DES_DECRYPT, (size_t)whole, iv, in, out);
  if (rest > 0) {
    unsigned char blk[8] = { 0 };
    if (enc) {
      memcpy(blk, in + whole, (size_t)rest);
      mbedtls_des_crypt_cbc(&d, MBEDTLS_DES_ENCRYPT, 8, iv, blk, out + whole);
    } else {
      unsigned char plain[8];
      memcpy(blk, in + whole, 8);                            /* the caller supplies a whole block */
      mbedtls_des_crypt_cbc(&d, MBEDTLS_DES_DECRYPT, 8, iv, blk, plain);
      memcpy(out + whole, plain, (size_t)rest);
    }
  }
  mbedtls_des_free(&d);
}
void DES_ncbc_encrypt(const unsigned char *in, unsigned char *out, long length, DES_key_schedule *ks,
                      DES_cblock *iv, int enc)
{
  if (length <= 0) return;
  des_cbc(ks, in, out, length, *iv, enc);
}
void DES_ede3_cbc_encrypt(const unsigned char *in, unsigned char *out, long length, DES_key_schedule *k1,
                          DES_key_schedule *k2, DES_key_schedule *k3, DES_cblock *iv, int enc)
{
  if (length <= 0) return;
  uint32_t s1[32], s2[32], s3[32];
  /* EDE: encrypt with k1, decrypt with k2, encrypt with k3 (and the mirror for decryption) -- one
   * Mbed 3DES context built from three single-DES round-key sets. */
  mbedtls_des3_context c;
  mbedtls_des3_init(&c);
  ks_to_mbed(k1, s1, !enc);
  ks_to_mbed(k2, s2, enc);
  ks_to_mbed(k3, s3, !enc);
  uint32_t *sk = c.MBEDTLS_PRIVATE(sk);
  if (enc) {
    memcpy(sk, s1, sizeof s1);
    memcpy(sk + 32, s2, sizeof s2);
    memcpy(sk + 64, s3, sizeof s3);
  } else {
    memcpy(sk, s3, sizeof s3);
    memcpy(sk + 32, s2, sizeof s2);
    memcpy(sk + 64, s1, sizeof s1);
  }
  long whole = length - length % 8, rest = length - whole;
  unsigned char *ivp = *iv;
  if (whole > 0) mbedtls_des3_crypt_cbc(&c, enc ? MBEDTLS_DES_ENCRYPT : MBEDTLS_DES_DECRYPT, (size_t)whole, ivp, in, out);
  if (rest > 0) {
    unsigned char blk[8] = { 0 }, res[8];
    memcpy(blk, in + whole, enc ? (size_t)rest : 8);
    mbedtls_des3_crypt_cbc(&c, enc ? MBEDTLS_DES_ENCRYPT : MBEDTLS_DES_DECRYPT, 8, ivp, blk, res);
    memcpy(out + whole, res, enc ? 8 : (size_t)rest);
  }
  mbedtls_des3_free(&c);
}
int CRYPTO_memcmp(const void *a, const void *b, size_t n)
{
  const volatile unsigned char *x = a, *y = b;
  unsigned char d = 0;
  for (size_t i = 0; i < n; ++i) d |= x[i] ^ y[i];
  return d != 0;
}
