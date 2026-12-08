/* java.nio.IntBuffer / LongBuffer / DoubleBuffer: the typed views ShortBuffer
 * already is.  Included by dvm_runtime.c after ShortBuffer, whose position,
 * limit, mark, flip, ... (they touch only the shared pos/count/capacity/mark
 * fields) serve every view.
 *
 * A view either wraps a primitive array (native byte order, base 0) or shares
 * a ByteBuffer's bytes in that buffer's order (ByteBuffer.asIntBuffer()).
 * Positions, limits and counts are in elements; base is a byte offset. */

static void nio_typed_copy(void *dst, const uint8_t *src, size_t size, bool swap)
{
  if (!swap) {
    memcpy(dst, src, size);
    return;
  }
  for (size_t i = 0; i < size; ++i) ((uint8_t *)dst)[i] = src[size - 1u - i];
}

#define NIO_TYPED_BUFFER(P, CT, SZ, KIND, ARRF, ARRSIG, CLS, GETRET, VAL)                      \
static dvm_ref P##_array_ref(struct dvm *vm, dvm_ref self)                                      \
{                                                                                               \
  union dvm_value a = {0};                                                                      \
  (void)(dvm_get_field)(vm, self, ARRF, ARRSIG, &a);                                            \
  return a.l;                                                                                   \
}                                                                                               \
/* Bytes of element 0, or NULL.  Byte-backed storage is shared with the ByteBuffer. */          \
static uint8_t *P##_data(struct dvm *vm, dvm_ref self)                                          \
{                                                                                               \
  dvm_ref a = P##_array_ref(vm, self);                                                          \
  struct dvm_object *b = a ? dvm__obj(vm, a) : stream_buf(vm, self);                            \
  return b && b->data ? (uint8_t *)b->data + (size_t)sb_base(vm, self) : NULL;                  \
}                                                                                               \
static bool P##_swaps(struct dvm *vm, dvm_ref self)                                             \
{                                                                                               \
  return !P##_array_ref(vm, self) && bb_little_endian(vm, self) != sb_native_little();          \
}                                                                                               \
static CT P##_load(struct dvm *vm, dvm_ref self, int32_t index)                                 \
{                                                                                               \
  CT v;                                                                                         \
  nio_typed_copy(&v, P##_data(vm, self) + (size_t)index * (SZ), (SZ), P##_swaps(vm, self));     \
  return v;                                                                                     \
}                                                                                               \
static void P##_store(struct dvm *vm, dvm_ref self, int32_t index, CT v)                        \
{                                                                                               \
  uint8_t *p = P##_data(vm, self) + (size_t)index * (SZ);                                       \
  if (!P##_swaps(vm, self)) memcpy(p, &v, (SZ));                                                \
  else for (size_t i = 0; i < (SZ); ++i) p[i] = ((const uint8_t *)&v)[(SZ) - 1u - i];           \
}                                                                                               \
static dvm_ref P##_new(struct dvm *vm, dvm_ref bytes, dvm_ref array, int64_t base, int32_t cap, \
                       bool little, bool direct, bool ro)                                       \
{                                                                                               \
  struct dvm_class *c = dvm__class_by_desc(vm, CLS);                                            \
  dvm_ref o = c ? dvm_new_object(vm, c) : 0;                                                    \
  if (!o) return 0;                                                                             \
  (void)(dvm_set_field)(vm, o, "buf", "[B", (union dvm_value) { .l = bytes });                  \
  (void)(dvm_set_field)(vm, o, ARRF, ARRSIG, (union dvm_value) { .l = array });                 \
  (void)(dvm_set_field)(vm, o, "little", "Z", (union dvm_value) { .i = little });               \
  (void)(dvm_set_field)(vm, o, "direct", "Z", (union dvm_value) { .i = direct });               \
  (void)(dvm_set_field)(vm, o, "readOnly", "Z", (union dvm_value) { .i = ro });                 \
  (void)(dvm_set_field)(vm, o, "base", "J", (union dvm_value) { .j = base });                   \
  stream_set_field(vm, o, "capacity", cap);                                                     \
  stream_set_field(vm, o, "count", cap);                                                        \
  stream_set_field(vm, o, "pos", 0);                                                            \
  stream_set_field(vm, o, "mark", -1);                                                          \
  return o;                                                                                     \
}                                                                                               \
static bool bb_as##P(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,      \
                     union dvm_value *out)                                                      \
{                                                                                               \
  (void)args;                                                                                   \
  (void)nargs;                                                                                  \
  union dvm_value bytes = {0}, direct = {0};                                                    \
  (void)(dvm_get_field)(vm, self, "buf", "[B", &bytes);                                         \
  (void)(dvm_get_field)(vm, self, "direct", "Z", &direct);                                      \
  const int32_t pos = sb_field(vm, self, "pos"), lim = sb_field(vm, self, "count");             \
  RETL(P##_new(vm, bytes.l, 0, pos, (lim - pos) / (SZ), bb_little_endian(vm, self),             \
               direct.i != 0, bb_read_only(vm, self)));                                         \
}                                                                                               \
static bool P##_allocate(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,  \
                         union dvm_value *out)                                                  \
{                                                                                               \
  (void)self;                                                                                   \
  if (ARG(0).i < 0) return sb_fail(vm, "java/lang/IllegalArgumentException");                   \
  dvm_ref a = dvm_new_array(vm, KIND, ELEM_SIG_##P, (uint32_t)ARG(0).i);                               \
  if (!a) return false;                                                                         \
  RETL(P##_new(vm, 0, a, 0, ARG(0).i, sb_native_little(), false, false));                       \
}                                                                                               \
static bool P##_wrap(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,      \
                     union dvm_value *out)                                                      \
{                                                                                               \
  (void)self;                                                                                   \
  struct dvm_object *a = ARG(0).l ? dvm__obj(vm, ARG(0).l) : NULL;                              \
  if (!a) return sb_fail(vm, "java/lang/NullPointerException");                                 \
  const int32_t pos = nargs >= 3 ? ARG(1).i : 0, len = nargs >= 3 ? ARG(2).i : (int32_t)a->length; \
  if (pos < 0 || len < 0 || (uint32_t)pos > a->length || (uint32_t)len > a->length - (uint32_t)pos) \
    return sb_fail(vm, "java/lang/IndexOutOfBoundsException");                                  \
  dvm_ref o = P##_new(vm, 0, ARG(0).l, 0, (int32_t)a->length, sb_native_little(), false, false); \
  if (!o) return false;                                                                         \
  stream_set_field(vm, o, "pos", pos);                                                          \
  stream_set_field(vm, o, "count", pos + len);                                                  \
  RETL(o);                                                                                      \
}                                                                                               \
static bool P##_get(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,       \
                    union dvm_value *out)                                                       \
{                                                                                               \
  const int32_t i = nargs ? ARG(0).i : sb_field(vm, self, "pos");                               \
  if (i < 0 || i >= sb_field(vm, self, "count"))                                                \
    return sb_fail(vm, nargs ? "java/lang/IndexOutOfBoundsException"                            \
                             : "java/nio/BufferUnderflowException");                            \
  const CT v = P##_load(vm, self, i);                                                           \
  if (!nargs) stream_set_field(vm, self, "pos", i + 1);                                         \
  GETRET(v);                                                                                    \
}                                                                                               \
static bool P##_put(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,       \
                    union dvm_value *out)                                                       \
{                                                                                               \
  if (!bb_writable(vm, self)) return false;                                                     \
  const int32_t i = nargs == 2 ? ARG(0).i : sb_field(vm, self, "pos");                          \
  if (i < 0 || i >= sb_field(vm, self, "count"))                                                \
    return sb_fail(vm, nargs == 2 ? "java/lang/IndexOutOfBoundsException"                       \
                                  : "java/nio/BufferOverflowException");                        \
  P##_store(vm, self, i, (CT)ARG(nargs == 2 ? 1 : 0).VAL);                                      \
  if (nargs != 2) stream_set_field(vm, self, "pos", i + 1);                                     \
  RETL(self);                                                                                   \
}                                                                                               \
/* get(T[] [, off, len]) / put(T[] [, off, len]) */                                             \
static bool P##_bulk(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,      \
                     union dvm_value *out, bool put)                                            \
{                                                                                               \
  if (put && !bb_writable(vm, self)) return false;                                              \
  struct dvm_object *a = ARG(0).l ? dvm__obj(vm, ARG(0).l) : NULL;                              \
  if (!a) return sb_fail(vm, "java/lang/NullPointerException");                                 \
  const int32_t off = nargs >= 3 ? ARG(1).i : 0, len = nargs >= 3 ? ARG(2).i : (int32_t)a->length; \
  const int32_t pos = sb_field(vm, self, "pos");                                                \
  if (off < 0 || len < 0 || (uint32_t)off > a->length || (uint32_t)len > a->length - (uint32_t)off) \
    return sb_fail(vm, "java/lang/IndexOutOfBoundsException");                                  \
  if (len > sb_field(vm, self, "count") - pos)                                                  \
    return sb_fail(vm, put ? "java/nio/BufferOverflowException" : "java/nio/BufferUnderflowException"); \
  CT *data = a->data;                                                                           \
  uint8_t *bytes = P##_data(vm, self) + (size_t)pos * (SZ);                                     \
  if (len && !P##_swaps(vm, self)) {                                                            \
    if (put) memmove(bytes, data + off, (size_t)len * (SZ));                                    \
    else memmove(data + off, bytes, (size_t)len * (SZ));                                        \
  }                                                                                             \
  else for (int32_t i = 0; i < len; ++i) {                                                      \
    if (put) {                                                                                  \
      for (size_t k = 0; k < (SZ); ++k) bytes[(size_t)i * (SZ) + k] = ((const uint8_t *)(data + off + i))[(SZ) - 1u - k]; \
    }                                                                                           \
    else nio_typed_copy(data + off + i, bytes + (size_t)i * (SZ), (SZ), true);                  \
  }                                                                                             \
  stream_set_field(vm, self, "pos", pos + len);                                                 \
  RETL(self);                                                                                   \
}                                                                                               \
static bool P##_get_array(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs, \
                          union dvm_value *out)                                                 \
{                                                                                               \
  return P##_bulk(vm, self, args, nargs, out, false);                                           \
}                                                                                               \
static bool P##_put_array(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs, \
                          union dvm_value *out)                                                 \
{                                                                                               \
  return P##_bulk(vm, self, args, nargs, out, true);                                            \
}                                                                                               \
static bool P##_put_buffer(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs, \
                           union dvm_value *out)                                                \
{                                                                                               \
  (void)nargs;                                                                                  \
  const dvm_ref src = ARG(0).l;                                                                 \
  if (src == self) return sb_fail(vm, "java/lang/IllegalArgumentException");                    \
  if (!bb_writable(vm, self)) return false;                                                     \
  if (!src) return sb_fail(vm, "java/lang/NullPointerException");                               \
  const int32_t from = sb_field(vm, src, "pos"), pos = sb_field(vm, self, "pos");               \
  const int32_t n = sb_field(vm, src, "count") - from;                                          \
  if (n > sb_field(vm, self, "count") - pos) return sb_fail(vm, "java/nio/BufferOverflowException"); \
  for (int32_t i = 0; i < n; ++i) P##_store(vm, self, pos + i, P##_load(vm, src, from + i));    \
  stream_set_field(vm, src, "pos", from + n);                                                   \
  stream_set_field(vm, self, "pos", pos + n);                                                   \
  RETL(self);                                                                                   \
}                                                                                               \
static bool P##_copy_view(struct dvm *vm, dvm_ref self, union dvm_value *out, bool slice, bool ro) \
{                                                                                               \
  union dvm_value bytes = {0}, direct = {0};                                                    \
  (void)(dvm_get_field)(vm, self, "buf", "[B", &bytes);                                         \
  (void)(dvm_get_field)(vm, self, "direct", "Z", &direct);                                      \
  const int32_t pos = sb_field(vm, self, "pos"), lim = sb_field(vm, self, "count");             \
  dvm_ref o = P##_new(vm, bytes.l, P##_array_ref(vm, self),                                     \
                      sb_base(vm, self) + (slice ? (int64_t)pos * (SZ) : 0),                    \
                      slice ? lim - pos : sb_field(vm, self, "capacity"),                       \
                      bb_little_endian(vm, self), direct.i != 0, ro || bb_read_only(vm, self)); \
  if (!o) return false;                                                                         \
  if (!slice) {                                                                                 \
    stream_set_field(vm, o, "pos", pos);                                                        \
    stream_set_field(vm, o, "count", lim);                                                      \
    stream_set_field(vm, o, "mark", sb_field(vm, self, "mark"));                                \
  }                                                                                             \
  RETL(o);                                                                                      \
}                                                                                               \
static bool P##_slice(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,     \
                      union dvm_value *out)                                                     \
{                                                                                               \
  (void)args;                                                                                   \
  (void)nargs;                                                                                  \
  return P##_copy_view(vm, self, out, true, false);                                             \
}                                                                                               \
static bool P##_duplicate(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs, \
                          union dvm_value *out)                                                 \
{                                                                                               \
  (void)args;                                                                                   \
  (void)nargs;                                                                                  \
  return P##_copy_view(vm, self, out, false, false);                                            \
}                                                                                               \
static bool P##_readonly(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,  \
                         union dvm_value *out)                                                  \
{                                                                                               \
  (void)args;                                                                                   \
  (void)nargs;                                                                                  \
  return P##_copy_view(vm, self, out, false, true);                                             \
}                                                                                               \
static bool P##_compact(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,   \
                        union dvm_value *out)                                                   \
{                                                                                               \
  (void)args;                                                                                   \
  (void)nargs;                                                                                  \
  if (!bb_writable(vm, self)) return false;                                                     \
  const int32_t pos = sb_field(vm, self, "pos"), n = sb_field(vm, self, "count") - pos;         \
  if (n) memmove(P##_data(vm, self), P##_data(vm, self) + (size_t)pos * (SZ), (size_t)n * (SZ)); \
  stream_set_field(vm, self, "pos", n);                                                         \
  stream_set_field(vm, self, "count", sb_field(vm, self, "capacity"));                          \
  stream_set_field(vm, self, "mark", -1);                                                       \
  RETL(self);                                                                                   \
}                                                                                               \
static bool P##_hasArray(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,  \
                         union dvm_value *out)                                                  \
{                                                                                               \
  (void)args;                                                                                   \
  (void)nargs;                                                                                  \
  RETI(P##_array_ref(vm, self) && !bb_read_only(vm, self));                                     \
}                                                                                               \
static bool P##_array(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,     \
                      union dvm_value *out)                                                     \
{                                                                                               \
  (void)args;                                                                                   \
  (void)nargs;                                                                                  \
  dvm_ref a = P##_array_ref(vm, self);                                                          \
  if (!a) return sb_fail(vm, "java/lang/UnsupportedOperationException");                        \
  if (!bb_writable(vm, self)) return false;                                                     \
  RETL(a);                                                                                      \
}                                                                                               \
static bool P##_arrayOffset(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs, \
                            union dvm_value *out)                                               \
{                                                                                               \
  union dvm_value a;                                                                            \
  if (!P##_array(vm, self, args, nargs, &a)) return false;                                      \
  RETI((int32_t)(sb_base(vm, self) / (SZ)));                                                    \
}                                                                                               \
static const struct rt_field rt_##P##_fields[] = {                                              \
  {"buf", "[B"}, {ARRF, ARRSIG}, {"base", "J"}, {"capacity", "I"}, {"count", "I"}, {"pos", "I"}, \
  {"mark", "I"}, {"little", "Z"}, {"direct", "Z"}, {"readOnly", "Z"}, F_END                     \
};                                                                                              \
static const struct rt_method rt_##P[] = {                                                      \
  SM("allocate", "(I)L" CLS_NAME_##P ";", P##_allocate),                                        \
  SM("wrap", "(" ARRSIG ")L" CLS_NAME_##P ";", P##_wrap),                                       \
  SM("wrap", "(" ARRSIG "II)L" CLS_NAME_##P ";", P##_wrap),                                     \
  M("get", "()" ELEM_SIG_##P, P##_get), M("get", "(I)" ELEM_SIG_##P, P##_get),                  \
  M("get", "(" ARRSIG ")L" CLS_NAME_##P ";", P##_get_array),                                    \
  M("get", "(" ARRSIG "II)L" CLS_NAME_##P ";", P##_get_array),                                  \
  M("put", "(" ELEM_SIG_##P ")L" CLS_NAME_##P ";", P##_put),                                    \
  M("put", "(I" ELEM_SIG_##P ")L" CLS_NAME_##P ";", P##_put),                                   \
  M("put", "(" ARRSIG ")L" CLS_NAME_##P ";", P##_put_array),                                    \
  M("put", "(" ARRSIG "II)L" CLS_NAME_##P ";", P##_put_array),                                  \
  M("put", "(L" CLS_NAME_##P ";)L" CLS_NAME_##P ";", P##_put_buffer),                           \
  M("position", "()I", sb_position), M("position", "(I)Ljava/nio/Buffer;", sb_position),        \
  M("position", "(I)L" CLS_NAME_##P ";", sb_position),                                          \
  M("limit", "()I", sb_limit), M("limit", "(I)Ljava/nio/Buffer;", sb_limit),                    \
  M("limit", "(I)L" CLS_NAME_##P ";", sb_limit),                                                \
  M("capacity", "()I", sb_capacity), M("remaining", "()I", bb_remaining),                       \
  M("mark", "()Ljava/nio/Buffer;", sb_mark), M("reset", "()Ljava/nio/Buffer;", sb_reset),       \
  M("rewind", "()Ljava/nio/Buffer;", sb_rewind), M("clear", "()Ljava/nio/Buffer;", sb_clear),   \
  M("flip", "()Ljava/nio/Buffer;", sb_flip),                                                    \
  M("mark", "()L" CLS_NAME_##P ";", sb_mark), M("reset", "()L" CLS_NAME_##P ";", sb_reset),     \
  M("rewind", "()L" CLS_NAME_##P ";", sb_rewind), M("clear", "()L" CLS_NAME_##P ";", sb_clear), \
  M("flip", "()L" CLS_NAME_##P ";", sb_flip),                                                   \
  M("slice", "()L" CLS_NAME_##P ";", P##_slice),                                                \
  M("duplicate", "()L" CLS_NAME_##P ";", P##_duplicate),                                        \
  M("asReadOnlyBuffer", "()L" CLS_NAME_##P ";", P##_readonly),                                  \
  M("compact", "()L" CLS_NAME_##P ";", P##_compact),                                            \
  M("isDirect", "()Z", bb_isDirect), M("isReadOnly", "()Z", bb_isReadOnly),                     \
  M("hasArray", "()Z", P##_hasArray), M("array", "()" ARRSIG, P##_array),                       \
  M("arrayOffset", "()I", P##_arrayOffset), M("order", "()Ljava/nio/ByteOrder;", sb_order),     \
  M_END                                                                                         \
}

#define CLS_NAME_IntBuffer    "java/nio/IntBuffer"
#define CLS_NAME_LongBuffer   "java/nio/LongBuffer"
#define CLS_NAME_DoubleBuffer "java/nio/DoubleBuffer"
#define ELEM_SIG_IntBuffer    "I"
#define ELEM_SIG_LongBuffer   "J"
#define ELEM_SIG_DoubleBuffer "D"

NIO_TYPED_BUFFER(IntBuffer, int32_t, 4u, 'I', "ints", "[I", "Ljava/nio/IntBuffer;", RETI, i);
NIO_TYPED_BUFFER(LongBuffer, int64_t, 8u, 'J', "longs", "[J", "Ljava/nio/LongBuffer;", RETJ, j);
NIO_TYPED_BUFFER(DoubleBuffer, double, 8u, 'D', "doubles", "[D", "Ljava/nio/DoubleBuffer;", RETD, d);
