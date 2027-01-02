/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/* java.util.stream (eager), java.util.Optional.
 *
 * A Stream here is a snapshot: every intermediate operation runs to
 * completion over an ArrayList and returns a new Stream holding the result.
 * That is observably the same as the lazy JDK pipeline for finite sources
 * without side effects that depend on interleaving, which is what the
 * application code that reaches for stream() does (map/filter/collect).
 * Included from dvm_runtime.c before rt_list_methods. */

#define ST_LIST_DESC "Ljava/util/ArrayList;"

static struct rt_list *st_items(struct dvm *vm, dvm_ref self)
{
  union dvm_value v = { 0 };
  if (!(dvm_get_field)(vm, self, "items", "Ljava/util/ArrayList;", &v) || !v.l)
    return NULL;
  return list_of(vm, v.l);
}

static dvm_ref st_new(struct dvm *vm, const char *desc, dvm_ref list)
{
  struct dvm_class *c = dvm__class_by_desc(vm, desc);
  dvm_ref s = c ? dvm_new_object(vm, c) : 0;
  if (!s) return 0;
  union dvm_value v = { .l = list };
  (void)(dvm_set_field)(vm, s, "items", "Ljava/util/ArrayList;", v);
  return s;
}

static bool st_add(struct dvm *vm, dvm_ref list, dvm_ref item)
{
  union dvm_value a = { .l = item }, ignored = { 0 };
  return list_add(vm, list, &a, 1, &ignored);
}

/* Items of any Collection / Iterable, copied into a fresh ArrayList. */
static dvm_ref st_snapshot(struct dvm *vm, dvm_ref source)
{
  dvm_ref list = coll_new_list(vm, ST_LIST_DESC);
  union dvm_value it = { 0 };
  if (!list) return 0;
  if (!am_vcall(vm, source, "iterator", "()Ljava/util/Iterator;", NULL, 0, &it))
    return 0;
  for (;;) {
    union dvm_value has = { 0 }, next = { 0 };
    if (!am_vcall(vm, it.l, "hasNext", "()Z", NULL, 0, &has)) return 0;
    if (!has.i) break;
    if (!am_vcall(vm, it.l, "next", "()Ljava/lang/Object;", NULL, 0, &next))
      return 0;
    if (!st_add(vm, list, next.l)) return 0;
  }
  return list;
}

static bool coll_stream(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)args; (void)nargs;
  dvm_ref list = st_snapshot(vm, self);
  if (!list) return false;
  RETL(st_new(vm, "Ljava/util/stream/Stream;", list));
}

static bool st_apply1(struct dvm *vm, dvm_ref fn, const char *name,
                      const char *sig, dvm_ref arg, union dvm_value *res)
{
  union dvm_value a = { .l = arg };
  return am_vcall(vm, fn, name, sig, &a, 1, res);
}

static const char *st_text(struct dvm *vm, dvm_ref s)
{
  return s ? dvm_string_utf8(vm, s) : NULL;
}

/* ---- Optional ---------------------------------------------------------- */

static dvm_ref opt_make(struct dvm *vm, dvm_ref value)
{
  struct dvm_class *c = dvm__class_by_desc(vm, "Ljava/util/Optional;");
  dvm_ref o = c ? dvm_new_object(vm, c) : 0;
  if (!o) return 0;
  union dvm_value v = { .l = value };
  (void)(dvm_set_field)(vm, o, "value", "Ljava/lang/Object;", v);
  return o;
}

static dvm_ref opt_value(struct dvm *vm, dvm_ref self)
{
  union dvm_value v = { 0 };
  (void)(dvm_get_field)(vm, self, "value", "Ljava/lang/Object;", &v);
  return v.l;
}

static bool opt_of(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                   int nargs, union dvm_value *out)
{
  (void)self;
  if (builtin_is("of") && !ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "value");
    return false;
  }
  RETL(opt_make(vm, ARG(0).l));
}

static bool opt_empty(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  (void)self; (void)args; (void)nargs;
  RETL(opt_make(vm, 0));
}

static bool opt_isPresent(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)args; (void)nargs;
  bool present = opt_value(vm, self) != 0;
  RETI(builtin_is("isEmpty") ? !present : present);
}

static bool opt_get(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                    int nargs, union dvm_value *out)
{
  dvm_ref v = opt_value(vm, self);
  if (v) RETL(v);
  if (nargs > 0 && ARG(0).l) {
    union dvm_value ex = { 0 };
    if (!am_vcall(vm, ARG(0).l, "get", "()Ljava/lang/Object;", NULL, 0, &ex))
      return false;
    vm->exception = ex.l;
    return false;
  }
  dvm__throw(vm, "java/util/NoSuchElementException", "No value present");
  return false;
}

static bool opt_orElse(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                       int nargs, union dvm_value *out)
{
  (void)nargs;
  dvm_ref v = opt_value(vm, self);
  if (v) RETL(v);
  if (builtin_is("orElseGet")) {
    union dvm_value r = { 0 };
    if (!am_vcall(vm, ARG(0).l, "get", "()Ljava/lang/Object;", NULL, 0, &r))
      return false;
    RETL(r.l);
  }
  RETL(ARG(0).l);
}

static bool opt_ifPresent(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)nargs; (void)out;
  dvm_ref v = opt_value(vm, self);
  union dvm_value ignored = { 0 };
  if (v && !st_apply1(vm, ARG(0).l, "accept", "(Ljava/lang/Object;)V", v, &ignored))
    return false;
  RETV();
}

