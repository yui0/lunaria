/* luna_ossl: a small DER reader/writer.  SPDX-License-Identifier: Apache-2.0 */
#include "lo_internal.h"

int lo_der_next(struct lo_der *r, int *tag, struct lo_der *body)
{
  const unsigned char *p = r->p;
  if (!p || p >= r->end) return 0;
  int t = *p++;
  if (p >= r->end) return 0;
  size_t len = *p++;
  if (len & 0x80) {
    int n = (int)(len & 0x7f);
    if (n < 1 || n > 4 || (size_t)(r->end - p) < (size_t)n) return 0;
    len = 0;
    while (n--) len = len << 8 | *p++;
  }
  if (len > (size_t)(r->end - p)) return 0;
  if (tag) *tag = t;
  if (body) {
    body->p = p;
    body->end = p + len;
  }
  r->p = p + len;
  return 1;
}
int lo_der_expect(struct lo_der *r, int tag, struct lo_der *body)
{
  int t;
  struct lo_der save = *r;
  if (!lo_der_next(r, &t, body) || t != tag) {
    *r = save;
    return 0;
  }
  return 1;
}
int lo_der_len(struct lo_der *r) { return (int)(r->end - r->p); }

static int buf_room(struct lo_buf *b, size_t more)
{
  if (b->err) return 0;
  if (b->n + more > b->cap) {
    size_t cap = b->cap ? b->cap : 64;
    while (cap < b->n + more) cap *= 2;
    unsigned char *p = realloc(b->p, cap);
    if (!p) {
      b->err = 1;
      return 0;
    }
    b->p = p;
    b->cap = cap;
  }
  return 1;
}
void lo_buf_put(struct lo_buf *b, const void *d, size_t n)
{
  if (!n || !buf_room(b, n)) return;
  memcpy(b->p + b->n, d, n);
  b->n += n;
}
static void put_len(struct lo_buf *b, size_t n)
{
  unsigned char h[5];
  int k = 0;
  if (n < 128) {
    h[k++] = (unsigned char)n;
  } else {
    int bytes = n > 0xffffff ? 4 : n > 0xffff ? 3 : n > 0xff ? 2 : 1;
    h[k++] = (unsigned char)(0x80 | bytes);
    for (int i = bytes - 1; i >= 0; --i) h[k++] = (unsigned char)(n >> (8 * i));
  }
  lo_buf_put(b, h, (size_t)k);
}
void lo_buf_tlv(struct lo_buf *b, int tag, const void *d, size_t n)
{
  unsigned char t = (unsigned char)tag;
  lo_buf_put(b, &t, 1);
  put_len(b, n);
  lo_buf_put(b, d, n);
}
void lo_buf_seq(struct lo_buf *b, int tag, struct lo_buf *inner)
{
  if (inner->err) b->err = 1;
  lo_buf_tlv(b, tag, inner->p, inner->n);
  lo_buf_free(inner);
}
void lo_buf_mpi(struct lo_buf *b, const mbedtls_mpi *m)
{
  size_t n = mbedtls_mpi_size(m);
  unsigned char *tmp = malloc(n + 2);
  if (!tmp) {
    b->err = 1;
    return;
  }
  tmp[0] = 0;
  if (n) mbedtls_mpi_write_binary(m, tmp + 1, n);
  size_t off = 1, len = n;
  if (!n) { off = 0; len = 1; }                          /* zero is 02 01 00 */
  else if (tmp[1] & 0x80) { off = 0; len = n + 1; }
  lo_buf_tlv(b, 0x02, tmp + off, len);
  free(tmp);
}
void lo_buf_free(struct lo_buf *b)
{
  free(b->p);
  b->p = NULL;
  b->n = b->cap = 0;
}
