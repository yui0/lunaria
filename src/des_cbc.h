/* SPDX-License-Identifier: MPL-2.0 */
#ifndef LUNA_DES_CBC_H
#define LUNA_DES_CBC_H

#include <openssl/des.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

enum { LUNA_DES_MIN_PART = 65536 };

struct luna_des_part {
  const unsigned char *in;
  unsigned char *out;
  DES_key_schedule *key;
  long len;
  DES_cblock iv;
};

static inline void *luna_des_decrypt_part(void *arg)
{
  struct luna_des_part *part = (struct luna_des_part *)arg;
  DES_ncbc_encrypt(part->in, part->out, part->len, part->key, &part->iv, DES_DECRYPT);
  return NULL;
}

/* CBC decryption needs only the preceding ciphertext block at each split.
 * Snapshot all IVs before starting any in-place writes. Only the last part
 * may end on a partial block and its final IV belongs to the caller. */
static inline void luna_des_cbc(const unsigned char *in, unsigned char *out,
                                long len, DES_key_schedule *key, DES_cblock *iv,
                                int enc, int cpus)
{
  enum { MAX_PARTS = 4 };
  const uintptr_t a = (uintptr_t)in, b = (uintptr_t)out;
  if (enc || len < 2 * LUNA_DES_MIN_PART || cpus < 2 ||
      (a != b && (a > b ? a - b : b - a) < (((size_t)len + 7u) & ~(size_t)7u))) {
    DES_ncbc_encrypt(in, out, len, key, iv, enc);
    return;
  }
  int count = cpus < MAX_PARTS ? cpus : MAX_PARTS;
  if (len / LUNA_DES_MIN_PART < count) count = (int)(len / LUNA_DES_MIN_PART);
  const long stride = (len / count) & ~63L;
  struct luna_des_part parts[MAX_PARTS];
  pthread_t threads[MAX_PARTS - 1];
  int started = 0;
  for (int i = 0; i < count; ++i) {
    const long offset = i * stride;
    parts[i].in = in + offset;
    parts[i].out = out + offset;
    parts[i].key = key;
    parts[i].len = i + 1 == count ? len - offset : stride;
    memcpy(parts[i].iv, i ? in + offset - 8 : *iv, 8);
  }
  while (started < count - 1 &&
         !pthread_create(&threads[started], NULL, luna_des_decrypt_part, &parts[started]))
    ++started;
  for (int i = started; i < count; ++i) luna_des_decrypt_part(&parts[i]);
  for (int i = 0; i < started; ++i) pthread_join(threads[i], NULL);
  memcpy(*iv, parts[count - 1].iv, 8);
}
#endif