static bool opt_map(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                    int nargs, union dvm_value *out)
{
  (void)nargs;
  dvm_ref v = opt_value(vm, self);
  union dvm_value r = { 0 };
  if (!v) RETL(opt_make(vm, 0));
  if (builtin_is("filter")) {
    if (!st_apply1(vm, ARG(0).l, "test", "(Ljava/lang/Object;)Z", v, &r)) return false;
    RETL(r.i ? self : opt_make(vm, 0));
  }
  if (!st_apply1(vm, ARG(0).l, "apply", "(Ljava/lang/Object;)Ljava/lang/Object;", v, &r))
    return false;
  if (builtin_is("flatMap")) RETL(r.l);
  RETL(opt_make(vm, r.l));
}

static bool opt_toString(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  (void)args; (void)nargs;
  dvm_ref v = opt_value(vm, self);
  if (!v) RETL(dvm_new_string(vm, "Optional.empty"));
  union dvm_value s = { 0 };
  if (!am_vcall(vm, v, "toString", "()Ljava/lang/String;", NULL, 0, &s)) return false;
  char buf[512];
  snprintf(buf, sizeof buf, "Optional[%s]", st_text(vm, s.l) ? st_text(vm, s.l) : "null");
  RETL(dvm_new_string(vm, buf));
}

static const struct rt_method rt_optional[] = {
  SM("of", "(Ljava/lang/Object;)Ljava/util/Optional;", opt_of),
  SM("ofNullable", "(Ljava/lang/Object;)Ljava/util/Optional;", opt_of),
  SM("empty", "()Ljava/util/Optional;", opt_empty),
  M("isPresent", "()Z", opt_isPresent),
  M("isEmpty", "()Z", opt_isPresent),
  M("get", "()Ljava/lang/Object;", opt_get),
  M("orElseThrow", "()Ljava/lang/Object;", opt_get),
  M("orElseThrow", "(Ljava/util/function/Supplier;)Ljava/lang/Object;", opt_get),
  M("orElse", "(Ljava/lang/Object;)Ljava/lang/Object;", opt_orElse),
  M("orElseGet", "(Ljava/util/function/Supplier;)Ljava/lang/Object;", opt_orElse),
  M("ifPresent", "(Ljava/util/function/Consumer;)V", opt_ifPresent),
  M("map", "(Ljava/util/function/Function;)Ljava/util/Optional;", opt_map),
  M("flatMap", "(Ljava/util/function/Function;)Ljava/util/Optional;", opt_map),
  M("filter", "(Ljava/util/function/Predicate;)Ljava/util/Optional;", opt_map),
  M("toString", "()Ljava/lang/String;", opt_toString),
  M_END,
};
static const struct rt_field rt_optional_fields[] = {
  { "value", "Ljava/lang/Object;" }, F_END
};

/* ---- Stream ------------------------------------------------------------ */

#define ST_FN "(Ljava/lang/Object;)Ljava/lang/Object;"

static bool st_filter_map(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)nargs;
  const char *name = builtin_name(vm);
  bool filter = dvm_streq(name,"filter"), flat = dvm_streq(name,"flatMap"),
       peek = dvm_streq(name,"peek"), to_int = dvm_streq(name,"mapToInt");
  struct rt_list *src = st_items(vm, self);
  dvm_ref list = coll_new_list(vm, ST_LIST_DESC);
  if (!src || !list || !ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "%s", name);
    return false;
  }
  for (uint32_t i = 0; i < src->size; ++i) {
    dvm_ref item = src->items[i];
    union dvm_value r = { 0 };
    if (filter) {
      if (!st_apply1(vm, ARG(0).l, "test", "(Ljava/lang/Object;)Z", item, &r)) return false;
      if (r.i && !st_add(vm, list, item)) return false;
    } else if (peek) {
      if (!st_apply1(vm, ARG(0).l, "accept", "(Ljava/lang/Object;)V", item, &r) ||
          !st_add(vm, list, item)) return false;
    } else if (to_int) {
      if (!st_apply1(vm, ARG(0).l, "applyAsInt", "(Ljava/lang/Object;)I", item, &r))
        return false;
      if (!st_add(vm, list, box_make(vm, "Ljava/lang/Integer;", r))) return false;
    } else {
      if (!st_apply1(vm, ARG(0).l, "apply", ST_FN, item, &r)) return false;
      if (flat) {
        struct rt_list *inner = r.l ? st_items(vm, r.l) : NULL;
        for (uint32_t j = 0; inner && j < inner->size; ++j)
          if (!st_add(vm, list, inner->items[j])) return false;
      } else if (!st_add(vm, list, r.l)) return false;
    }
  }
  RETL(st_new(vm, to_int ? "Ljava/util/stream/IntStream;" : "Ljava/util/stream/Stream;", list));
}

static bool st_for_each(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)nargs; (void)out;
  struct rt_list *src = st_items(vm, self);
  union dvm_value ignored = { 0 };
  for (uint32_t i = 0; src && i < src->size; ++i)
    if (!st_apply1(vm, ARG(0).l, "accept", "(Ljava/lang/Object;)V", src->items[i], &ignored))
      return false;
  RETV();
}

static bool st_match(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)nargs;
  const char *name = builtin_name(vm);
  bool any = dvm_streq(name,"anyMatch"), all = dvm_streq(name,"allMatch");
  struct rt_list *src = st_items(vm, self);
  for (uint32_t i = 0; src && i < src->size; ++i) {
    union dvm_value r = { 0 };
    if (!st_apply1(vm, ARG(0).l, "test", "(Ljava/lang/Object;)Z", src->items[i], &r))
      return false;
    if (any && r.i) RETI(1);
    if (all && !r.i) RETI(0);
    if (!any && !all && r.i) RETI(0); /* noneMatch */
  }
  RETI(any ? 0 : 1);
}

static bool st_find_first(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)args; (void)nargs;
  struct rt_list *src = st_items(vm, self);
  RETL(opt_make(vm, src && src->size ? src->items[0] : 0));
}

static bool st_count(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)args; (void)nargs;
  struct rt_list *src = st_items(vm, self);
  RETJ(src ? src->size : 0);
}

static bool st_self(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                    int nargs, union dvm_value *out)
{
  (void)vm; (void)args; (void)nargs;
  RETL(self);
}

static bool st_limit_skip(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)nargs;
  bool limit = builtin_is("limit");
  struct rt_list *src = st_items(vm, self);
  int64_t n = ARG(0).j;
  if (n < 0) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "%lld", (long long)n);
    return false;
  }
  dvm_ref list = coll_new_list(vm, ST_LIST_DESC);
  uint32_t size = src ? src->size : 0;
  uint32_t from = limit ? 0 : (n > size ? size : (uint32_t)n);
  uint32_t to = limit ? (n > size ? size : (uint32_t)n) : size;
  for (uint32_t i = from; list && i < to; ++i)
    if (!st_add(vm, list, src->items[i])) return false;
  RETL(st_new(vm, "Ljava/util/stream/Stream;", list));
}

/* Objects.equals(a, b) through the receiver's own equals(). */
static bool st_equals(struct dvm *vm, dvm_ref a, dvm_ref b, bool *eq)
{
  if (a == b || !a || !b) { *eq = a == b; return true; }
  union dvm_value arg = { .l = b }, r = { 0 };
  if (!am_vcall(vm, a, "equals", "(Ljava/lang/Object;)Z", &arg, 1, &r)) return false;
  *eq = r.i != 0;
  return true;
}

static bool st_distinct(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)args; (void)nargs;
  struct rt_list *src = st_items(vm, self);
  dvm_ref list = coll_new_list(vm, ST_LIST_DESC);
  for (uint32_t i = 0; list && src && i < src->size; ++i) {
    struct rt_list *dst = list_of(vm, list);
    bool seen = false;
    for (uint32_t j = 0; dst && j < dst->size && !seen; ++j)
      if (!st_equals(vm, dst->items[j], src->items[i], &seen)) return false;
    if (!seen && !st_add(vm, list, src->items[i])) return false;
  }
  RETL(st_new(vm, "Ljava/util/stream/Stream;", list));
}

/* Stable merge sort; `cmp` is a Comparator or NULL for Comparable order. */
static bool st_compare(struct dvm *vm, dvm_ref cmp, dvm_ref a, dvm_ref b, int *order)
{
  union dvm_value args[2] = { { .l = a }, { .l = b } }, r = { 0 };
  bool ok = cmp
    ? am_vcall(vm, cmp, "compare", "(Ljava/lang/Object;Ljava/lang/Object;)I", args, 2, &r)
    : am_vcall(vm, a, "compareTo", "(Ljava/lang/Object;)I", &args[1], 1, &r);
  *order = r.i;
  return ok;
}

static bool st_msort(struct dvm *vm, dvm_ref cmp, dvm_ref *a, dvm_ref *tmp, uint32_t n)
{
  if (n < 2) return true;
  uint32_t mid = n / 2, i = 0, j = mid, k = 0;
  if (!st_msort(vm, cmp, a, tmp, mid) || !st_msort(vm, cmp, a + mid, tmp, n - mid))
    return false;
  while (i < mid && j < n) {
    int order;
    if (!st_compare(vm, cmp, a[j], a[i], &order)) return false;
    tmp[k++] = order < 0 ? a[j++] : a[i++];
  }
  while (i < mid) tmp[k++] = a[i++];
  while (j < n) tmp[k++] = a[j++];
  memcpy(a, tmp, n * sizeof *a);
  return true;
}

static bool st_sorted(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  struct rt_list *src = st_items(vm, self);
  dvm_ref list = coll_new_list(vm, ST_LIST_DESC);
  uint32_t n = src ? src->size : 0;
  dvm_ref *buf = malloc((n ? n : 1) * 2 * sizeof *buf);
  if (!buf || !list) {
    free(buf);
    dvm__throw(vm, "java/lang/OutOfMemoryError", "sorted");
    return false;
  }
  if (n) memcpy(buf, src->items, n * sizeof *buf);
  bool ok = st_msort(vm, nargs > 0 ? ARG(0).l : 0, buf, buf + n, n);
  for (uint32_t i = 0; ok && i < n; ++i) ok = st_add(vm, list, buf[i]);
  free(buf);
  if (!ok) return false;
  RETL(st_new(vm, "Ljava/util/stream/Stream;", list));
}

static bool st_min_max(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                       int nargs, union dvm_value *out)
{
  (void)nargs;
  bool max = builtin_is("max");
  struct rt_list *src = st_items(vm, self);
  dvm_ref best = 0;
  for (uint32_t i = 0; src && i < src->size; ++i) {
    int order = 0;
    if (i && !st_compare(vm, ARG(0).l, src->items[i], best, &order)) return false;
    if (!i || (max ? order > 0 : order < 0)) best = src->items[i];
  }
  RETL(opt_make(vm, best));
}

static bool st_reduce(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  struct rt_list *src = st_items(vm, self);
  dvm_ref acc = nargs > 1 ? ARG(0).l : 0;
  dvm_ref op = nargs > 1 ? ARG(1).l : ARG(0).l;
  for (uint32_t i = 0; src && i < src->size; ++i) {
    if (nargs == 1 && i == 0) { acc = src->items[0]; continue; }
    union dvm_value ab[2] = { { .l = acc }, { .l = src->items[i] } }, r = { 0 };
    if (!am_vcall(vm, op, "apply", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;",
                  ab, 2, &r)) return false;
    acc = r.l;
  }
  RETL(nargs > 1 ? acc : opt_make(vm, acc));
}

static bool st_to_array(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)args; (void)nargs;
  struct rt_list *src = st_items(vm, self);
  uint32_t n = src ? src->size : 0;
  dvm_ref arr = dvm_new_array(vm, 'L', "Ljava/lang/Object;", n);
  for (uint32_t i = 0; arr && i < n; ++i)
    ((dvm_ref *)dvm_array_data(vm, arr))[i] = src->items[i];
  RETL(arr);
}

static bool st_to_list(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                       int nargs, union dvm_value *out)
{
  (void)args; (void)nargs;
  struct rt_list *src = st_items(vm, self);
  dvm_ref list = coll_new_list(vm, ST_LIST_DESC);
  for (uint32_t i = 0; list && src && i < src->size; ++i)
    if (!st_add(vm, list, src->items[i])) return false;
  RETL(list);
}

static bool st_iterator(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  union dvm_value list = { 0 };
  if (!st_to_list(vm, self, args, nargs, &list) || !list.l) return false;
  return am_vcall(vm, list.l, "iterator", "()Ljava/util/Iterator;", NULL, 0, out);
}

static bool st_of(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                  int nargs, union dvm_value *out)
{
  (void)self;
  dvm_ref list = coll_new_list(vm, ST_LIST_DESC);
  if (nargs == 1 && ARG(0).l && dvm_object_class(vm, ARG(0).l) &&
      dvm_object_class(vm, ARG(0).l)->is_array) {
    uint32_t n = dvm_array_length(vm, ARG(0).l);
    for (uint32_t i = 0; list && i < n; ++i)
      if (!st_add(vm, list, ((dvm_ref *)dvm_array_data(vm, ARG(0).l))[i])) return false;
  } else if (nargs == 1 && list && !st_add(vm, list, ARG(0).l)) return false;
  RETL(st_new(vm, "Ljava/util/stream/Stream;", list));
}

/* ---- Collector(s) ------------------------------------------------------ */

enum { CK_LIST = 1, CK_SET, CK_JOIN, CK_COLLECTION, CK_MAP };

static dvm_ref cl_make(struct dvm *vm, int kind, dvm_ref a, dvm_ref b, dvm_ref c, dvm_ref d)
{
  struct dvm_class *k = dvm__class_by_desc(vm, "Ljava/util/stream/Collector;");
  dvm_ref o = k ? dvm_new_object(vm, k) : 0;
  if (!o) return 0;
  union dvm_value v = { .i = kind };
  (void)(dvm_set_field)(vm, o, "kind", "I", v);
  v.l = a; (void)(dvm_set_field)(vm, o, "a", "Ljava/lang/Object;", v);
  v.l = b; (void)(dvm_set_field)(vm, o, "b", "Ljava/lang/Object;", v);
  v.l = c; (void)(dvm_set_field)(vm, o, "c", "Ljava/lang/Object;", v);
  v.l = d; (void)(dvm_set_field)(vm, o, "d", "Ljava/lang/Object;", v);
  return o;
}

static bool cls_make(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)self;
  const char *name = builtin_name(vm);
  if (dvm_streq(name,"toList")) RETL(cl_make(vm, CK_LIST, 0, 0, 0, 0));
  if (dvm_streq(name,"toSet")) RETL(cl_make(vm, CK_SET, 0, 0, 0, 0));
  if (dvm_streq(name,"toCollection")) RETL(cl_make(vm, CK_COLLECTION, ARG(0).l, 0, 0, 0));
  if (dvm_streq(name,"joining"))
    RETL(cl_make(vm, CK_JOIN, nargs > 0 ? ARG(0).l : 0, nargs > 1 ? ARG(1).l : 0,
                 nargs > 2 ? ARG(2).l : 0, 0));
  RETL(cl_make(vm, CK_MAP, ARG(0).l, ARG(1).l, nargs > 2 ? ARG(2).l : 0, 0));
}

static dvm_ref cl_field(struct dvm *vm, dvm_ref o, const char *name)
{
  union dvm_value v = { 0 };
  (void)(dvm_get_field)(vm, o, name, "Ljava/lang/Object;", &v);
  return v.l;
}

static bool st_run_collector(struct dvm *vm, dvm_ref collector, struct rt_list *src,
                             union dvm_value *out)
{
  union dvm_value kind = { 0 };
  (void)(dvm_get_field)(vm, collector, "kind", "I", &kind);
  dvm_ref a = cl_field(vm, collector, "a"), b = cl_field(vm, collector, "b"),
          c = cl_field(vm, collector, "c");
  uint32_t n = src ? src->size : 0;
  if (kind.i == CK_LIST || kind.i == CK_SET || kind.i == CK_COLLECTION) {
    dvm_ref target;
    if (kind.i == CK_COLLECTION) {
      union dvm_value r = { 0 };
      if (!am_vcall(vm, a, "get", "()Ljava/lang/Object;", NULL, 0, &r)) return false;
      target = r.l;
    } else {
      target = coll_new_list(vm, kind.i == CK_LIST ? ST_LIST_DESC
                                                   : "Ljava/util/HashSet;");
    }
    for (uint32_t i = 0; target && i < n; ++i) {
      union dvm_value arg = { .l = src->items[i] }, ignored = { 0 };
      if (!am_vcall(vm, target, "add", "(Ljava/lang/Object;)Z", &arg, 1, &ignored))
        return false;
    }
    RETL(target);
  }
  if (kind.i == CK_JOIN) {
    const char *delim = a ? st_text(vm, a) : "", *prefix = b ? st_text(vm, b) : "",
               *suffix = c ? st_text(vm, c) : "";
    if (!delim) delim = "";
    if (!prefix) prefix = "";
    if (!suffix) suffix = "";
    size_t cap = strlen(prefix) + strlen(suffix) + 1, len = 0;
    char *buf = malloc(cap);
    if (!buf) { dvm__throw(vm, "java/lang/OutOfMemoryError", "joining"); return false; }
    len = snprintf(buf, cap, "%s", prefix);
    for (uint32_t i = 0; i < n; ++i) {
      union dvm_value s = { 0 };
      if (!am_vcall(vm, src->items[i], "toString", "()Ljava/lang/String;", NULL, 0, &s)) {
        free(buf);
        return false;
      }
      const char *t = st_text(vm, s.l) ? st_text(vm, s.l) : "null";
      size_t add = strlen(t) + (i ? strlen(delim) : 0);
      char *grown = realloc(buf, cap + add);
      if (!grown) { free(buf); dvm__throw(vm, "java/lang/OutOfMemoryError", "joining"); return false; }
      buf = grown;
      cap += add;
      if (i) { memcpy(buf + len, delim, strlen(delim)); len += strlen(delim); }
      memcpy(buf + len, t, strlen(t));
      len += strlen(t);
    }
    memcpy(buf + len, suffix, strlen(suffix) + 1);
    dvm_ref s = dvm_new_string(vm, buf);
    free(buf);
    RETL(s);
  }
  /* CK_MAP: toMap(keyFn, valueFn[, merge]) */
  dvm_ref map = coll_new_map(vm);
  for (uint32_t i = 0; map && i < n; ++i) {
    union dvm_value k = { 0 }, v = { 0 }, has = { 0 }, ignored = { 0 };
    if (!st_apply1(vm, a, "apply", ST_FN, src->items[i], &k) ||
        !st_apply1(vm, b, "apply", ST_FN, src->items[i], &v)) return false;
    union dvm_value key = { .l = k.l };
    if (!am_vcall(vm, map, "containsKey", "(Ljava/lang/Object;)Z", &key, 1, &has))
      return false;
    if (has.i) {
      if (!c) {
        dvm__throw(vm, "java/lang/IllegalStateException", "Duplicate key");
        return false;
      }
      union dvm_value old = { 0 }, ab[2];
      if (!am_vcall(vm, map, "get", ST_FN, &key, 1, &old)) return false;
      ab[0].l = old.l; ab[1].l = v.l;
      if (!am_vcall(vm, c, "apply", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;",
                    ab, 2, &v)) return false;
    }
    union dvm_value kv[2] = { { .l = k.l }, { .l = v.l } };
    if (!map_put(vm, map, kv, 2, &ignored)) return false;
  }
  RETL(map);
}

static bool st_collect(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                       int nargs, union dvm_value *out)
{
  struct rt_list *src = st_items(vm, self);
  if (nargs == 1) {
    if (!ARG(0).l) {
      dvm__throw(vm, "java/lang/NullPointerException", "collector");
      return false;
    }
    return st_run_collector(vm, ARG(0).l, src, out);
  }
  /* collect(Supplier, BiConsumer accumulator, BiConsumer combiner) */
  union dvm_value container = { 0 };
  if (!am_vcall(vm, ARG(0).l, "get", "()Ljava/lang/Object;", NULL, 0, &container))
    return false;
  for (uint32_t i = 0; src && i < src->size; ++i) {
    union dvm_value ab[2] = { { .l = container.l }, { .l = src->items[i] } }, ignored = { 0 };
    if (!am_vcall(vm, ARG(1).l, "accept", "(Ljava/lang/Object;Ljava/lang/Object;)V",
                  ab, 2, &ignored)) return false;
  }
  RETL(container.l);
}

/* Primitive array streams hold a slice of the original array. Creating a
 * stream or consuming it through a primitive iterator does not box values. */
static bool arrays_primitive_stream(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                                    int nargs,union dvm_value *out)
{
  (void)self;
  const struct dvm_object *array=dvm__obj(vm,ARG(0).l);
  if (!array) {
    dvm__throw(vm,"java/lang/NullPointerException","array");
    return false;
  }
  int64_t start=nargs==3 ? ARG(1).i : 0;
  int64_t end=nargs==3 ? (int64_t)ARG(2).i : array->length;
  if (start<0 || end<start || end>array->length) {
    dvm__throw(vm,"java/lang/ArrayIndexOutOfBoundsException","stream range");
    return false;
  }
  const char *cls=array->elem_kind=='I' ? "Ljava/util/stream/IntStream;" : "Ljava/util/stream/DoubleStream;";
  dvm_ref stream=st_new(vm,cls,0);
  if (!stream) return false;
  (void)(dvm_set_field)(vm,stream,"array","Ljava/lang/Object;",ARG(0));
  rt_set_int(vm,stream,"start",(int32_t)start);
  rt_set_int(vm,stream,"end",(int32_t)end);
  RETL(stream);
}

struct primitive_stream_slice {
  const struct dvm_object *array;
  const struct rt_list *items;
  uint32_t start,end;
};

static struct primitive_stream_slice primitive_stream_slice(struct dvm *vm,dvm_ref stream)
{
  union dvm_value value={0};
  (void)(dvm_get_field)(vm,stream,"array","Ljava/lang/Object;",&value);
  const struct dvm_object *array=dvm__obj(vm,value.l);
  if (array)
    return (struct primitive_stream_slice){.array=array,.start=(uint32_t)rt_get_int(vm,stream,"start"),
                                           .end=(uint32_t)rt_get_int(vm,stream,"end")};
  const struct rt_list *list=st_items(vm,stream);
  return (struct primitive_stream_slice){.items=list,.end=list ? list->size : 0};
}

static bool primitive_stream_consume(struct dvm *vm,dvm_ref stream)
{
  if (rt_get_int(vm,stream,"consumed")) {
    dvm__throw(vm,"java/lang/IllegalStateException","stream has already been operated upon or closed");
    return false;
  }
  rt_set_int(vm,stream,"consumed",1);
  return true;
}

static bool primitive_stream_iterator(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                                      int nargs,union dvm_value *out)
{
  (void)args; (void)nargs;
  if (!primitive_stream_consume(vm,self)) return false;
  struct primitive_stream_slice slice=primitive_stream_slice(vm,self);
  const char *cls=slice.array && slice.array->elem_kind=='D' ? "Llunaria/util/DoubleArrayIterator;"
                                                          : "Llunaria/util/IntArrayIterator;";
  dvm_ref iterator=dvm_new_object(vm,dvm__class_by_desc(vm,cls));
  if (!iterator) return false;
  (void)(dvm_set_field)(vm,iterator,"stream","Ljava/lang/Object;",(union dvm_value){.l=self});
  rt_set_int(vm,iterator,"index",(int32_t)slice.start);
  rt_set_int(vm,iterator,"end",(int32_t)slice.end);
  RETL(iterator);
}

static bool primitive_iterator_next(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                                    int nargs,union dvm_value *out)
{
  (void)args; (void)nargs;
  uint32_t index=(uint32_t)rt_get_int(vm,self,"index");
  bool available=index<(uint32_t)rt_get_int(vm,self,"end");
  if (builtin_is("hasNext")) RETI(available);
  if (!available) {
    dvm__throw(vm,"java/util/NoSuchElementException","iterator exhausted");
    return false;
  }
  union dvm_value stream={0},value={0};
  (void)(dvm_get_field)(vm,self,"stream","Ljava/lang/Object;",&stream);
  struct primitive_stream_slice slice=primitive_stream_slice(vm,stream.l);
  rt_set_int(vm,self,"index",(int32_t)(index+1));
  bool doubles=slice.array && slice.array->elem_kind=='D';
  if (doubles) value.d=((const double *)slice.array->data)[index];
  else if (slice.array) value.i=((const int32_t *)slice.array->data)[index];
  else if (!am_vcall(vm,slice.items->items[index],"intValue","()I",NULL,0,&value)) return false;
  if (builtin_is("next"))
    RETL(box_make(vm,doubles ? "Ljava/lang/Double;" : "Ljava/lang/Integer;",value));
  if (out) *out=value;
  return true;
}

static const struct rt_field rt_primitive_iterator_fields[]={
  {"stream","Ljava/lang/Object;"},{"index","I"},{"end","I"},F_END
};
static const struct rt_method rt_int_iterator[]={
  M("hasNext","()Z",primitive_iterator_next),
  M("nextInt","()I",primitive_iterator_next),
  M("next","()Ljava/lang/Integer;",primitive_iterator_next),
  M("next","()Ljava/lang/Object;",primitive_iterator_next),
  M_END
};
static const struct rt_method rt_double_iterator[]={
  M("hasNext","()Z",primitive_iterator_next),
  M("nextDouble","()D",primitive_iterator_next),
  M("next","()Ljava/lang/Double;",primitive_iterator_next),
  M("next","()Ljava/lang/Object;",primitive_iterator_next),
  M_END
};
static const char *const rt_primitive_iterator_ifaces[]={"Ljava/util/Iterator;",NULL};
static const char *const rt_primitive_specialized_ifaces[]={"Ljava/util/PrimitiveIterator;",NULL};
static const char *const rt_int_iterator_ifaces[]={"Ljava/util/PrimitiveIterator$OfInt;",NULL};
static const char *const rt_double_iterator_ifaces[]={"Ljava/util/PrimitiveIterator$OfDouble;",NULL};

static bool primitive_stream_terminal(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                                      int nargs,union dvm_value *out)
{
  (void)args; (void)nargs;
  if (builtin_is("close")) {
    rt_set_int(vm,self,"consumed",1);
    RETV();
  }
  if (!primitive_stream_consume(vm,self)) return false;
  struct primitive_stream_slice slice=primitive_stream_slice(vm,self);
  uint32_t count=slice.end-slice.start;
  if (builtin_is("count")) RETJ(count);
  bool doubles=slice.array && slice.array->elem_kind=='D';
  bool sum=builtin_is("sum"), boxed=builtin_is("boxed");
  dvm_ref container=0;
  if (!sum) {
    container=boxed ? coll_new_list(vm,ST_LIST_DESC) : dvm_new_array(vm,doubles ? 'D' : 'I',NULL,count);
    if (!container) return false;
    if (!boxed && slice.array) {
      size_t width=doubles ? sizeof(double) : sizeof(int32_t);
      if (count) memcpy(dvm_array_data(vm,container),(const char *)slice.array->data+(size_t)slice.start*width,
                        (size_t)count*width);
      RETL(container);
    }
  }
  uint32_t total=0;
  for (uint32_t i=slice.start; i<slice.end; ++i) {
    union dvm_value value={0};
    if (doubles) value.d=((const double *)slice.array->data)[i];
    else if (slice.array) value.i=((const int32_t *)slice.array->data)[i];
    else if (!am_vcall(vm,slice.items->items[i],"intValue","()I",NULL,0,&value)) return false;
    if (sum) total+=(uint32_t)value.i;
    else if (boxed) {
      dvm_ref item=slice.items ? slice.items->items[i] : box_make(vm,doubles ? "Ljava/lang/Double;" : "Ljava/lang/Integer;",value);
      if (!item || !st_add(vm,container,item)) return false;
    } else ((int32_t *)dvm_array_data(vm,container))[i-slice.start]=value.i;
  }
  if (sum) RETI((int32_t)total);
  if (boxed) RETL(st_new(vm,"Ljava/util/stream/Stream;",container));
  RETL(container);
}

static const struct rt_method rt_stream[] = {
  M("filter", "(Ljava/util/function/Predicate;)Ljava/util/stream/Stream;", st_filter_map),
  M("map", "(Ljava/util/function/Function;)Ljava/util/stream/Stream;", st_filter_map),
  M("flatMap", "(Ljava/util/function/Function;)Ljava/util/stream/Stream;", st_filter_map),
  M("peek", "(Ljava/util/function/Consumer;)Ljava/util/stream/Stream;", st_filter_map),
  M("mapToInt", "(Ljava/util/function/ToIntFunction;)Ljava/util/stream/IntStream;", st_filter_map),
  M("forEach", "(Ljava/util/function/Consumer;)V", st_for_each),
  M("forEachOrdered", "(Ljava/util/function/Consumer;)V", st_for_each),
  M("anyMatch", "(Ljava/util/function/Predicate;)Z", st_match),
  M("allMatch", "(Ljava/util/function/Predicate;)Z", st_match),
  M("noneMatch", "(Ljava/util/function/Predicate;)Z", st_match),
  M("findFirst", "()Ljava/util/Optional;", st_find_first),
  M("findAny", "()Ljava/util/Optional;", st_find_first),
  M("count", "()J", st_count),
  M("limit", "(J)Ljava/util/stream/Stream;", st_limit_skip),
  M("skip", "(J)Ljava/util/stream/Stream;", st_limit_skip),
  M("distinct", "()Ljava/util/stream/Stream;", st_distinct),
  M("sorted", "()Ljava/util/stream/Stream;", st_sorted),
  M("sorted", "(Ljava/util/Comparator;)Ljava/util/stream/Stream;", st_sorted),
  M("min", "(Ljava/util/Comparator;)Ljava/util/Optional;", st_min_max),
  M("max", "(Ljava/util/Comparator;)Ljava/util/Optional;", st_min_max),
  M("reduce", "(Ljava/lang/Object;Ljava/util/function/BinaryOperator;)Ljava/lang/Object;", st_reduce),
  M("reduce", "(Ljava/util/function/BinaryOperator;)Ljava/util/Optional;", st_reduce),
  M("toArray", "()[Ljava/lang/Object;", st_to_array),
  M("toList", "()Ljava/util/List;", st_to_list),
  M("iterator", "()Ljava/util/Iterator;", st_iterator),
  M("collect", "(Ljava/util/stream/Collector;)Ljava/lang/Object;", st_collect),
  M("collect", "(Ljava/util/function/Supplier;Ljava/util/function/BiConsumer;"
               "Ljava/util/function/BiConsumer;)Ljava/lang/Object;", st_collect),
  M("parallel", "()Ljava/util/stream/Stream;", st_self),
  M("sequential", "()Ljava/util/stream/Stream;", st_self),
  M("unordered", "()Ljava/util/stream/Stream;", st_self),
  M("onClose", "(Ljava/lang/Runnable;)Ljava/util/stream/Stream;", st_self),
  M("close", "()V", nop_void),
  SM("of", "([Ljava/lang/Object;)Ljava/util/stream/Stream;", st_of),
  SM("of", "(Ljava/lang/Object;)Ljava/util/stream/Stream;", st_of),
  SM("empty", "()Ljava/util/stream/Stream;", st_of),
  M_END,
};

static bool int_stream_range(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self; (void)nargs;
  const int64_t last=(int64_t)ARG(1).i+(builtin_is("rangeClosed") ? 1 : 0);
  const int64_t count=last>ARG(0).i ? last-ARG(0).i : 0;
  dvm_ref array=count<=INT32_MAX ? dvm_new_array(vm,'I',NULL,(uint32_t)count) : 0;
  if (!array) {
    if (!dvm_exception(vm)) dvm__throw(vm,"java/lang/OutOfMemoryError","int range");
    return false;
  }
  for (int64_t i=0;i<count;++i) ((int32_t *)dvm_array_data(vm,array))[i]=(int32_t)(ARG(0).i+i);
  dvm_pin(vm,array);
  dvm_ref stream=dvm_new_object(vm,dvm_find_class(vm,"java/util/stream/IntStream"));
  dvm_unpin(vm,array);
  if (!stream) return false;
  (void)(dvm_set_field)(vm,stream,"array","Ljava/lang/Object;",(union dvm_value){.l=array});
  rt_set_int(vm,stream,"end",(int32_t)count);
  RETL(stream);
}
/* mapToObj / forEach: one call of the function per value. */
static bool int_stream_each(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if (!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","function");
    return false;
  }
  if (!primitive_stream_consume(vm,self)) return false;
  const bool map=builtin_is("mapToObj");
  const dvm_ref list=map ? coll_new_list(vm,ST_LIST_DESC) : 0;
  if (map && !list) return false;
  if (list) dvm_pin(vm,list);
  struct primitive_stream_slice slice=primitive_stream_slice(vm,self);
  bool good=true;
  for (uint32_t i=slice.start;good && i<slice.end;++i) {
    union dvm_value value={0},result={0};
    if (slice.array) value.i=((const int32_t *)slice.array->data)[i];
    else good=am_vcall(vm,slice.items->items[i],"intValue","()I",NULL,0,&value);
    good=good && am_vcall(vm,ARG(0).l,map ? "apply" : "accept",map ? "(I)Ljava/lang/Object;" : "(I)V",&value,1,&result);
    if (good && map) good=st_add(vm,list,result.l);
  }
  const dvm_ref stream=good && map ? st_new(vm,"Ljava/util/stream/Stream;",list) : 0;
  if (list) dvm_unpin(vm,list);
  if (!good) return false;
  RETL(stream);
}

static const struct rt_method rt_int_stream[] = {
  SM("range","(II)Ljava/util/stream/IntStream;",int_stream_range),
  SM("rangeClosed","(II)Ljava/util/stream/IntStream;",int_stream_range),
  M("mapToObj","(Ljava/util/function/IntFunction;)Ljava/util/stream/Stream;",int_stream_each),
  M("forEach","(Ljava/util/function/IntConsumer;)V",int_stream_each),
  M("iterator","()Ljava/util/PrimitiveIterator$OfInt;",primitive_stream_iterator),
  M("iterator","()Ljava/util/Iterator;",primitive_stream_iterator),
  M("sum","()I",primitive_stream_terminal),
  M("count","()J",primitive_stream_terminal),
  M("toArray","()[I",primitive_stream_terminal),
  M("boxed","()Ljava/util/stream/Stream;",primitive_stream_terminal),
  M("close","()V",primitive_stream_terminal),
  M_END,
};
static const struct rt_method rt_double_stream[] = {
  M("iterator","()Ljava/util/PrimitiveIterator$OfDouble;",primitive_stream_iterator),
  M("iterator","()Ljava/util/Iterator;",primitive_stream_iterator),
  M("count","()J",primitive_stream_terminal),
  M("toArray","()[D",primitive_stream_terminal),
  M("boxed","()Ljava/util/stream/Stream;",primitive_stream_terminal),
  M("close","()V",primitive_stream_terminal),
  M_END,
};
static const struct rt_field rt_primitive_stream_fields[]={
  {"items","Ljava/util/ArrayList;"},{"array","Ljava/lang/Object;"},
  {"start","I"},{"end","I"},{"consumed","I"},F_END
};

static const struct rt_field rt_stream_fields[] = {
  { "items", "Ljava/util/ArrayList;" }, F_END
};

static const struct rt_method rt_collectors[] = {
  SM("toList", "()Ljava/util/stream/Collector;", cls_make),
  SM("toSet", "()Ljava/util/stream/Collector;", cls_make),
  SM("toCollection", "(Ljava/util/function/Supplier;)Ljava/util/stream/Collector;", cls_make),
  SM("joining", "()Ljava/util/stream/Collector;", cls_make),
  SM("joining", "(Ljava/lang/CharSequence;)Ljava/util/stream/Collector;", cls_make),
  SM("joining", "(Ljava/lang/CharSequence;Ljava/lang/CharSequence;Ljava/lang/CharSequence;)"
                "Ljava/util/stream/Collector;", cls_make),
  SM("toMap", "(Ljava/util/function/Function;Ljava/util/function/Function;)"
              "Ljava/util/stream/Collector;", cls_make),
  SM("toMap", "(Ljava/util/function/Function;Ljava/util/function/Function;"
              "Ljava/util/function/BinaryOperator;)Ljava/util/stream/Collector;", cls_make),
  M_END,
};

static const struct rt_field rt_collector_fields[] = {
  { "kind", "I" }, { "a", "Ljava/lang/Object;" }, { "b", "Ljava/lang/Object;" },
  { "c", "Ljava/lang/Object;" }, { "d", "Ljava/lang/Object;" }, F_END
};

/* Arrays.stream(T[]) is Stream.of(array): same items, same order. */
static const struct rt_method rt_x_arrays_stream[] = {
  SM("stream", "([Ljava/lang/Object;)Ljava/util/stream/Stream;", st_of),
  M_END,
};
