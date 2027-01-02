/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/* android.content / android.os / android.net / android.webkit / android.text /
 * android.media additions.
 *
 * Merged into the builtin tables through rt_extras (see dvm_runtime_define).
 * Included from dvm_runtime.c; the platform classes these extend are defined
 * above. */

#ifndef DVM_EXTRAS_ANDROID_H
#define DVM_EXTRAS_ANDROID_H

/* -------------------------------------------------------------- AudioManager */

/* generateAudioSessionId(): a fresh, positive session id every call, as
 * audioserver hands them out. */
static bool x_audio_generateSessionId(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                      int nargs, union dvm_value *out)
{
  (void)vm;
  (void)self;
  (void)args;
  (void)nargs;
  static _Atomic int32_t next = 1;
  RETI(atomic_fetch_add(&next, 1));
}

static const struct rt_method rt_x_audio_manager[] = {
  M("generateAudioSessionId", "()I", x_audio_generateSessionId),
  M_END,
};

/* ---------------------------------------------------------------- Vibrator */

/* This device has no vibration motor, so no haptic primitive is supported. */
static const struct rt_method rt_x_vibrator[] = {
  M("hasVibrator", "()Z", ret_false),
  M("hasAmplitudeControl", "()Z", ret_false),
  M("areAllPrimitivesSupported", "([I)Z", ret_false),
  M("areAllEffectsSupported", "([I)[I", ret_null),
  M_END,
};

/* -------------------------------------------------------------- StrictMode */

/* The VM policy is process-wide (the thread policy is per thread): a mask of
 * the detectors and penalties its builder switched on. */
static const struct rt_field rt_x_vm_policy_fields[] = { { "mask", "I" }, F_END };

static dvm_ref x_vm_policy_new(struct dvm *vm, int32_t mask)
{
  dvm_ref policy = dvm_new_object(vm, dvm_find_class(vm, "android/os/StrictMode$VmPolicy"));
  if (policy) rt_set_int(vm, policy, "mask", mask);
  return policy;
}

static dvm_ref g_x_vm_policy;

static bool x_strict_vmPolicy(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                              int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  if (builtin_is("setVmPolicy")) {
    if (!ARG(0).l) {
      dvm__throw(vm, "java/lang/NullPointerException", "policy");
      return false;
    }
    if (g_x_vm_policy) dvm_unpin(vm, g_x_vm_policy);
    g_x_vm_policy = ARG(0).l;
    dvm_pin(vm, g_x_vm_policy);
    RETV();
  }
  if (!g_x_vm_policy) {
    g_x_vm_policy = x_vm_policy_new(vm, 0);       /* VmPolicy.LAX */
    if (!g_x_vm_policy) return false;
    dvm_pin(vm, g_x_vm_policy);
  }
  RETL(g_x_vm_policy);
}

static const struct rt_method rt_x_strictmode[] = {
  SM("getVmPolicy", "()Landroid/os/StrictMode$VmPolicy;", x_strict_vmPolicy),
  SM("setVmPolicy", "(Landroid/os/StrictMode$VmPolicy;)V", x_strict_vmPolicy),
  M_END,
};

/* VmPolicy.Builder: each detect... or penalty... call sets one bit, in the order the
 * methods are listed; build() freezes them into a VmPolicy. */
static const char *const x_vm_builder_bits[] = {
  "detectActivityLeaks", "detectCleartextNetwork", "detectContentUriWithoutPermission",
  "detectCredentialProtectedWhileLocked", "detectFileUriExposure", "detectImplicitDirectBoot",
  "detectIncorrectContextUse", "detectLeakedClosableObjects", "detectLeakedRegistrationObjects",
  "detectLeakedSqlLiteObjects", "detectNonSdkApiUsage", "detectUnsafeIntentLaunch",
  "detectUntaggedSockets", "penaltyDeath", "penaltyDeathOnCleartextNetwork",
  "penaltyDeathOnFileUriExposure", "penaltyDropBox", "penaltyListener", "penaltyLog", NULL
};

static bool x_vm_builder(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  const char *name = builtin_name(vm);
  int32_t mask = rt_get_int(vm, self, "mask");
  if (dvm_streq(name,"<init>")) RETV();
  if (dvm_streq(name,"build")) {
    dvm_ref policy = x_vm_policy_new(vm, mask);
    if (!policy) return false;
    RETL(policy);
  }
  if (dvm_streq(name,"detectAll")) mask |= 0x1fff;                       /* every detector, no penalty */
  else if (dvm_streq(name,"permitNonSdkApiUsage")) mask &= ~(1 << 10);
  else if (dvm_streq(name,"permitUnsafeIntentLaunch")) mask &= ~(1 << 11);
  else for (int i = 0; x_vm_builder_bits[i]; ++i)
      if (!strcmp(name, x_vm_builder_bits[i])) {
        mask |= 1 << i;
        break;
      }
  rt_set_int(vm, self, "mask", mask);
  RETL(self);
}

static const struct rt_method rt_x_vm_builder[] = {
  M("<init>", "()V", x_vm_builder),
  M("detectActivityLeaks", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("detectAll", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("detectCleartextNetwork", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("detectContentUriWithoutPermission", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("detectCredentialProtectedWhileLocked", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("detectFileUriExposure", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("detectImplicitDirectBoot", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("detectIncorrectContextUse", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("detectLeakedClosableObjects", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("detectLeakedRegistrationObjects", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("detectLeakedSqlLiteObjects", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("detectNonSdkApiUsage", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("detectUnsafeIntentLaunch", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("detectUntaggedSockets", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("penaltyDeath", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("penaltyDeathOnCleartextNetwork", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("penaltyDeathOnFileUriExposure", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("penaltyDropBox", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("penaltyListener", "(Ljava/util/concurrent/Executor;Landroid/os/StrictMode$OnVmViolationListener;)Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("penaltyLog", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("permitNonSdkApiUsage", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("permitUnsafeIntentLaunch", "()Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("setClassInstanceLimit", "(Ljava/lang/Class;I)Landroid/os/StrictMode$VmPolicy$Builder;", x_vm_builder),
  M("build", "()Landroid/os/StrictMode$VmPolicy;", x_vm_builder),
  M_END,
};

/* ----------------------------------------------------------- ComponentName */

/* flattenToShortString(): "pkg/.Class" when the class lives in the package. */
static bool x_component_flattenShort(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                     int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value pkg = { 0 }, cls = { 0 };
  (void)(dvm_get_field)(vm, self, "pkg", "Ljava/lang/String;", &pkg);
  (void)(dvm_get_field)(vm, self, "cls", "Ljava/lang/String;", &cls);
  if (!pkg.l || !cls.l) {
    /* The long form is the only one this component has fields for. */
    return am_vcall(vm, self, "flattenToString", "()Ljava/lang/String;", NULL, 0, out);
  }
  const char *p = dvm_string_utf8(vm, pkg.l), *c = dvm_string_utf8(vm, cls.l);
  if (!p || !c) return false;
  const size_t pl = strlen(p);
  char text[1024];
  if (!strncmp(c, p, pl) && c[pl] == '.') snprintf(text, sizeof text, "%s/%s", p, c + pl);
  else snprintf(text, sizeof text, "%s/%s", p, c);
  RETL(dvm_new_string(vm, text));
}

static const struct rt_method rt_x_component[] = {
  M("flattenToShortString", "()Ljava/lang/String;", x_component_flattenShort),
  M_END,
};

/* ------------------------------------------------------------- IntentFilter *
 *
 * Action, category and data matching exactly as the framework does it, so a
 * receiver registered for an action (or a scheme/type) hears what it should. */

static bool x_if_str_in(struct dvm *vm, dvm_ref list, const char *s, bool fold)
{
  struct rt_list *l = list ? list_of(vm, list) : NULL;
  for (uint32_t i = 0; l && i < l->size; ++i) {
    const char *e = dvm_string_utf8(vm, l->items[i]);
    if (e && (fold ? !strcasecmp(e, s) : !strcmp(e, s))) return true;
  }
  return false;
}

static const char *x_if_field_for(const char *name)
{
  if (strstr(name, "Action") || !strcmp(name, "actionsIterator")) return "actions";
  if (strstr(name, "Categor") || !strcmp(name, "categoriesIterator")) return "categories";
  if (strstr(name, "Scheme") || !strcmp(name, "schemesIterator")) return "schemes";
  if (strstr(name, "Type") || !strcmp(name, "typesIterator")) return "types";
  if (strstr(name, "Authorit")) return "authorities";
  return "paths";
}

/* addAction / addCategory / addDataScheme: a set, in insertion order. */
static bool x_if_add(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)nargs;
  (void)out;
  const char *name = builtin_name(vm);
  /* IntentFilter(String action) has the same action semantics as addAction,
   * including null rejection. A constructor name is not a data-path API. */
  if (!strcmp(name, "<init>")) name = "addAction";
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "%s", name);
    return false;
  }
  const char *s = dvm_string_utf8(vm, ARG(0).l);
  const char *field = x_if_field_for(name);
  dvm_ref list = x_if_list(vm, self, field, true);
  if (!list || !s) return false;
  if (!strcmp(name, "addDataType")) {
    /* MIME types are "type/subtype"; anything else is malformed. */
    const char *slash = strchr(s, '/');
    if (!slash || slash == s || !slash[1] || strchr(slash + 1, '/')) {
      dvm__throw(vm, "android/content/IntentFilter$MalformedMimeTypeException", "%s", s);
      return false;
    }
  }
  if (!x_if_str_in(vm, list, s, !strcmp(name, "addDataType"))) {
    union dvm_value ignored = { 0 };
    if (!list_add(vm, list, args, 1, &ignored)) return false;
  }
  if (!strcmp(name, "addAction")) {
    union dvm_value first = { 0 };
    (void)(dvm_get_field)(vm, self, "action", "Ljava/lang/String;", &first);
    if (!first.l) (void)(dvm_set_field)(vm, self, "action", "Ljava/lang/String;", ARG(0));
  } else if (!strcmp(name, "addDataScheme")) {
    (void)(dvm_set_field)(vm, self, "scheme", "Ljava/lang/String;", ARG(0));
  }
  RETV();
}

static bool x_if_has(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)nargs;
  const char *name = builtin_name(vm);
  const char *s = ARG(0).l ? dvm_string_utf8(vm, ARG(0).l) : NULL;
  RETI(s && x_if_str_in(vm, x_if_list(vm, self, x_if_field_for(name), false), s, dvm_streq(name,"hasDataType")));
}

static bool x_if_count(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                       int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct rt_list *l = list_of(vm, x_if_list(vm, self, x_if_field_for(builtin_name(vm)), false));
  RETI(l ? (int32_t)l->size : 0);
}

static bool x_if_get(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)nargs;
  struct rt_list *l = list_of(vm, x_if_list(vm, self, x_if_field_for(builtin_name(vm)), false));
  if (!l || ARG(0).i < 0 || (uint32_t)ARG(0).i >= l->size) {
    dvm__throw(vm, "java/lang/IndexOutOfBoundsException", "Index: %d", ARG(0).i);
    return false;
  }
  RETL(l->items[ARG(0).i]);
}

static bool x_if_iterator(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  dvm_ref list = x_if_list(vm, self, x_if_field_for(builtin_name(vm)), false);
  if (!list) {
    list = coll_new_list(vm, "Ljava/util/ArrayList;");
    if (!list) return false;
  }
  return am_vcall(vm, list, "iterator", "()Ljava/util/Iterator;", NULL, 0, out);
}

static bool x_if_setPriority(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)nargs;
  (void)out;
  if (builtin_is("getPriority")) RETI(rt_get_int(vm, self, "priority"));
  rt_set_int(vm, self, "priority", ARG(0).i);
  RETV();
}

/* addDataAuthority(host, port): kept as "host" or "host:port".  A leading '*'
 * in the host is a wildcard prefix; a port of "*" or null accepts any. */
static bool x_if_addAuthority(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                              int nargs, union dvm_value *out)
{
  (void)nargs;
  (void)out;
  const char *host = ARG(0).l ? dvm_string_utf8(vm, ARG(0).l) : NULL;
  const char *port = ARG(1).l ? dvm_string_utf8(vm, ARG(1).l) : NULL;
  if (!host) {
    dvm__throw(vm, "java/lang/NullPointerException", "host");
    return false;
  }
  char text[512];
  snprintf(text, sizeof text, "%s:%s", host, port ? port : "*");
  dvm_ref list = x_if_list(vm, self, "authorities", true);
  union dvm_value item = { .l = dvm_new_string(vm, text) }, ignored = { 0 };
  if (!list || !item.l || !list_add(vm, list, &item, 1, &ignored)) return false;
  RETV();
}

/* addDataPath(path, type): LITERAL (0), PREFIX (1), SIMPLE_GLOB (2). */
static bool x_if_addPath(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  (void)nargs;
  (void)out;
  const char *path = ARG(0).l ? dvm_string_utf8(vm, ARG(0).l) : NULL;
  if (!path) {
    dvm__throw(vm, "java/lang/NullPointerException", "path");
    return false;
  }
  char text[1024];
  snprintf(text, sizeof text, "%d:%s", ARG(1).i, path);
  dvm_ref list = x_if_list(vm, self, "paths", true);
  union dvm_value item = { .l = dvm_new_string(vm, text) }, ignored = { 0 };
  if (!list || !item.l || !list_add(vm, list, &item, 1, &ignored)) return false;
  RETV();
}

/* Simple glob: '.' matches one char, '*' any run; ".*" is the usual wildcard. */
static bool x_glob(const char *pat, const char *s)
{
  if (!*pat) return !*s;
  if (pat[0] == '\\' && pat[1]) return *s == pat[1] && x_glob(pat + 2, s + 1);
  if (pat[1] == '*') {
    for (const char *t = s;; ++t) {
      if (x_glob(pat + 2, t)) return true;
      if (!*t || (pat[0] != '.' && *t != pat[0])) return false;
    }
  }
  if (*s && (pat[0] == '.' || pat[0] == *s)) return x_glob(pat + 1, s + 1);
  return false;
}

static bool x_if_path_ok(struct dvm *vm, dvm_ref paths, const char *path)
{
  struct rt_list *l = paths ? list_of(vm, paths) : NULL;
  for (uint32_t i = 0; l && i < l->size; ++i) {
    const char *e = dvm_string_utf8(vm, l->items[i]);
    if (!e || !path) continue;
    const int type = atoi(e);
    const char *p = strchr(e, ':') + 1;
    if ((type == 0 && !strcmp(p, path)) || (type == 1 && !strncmp(p, path, strlen(p)) && false) ||
        (type == 1 && !strncmp(path, p, strlen(p))) || (type == 2 && x_glob(p, path))) return true;
  }
  return false;
}

static bool x_if_hasPath(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  (void)nargs;
  const char *path = ARG(0).l ? dvm_string_utf8(vm, ARG(0).l) : NULL;
  RETI(x_if_path_ok(vm, x_if_list(vm, self, "paths", false), path));
}

/* The Uri's authority matched against the filter's: -2 for none, else a
 * MATCH_CATEGORY_HOST (0x300000) or _PORT (0x400000) score. */
static int32_t x_if_matchAuthority(struct dvm *vm, dvm_ref self, dvm_ref data)
{
  dvm_ref list = x_if_list(vm, self, "authorities", false);
  struct rt_list *l = list ? list_of(vm, list) : NULL;
  if (!l || !l->size) return -2;
  if (!data) return -2;
  union dvm_value host = { 0 }, port = { .i = -1 };
  if (!am_vcall(vm, data, "getHost", "()Ljava/lang/String;", NULL, 0, &host) ||
      !am_vcall(vm, data, "getPort", "()I", NULL, 0, &port)) return -2;
  const char *h = host.l ? dvm_string_utf8(vm, host.l) : NULL;
  if (!h) return -2;
  int32_t best = -2;
  for (uint32_t i = 0; i < l->size; ++i) {
    const char *e = dvm_string_utf8(vm, l->items[i]);
    if (!e) continue;
    char fh[512];
    snprintf(fh, sizeof fh, "%s", e);
    char *colon = strrchr(fh, ':');
    const char *fp = colon ? colon + 1 : "*";
    if (colon) *colon = '\0';
    const bool wild = fh[0] == '*';
    if (wild ? (strlen(h) < strlen(fh + 1) || strcasecmp(h + strlen(h) - strlen(fh + 1), fh + 1)) : strcasecmp(h, fh)) continue;
    if (!strcmp(fp, "*")) {
      if (best < 0x300000) best = 0x300000;
      continue;
    }
    if (port.i == atoi(fp)) best = 0x400000;
  }
  return best;
}

static int32_t x_if_match_data(struct dvm *vm, dvm_ref self, const char *type, const char *scheme, dvm_ref data)
{
  dvm_ref types = x_if_list(vm, self, "types", false), schemes = x_if_list(vm, self, "schemes", false);
  struct rt_list *tl = types ? list_of(vm, types) : NULL, *sl = schemes ? list_of(vm, schemes) : NULL;
  const bool has_types = tl && tl->size, has_schemes = sl && sl->size;
  int32_t match = 0x100000;                       /* MATCH_CATEGORY_EMPTY */
  if (!has_types && !has_schemes) return !type && !data ? 0x108000 : -2;
  if (has_schemes) {
    if (x_if_str_in(vm, schemes, scheme ? scheme : "", false)) match = 0x200000;   /* SCHEME */
    else return -2;
    if (x_if_list(vm, self, "authorities", false) && list_of(vm, x_if_list(vm, self, "authorities", false))->size) {
      const int32_t auth = x_if_matchAuthority(vm, self, data);
      if (auth < 0) return -2;
      dvm_ref paths = x_if_list(vm, self, "paths", false);
      if (!paths || !list_of(vm, paths)->size) match = auth;
      else {
        union dvm_value p = { 0 };
        if (data && !am_vcall(vm, data, "getPath", "()Ljava/lang/String;", NULL, 0, &p)) return -2;
        if (x_if_path_ok(vm, paths, p.l ? dvm_string_utf8(vm, p.l) : NULL)) match = 0x500000;   /* PATH */
        else return -2;
      }
    }
  } else if (scheme && *scheme && strcmp(scheme, "content") && strcmp(scheme, "file")) return -2;
  if (has_types) {
    bool found = false;
    if (type) {
      const char *slash = strchr(type, '/');
      for (uint32_t i = 0; !found && i < tl->size; ++i) {
        const char *want = dvm_string_utf8(vm, tl->items[i]);
        if (!want) continue;
        if (!strcasecmp(want, type)) found = true;
        else if (slash) {
          const char *ws = strchr(want, '/');
          if (ws && !strcmp(ws, "/*") && !strncasecmp(want, type, (size_t)(slash - type)) && ws - want == slash - type) found = true;
          else if (!strcmp(want, "*/*")) found = true;
        }
      }
    }
    if (found) match = 0x600000;
    else return -1;     /* TYPE; NO_MATCH_TYPE */
  } else if (type) return -1;
  return match + 0x8000;                            /* MATCH_ADJUSTMENT_NORMAL */
}

static bool x_if_matchAction(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)nargs;
  const char *a = ARG(0).l ? dvm_string_utf8(vm, ARG(0).l) : NULL;
  RETI(a && x_if_str_in(vm, x_if_list(vm, self, "actions", false), a, false));
}

/* matchCategories(set): null when every category is one the filter lists, else
 * the first that is not. */
static bool x_if_matchCategories(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                 int nargs, union dvm_value *out)
{
  (void)nargs;
  if (!ARG(0).l) RETL(0);
  union dvm_value it = { 0 }, more = { 0 }, item = { 0 };
  if (!am_vcall(vm, ARG(0).l, "iterator", "()Ljava/util/Iterator;", NULL, 0, &it)) return false;
  dvm_ref mine = x_if_list(vm, self, "categories", false);
  for (;;) {
    if (!am_vcall(vm, it.l, "hasNext", "()Z", NULL, 0, &more) || !more.i) break;
    if (!am_vcall(vm, it.l, "next", "()Ljava/lang/Object;", NULL, 0, &item)) return false;
    const char *c = item.l ? dvm_string_utf8(vm, item.l) : NULL;
    if (c && !x_if_str_in(vm, mine, c, false)) RETL(item.l);
  }
  RETL(0);
}

static bool x_if_matchDataM(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  (void)nargs;
  RETI(x_if_match_data(vm, self,
                       ARG(0).l ? dvm_string_utf8(vm, ARG(0).l) : NULL, ARG(1).l ? dvm_string_utf8(vm, ARG(1).l) : NULL, ARG(2).l));
}

/* match(action, type, scheme, data, categories, logTag), and the Intent form. */
static bool x_if_match(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                       int nargs, union dvm_value *out)
{
  (void)nargs;
  const char *action, *type, *scheme;
  dvm_ref data, categories;
  if (strstr(builtin_sig(vm), "Intent;")) {              /* (ContentResolver, Intent, boolean, String) */
    dvm_ref intent = ARG(1).l;
    if (!intent) {
      dvm__throw(vm, "java/lang/NullPointerException", "intent");
      return false;
    }
    union dvm_value a = { 0 }, t = { 0 }, s = { 0 }, d = { 0 }, c = { 0 };
    if (!am_vcall(vm, intent, "getAction", "()Ljava/lang/String;", NULL, 0, &a) ||
        !am_vcall(vm, intent, "getType", "()Ljava/lang/String;", NULL, 0, &t) ||
        !am_vcall(vm, intent, "getScheme", "()Ljava/lang/String;", NULL, 0, &s) ||
        !am_vcall(vm, intent, "getData", "()Landroid/net/Uri;", NULL, 0, &d) ||
        !am_vcall(vm, intent, "getCategories", "()Ljava/util/Set;", NULL, 0, &c)) return false;
    action = a.l ? dvm_string_utf8(vm, a.l) : NULL;
    type = t.l ? dvm_string_utf8(vm, t.l) : NULL;
    scheme = s.l ? dvm_string_utf8(vm, s.l) : NULL;
    data = d.l;
    categories = c.l;
  } else {
    action = ARG(0).l ? dvm_string_utf8(vm, ARG(0).l) : NULL;
    type = ARG(1).l ? dvm_string_utf8(vm, ARG(1).l) : NULL;
    scheme = ARG(2).l ? dvm_string_utf8(vm, ARG(2).l) : NULL;
    data = ARG(3).l;
    categories = ARG(4).l;
  }
  if (action && !x_if_str_in(vm, x_if_list(vm, self, "actions", false), action, false)) RETI(-3);   /* NO_MATCH_ACTION */
  const int32_t dm = x_if_match_data(vm, self, type, scheme, data);
  if (dm < 0) RETI(dm);
  if (categories) {
    union dvm_value arg = { .l = categories }, missing = { 0 };
    if (!x_if_matchCategories(vm, self, &arg, 1, &missing)) return false;
    if (missing.l) RETI(-4);                                                         /* NO_MATCH_CATEGORY */
  }
  RETI(dm);
}

static bool x_if_copy(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  (void)nargs;
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "source");
    return false;
  }
  for (const struct rt_field *field = rt_intent_filter_fields; field->name; ++field) {
    union dvm_value value = {0};
    if (!(dvm_get_field)(vm, ARG(0).l, field->name, field->type, &value)) return false;
    if (value.l && !strcmp(field->type, "Ljava/util/List;")) {
      struct rt_list *source = list_of(vm, value.l);
      dvm_ref copy = coll_new_list(vm, "Ljava/util/ArrayList;");
      if (!source || !copy) return false;
      for (uint32_t i = 0; i < source->size; ++i) {
        union dvm_value item = { .l = source->items[i] }, ignored = {0};
        if (!list_add(vm, copy, &item, 1, &ignored)) return false;
      }
      value.l = copy;
    }
    if (!(dvm_set_field)(vm, self, field->name, field->type, value)) return false;
  }
  RETV();
}

static const struct rt_method rt_x_intent_filter[] = {
  M("<init>", "()V", empty_void),
  M("<init>", "(Ljava/lang/String;)V", x_if_add),
  M("<init>", "(Landroid/content/IntentFilter;)V", x_if_copy),
  M("addAction", "(Ljava/lang/String;)V", x_if_add), M("hasAction", "(Ljava/lang/String;)Z", x_if_has),
  M("countActions", "()I", x_if_count), M("getAction", "(I)Ljava/lang/String;", x_if_get),
  M("actionsIterator", "()Ljava/util/Iterator;", x_if_iterator),
  M("addCategory", "(Ljava/lang/String;)V", x_if_add), M("hasCategory", "(Ljava/lang/String;)Z", x_if_has),
  M("countCategories", "()I", x_if_count), M("getCategory", "(I)Ljava/lang/String;", x_if_get),
  M("categoriesIterator", "()Ljava/util/Iterator;", x_if_iterator),
  M("addDataScheme", "(Ljava/lang/String;)V", x_if_add), M("hasDataScheme", "(Ljava/lang/String;)Z", x_if_has),
  M("countDataSchemes", "()I", x_if_count), M("getDataScheme", "(I)Ljava/lang/String;", x_if_get),
  M("schemesIterator", "()Ljava/util/Iterator;", x_if_iterator),
  M("addDataType", "(Ljava/lang/String;)V", x_if_add), M("hasDataType", "(Ljava/lang/String;)Z", x_if_has),
  M("countDataTypes", "()I", x_if_count), M("getDataType", "(I)Ljava/lang/String;", x_if_get),
  M("typesIterator", "()Ljava/util/Iterator;", x_if_iterator),
  M("addDataAuthority", "(Ljava/lang/String;Ljava/lang/String;)V", x_if_addAuthority),
  M("countDataAuthorities", "()I", x_if_count),
  M("addDataPath", "(Ljava/lang/String;I)V", x_if_addPath), M("hasDataPath", "(Ljava/lang/String;)Z", x_if_hasPath),
  M("countDataPaths", "()I", x_if_count),
  M("setPriority", "(I)V", x_if_setPriority), M("getPriority", "()I", x_if_setPriority),
  M("matchAction", "(Ljava/lang/String;)Z", x_if_matchAction),
  M("matchCategories", "(Ljava/util/Set;)Ljava/lang/String;", x_if_matchCategories),
  M("matchData", "(Ljava/lang/String;Ljava/lang/String;Landroid/net/Uri;)I", x_if_matchDataM),
  M("match", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Landroid/net/Uri;Ljava/util/Set;Ljava/lang/String;)I", x_if_match),
  M("match", "(Landroid/content/ContentResolver;Landroid/content/Intent;ZLjava/lang/String;)I", x_if_match),
  M_END,
};


/* -------------------------------------------------------------- Connectivity *
 *
 * The link is one always-up wired interface (see cm_getActiveNetwork).  The
 * legacy NetworkInfo views and LinkProperties describe that same link. */

static const struct rt_method rt_x_enum_net_state[] = {
  SM("values", "()[Landroid/net/NetworkInfo$State;", builtin_enum_values),
  SM("valueOf", "(Ljava/lang/String;)Landroid/net/NetworkInfo$State;", builtin_enum_values),
  M_END,
};
static const struct rt_method rt_x_enum_net_detailed[] = {
  SM("values", "()[Landroid/net/NetworkInfo$DetailedState;", builtin_enum_values),
  SM("valueOf", "(Ljava/lang/String;)Landroid/net/NetworkInfo$DetailedState;", builtin_enum_values),
  M_END,
};
static const struct rt_field rt_x_net_state_sfields[] = {
  { "CONNECTED", "Landroid/net/NetworkInfo$State;" }, { "CONNECTING", "Landroid/net/NetworkInfo$State;" },
  { "DISCONNECTED", "Landroid/net/NetworkInfo$State;" }, { "DISCONNECTING", "Landroid/net/NetworkInfo$State;" },
  { "SUSPENDED", "Landroid/net/NetworkInfo$State;" }, { "UNKNOWN", "Landroid/net/NetworkInfo$State;" }, F_END
};
static const struct rt_field rt_x_net_detailed_sfields[] = {
  { "IDLE", "Landroid/net/NetworkInfo$DetailedState;" }, { "SCANNING", "Landroid/net/NetworkInfo$DetailedState;" },
  { "CONNECTING", "Landroid/net/NetworkInfo$DetailedState;" }, { "AUTHENTICATING", "Landroid/net/NetworkInfo$DetailedState;" },
  { "OBTAINING_IPADDR", "Landroid/net/NetworkInfo$DetailedState;" }, { "CONNECTED", "Landroid/net/NetworkInfo$DetailedState;" },
  { "SUSPENDED", "Landroid/net/NetworkInfo$DetailedState;" }, { "DISCONNECTING", "Landroid/net/NetworkInfo$DetailedState;" },
  { "DISCONNECTED", "Landroid/net/NetworkInfo$DetailedState;" }, { "FAILED", "Landroid/net/NetworkInfo$DetailedState;" },
  { "BLOCKED", "Landroid/net/NetworkInfo$DetailedState;" }, { "VERIFYING_POOR_LINK", "Landroid/net/NetworkInfo$DetailedState;" },
  { "CAPTIVE_PORTAL_CHECK", "Landroid/net/NetworkInfo$DetailedState;" }, F_END
};

static bool x_ni_state(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                       int nargs, union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  const bool detailed = builtin_is("getDetailedState");
  union dvm_value v = { 0 };
  (void)dvm_get_static(vm, dvm_find_class(vm, detailed ? "android/net/NetworkInfo$DetailedState" : "android/net/NetworkInfo$State"),
                       dvm_network_enabled() ? "CONNECTED" : "DISCONNECTED",
                       detailed ? "Landroid/net/NetworkInfo$DetailedState;" : "Landroid/net/NetworkInfo$State;", &v);
  RETL(v.l);
}

static const struct rt_method rt_x_network_info[] = {
  M("getState", "()Landroid/net/NetworkInfo$State;", x_ni_state),
  M("getDetailedState", "()Landroid/net/NetworkInfo$DetailedState;", x_ni_state),
  /* Only a Wi-Fi or mobile link carries an SSID/APN; a wired one has none. */
  M("getExtraInfo", "()Ljava/lang/String;", ret_null),
  M("getReason", "()Ljava/lang/String;", ret_null),
  M("isFailover", "()Z", ret_false),
  M_END,
};

/* getNetworkInfo(Network) and getAllNetworkInfo(): the one link. */
static bool x_cm_networkInfo(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value info = { 0 };
  if (!cm_getActiveNetworkInfo(vm, self, NULL, 0, &info)) return false;
  if (!builtin_is("getAllNetworkInfo")) RETL(info.l);
  dvm_ref arr = dvm_new_array(vm, 'L', "Landroid/net/NetworkInfo;", info.l ? 1u : 0u);
  if (arr && info.l) ((dvm_ref *)dvm_array_data(vm, arr))[0] = info.l;
  RETL(arr);
}

/* LinkProperties: the interface name the host's default route uses, its
 * addresses, and the resolvers from resolv.conf. */
static const struct rt_field rt_x_link_properties_fields[] = {
  { "interfaceName", "Ljava/lang/String;" }, { "dnsServers", "Ljava/util/List;" }, F_END
};

static bool x_default_interface(char *name, size_t size)
{
  FILE *f = fopen("/proc/net/route", "r");
  if (!f) return false;
  char line[256];
  bool found = false;
  if (!fgets(line, sizeof line, f)) {                  /* header */
    fclose(f);
    return false;
  }
  while (fgets(line, sizeof line, f)) {
    char iface[32];
    unsigned long dest;
    if (sscanf(line, "%31s %lx", iface, &dest) == 2 && dest == 0) {
      snprintf(name, size, "%s", iface);
      found = true;
      break;
    }
  }
  fclose(f);
  return found;
}

static dvm_ref x_link_properties(struct dvm *vm)
{
  dvm_ref lp = dvm_new_object(vm, dvm_find_class(vm, "android/net/LinkProperties"));
  if (!lp) return 0;
  char iface[32] = "eth0";
  (void)x_default_interface(iface, sizeof iface);
  (void)(dvm_set_field)(vm, lp, "interfaceName", "Ljava/lang/String;", (union dvm_value) {
    .l = dvm_new_string(vm, iface)
  });
  dvm_ref dns = coll_new_list(vm, "Ljava/util/ArrayList;");
  FILE *f = fopen("/etc/resolv.conf", "r");
  char line[256];
  while (dns && f && fgets(line, sizeof line, f)) {
    char ip[128];
    if (sscanf(line, "nameserver %127s", ip) != 1) continue;
    union dvm_value name = { .l = dvm_new_string(vm, ip) }, addr = { 0 }, ignored = { 0 };
    if (name.l && x_call_static(vm, "java/net/InetAddress", "getByName", "(Ljava/lang/String;)Ljava/net/InetAddress;", &name, 1, &addr) && addr.l)
      (void)list_add(vm, dns, &addr, 1, &ignored);
    else dvm_clear_exception(vm);
  }
  if (f) fclose(f);
  (void)(dvm_set_field)(vm, lp, "dnsServers", "Ljava/util/List;", (union dvm_value) {
    .l = dns
  });
  return lp;
}

static bool x_cm_linkProperties(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                int nargs, union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  if (!dvm_network_enabled()) RETL(0);
  RETL(x_link_properties(vm));
}

static bool x_lp_get(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  const char *name = builtin_name(vm);
  if (dvm_streq(name,"getInterfaceName")) return (dvm_get_field)(vm, self, "interfaceName", "Ljava/lang/String;", out);
  if (dvm_streq(name,"getDnsServers")) return (dvm_get_field)(vm, self, "dnsServers", "Ljava/util/List;", out);
  if (dvm_streq(name,"getHttpProxy") || dvm_streq(name,"getPrivateDnsServerName") || dvm_streq(name,"getDomains") ||
      dvm_streq(name,"getTcpBufferSizes")) RETL(0);
  if (dvm_streq(name,"isPrivateDnsActive")) RETI(0);
  RETL(coll_new_list(vm, "Ljava/util/ArrayList;"));          /* getLinkAddresses / getRoutes */
}

static const struct rt_method rt_x_link_properties[] = {
  M("<init>", "()V", empty_void),
  M("getInterfaceName", "()Ljava/lang/String;", x_lp_get), M("getDnsServers", "()Ljava/util/List;", x_lp_get),
  M("getLinkAddresses", "()Ljava/util/List;", x_lp_get), M("getRoutes", "()Ljava/util/List;", x_lp_get),
  M("getHttpProxy", "()Landroid/net/ProxyInfo;", x_lp_get), M("getDomains", "()Ljava/lang/String;", x_lp_get),
  M("isPrivateDnsActive", "()Z", x_lp_get), M("getPrivateDnsServerName", "()Ljava/lang/String;", x_lp_get),
  M_END,
};

static const struct rt_method rt_x_conn_manager[] = {
  M("getNetworkInfo", "(Landroid/net/Network;)Landroid/net/NetworkInfo;", x_cm_networkInfo),
  M("getAllNetworkInfo", "()[Landroid/net/NetworkInfo;", x_cm_networkInfo),
  M("getLinkProperties", "(Landroid/net/Network;)Landroid/net/LinkProperties;", x_cm_linkProperties),
  M_END,
};


/* ------------------------------------------------------------------- Looper *
 *
 * setMessageLogging(Printer): the loop prints a line before and after every
 * message it dispatches, which is how block detectors time the main thread.
 * The line names the handler, its callback and the message's `what`. */

static bool x_looper_setMessageLogging(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                       int nargs, union dvm_value *out)
{
  (void)nargs;
  (void)out;
  (void)(dvm_set_field)(vm, self, "messageLogging", "Landroid/util/Printer;", ARG(0));
  RETV();
}

/* Called by the dispatchers; `looper` 0 is the main looper. */
void dvm_runtime_looper_log(struct dvm *vm, dvm_ref looper, bool begin, dvm_ref runnable)
{
  dvm_ref l = looper ? looper : looper_main(vm);
  union dvm_value printer = { 0 };
  if (!l || !(dvm_get_field)(vm, l, "messageLogging", "Landroid/util/Printer;", &printer) || !printer.l) return;
  struct dvm_class *c = runnable ? dvm_object_class(vm, runnable) : NULL;
  char text[256];
  snprintf(text, sizeof text, "%s Handler (android.os.Handler) {%x} %s: 0",
           begin ? ">>>>> Dispatching to" : "<<<<< Finished to", (unsigned)runnable, c && c->name ? c->name : "null");
  union dvm_value line = { .l = dvm_new_string(vm, text) }, ignored = { 0 };
  dvm_ref raised = vm->exception;
  if (raised) {
    dvm_pin(vm, raised);
    dvm_clear_exception(vm);
  }
  if (line.l) (void)am_vcall(vm, printer.l, "println", "(Ljava/lang/String;)V", &line, 1, &ignored);
  if (dvm_exception(vm)) dvm_clear_exception(vm);        /* a logger must not break the loop */
  if (raised) {
    vm->exception = raised;
    dvm_unpin(vm, raised);
  }
}

static const struct rt_method rt_x_looper[] = {
  M("setMessageLogging", "(Landroid/util/Printer;)V", x_looper_setMessageLogging),
  M_END,
};

/* HandlerThread.onLooperPrepared(): empty in the base class; run() calls it
 * between prepare() and loop(). */
static const struct rt_method rt_x_handler_thread[] = {
  M("onLooperPrepared", "()V", empty_void),
  M_END,
};

/* ------------------------------------------------------------ Settings, etc. */

/* Settings.canDrawOverlays()/canWrite(): SYSTEM_ALERT_WINDOW and WRITE_SETTINGS
 * are special permissions a user grants in Settings; this device has not. */
static const struct rt_method rt_x_settings[] = {
  SM("canDrawOverlays", "(Landroid/content/Context;)Z", ret_false),
  SM("canWrite", "(Landroid/content/Context;)Z", ret_false),
  M_END,
};

static const struct {
  const char *name, *value;
} x_settings_actions[] = {
  { "ACTION_SETTINGS", "android.settings.SETTINGS" },
  { "ACTION_APPLICATION_DETAILS_SETTINGS", "android.settings.APPLICATION_DETAILS_SETTINGS" },
  { "ACTION_MANAGE_OVERLAY_PERMISSION", "android.settings.action.MANAGE_OVERLAY_PERMISSION" },
  { "ACTION_MANAGE_WRITE_SETTINGS", "android.settings.action.MANAGE_WRITE_SETTINGS" },
  { "ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION", "android.settings.MANAGE_ALL_FILES_ACCESS_PERMISSION" },
  { "ACTION_WIRELESS_SETTINGS", "android.settings.WIRELESS_SETTINGS" },
  { "ACTION_WIFI_SETTINGS", "android.settings.WIFI_SETTINGS" },
  { "ACTION_BLUETOOTH_SETTINGS", "android.settings.BLUETOOTH_SETTINGS" },
  { "ACTION_LOCATION_SOURCE_SETTINGS", "android.settings.LOCATION_SOURCE_SETTINGS" },
  { "ACTION_SECURITY_SETTINGS", "android.settings.SECURITY_SETTINGS" },
  { "ACTION_ACCESSIBILITY_SETTINGS", "android.settings.ACCESSIBILITY_SETTINGS" },
  { "ACTION_DATE_SETTINGS", "android.settings.DATE_SETTINGS" },
  { "ACTION_NOTIFICATION_LISTENER_SETTINGS", "android.settings.ACTION_NOTIFICATION_LISTENER_SETTINGS" },
  { "ACTION_APP_NOTIFICATION_SETTINGS", "android.settings.APP_NOTIFICATION_SETTINGS" },
  { "ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS", "android.settings.REQUEST_IGNORE_BATTERY_OPTIMIZATIONS" },
  { "ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS", "android.settings.IGNORE_BATTERY_OPTIMIZATION_SETTINGS" },
  { "EXTRA_APP_PACKAGE", "android.provider.extra.APP_PACKAGE" },
  { "EXTRA_CHANNEL_ID", "android.provider.extra.CHANNEL_ID" },
  { NULL, NULL }
};
static const struct rt_field rt_x_settings_sfields[] = {
  { "ACTION_SETTINGS", "Ljava/lang/String;" }, { "ACTION_APPLICATION_DETAILS_SETTINGS", "Ljava/lang/String;" },
  { "ACTION_MANAGE_OVERLAY_PERMISSION", "Ljava/lang/String;" }, { "ACTION_MANAGE_WRITE_SETTINGS", "Ljava/lang/String;" },
  { "ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION", "Ljava/lang/String;" }, { "ACTION_WIRELESS_SETTINGS", "Ljava/lang/String;" },
  { "ACTION_WIFI_SETTINGS", "Ljava/lang/String;" }, { "ACTION_BLUETOOTH_SETTINGS", "Ljava/lang/String;" },
  { "ACTION_LOCATION_SOURCE_SETTINGS", "Ljava/lang/String;" }, { "ACTION_SECURITY_SETTINGS", "Ljava/lang/String;" },
  { "ACTION_ACCESSIBILITY_SETTINGS", "Ljava/lang/String;" }, { "ACTION_DATE_SETTINGS", "Ljava/lang/String;" },
  { "ACTION_NOTIFICATION_LISTENER_SETTINGS", "Ljava/lang/String;" }, { "ACTION_APP_NOTIFICATION_SETTINGS", "Ljava/lang/String;" },
  { "ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS", "Ljava/lang/String;" },
  { "ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS", "Ljava/lang/String;" },
  { "EXTRA_APP_PACKAGE", "Ljava/lang/String;" }, { "EXTRA_CHANNEL_ID", "Ljava/lang/String;" }, F_END
};

/* android.os.ServiceManager is hidden API: a service this process has not been
 * given a binder for is simply absent, which is a null, not an error. */
static bool x_servicemanager_list(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                  int nargs, union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  RETL(dvm_new_array(vm, 'L', "Ljava/lang/String;", 0));
}

static const struct rt_method rt_x_service_manager[] = {
  SM("getService", "(Ljava/lang/String;)Landroid/os/IBinder;", ret_null),
  SM("checkService", "(Ljava/lang/String;)Landroid/os/IBinder;", ret_null),
  SM("listServices", "()[Ljava/lang/String;", x_servicemanager_list),
  M_END,
};

/* ----------------------------------------------------------------- Context */

/* deleteSharedPreferences(name): the file goes, and so does the in-memory map,
 * so a later getSharedPreferences(name) starts empty. */
static bool x_context_deleteSharedPreferences(struct dvm *vm, dvm_ref self, const union dvm_value *args,
    int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  const char *name = ARG(0).l ? dvm_string_utf8(vm, ARG(0).l) : NULL;
  if (!name) {
    dvm__throw(vm, "java/lang/NullPointerException", "fileName");
    return false;
  }
  for (int i = 0; i < g_nprefs; ++i) {
    if (strcmp(g_prefs[i].name, name)) continue;
    union dvm_value ignored = { 0 };
    if (g_prefs[i].map) (void)map_clear(vm, g_prefs[i].map, NULL, 0, &ignored);
    g_prefs[i].dirty = false;
  }
  char path[DVM_PATH_MAX];
  prefs_path(name, path, sizeof path);
  const int rc = unlink(path);
  RETI(rc == 0);
}

static const struct rt_method rt_x_context[] = {
  M("deleteSharedPreferences", "(Ljava/lang/String;)Z", x_context_deleteSharedPreferences),
  M_END,
};

/* ---------------------------------------------------------- ContentResolver */

/* The installed provider that owns an authority, or 0. */
static dvm_ref x_find_provider(struct dvm *vm, const char *wanted)
{
  const size_t wanted_len = strlen(wanted);
  for (dvm_ref p = vm->content_providers; p;) {
    union dvm_value info = { 0 }, names = { 0 }, next = { 0 };
    (void)(dvm_get_field)(vm, p, "info", "Landroid/content/pm/ProviderInfo;", &info);
    (void)(dvm_get_field)(vm, info.l, "authority", "Ljava/lang/String;", &names);
    const char *entry = dvm_string_utf8(vm, names.l);
    while (entry && *entry) {
      const char *end = strchr(entry, ';');
      const size_t len = end ? (size_t)(end - entry) : strlen(entry);
      if (len == wanted_len && !memcmp(entry, wanted, len)) return p;
      entry = end ? end + 1 : NULL;
    }
    (void)(dvm_get_field)(vm, p, "resolverNext", "Landroid/content/ContentProvider;", &next);
    p = next.l;
  }
  return 0;
}

/* ---- Providers in other processes ---------------------------------------
 *
 * An authority this process does not serve belongs to another installed package.
 * The device finds its owner from the manifests of the packages run as component
 * hosts (without starting them), asks that package's process to run the
 * operation against its own provider, and brings the answer back: a Cursor as a
 * snapshot, a Bundle as a parcel.  Request body (little-endian):
 *   u32 operation | uri string | operation arguments
 *     query:   projection[] | selection | selectionArgs[] | sortOrder
 *     call:    method | arg | u32 length + extras Bundle parcel (0 = null)
 *     getType: (none)
     openFile: mode   (the reply carries the file descriptor, no payload)
 * with a string written as u32 length + bytes (0xFFFFFFFF is null) and a string
 * array as i32 count (-1 is null) + strings.  The reply's status is 0 with a
 * payload, 1 for a null result, or a negative errno. */
enum { PQ_QUERY = 1, PQ_CALL = 2, PQ_GET_TYPE = 3, PQ_INSERT = 4, PQ_UPDATE = 5, PQ_DELETE = 6, PQ_OPEN_FILE = 7 };

struct pq_writer {
  uint8_t *p;
  size_t n, cap;
  bool failed;
};
static void pq_put(struct pq_writer *w, const void *src, size_t n)
{
  if (w->failed) return;
  if (w->n + n > w->cap) {
    size_t cap = w->cap ? w->cap : 256;
    while (cap < w->n + n) cap *= 2;
    uint8_t *grown = realloc(w->p, cap);
    if (!grown) {
      w->failed = true;
      return;
    }
    w->p = grown;
    w->cap = cap;
  }
  memcpy(w->p + w->n, src, n);
  w->n += n;
}
static void pq_u32(struct pq_writer *w, uint32_t v) {
  uint8_t b[4];
  bput(b, v);
  pq_put(w, b, 4);
}
static void pq_string(struct dvm *vm, struct pq_writer *w, dvm_ref s)
{
  if (!s) {
    pq_u32(w, 0xFFFFFFFFu);
    return;
  }
  const char *text = dvm_string_utf8(vm, s);
  const size_t n = text ? strlen(text) : 0;
  pq_u32(w, (uint32_t)n);
  pq_put(w, text, n);
}
static void pq_strings(struct dvm *vm, struct pq_writer *w, dvm_ref array)
{
  struct dvm_object *o = array ? dvm__obj(vm, array) : NULL;
  if (!o || o->kind != DVM_OBJ_ARRAY) {
    pq_u32(w, 0xFFFFFFFFu);
    return;
  }
  pq_u32(w, o->length);
  for (uint32_t i = 0; i < o->length; ++i) pq_string(vm, w, ((dvm_ref *)o->data)[i]);
}

struct pq_reader {
  const uint8_t *p, *end;
  bool failed;
};
static uint32_t pq_get32(struct pq_reader *r)
{
  if (r->end - r->p < 4) {
    r->failed = true;
    return 0;
  }
  const uint32_t v = bget(r->p);
  r->p += 4;
  return v;
}
static dvm_ref pq_get_string(struct dvm *vm, struct pq_reader *r)
{
  const uint32_t n = pq_get32(r);
  if (r->failed || n == 0xFFFFFFFFu) return 0;
  if ((size_t)(r->end - r->p) < n) {
    r->failed = true;
    return 0;
  }
  dvm_ref s = dvm_new_string_n(vm, (const char *)r->p, n);
  r->p += n;
  return s;
}
static dvm_ref pq_get_strings(struct dvm *vm, struct pq_reader *r)
{
  const uint32_t n = pq_get32(r);
  if (r->failed || n == 0xFFFFFFFFu) return 0;
  if (n > (size_t)(r->end - r->p) / 4) {
    r->failed = true;
    return 0;
  }
  dvm_ref array = dvm_new_array(vm, 'L', "Ljava/lang/String;", n);
  if (!array) {
    r->failed = true;
    return 0;
  }
  dvm_pin(vm, array);
  for (uint32_t i = 0; i < n && !r->failed; ++i) {
    dvm_ref item = pq_get_string(vm, r);
    ((dvm_ref *)dvm_array_data(vm, array))[i] = item;
  }
  dvm_unpin(vm, array);
  return array;
}

/* A Bundle <-> a parcel's bytes (0 length is null). */
static bool pq_bundle_out(struct dvm *vm, struct pq_writer *w, dvm_ref bundle)
{
  if (!bundle) {
    pq_u32(w, 0);
    return true;
  }
  union dvm_value parcel = {0};
  if (!parcel_obtain(vm, 0, NULL, 0, &parcel) || !parcel.l) return false;
  dvm_pin(vm, parcel.l);
  struct rt_parcel *p = parcel_of(vm, parcel.l);
  bool ok = p && parcel_write_bundle(vm, parcel.l, p, bundle) && !p->failed && !dvm_exception(vm);
  if(ok && p->descriptors.count) {
    w->failed=true;
    ok=false;
  }
  if (ok) {
    pq_u32(w, p->size);
    pq_put(w, p->buf, p->size);
  }
  union dvm_value ignored = {0};
  (void)parcel_recycle(vm, parcel.l, NULL, 0, &ignored);
  dvm_unpin(vm, parcel.l);
  return ok;
}
static dvm_ref pq_bundle_in_as(struct dvm *vm, const uint8_t *bytes, size_t size, const char *desc)
{
  if (!size) return 0;
  dvm_ref parcel = binder_parcel_from(vm, bytes, size);
  struct rt_parcel *p = parcel ? parcel_of(vm, parcel) : NULL;
  dvm_ref bundle = 0;
  if (p) {
    dvm_pin(vm, parcel);
    if (!parcel_read_bundle_as(vm, parcel, p, &bundle, desc)) bundle = 0;
    dvm_unpin(vm, parcel);
  }
  return bundle;
}
static dvm_ref pq_bundle_in(struct dvm *vm, const uint8_t *bytes, size_t size)
{
  return pq_bundle_in_as(vm, bytes, size, "Landroid/os/Bundle;");
}

/* The authorities each component host's manifest declares, read once. */
struct pq_authorities {
  char package[256];
  char *list;
};
static struct pq_authorities g_pq_authorities[8];
static int g_npq_authorities;

static const char *pq_package_authorities(const char *package)
{
  for (int i = 0; i < g_npq_authorities; ++i)
    if (!strcmp(g_pq_authorities[i].package, package)) return g_pq_authorities[i].list;
  if (g_npq_authorities >= 8) return NULL;
  struct lunaria_android_package record;
  char host[4096];
  char *list = NULL;
  if (!lunaria_android_package_find(package, &record) || !record.source_dir ||
      !arm_exec_map_guest_path(record.source_dir, host, sizeof host) ||
      luna_apk_content_authorities(host, &list) < 0)
    list = strdup("");        /* no readable APK: it owns nothing, and is not asked again */
  if (!list) return NULL;
  snprintf(g_pq_authorities[g_npq_authorities].package, sizeof g_pq_authorities[0].package, "%s", package);
  g_pq_authorities[g_npq_authorities].list = list;
  ++g_npq_authorities;
  return list;
}

/* The component host that owns `authority`, as a malloc'd package name, or NULL. */
static char *pq_owner(const char *authority)
{
  const char *self = getenv("ANDROID_PACKAGE_NAME");
  if(self) {
    struct luna_providers providers;
    if(!luna_providers_open(&providers,luna_meta_get("ANDROID_CONTENT_PROVIDERS"),self)) {
      const char *process=getenv("ANDROID_PROCESS_NAME");
      if(!process || !*process)process=self;
      bool remote=false;
      for(size_t i=0; i<providers.count; ++i) {
        const struct luna_provider *p=&providers.items[i];
        if(p->enabled && luna_provider_authority(p,authority) && !luna_provider_local(p,process))remote=true;
      }
      luna_providers_close(&providers);
      if(remote)return strdup(self);
    }
  }
  const char *cursor = NULL;
  char host[256];
  const size_t n = strlen(authority);
  while (svc_next_host(&cursor, host, sizeof host)) {
    if (self && !strcmp(host, self)) continue;
    const char *list = pq_package_authorities(host);
    for (const char *e = list; e && *e; ) {
      const char *end = strchr(e, ';');
      const size_t len = end ? (size_t)(end - e) : strlen(e);
      if (len == n && !memcmp(e, authority, n)) return strdup(host);
      e = end ? end + 1 : NULL;
    }
  }
  return NULL;
}

/* Runs one operation against the owner process.  *handled is false when no
 * component host owns the authority (the caller reports "no such provider"). */
static bool x_provider_remote(struct dvm *vm, uint32_t operation, const union dvm_value *args,
                              union dvm_value *out, bool *handled)
{
  *handled = false;
  union dvm_value authority = {0}, uri_text = {0};
  if (!am_vcall(vm, args[0].l, "getAuthority", "()Ljava/lang/String;", NULL, 0, &authority) || !authority.l) return true;
  const char *name = dvm_string_utf8(vm, authority.l);
  char *owner = name ? pq_owner(name) : NULL;
  if (!owner) return true;
  *handled = true;
  if (!am_vcall(vm, args[0].l, "toString", "()Ljava/lang/String;", NULL, 0, &uri_text)) {
    free(owner);
    return false;
  }
  struct pq_writer w = {0};
  pq_u32(&w, operation);
  pq_string(vm, &w, uri_text.l);
  bool ok = true;
  if (operation == PQ_QUERY) {
    pq_strings(vm, &w, args[1].l);
    pq_string(vm, &w, args[2].l);
    pq_strings(vm, &w, args[3].l);
    pq_string(vm, &w, args[4].l);
  } else if (operation == PQ_CALL) {
    pq_string(vm, &w, args[1].l);
    pq_string(vm, &w, args[2].l);
    ok = pq_bundle_out(vm, &w, args[3].l);
  } else if (operation == PQ_INSERT) {
    ok = pq_bundle_out(vm, &w, args[1].l);
  } else if (operation == PQ_UPDATE) {
    ok = pq_bundle_out(vm, &w, args[1].l);
    pq_string(vm, &w, args[2].l);
    pq_strings(vm, &w, args[3].l);
  } else if (operation == PQ_DELETE) {
    pq_string(vm, &w, args[1].l);
    pq_strings(vm, &w, args[2].l);
  } else if (operation == PQ_OPEN_FILE) {
    pq_string(vm, &w, args[1].l);
  }
  if (!ok || w.failed) {
    free(w.p);
    free(owner);
    return false;
  }
  int32_t status = 0;
  uint8_t *payload = NULL;
  size_t psize = 0;
  int fd = -1;
  const int rc = dvm_binder_request_fd(vm, owner, "LBQ1", w.p, w.n, &status, &payload, &psize, &fd);
  free(w.p);
  if (rc < 0) {
    dvm__throw(vm, "android/os/DeadObjectException", "content provider process %s: %s", owner, strerror(-rc));
    free(owner);
    return false;
  }
  free(owner);
  out->l = 0;
  if (status < 0) {
    free(payload);
    dvm__throw(vm, "java/lang/IllegalArgumentException", "Unknown content provider %s", name);
    return false;
  }
  if (status == 0 && operation == PQ_OPEN_FILE && fd >= 0) {
    out->l = parcel_fd_adopt(vm, fd);
    fd = -1;
  }
  if (fd >= 0) luna_fd_close(fd);
  if (status == 0 && operation == PQ_QUERY) out->l = dvm_sqlite_cursor_from_snapshot(vm, payload, psize);
  else if (status == 0 && operation == PQ_CALL) out->l = pq_bundle_in(vm, payload, psize);
  else if (status == 0 && operation == PQ_GET_TYPE) out->l = dvm_new_string_n(vm, (const char *)payload, psize);
  else if (status == 0 && operation == PQ_INSERT && psize) {
    union dvm_value text = { .l = dvm_new_string_n(vm, (const char *)payload, psize) }, uri = {0};
    struct dvm_class *uc = dvm__class_by_desc(vm, "Landroid/net/Uri;");
    struct dvm_method *parse = uc ? dvm_find_method(vm, uc, "parse", "(Ljava/lang/String;)Landroid/net/Uri;") : NULL;
    if (text.l && parse && dvm_call(vm, parse, 0, &text, 1, &uri)) out->l = uri.l;
  } else if (status == 0 && (operation == PQ_UPDATE || operation == PQ_DELETE) && psize >= 4)
    out->i = (int32_t)bget(payload);
  free(payload);
  return !dvm_exception(vm);
}

/* The owner side: run the operation against this process's own provider. */
static int x_provider_serve(struct dvm *vm, uint32_t sender, uint32_t seq, const uint8_t *body, size_t size)
{
  if (!dvm_content_providers_wait(vm)) return -ETIMEDOUT;
  struct pq_reader r = { body, body + size, false };
  const uint32_t operation = pq_get32(&r);
  dvm_ref uri_text = pq_get_string(vm, &r);
  if (r.failed || !uri_text) return -EINVAL;
  dvm_pin(vm, uri_text);
  union dvm_value text = { .l = uri_text }, uri = {0};
  struct dvm_class *uc = dvm__class_by_desc(vm, "Landroid/net/Uri;");
  struct dvm_method *parse = uc ? dvm_find_method(vm, uc, "parse", "(Ljava/lang/String;)Landroid/net/Uri;") : NULL;
  int rc = -EIO;
  if (parse && dvm_call(vm, parse, 0, &text, 1, &uri) && uri.l) {
    dvm_pin(vm, uri.l);
    union dvm_value authority = {0};
    const char *name = NULL;
    if (am_vcall(vm, uri.l, "getAuthority", "()Ljava/lang/String;", NULL, 0, &authority) && authority.l)
      name = dvm_string_utf8(vm, authority.l);
    dvm_ref provider = name ? x_find_provider(vm, name) : 0;
    if (!provider) rc = -ENOENT;
    else {
      union dvm_value result = {0};
      bool ok = false;
      int32_t status = 0;
      uint8_t *payload = NULL;
      size_t psize = 0;
      if (operation == PQ_QUERY) {
        union dvm_value a[5] = { uri, { .l = pq_get_strings(vm, &r) }, {0}, {0}, {0} };
        a[2].l = pq_get_string(vm, &r);
        a[3].l = pq_get_strings(vm, &r);
        a[4].l = pq_get_string(vm, &r);
        if (a[1].l) dvm_pin(vm, a[1].l);
        if (a[3].l) dvm_pin(vm, a[3].l);
        ok = !r.failed && am_vcall(vm, provider, "query",
                                   "(Landroid/net/Uri;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;",
                                   a, 5, &result);
        if (a[1].l) dvm_unpin(vm, a[1].l);
        if (a[3].l) dvm_unpin(vm, a[3].l);
        if (ok && !result.l) status = 1;
        else if (ok) {
          void *bytes = NULL;
          size_t n = 0;
          if (dvm_sqlite_cursor_snapshot(vm, result.l, (void **)&bytes, &n) == 0) {
            payload = bytes;
            psize = n;
          }
          else ok = false;
          union dvm_value ignored = {0};
          (void)am_vcall(vm, result.l, "close", "()V", NULL, 0, &ignored);
        }
      } else if (operation == PQ_CALL) {
        union dvm_value a[3] = {0};
        a[0].l = pq_get_string(vm, &r);
        a[1].l = pq_get_string(vm, &r);
        const uint32_t blen = pq_get32(&r);
        if (!r.failed && (size_t)(r.end - r.p) >= blen) a[2].l = pq_bundle_in(vm, r.p, blen);
        if (a[2].l) dvm_pin(vm, a[2].l);
        ok = !r.failed && am_vcall(vm, provider, "call",
                                   "(Ljava/lang/String;Ljava/lang/String;Landroid/os/Bundle;)Landroid/os/Bundle;", a, 3, &result);
        if (a[2].l) dvm_unpin(vm, a[2].l);
        if (ok && !result.l) status = 1;
        else if (ok) {
          struct pq_writer w = {0};
          if (pq_bundle_out(vm, &w, result.l) && !w.failed && w.n >= 4) {
            psize = w.n - 4;
            payload = malloc(psize ? psize : 1);
            if (payload) memcpy(payload, w.p + 4, psize);
            else ok = false;
          } else ok = false;
          free(w.p);
        }
      } else if (operation == PQ_INSERT || operation == PQ_UPDATE || operation == PQ_DELETE) {
        uint32_t blen = 0;
        union dvm_value a[4] = { uri, {0}, {0}, {0} };
        if (operation != PQ_DELETE) {
          blen = pq_get32(&r);
          if (!r.failed && (size_t)(r.end - r.p) >= blen) {
            a[1].l = pq_bundle_in_as(vm, r.p, blen, "Landroid/content/ContentValues;");
            r.p += blen;
          } else r.failed = true;
          if (a[1].l) dvm_pin(vm, a[1].l);
        }
        if (operation == PQ_INSERT) {
          ok = !r.failed && am_vcall(vm, provider, "insert",
                                     "(Landroid/net/Uri;Landroid/content/ContentValues;)Landroid/net/Uri;", a, 2, &result);
        } else {
          const int shift = operation == PQ_UPDATE ? 2 : 1;
          a[shift].l = pq_get_string(vm, &r);
          dvm_ref hold = a[shift].l;
          a[shift + 1].l = pq_get_strings(vm, &r);
          (void)hold;
          if (a[shift + 1].l) dvm_pin(vm, a[shift + 1].l);
          ok = !r.failed && (operation == PQ_UPDATE
                             ? am_vcall(vm, provider, "update",
                                        "(Landroid/net/Uri;Landroid/content/ContentValues;Ljava/lang/String;[Ljava/lang/String;)I", a, 4, &result)
                             : am_vcall(vm, provider, "delete",
                                        "(Landroid/net/Uri;Ljava/lang/String;[Ljava/lang/String;)I", a, 3, &result));
          if (a[shift + 1].l) dvm_unpin(vm, a[shift + 1].l);
          if (ok) {
            payload = malloc(4);
            if (payload) {
              bput(payload, (uint32_t)result.i);
              psize = 4;
            }
            else ok = false;
          }
        }
        if (a[1].l && operation != PQ_DELETE) dvm_unpin(vm, a[1].l);
        if (ok && operation == PQ_INSERT) {
          if (!result.l) status = 1;
          else {
            union dvm_value t = {0};
            const char *text = am_vcall(vm, result.l, "toString", "()Ljava/lang/String;", NULL, 0, &t) && t.l
                               ? dvm_string_utf8(vm, t.l) : NULL;
            psize = text ? strlen(text) : 0;
            payload = malloc(psize ? psize : 1);
            if (payload && text) memcpy(payload, text, psize);
            else ok = false;
          }
        }
      } else if (operation == PQ_OPEN_FILE) {
        union dvm_value a[2] = { uri, { .l = pq_get_string(vm, &r) } };
        union dvm_value fd = { .i = -1 };
        ok = !r.failed && am_vcall(vm, provider, "openFile",
                                   "(Landroid/net/Uri;Ljava/lang/String;)Landroid/os/ParcelFileDescriptor;", a, 2, &result);
        if (ok && !result.l) status = 1;
        else if (ok) ok = am_vcall(vm, result.l, "getFd", "()I", NULL, 0, &fd);
        if (dvm_exception(vm)) {
          dvm_clear_exception(vm);
          ok = false;
        }
        if (ok && !status) {
          int fds[1] = { fd.i };
          struct parcel_fds list = { fds, 1 };
          binder_reply_fds(sender, seq, 0, 0, NULL, 0, &list);
        } else binder_reply(sender, seq, ok ? status : -EIO, 0, NULL, 0);
        if (result.l) (void)am_vcall(vm, result.l, "close", "()V", NULL, 0, &fd);
        dvm_unpin(vm, uri.l);
        dvm_unpin(vm, uri_text);
        return 0;
      } else if (operation == PQ_GET_TYPE) {
        ok = am_vcall(vm, provider, "getType", "(Landroid/net/Uri;)Ljava/lang/String;", &uri, 1, &result);
        if (ok && !result.l) status = 1;
        else if (ok) {
          const char *t = dvm_string_utf8(vm, result.l);
          psize = t ? strlen(t) : 0;
          payload = malloc(psize ? psize : 1);
          if (payload) memcpy(payload, t, psize);
          else ok = false;
        }
      }
      if (dvm_exception(vm)) {
        dvm_clear_exception(vm);
        ok = false;
      }
      binder_reply(sender, seq, ok ? status : -EIO, 0, payload, psize);
      free(payload);
      rc = 0;
    }
    dvm_unpin(vm, uri.l);
  }
  dvm_unpin(vm, uri_text);
  if (dvm_exception(vm)) dvm_clear_exception(vm);
  return rc;
}

/* openFileDescriptor / openFile (uri, mode[, CancellationSignal]): the provider's
 * openFile(), in this process or the one that owns the authority.  A remote
 * provider's descriptor travels over the process channel, so both processes
 * read and write the same open file. */
static bool x_open_file(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  if (!ARG(0).l || !ARG(1).l) {
    dvm__throw(vm, "java/lang/NullPointerException", !ARG(0).l ? "uri" : "mode");
    return false;
  }
  union dvm_value authority = {0};
  if (!am_vcall(vm, ARG(0).l, "getAuthority", "()Ljava/lang/String;", NULL, 0, &authority)) return false;
  const char *name = authority.l ? dvm_string_utf8(vm, authority.l) : NULL;
  dvm_ref provider = name ? x_find_provider(vm, name) : 0;
  if (provider)
    return am_vcall(vm, provider, "openFile", "(Landroid/net/Uri;Ljava/lang/String;)Landroid/os/ParcelFileDescriptor;",
                    (union dvm_value *)args, 2, out);
  bool handled = false;
  if (name && !x_provider_remote(vm, PQ_OPEN_FILE, args, out, &handled)) return false;
  if (handled && out->l) return true;
  dvm__throw(vm, "java/io/FileNotFoundException", "No content provider: %s", name ? name : "");
  return false;
}

/* call(uri, method, arg, extras): the provider's own call(), the way the
 * framework reaches one for an authority the uri names. */
static bool x_resolver_call(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "uri");
    return false;
  }
  if (!ARG(1).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "method");
    return false;
  }
  union dvm_value authority = { 0 };
  if (!am_vcall(vm, ARG(0).l, "getAuthority", "()Ljava/lang/String;", NULL, 0, &authority)) return false;
  const char *a = authority.l ? dvm_string_utf8(vm, authority.l) : NULL;
  if (a && !strcmp(a, "settings")) return settings_provider_call(vm, args, out);
  dvm_ref provider = a ? x_find_provider(vm, a) : 0;
  if (!provider && a) {
    /* An authority a component host in another process owns. */
    bool handled = false;
    union dvm_value request[4] = { ARG(0), ARG(1), ARG(2), ARG(3) };
    if (!x_provider_remote(vm, PQ_CALL, request, out, &handled)) return false;
    if (handled) return true;
  }
  if (!provider) {
    /* No such provider: acquireProvider() comes back empty. */
    char text[256];
    union dvm_value s = { 0 };
    (void)am_vcall(vm, ARG(0).l, "toString", "()Ljava/lang/String;", NULL, 0, &s);
    snprintf(text, sizeof text, "Unknown URI %s", s.l ? dvm_string_utf8(vm, s.l) : "?");
    dvm__throw(vm, "java/lang/IllegalArgumentException", "%s", text);
    return false;
  }
  return am_vcall(vm, provider, "call", "(Ljava/lang/String;Ljava/lang/String;Landroid/os/Bundle;)Landroid/os/Bundle;",
                  &args[1], 3, out);
}

/* CRUD operates on the attached provider, including its real storage and
 * exceptions. An empty cursor or a success count from the framework would
 * discard the application's reads/writes. */
static bool x_resolver_operation(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                                 int nargs,union dvm_value *out)
{
  (void)self;
  const struct dvm_method *operation=dvm__builtin_method(vm);
  if (!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","uri");
    return false;
  }
  /* query(..., CancellationSignal) is the five-argument query to a provider
   * that does not watch the signal, which is what ContentProvider's own
   * default does.  FontsContractCompat reaches fonts providers this way. */
  const char *sig=operation->sig;
  if (!strcmp(operation->name,"query") && nargs==6) {
    nargs=5;
    sig="(Landroid/net/Uri;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;";
  }
  union dvm_value scheme= {0},authority= {0};
  if (!am_vcall(vm,ARG(0).l,"getScheme","()Ljava/lang/String;",NULL,0,&scheme) ||
      !am_vcall(vm,ARG(0).l,"getAuthority","()Ljava/lang/String;",NULL,0,&authority)) return false;
  const char *protocol=dvm_string_utf8(vm,scheme.l);
  const char *name=dvm_string_utf8(vm,authority.l);
  if (protocol && !strcmp(protocol, "content") && name && !strcmp(name, "settings"))
    return settings_provider_operation(vm, operation->name, args, nargs, out);
  dvm_ref provider=protocol && !strcmp(protocol,"content") && name ? x_find_provider(vm,name) : 0;
  if (!provider && protocol && !strcmp(protocol,"content") && name && !strcmp(operation->name,"query") && nargs>=5) {
    /* An authority a component host in another process owns. */
    bool handled=false;
    if (!x_provider_remote(vm,PQ_QUERY,args,out,&handled)) return false;
    if (handled) return true;
  }
  if (!provider && protocol && !strcmp(protocol,"content") && name) {
    const uint32_t remote = !strcmp(operation->name,"insert") ? PQ_INSERT :
                            !strcmp(operation->name,"update") ? PQ_UPDATE :
                            !strcmp(operation->name,"delete") ? PQ_DELETE : 0;
    bool handled=false;
    if (remote) {
      if (!x_provider_remote(vm,remote,args,out,&handled)) return false;
      if (handled) return true;
    }
  }
  if (!provider) {
    if (!strcmp(operation->name,"query")) RETL(0);
    dvm__throw(vm,"java/lang/IllegalArgumentException","Unknown content provider %s",name ? name : "");
    return false;
  }
  return am_vcall(vm,provider,operation->name,sig,args,nargs,out);
}

/* ---- ContentProviderClient ------------------------------------------------
 *
 * acquireContentProviderClient()/acquireUnstableContentProviderClient() answer a
 * client bound to one authority, or null when no installed provider owns it (this
 * process's own, or a component host's).  The client's operations are the
 * resolver's, aimed at that authority. */
static bool x_authority_exists(struct dvm *vm, const char *authority)
{
  if (!strcmp(authority, "settings") || x_find_provider(vm, authority)) return true;
  char *owner = pq_owner(authority);
  free(owner);
  return owner != NULL;
}

static bool x_resolver_acquire(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                               int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "uri");
    return false;
  }
  dvm_ref authority = ARG(0).l;
  union dvm_value got = {0};
  if (!strcmp(builtin_sig(vm), "(Landroid/net/Uri;)Landroid/content/ContentProviderClient;")) {
    if (!am_vcall(vm, ARG(0).l, "getAuthority", "()Ljava/lang/String;", NULL, 0, &got)) return false;
    authority = got.l;
  }
  const char *name = authority ? dvm_string_utf8(vm, authority) : NULL;
  if (!name || !x_authority_exists(vm, name)) RETL(0);
  struct dvm_class *c = dvm__class_by_desc(vm, "Landroid/content/ContentProviderClient;");
  dvm_ref client = c ? dvm_new_object(vm, c) : 0;
  if (!client) return false;
  (void)(dvm_set_field)(vm, client, "authority", "Ljava/lang/String;", (union dvm_value) {
    .l = authority
  });
  RETL(client);
}

/* client.call(method, arg, extras) (and, from API 29, call(authority, method, ...)):
 * the resolver's call() on this client's authority. */
static bool x_client_call(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  union dvm_value authority = {0}, uri = {0};
  const bool with_authority = nargs == 4;
  (void)(dvm_get_field)(vm, self, "authority", "Ljava/lang/String;", &authority);
  struct dvm_class *uc = dvm__class_by_desc(vm, "Landroid/net/Uri;");
  struct dvm_method *parse = uc ? dvm_find_method(vm, uc, "parse", "(Ljava/lang/String;)Landroid/net/Uri;") : NULL;
  char text[512];
  snprintf(text, sizeof text, "content://%s", with_authority && ARG(0).l ? dvm_string_utf8(vm, ARG(0).l)
           : authority.l ? dvm_string_utf8(vm, authority.l) : "");
  union dvm_value s = { .l = dvm_new_string(vm, text) };
  if (!parse || !dvm_call(vm, parse, 0, &s, 1, &uri) || !uri.l) return false;
  const int base = with_authority ? 1 : 0;
  union dvm_value request[4] = { uri, ARG(base), ARG(base + 1), ARG(base + 2) };
  return x_resolver_call(vm, 0, request, 4, out);
}

static bool x_client_true(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                          union dvm_value *out)
{
  (void)vm;
  (void)self;
  (void)args;
  (void)nargs;
  RETI(1);
}
static bool x_client_void(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                          union dvm_value *out)
{
  (void)vm;
  (void)self;
  (void)args;
  (void)nargs;
  (void)out;
  return true;
}

static const struct rt_field rt_content_provider_client_fields[] = {
  { "authority", "Ljava/lang/String;" }, F_END
};
static const struct rt_method rt_content_provider_client[] = {
  M("query", "(Landroid/net/Uri;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;", x_resolver_operation),
  M("query", "(Landroid/net/Uri;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;Landroid/os/CancellationSignal;)Landroid/database/Cursor;", x_resolver_operation),
  M("insert", "(Landroid/net/Uri;Landroid/content/ContentValues;)Landroid/net/Uri;", x_resolver_operation),
  M("update", "(Landroid/net/Uri;Landroid/content/ContentValues;Ljava/lang/String;[Ljava/lang/String;)I", x_resolver_operation),
  M("delete", "(Landroid/net/Uri;Ljava/lang/String;[Ljava/lang/String;)I", x_resolver_operation),
  M("call", "(Ljava/lang/String;Ljava/lang/String;Landroid/os/Bundle;)Landroid/os/Bundle;", x_client_call),
  M("call", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Landroid/os/Bundle;)Landroid/os/Bundle;", x_client_call),
  M("openFile", "(Landroid/net/Uri;Ljava/lang/String;)Landroid/os/ParcelFileDescriptor;", x_open_file),
  M("openFile", "(Landroid/net/Uri;Ljava/lang/String;Landroid/os/CancellationSignal;)Landroid/os/ParcelFileDescriptor;", x_open_file),
  M("close", "()V", x_client_void),
  M("release", "()Z", x_client_true),
  M_END,
};

static const struct rt_method rt_x_content_resolver[] = {
  M("call", "(Landroid/net/Uri;Ljava/lang/String;Ljava/lang/String;Landroid/os/Bundle;)Landroid/os/Bundle;", x_resolver_call),
  M("insert","(Landroid/net/Uri;Landroid/content/ContentValues;)Landroid/net/Uri;",x_resolver_operation),
  M("update","(Landroid/net/Uri;Landroid/content/ContentValues;Ljava/lang/String;[Ljava/lang/String;)I",x_resolver_operation),
  M("delete","(Landroid/net/Uri;Ljava/lang/String;[Ljava/lang/String;)I",x_resolver_operation),
  M("openFileDescriptor","(Landroid/net/Uri;Ljava/lang/String;)Landroid/os/ParcelFileDescriptor;",x_open_file),
  M("openFileDescriptor","(Landroid/net/Uri;Ljava/lang/String;Landroid/os/CancellationSignal;)Landroid/os/ParcelFileDescriptor;",x_open_file),
  M("acquireContentProviderClient","(Landroid/net/Uri;)Landroid/content/ContentProviderClient;",x_resolver_acquire),
  M("acquireContentProviderClient","(Ljava/lang/String;)Landroid/content/ContentProviderClient;",x_resolver_acquire),
  M("acquireUnstableContentProviderClient","(Landroid/net/Uri;)Landroid/content/ContentProviderClient;",x_resolver_acquire),
  M("acquireUnstableContentProviderClient","(Ljava/lang/String;)Landroid/content/ContentProviderClient;",x_resolver_acquire),
  M_END,
};

/* ------------------------------------------------------------------ WebKit *
 *
 * WebSettings keeps every setting the app gives it so the getters answer what
 * was set (and the framework's default when nothing was).  The engine reads
 * the few it acts on (JavaScript, user agent) from their own fields. */

static const struct {
  const char *key;
  char kind;                /* Z bool, I int, J long, S string */
  int64_t ival;
  const char *sval;
} x_ws_settings[] = {
  { "AllowContentAccess", 'Z', 1, NULL }, { "AllowFileAccess", 'Z', 1, NULL },
  { "AllowFileAccessFromFileURLs", 'Z', 0, NULL }, { "AllowUniversalAccessFromFileURLs", 'Z', 0, NULL },
  { "AppCacheEnabled", 'Z', 0, NULL }, { "AppCacheMaxSize", 'J', 0, NULL }, { "AppCachePath", 'S', 0, "" },
  { "BlockNetworkImage", 'Z', 0, NULL }, { "BlockNetworkLoads", 'Z', 0, NULL },
  { "BuiltInZoomControls", 'Z', 0, NULL }, { "CacheMode", 'I', -1, NULL },
  { "DatabaseEnabled", 'Z', 0, NULL }, { "DatabasePath", 'S', 0, "" },
  { "DefaultFixedFontSize", 'I', 13, NULL }, { "DefaultFontSize", 'I', 16, NULL },
  { "DefaultTextEncodingName", 'S', 0, "UTF-8" }, { "DisplayZoomControls", 'Z', 1, NULL },
  { "DomStorageEnabled", 'Z', 0, NULL }, { "EnableSmoothTransition", 'Z', 0, NULL },
  { "ForceDark", 'I', 1, NULL }, { "GeolocationDatabasePath", 'S', 0, "" },
  { "GeolocationEnabled", 'Z', 1, NULL }, { "JavaScriptCanOpenWindowsAutomatically", 'Z', 0, NULL },
  { "LightTouchEnabled", 'Z', 0, NULL }, { "LoadWithOverviewMode", 'Z', 0, NULL },
  { "LoadsImagesAutomatically", 'Z', 1, NULL }, { "MediaPlaybackRequiresUserGesture", 'Z', 1, NULL },
  { "MinimumFontSize", 'I', 8, NULL }, { "MinimumLogicalFontSize", 'I', 8, NULL },
  { "MixedContentMode", 'I', 1, NULL }, { "NeedInitialFocus", 'Z', 1, NULL },
  { "OffscreenPreRaster", 'Z', 0, NULL }, { "SafeBrowsingEnabled", 'Z', 1, NULL },
  { "SaveFormData", 'Z', 1, NULL }, { "SavePassword", 'Z', 1, NULL },
  { "StandardFontFamily", 'S', 0, "sans-serif" }, { "FixedFontFamily", 'S', 0, "monospace" },
  { "SansSerifFontFamily", 'S', 0, "sans-serif" }, { "SerifFontFamily", 'S', 0, "serif" },
  { "CursiveFontFamily", 'S', 0, "cursive" }, { "FantasyFontFamily", 'S', 0, "fantasy" },
  { "SupportMultipleWindows", 'Z', 0, NULL }, { "SupportZoom", 'Z', 1, NULL },
  { "TextZoom", 'I', 100, NULL }, { "UseWideViewPort", 'Z', 0, NULL },
  { "DomStorage", 'Z', 0, NULL },
};

static bool x_ws_setting(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  (void)nargs;
  const char *name = builtin_name(vm);
  const bool set = !strncmp(name, "set", 3);
  const char *key = name + (set || !strncmp(name, "get", 3) ? 3 : 2);
  size_t index = SIZE_MAX;
  for (size_t i = 0; i < sizeof x_ws_settings / sizeof x_ws_settings[0]; ++i)
    if (!strcmp(x_ws_settings[i].key, key)) {
      index = i;
      break;
    }
  if (index == SIZE_MAX) {
    dvm__throw(vm, "java/lang/NoSuchMethodError", "WebSettings.%s", name);
    return false;
  }
  union dvm_value map = { 0 };
  (void)(dvm_get_field)(vm, self, "props", "Ljava/util/Map;", &map);
  if (!map.l) {
    map.l = coll_new_map(vm);
    if (!map.l) return false;
    (void)(dvm_set_field)(vm, self, "props", "Ljava/util/Map;", map);
  }
  union dvm_value k = { .l = dvm_new_string(vm, key) };
  if (!k.l) return false;
  if (set) {
    union dvm_value kv[2] = { k, { 0 } }, ignored = { 0 };
    switch (x_ws_settings[index].kind) {
    case 'Z':
      kv[1].l = box_make(vm, "Ljava/lang/Boolean;", (union dvm_value) {
        .i = ARG(0).i != 0
      });
      break;
    case 'I':
      kv[1].l = box_make(vm, "Ljava/lang/Integer;", (union dvm_value) {
        .i = ARG(0).i
      });
      break;
    case 'J':
      kv[1].l = box_make(vm, "Ljava/lang/Long;", (union dvm_value) {
        .j = ARG(0).j
      });
      break;
    default:
      kv[1].l = ARG(0).l;
      break;
    }
    if (!kv[1].l && x_ws_settings[index].kind != 'S') return false;
    if (!map_put(vm, map.l, kv, 2, &ignored)) return false;
    RETV();
  }
  union dvm_value got = { 0 };
  if (!map_get(vm, map.l, &k, 1, &got)) return false;
  switch (x_ws_settings[index].kind) {
  case 'Z':
    RETI(got.l ? box_get(vm, got.l).i != 0 : x_ws_settings[index].ival != 0);
  case 'I':
    RETI(got.l ? box_get(vm, got.l).i : (int32_t)x_ws_settings[index].ival);
  case 'J':
    RETJ(got.l ? box_get(vm, got.l).j : x_ws_settings[index].ival);
  default:
    RETL(got.l ? got.l : dvm_new_string(vm, x_ws_settings[index].sval ? x_ws_settings[index].sval : ""));
  }
}

#define WS_Z(n) M("set" n, "(Z)V", x_ws_setting), M("get" n, "()Z", x_ws_setting)
#define WS_I(n) M("set" n, "(I)V", x_ws_setting), M("get" n, "()I", x_ws_setting)
#define WS_S(n) M("set" n, "(Ljava/lang/String;)V", x_ws_setting), M("get" n, "()Ljava/lang/String;", x_ws_setting)
static const struct rt_method rt_x_web_settings[] = {
  WS_Z("AllowContentAccess"), WS_Z("AllowFileAccess"), WS_Z("AllowFileAccessFromFileURLs"),
  WS_Z("AllowUniversalAccessFromFileURLs"), WS_Z("AppCacheEnabled"),
  M("setAppCacheMaxSize", "(J)V", x_ws_setting), WS_S("AppCachePath"),
  WS_Z("BlockNetworkImage"), WS_Z("BlockNetworkLoads"), WS_Z("BuiltInZoomControls"),
  WS_I("CacheMode"), WS_Z("DatabaseEnabled"), WS_S("DatabasePath"),
  WS_I("DefaultFixedFontSize"), WS_I("DefaultFontSize"), WS_S("DefaultTextEncodingName"),
  WS_Z("DisplayZoomControls"), WS_Z("DomStorageEnabled"), M("setEnableSmoothTransition", "(Z)V", x_ws_setting),
  WS_I("ForceDark"), M("setGeolocationDatabasePath", "(Ljava/lang/String;)V", x_ws_setting),
  M("setGeolocationEnabled", "(Z)V", x_ws_setting),
  WS_Z("JavaScriptCanOpenWindowsAutomatically"), M("setLightTouchEnabled", "(Z)V", x_ws_setting),
  M("getLightTouchEnabled", "()Z", x_ws_setting), WS_Z("LoadWithOverviewMode"),
  WS_Z("LoadsImagesAutomatically"), WS_Z("MediaPlaybackRequiresUserGesture"),
  WS_I("MinimumFontSize"), WS_I("MinimumLogicalFontSize"), WS_I("MixedContentMode"),
  M("setNeedInitialFocus", "(Z)V", x_ws_setting), WS_Z("OffscreenPreRaster"), WS_Z("SafeBrowsingEnabled"),
  M("setSaveFormData", "(Z)V", x_ws_setting), M("getSaveFormData", "()Z", x_ws_setting),
  M("setSavePassword", "(Z)V", x_ws_setting), M("getSavePassword", "()Z", x_ws_setting),
  WS_S("StandardFontFamily"), WS_S("FixedFontFamily"), WS_S("SansSerifFontFamily"),
  WS_S("SerifFontFamily"), WS_S("CursiveFontFamily"), WS_S("FantasyFontFamily"),
  WS_Z("SupportMultipleWindows"), M("setSupportZoom", "(Z)V", x_ws_setting), M("supportZoom", "()Z", x_ws_setting),
  WS_I("TextZoom"), WS_Z("UseWideViewPort"),
  M_END,
};
#undef WS_Z
#undef WS_I
#undef WS_S

/* The WebView implementation package.  This emulator renders with its own
 * Chromium-based engine, reported at the version its user agent names. */
static bool x_webview_package(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                              int nargs, union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  dvm_ref pi = dvm_new_object(vm, dvm_find_class(vm, "android/content/pm/PackageInfo"));
  if (!pi) return false;
  (void)(dvm_set_field)(vm, pi, "packageName", "Ljava/lang/String;", (union dvm_value) {
    .l = dvm_new_string(vm, "com.google.android.webview")
  });
  (void)(dvm_set_field)(vm, pi, "versionName", "Ljava/lang/String;", (union dvm_value) {
    .l = dvm_new_string(vm, "120.0.0.0")
  });
  rt_set_int(vm, pi, "versionCode", 612000000);
  RETL(pi);
}

static bool x_webview_classloader(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                  int nargs, union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  return cl_getClassLoader(vm, 0, NULL, 0, out);
}

static char g_x_webview_suffix[64];
static bool g_x_webview_suffix_set;

/* setDataDirectorySuffix(): must come before any WebView is made, and a
 * suffix is a single path component. */
static bool x_webview_setDataDirectorySuffix(struct dvm *vm, dvm_ref self, const union dvm_value *args,
    int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  (void)out;
  const char *suffix = ARG(0).l ? dvm_string_utf8(vm, ARG(0).l) : NULL;
  if (!suffix) {
    dvm__throw(vm, "java/lang/NullPointerException", "suffix");
    return false;
  }
  if (strchr(suffix, '/') || strchr(suffix, '\\')) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "Suffix %s contains a path separator", suffix);
    return false;
  }
  if (dvm_webview_count() > 0) {
    dvm__throw(vm, "java/lang/IllegalStateException",
               "Can't set data directory suffix: WebView already initialized");
    return false;
  }
  snprintf(g_x_webview_suffix, sizeof g_x_webview_suffix, "%s", suffix);
  g_x_webview_suffix_set = true;
  RETV();
}

static const struct rt_method rt_x_webview[] = {
  SM("getCurrentWebViewPackage", "()Landroid/content/pm/PackageInfo;", x_webview_package),
  SM("getWebViewClassLoader", "()Ljava/lang/ClassLoader;", x_webview_classloader),
  SM("setDataDirectorySuffix", "(Ljava/lang/String;)V", x_webview_setDataDirectorySuffix),
  M("pauseTimers", "()V", empty_void),
  M("resumeTimers", "()V", empty_void),
  M_END,
};


/* ------------------------------------------------------------ WindowManager */

/* The windows added straight to a WindowManager (an SDK's login overlay, a
 * floating button).  Each view gets a window object of its own that carries the
 * view and its WindowManager.LayoutParams, which is all the UI layer asks of a
 * window; presenting it, measuring it against the display and hiding it again
 * are the UI layer's, exactly as for a Dialog or a PopupWindow. */
static const struct rt_field rt_managed_window_fields[] = {
  { "contentView", "Landroid/view/View;" },
  { "attributes", "Landroid/view/WindowManager$LayoutParams;" },
  F_END
};

static struct {
  dvm_ref view, window;
} g_wm_added[UI_MAX_WINDOWS];
static int g_wm_nadded;

static int wm_find(dvm_ref view)
{
  for (int i = 0; i < g_wm_nadded; ++i)
    if (g_wm_added[i].view == view) return i;
  return -1;
}

/* A WindowManager.LayoutParams for `lp`: itself when it already is one, else a
 * fresh one with the same size (a plain ViewGroup.LayoutParams has no window
 * attributes of its own). */
static dvm_ref wm_attributes(struct dvm *vm, dvm_ref lp)
{
  struct dvm_class *c = dvm__class_by_desc(vm, "Landroid/view/WindowManager$LayoutParams;");
  if (!c || ui_is_a(vm, lp, "android/view/WindowManager$LayoutParams")) return lp;
  dvm_ref fresh = dvm_new_object(vm, c);
  struct dvm_method *init = fresh ? dvm_find_method(vm, c, "<init>", "()V") : NULL;
  union dvm_value ignored = {0};
  if (!fresh || !init || !dvm_call(vm, init, fresh, NULL, 0, &ignored)) return 0;
  rt_set_int(vm, fresh, "width", rt_get_int(vm, lp, "width"));
  rt_set_int(vm, fresh, "height", rt_get_int(vm, lp, "height"));
  return fresh;
}

static bool x_wm_addView(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "View must not be null");
    return false;
  }
  if (!ARG(1).l) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "Params must not be null");
    return false;
  }
  if (wm_find(ARG(0).l) >= 0 || ui_obj(vm, ARG(0).l, "parent", "Landroid/view/ViewParent;")) {
    dvm__throw(vm, "java/lang/IllegalStateException",
               "The specified view has already been added to a parent or the WindowManager");
    return false;
  }
  if (g_wm_nadded >= UI_MAX_WINDOWS) {
    dvm__throw(vm, "android/view/WindowManager$BadTokenException", "too many windows");
    return false;
  }
  struct dvm_class *c = dvm__class_by_desc(vm, "Llunaria/ManagedWindow;");
  dvm_ref window = c ? dvm_new_object(vm, c) : 0;
  dvm_ref attributes = window ? wm_attributes(vm, ARG(1).l) : 0;
  if (!window || !attributes) return false;
  (void)(dvm_set_field)(vm, window, "contentView", "Landroid/view/View;", ARG(0));
  (void)(dvm_set_field)(vm, window, "attributes", "Landroid/view/WindowManager$LayoutParams;",
  (union dvm_value) {
    .l = attributes
  });
  dvm_pin(vm, ARG(0).l);
  dvm_pin(vm, window);
  g_wm_added[g_wm_nadded].view = ARG(0).l;
  g_wm_added[g_wm_nadded++].window = window;
  ui_window_shown(vm, window);
  RETV();
}

static bool x_wm_removeView(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  const int i = ARG(0).l ? wm_find(ARG(0).l) : -1;
  if (i < 0) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "View not attached to window manager");
    return false;
  }
  const dvm_ref view = g_wm_added[i].view, window = g_wm_added[i].window;
  ui_window_hidden(vm, window);
  memmove(&g_wm_added[i], &g_wm_added[i + 1], (size_t)(g_wm_nadded - i - 1) * sizeof g_wm_added[0]);
  --g_wm_nadded;
  dvm_unpin(vm, window);
  dvm_unpin(vm, view);
  RETV();
}

static bool x_wm_updateViewLayout(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                  int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  const int i = ARG(0).l ? wm_find(ARG(0).l) : -1;
  if (i < 0 || !ARG(1).l) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", i < 0 ? "View not attached to window manager"
               : "Params must not be null");
    return false;
  }
  dvm_ref attributes = wm_attributes(vm, ARG(1).l);
  if (!attributes) return false;
  (void)(dvm_set_field)(vm, g_wm_added[i].window, "attributes", "Landroid/view/WindowManager$LayoutParams;",
  (union dvm_value) {
    .l = attributes
  });
  ui_layout_changed();
  ui_invalidate();
  RETV();
}

static const struct rt_method rt_x_window_manager[] = {
  M("addView", "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V", x_wm_addView),
  M("removeView", "(Landroid/view/View;)V", x_wm_removeView),
  M("removeViewImmediate", "(Landroid/view/View;)V", x_wm_removeView),
  M("updateViewLayout", "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V", x_wm_updateViewLayout),
  M_END,
};

/* --------------------------------------------------------------- ImageFormat */

/* Bits per pixel of the formats Camera, MediaCodec and ImageReader name; -1
 * for the ones with no fixed density (JPEG, the private and compressed ones). */
static bool x_imageformat_bits(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                               int nargs, union dvm_value *out)
{
  (void)vm;
  (void)self;
  (void)nargs;
  switch (args[0].i) {
  case 4:
  case 16:
  case 20:
  case 0x44363159:
  case 0x20363159:
  case 0x101:
    RETI(16);  /* RGB_565 NV16 YUY2 DEPTH16 Y16 DEPTH_POINT_CLOUD */
  case 17:
  case 0x32315659:
  case 35:
    RETI(12);                                       /* NV21 YV12 YUV_420_888 */
  case 39:
    RETI(16);                                                                 /* YUV_422_888 */
  case 40:
  case 41:
    RETI(24);                                                        /* YUV_444_888 FLEX_RGB_888 */
  case 42:
    RETI(32);                                                                 /* FLEX_RGBA_8888 */
  case 32:
    RETI(16);                                                                 /* RAW_SENSOR */
  case 37:
    RETI(10);                                                                 /* RAW10 */
  case 38:
    RETI(12);                                                                 /* RAW12 */
  case 0x20203859:
    RETI(8);                                                          /* Y8 */
  default:
    RETI(-1);
  }
}

static const struct rt_method rt_x_image_format[] = {
  SM("getBitsPerPixel", "(I)I", x_imageformat_bits),
  M_END,
};

/* ------------------------------------------------------ AudioFormat / AudioTrack */

/* android.media.AudioFormat and the API 21+ AudioTrack surface.  Media3's
 * DefaultAudioSink builds its track as
 *   new AudioTrack(AudioAttributes, new AudioFormat.Builder()...build(), size, mode, session)
 * (or AudioTrack.Builder) and feeds it ByteBuffers; the legacy
 * AudioTrack(int,int,int,int,int,int) constructor and write(byte[]) were the only
 * entry points modelled, so the first video with sound stopped in
 * AudioFormat$Builder.setChannelMask.  Everything here lands on the same
 * luna_audio_track the legacy path drives. */

static const struct rt_field rt_audio_format_fields[] = {
  { "rate", "I" }, { "mask", "I" }, { "encoding", "I" }, F_END
};

static bool af_builder_init(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  rt_set_int(vm, self, "encoding", 1);          /* ENCODING_DEFAULT */
  RETV();
}

static bool af_builder_set(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, union dvm_value *out)
{
  (void)nargs;
  const char *n = builtin_name(vm);
  if (dvm_streq(n,"setEncoding")) rt_set_int(vm, self, "encoding", args[0].i);
  else if (dvm_streq(n,"setSampleRate")) {
    if (args[0].i <= 0) {
      dvm__throw(vm, "java/lang/IllegalArgumentException", "Invalid sample rate %d", args[0].i);
      return false;
    }
    rt_set_int(vm, self, "rate", args[0].i);
  } else if (dvm_streq(n,"setChannelMask")) rt_set_int(vm, self, "mask", args[0].i);
  RETL(self);                                   /* setChannelIndexMask and friends are ignored */
}

static bool af_builder_build(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct dvm_class *c = dvm__class_by_desc(vm, "Landroid/media/AudioFormat;");
  dvm_ref f = c ? dvm_new_object(vm, c) : 0;
  if (!f) return false;
  static const char *const names[] = { "rate", "mask", "encoding" };
  for (int i = 0; i < 3; ++i) rt_set_int(vm, f, names[i], rt_get_int(vm, self, names[i]));
  RETL(f);
}

static bool af_get(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                   int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  const char *n = builtin_name(vm);
  if (dvm_streq(n,"getSampleRate")) RETI(rt_get_int(vm, self, "rate"));
  if (dvm_streq(n,"getEncoding")) RETI(rt_get_int(vm, self, "encoding"));
  if (dvm_streq(n,"getChannelCount")) RETI(audiotrack_channel_count(rt_get_int(vm, self, "mask")));
  RETI(rt_get_int(vm, self, "mask"));           /* getChannelMask */
}

static const struct rt_method rt_audio_format_builder[] = {
  M("<init>", "()V", af_builder_init),
  M("setEncoding", "(I)Landroid/media/AudioFormat$Builder;", af_builder_set),
  M("setSampleRate", "(I)Landroid/media/AudioFormat$Builder;", af_builder_set),
  M("setChannelMask", "(I)Landroid/media/AudioFormat$Builder;", af_builder_set),
  M("setChannelIndexMask", "(I)Landroid/media/AudioFormat$Builder;", af_builder_set),
  M("build", "()Landroid/media/AudioFormat;", af_builder_build),
  M_END,
};

static const struct rt_method rt_audio_format[] = {
  M("getSampleRate", "()I", af_get), M("getEncoding", "()I", af_get),
  M("getChannelMask", "()I", af_get), M("getChannelCount", "()I", af_get),
  M_END,
};

/* AudioTrack(AudioAttributes, AudioFormat, bufferSizeInBytes, mode, sessionId). */
static bool at_init_format(struct dvm *vm, dvm_ref self, int rate, int mask, int encoding,
                           int buffer_size, int mode)
{
  union dvm_value query[3] = { { .i = rate }, { .i = mask }, { .i = encoding } }, min = {0};
  if (buffer_size <= 0) {
    (void)audiotrack_getMinBufferSize(vm, self, query, 3, &min);
    buffer_size = min.i > 0 ? min.i : 0;
  }
  union dvm_value init[6] = { { .i = 3 }, { .i = rate }, { .i = mask }, { .i = encoding },
    { .i = buffer_size }, { .i = mode }
  }, ignored = {0};
  return audiotrack_init(vm, self, init, 6, &ignored);
}

static bool at_init_modern(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, union dvm_value *out)
{
  (void)out;
  dvm_ref fmt = args[1].l;
  if (!fmt) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "Illegal null AudioFormat");
    return false;
  }
  if (!at_init_format(vm, self, rt_get_int(vm, fmt, "rate"), rt_get_int(vm, fmt, "mask"),
                      rt_get_int(vm, fmt, "encoding"), args[2].i, nargs > 3 ? args[3].i : 1))
    return false;
  if (nargs > 4 && args[4].i > 0) rt_set_int(vm, self, "mSessionId", args[4].i);
  RETV();
}

static const struct rt_field rt_audio_track_builder_fields[] = {
  { "format", "Landroid/media/AudioFormat;" }, { "size", "I" }, { "mode", "I" }, { "session", "I" }, F_END
};

static bool atb_set(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                    int nargs, union dvm_value *out)
{
  (void)nargs;
  const char *n = builtin_name(vm);
  if (dvm_streq(n,"setAudioFormat")) (void)(dvm_set_field)(vm, self, "format", "Landroid/media/AudioFormat;", args[0]);
  else if (dvm_streq(n,"setBufferSizeInBytes")) rt_set_int(vm, self, "size", args[0].i);
  else if (dvm_streq(n,"setTransferMode")) rt_set_int(vm, self, "mode", args[0].i);
  else if (dvm_streq(n,"setSessionId")) rt_set_int(vm, self, "session", args[0].i);
  RETL(self);              /* setAudioAttributes, setPerformanceMode, setOffloadedPlayback ... */
}

static bool atb_build(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value fmt = {0};
  (void)(dvm_get_field)(vm, self, "format", "Landroid/media/AudioFormat;", &fmt);
  if (!fmt.l) {
    dvm__throw(vm, "java/lang/UnsupportedOperationException", "Audio format must be set");
    return false;
  }
  struct dvm_class *c = dvm__class_by_desc(vm, "Landroid/media/AudioTrack;");
  dvm_ref track = c ? dvm_new_object(vm, c) : 0;
  if (!track) return false;
  const int mode = rt_get_int(vm, self, "mode");
  if (!at_init_format(vm, track, rt_get_int(vm, fmt.l, "rate"), rt_get_int(vm, fmt.l, "mask"),
                      rt_get_int(vm, fmt.l, "encoding"), rt_get_int(vm, self, "size"), mode ? mode : 1))
    return false;
  if (rt_get_int(vm, self, "session") > 0) rt_set_int(vm, track, "mSessionId", rt_get_int(vm, self, "session"));
  RETL(track);
}

static const struct rt_method rt_audio_track_builder[] = {
  M("<init>", "()V", nop_void),
  M("setAudioAttributes", "(Landroid/media/AudioAttributes;)Landroid/media/AudioTrack$Builder;", atb_set),
  M("setAudioFormat", "(Landroid/media/AudioFormat;)Landroid/media/AudioTrack$Builder;", atb_set),
  M("setBufferSizeInBytes", "(I)Landroid/media/AudioTrack$Builder;", atb_set),
  M("setTransferMode", "(I)Landroid/media/AudioTrack$Builder;", atb_set),
  M("setSessionId", "(I)Landroid/media/AudioTrack$Builder;", atb_set),
  M("setPerformanceMode", "(I)Landroid/media/AudioTrack$Builder;", atb_set),
  M("setOffloadedPlayback", "(Z)Landroid/media/AudioTrack$Builder;", atb_set),
  M("build", "()Landroid/media/AudioTrack;", atb_build),
  M_END,
};

/* write(ByteBuffer, size, mode[, timestamp]): the buffer's remaining bytes go
 * through the byte[] writer and its position advances by what was taken. */
static bool at_write_buffer(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  dvm_ref buffer = args[0].l;
  if (!buffer) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "buffer is null");
    return false;
  }
  const int8_t *bytes;
  int32_t remaining, pos = 0;
  if (!bb_window(vm, buffer, &bytes, &remaining)) RETI(AT_ERROR_BAD_VALUE);
  (void)stream_field(vm, buffer, "pos", &pos);
  int32_t size = args[1].i;
  if (size < 0 || size > remaining) RETI(AT_ERROR_BAD_VALUE);
  if (!size) RETI(0);
  if (rt_get_int(vm,self,"mState") != AT_STATE_INITIALIZED) RETI(AT_ERROR_INVALID_OPERATION);
  int mode = nargs > 2 ? args[2].i : 0;
  if (mode < 0 || mode > 1) RETI(AT_ERROR_BAD_VALUE);
  int written = audiotrack_write_samples(vm,self,(const uint8_t *)bytes,size,1,mode == 1);
  if (written > 0) stream_set_field(vm, buffer, "pos", pos + written);
  RETI(written);
}

static bool at_false(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)vm;
  (void)self;
  (void)args;
  (void)nargs;
  RETI(0);
}

static bool at_channel_config(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                              int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETI(rt_get_int(vm, self, "mChannelConfig"));
}

static const struct rt_method rt_x_audio_track[] = {
  M("<init>", "(Landroid/media/AudioAttributes;Landroid/media/AudioFormat;III)V", at_init_modern),
  M("<init>", "(Landroid/media/AudioAttributes;Landroid/media/AudioFormat;II)V", at_init_modern),
  M("write", "(Ljava/nio/ByteBuffer;II)I", at_write_buffer),
  M("write", "(Ljava/nio/ByteBuffer;III)I", at_write_buffer),
  M("write", "(Ljava/nio/ByteBuffer;IIJ)I", at_write_buffer),
  M("getTimestamp", "(Landroid/media/AudioTimestamp;)Z", at_false),
  M("getUnderrunCount", "()I", at_false),
  M("isOffloadedPlayback", "()Z", at_false),
  M("setOffloadDelayPadding", "(II)V", nop_void),
  M("setOffloadEndOfStream", "()V", nop_void),
  M("setPlaybackParams", "(Landroid/media/PlaybackParams;)V", nop_void),
  M("setPreferredDevice", "(Landroid/media/AudioDeviceInfo;)Z", at_false),
  M("attachAuxEffect", "(I)I", at_false),
  M("setAuxEffectSendLevel", "(F)I", at_false),
  M("addOnRoutingChangedListener", "(Landroid/media/AudioRouting$OnRoutingChangedListener;Landroid/os/Handler;)V", nop_void),
  M("removeOnRoutingChangedListener", "(Landroid/media/AudioRouting$OnRoutingChangedListener;)V", nop_void),
  M("getBufferCapacityInFrames", "()I", audiotrack_getBufferSizeInFrames),
  M("setBufferSizeInFrames", "(I)I", audiotrack_getBufferSizeInFrames),
  M("getChannelConfiguration", "()I", at_channel_config),
  M_END,
};

/* ---------------------------------------------------- CloseGuard / platform hooks */

/* Small platform APIs apps and SDKs call that had no implementation: the
 * dalvik.system.CloseGuard leak detector, Configuration.setToDefaults(),
 * FileObserver(String), and the Activity entry points with nothing to do on
 * this device. */

/* CloseGuard: get() makes a guard, open(what) arms it with the caller's
 * description, close() disarms it, warnIfOpen() reports a guard still armed. */
static const struct rt_field rt_close_guard_fields[] = {
  { "opener", "Ljava/lang/String;" }, F_END
};

static bool close_guard_get(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  struct dvm_class *c = dvm__class_by_desc(vm, "Ldalvik/system/CloseGuard;");
  RETL(c ? dvm_new_object(vm, c) : 0);
}

static bool close_guard_open(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)out;
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "closer == null");
    return false;
  }
  (void)(dvm_set_field)(vm, self, "opener", "Ljava/lang/String;", ARG(0));
  RETV();
}

static bool close_guard_close(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                              int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  (void)(dvm_set_field)(vm, self, "opener", "Ljava/lang/String;", (union dvm_value) {
    .l = 0
  });
  RETV();
}

static bool close_guard_warn(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  union dvm_value opener = { 0 };
  (void)args;
  (void)nargs;
  (void)out;
  (void)(dvm_get_field)(vm, self, "opener", "Ljava/lang/String;", &opener);
  if (opener.l)
    fprintf(stderr, "[dvm] CloseGuard: A resource was acquired at attached stack trace "
                    "but never released (%s)\n", dvm_string_utf8(vm, opener.l));
  RETV();
}

static const struct rt_method rt_close_guard[] = {
  SM("get", "()Ldalvik/system/CloseGuard;", close_guard_get),
  M("open", "(Ljava/lang/String;)V", close_guard_open),
  M("close", "()V", close_guard_close),
  M("warnIfOpen", "()V", close_guard_warn),
  M_END,
};

/* Configuration.setToDefaults(): font scale 1, no locale override, nothing
 * else set. */
static bool cfg_set_to_defaults(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  (void)(dvm_set_field)(vm, self, "fontScale", "F", (union dvm_value) {
    .f = 1.0f
  });
  (void)(dvm_set_field)(vm, self, "screenLayout", "I", (union dvm_value) {
    .i = 0
  });
  configuration_ensure_locale(vm, self);
  RETV();
}

static const struct rt_method rt_x_configuration[] = {
  M("setToDefaults", "()V", cfg_set_to_defaults),
  M_END,
};

/* FileObserver(String path) watches for every event. */
static const struct rt_method rt_x_file_observer[] = {
  M("<init>", "(Ljava/lang/String;)V", file_observer_init),
  M_END,
};

/* Activity: no touch-outside dismissal on a full-screen window; Unity reports
 * first-frame completion for a system that has no startup trace; a plain launch
 * has no calling package; onContentChanged() is empty in the base class. */
/* Activity.setRequestedOrientation: the device is the host window, and turning
 * the device is swapping its width and height (the same operation as the menu's
 * rotate-device).  Landscape/portrait requests rotate when the window is the
 * other way round; unspecified and sensor-driven requests return to the
 * orientation the window had when the app started, which is what a device
 * held in its natural position reports; in full screen, the whole screen.  The layout, Configuration and
 * onConfigurationChanged follow from the display-size change in the UI tick,
 * exactly as for any other display change. */
static int g_natural_landscape = -1;
static bool act_set_requested_orientation(struct dvm *vm, dvm_ref self,
    const union dvm_value *args, int nargs,
    union dvm_value *out)
{
  (void)nargs;
  (void)out;
  const int o = ARG(0).i;
  rt_set_int(vm,self,"requestedOrientation",o);
  rt_set_int(vm,self,"requestedOrientationSet",1);
  const int w = rt_surface_w(), h = rt_surface_h();
  fprintf(stderr, "[orientation] setRequestedOrientation(%d) on a %dx%d window\n", o, w, h);
  if (w <= 0 || h <= 0) {
    RETV();
  }
  const bool full = arm_exec_is_fullscreen();
  if (g_natural_landscape < 0 && !full) g_natural_landscape = w >= h;
  bool landscape, any = false;
  switch (o) {
  case 0:
  case 6:
  case 8:
  case 11:
    landscape = true;
    break;   /* LANDSCAPE, SENSOR/REVERSE/USER */
  case 1:
  case 7:
  case 9:
  case 12:
    landscape = false;
    break;  /* PORTRAIT, SENSOR/REVERSE/USER */
  default:
    if (g_natural_landscape < 0) RETV();   /* nothing has turned the display yet */
    landscape = g_natural_landscape != 0;
    any = true;
    break;
  }
  if (full) arm_exec_fullscreen_orientation(landscape, any);
  else if (landscape != (w >= h)) arm_exec_request_view_resize(h, w);
  RETV();
}
static bool act_get_requested_orientation(struct dvm *vm, dvm_ref self,
    const union dvm_value *args, int nargs,
    union dvm_value *out)
{
  (void)args;
  (void)nargs;
  if (rt_get_int(vm,self,"requestedOrientationSet"))
    RETI(rt_get_int(vm,self,"requestedOrientation"));
  /* The launcher's manifest request precedes any explicit request. It is
   * distinct from the display's current physical orientation. */
  const char *launcher=getenv("ANDROID_LAUNCH_ACTIVITY");
  struct dvm_class *cls=dvm_object_class(vm,self);
  const char *name=cls ? cls->name : NULL;
  if (launcher && name) {
    while (*launcher && *name && (*launcher==*name || (*launcher=='.' && *name=='/'))) {
      ++launcher;
      ++name;
    }
    const char *value=getenv("ANDROID_SCREEN_ORIENTATION");
    if (!*launcher && !*name && value && *value) RETI((int)strtol(value,NULL,10));
  }
  RETI(-1);
}

static const struct rt_method rt_x_activity[] = {
  M("setRequestedOrientation", "(I)V", act_set_requested_orientation),
  M("getRequestedOrientation", "()I", act_get_requested_orientation),
  M("setFinishOnTouchOutside", "(Z)V", empty_void),
  M("reportFullyDrawn", "()V", empty_void),
  M("onContentChanged", "()V", empty_void),
  M_END,
};

#endif

/* MPL-2.0. Alarm service for the running virtual device. All state is under
 * the VM lock. The Looper polls clock domains without a timer thread per app. */
struct dvm_alarm {
  struct dvm_alarm *next;
  dvm_ref token,listener,handler;
  int type;
  int64_t when,interval,min_elapsed;
};
static void alarm_free(struct dvm *vm,struct dvm_alarm *a)
{
  if(a->token)dvm_unpin(vm,a->token);
  if(a->listener)dvm_unpin(vm,a->listener);
  if(a->handler)dvm_unpin(vm,a->handler);
  free(a);
}
static void alarm_remove(struct dvm *vm,dvm_ref token,dvm_ref listener)
{
  struct dvm_alarm **link=&vm->alarms;
  while(*link) {
    struct dvm_alarm *a=*link;
    if((token && a->token==token) || (listener && a->listener==listener)) {
      *link=a->next;
      alarm_free(vm,a);
    } else link=&a->next;
  }
}
static void alarm_cancel_token(struct dvm *vm,dvm_ref token)
{
  alarm_remove(vm,token,0);
}
void dvm_alarm_finish(struct dvm *vm)
{
  while(vm->alarms) {
    struct dvm_alarm *a=vm->alarms;
    vm->alarms=a->next;
    alarm_free(vm,a);
  }
}
/* Sends the PendingIntent; `fill_in` carries the extras a sender such as the
 * package installer adds to a mutable one. */
static bool pending_send_filled(struct dvm *vm,dvm_ref token,int alarm_count,dvm_ref fill_in)
{
  if(!token || rt_get_int(vm,token,"cancelled")) {
    dvm__throw(vm,"android/app/PendingIntent$CanceledException","PendingIntent is cancelled");
    return false;
  }
  dvm_ref remote=pending_field(vm,token,"remote","Landroid/os/IBinder;");
  if(remote) {
    bool sent=false;
    if(!dvm_binder_proxy_transact(vm,remote,PI_SEND_ACTIVITY,0,0,0,&sent)) return false;
    if(!sent) dvm__throw(vm,"android/app/PendingIntent$CanceledException","PendingIntent is cancelled");
    return sent;
  }
  dvm_ref original=pending_field(vm,token,"intent","Landroid/content/Intent;");
  dvm_ref intent=dvm_new_object(vm,dvm_find_class(vm,"android/content/Intent"));
  if(!intent)return false;
  dvm_pin(vm,intent);
  if(!intent_copy_into(vm,intent,original,false)) {
    dvm_unpin(vm,intent);
    return false;
  }
  uint32_t flags=(uint32_t)rt_get_int(vm,token,"flags");
  /* FLAG_IMMUTABLE ignores sender fill-in extras, including alarm counts. */
  if(alarm_count>0 && !(flags&UINT32_C(0x04000000)))
    intent_put_int(vm,intent,"android.intent.extra.ALARM_COUNT",alarm_count);
  if(fill_in && !(flags&UINT32_C(0x04000000)) &&
     !am_vcall(vm,intent,"putExtras","(Landroid/content/Intent;)Landroid/content/Intent;",
               &(union dvm_value) {.l=fill_in},1,&(union dvm_value) {0})) {
    dvm_unpin(vm,intent);
    return false;
  }
  if(flags&UINT32_C(0x40000000))pending_cancel_token(vm,token);
  dvm_ref context=pending_field(vm,token,"context","Landroid/content/Context;");
  union dvm_value a= {.l=intent},ignored= {0};
  bool handled;
  switch(rt_get_int(vm,token,"type")) {
  case PI_SERVICE:
    handled=am_vcall(vm,context,"startService","(Landroid/content/Intent;)Landroid/content/ComponentName;",&a,1,&ignored);
    break;
  case PI_FOREGROUND_SERVICE:
    handled=am_vcall(vm,context,"startForegroundService","(Landroid/content/Intent;)Landroid/content/ComponentName;",&a,1,&ignored);
    break;
  case PI_ACTIVITY:
    /* A standalone send has no source Activity. The system starts a task
     * for the delivered copy, leaving the creator's Intent unchanged. */
    rt_set_int(vm,intent,"flags",rt_get_int(vm,intent,"flags") | ACT_FLAG_NEW_TASK);
    handled=act_start_common(vm,0,intent,false,false,-1);
    break;
  default:
    handled=dvm_runtime_context_broadcast(vm,"sendBroadcast","(Landroid/content/Intent;)V",context,&a,1,&ignored);
  }
  dvm_unpin(vm,intent);
  return handled && !dvm_exception(vm);
}
static bool pending_send_token(struct dvm *vm,dvm_ref token,int alarm_count)
{
  return pending_send_filled(vm,token,alarm_count,0);
}
static bool alarm_listener_run(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  dvm_ref listener=pending_field(vm,self,"listener","Landroid/app/AlarmManager$OnAlarmListener;");
  struct dvm_class *cls=dvm_object_class(vm,listener);
  struct dvm_method *method=cls ? dvm_find_method(vm,cls,"onAlarm","()V") : NULL;
  if(!method) {
    dvm__throw(vm,"java/lang/AbstractMethodError","OnAlarmListener.onAlarm");
    return false;
  }
  union dvm_value ignored= {0};
  return dvm_call(vm,method,listener,NULL,0,&ignored);
}
static bool alarm_queue_listener(struct dvm *vm,dvm_ref listener,dvm_ref handler)
{
  dvm_ref job=dvm_new_object(vm,dvm_find_class(vm,"lunaria/AlarmDelivery"));
  if(!job)return false;
  dvm_pin(vm,job);
  (dvm_set_field)(vm,job,"listener","Landroid/app/AlarmManager$OnAlarmListener;",(union dvm_value) {
    .l=listener
  });
  bool ok;
  if(handler) {
    struct dvm_class *cls=dvm_object_class(vm,handler);
    struct dvm_method *post=cls ? dvm_find_method(vm,cls,"post","(Ljava/lang/Runnable;)Z") : NULL;
    union dvm_value arg= {.l=job},result= {0};
    ok=post && dvm_call(vm,post,handler,&arg,1,&result) && result.i;
  } else ok=dvm__queue_runnable_at(vm,job,false,0);
  dvm_unpin(vm,job);
  return ok;
}
void dvm_alarm_poll_at(struct dvm *vm,int64_t wall_ms,int64_t elapsed_ms)
{
  if(!vm || dvm_exception(vm) || dvm_is_stopping(vm))return;
  /* Queue delivery, never invoke application callbacks in the scheduler. A
   * fresh search also remains safe when a one-shot token cancels its alarm. */
  for(unsigned dispatched=0; dispatched<500; ++dispatched) {
    struct dvm_alarm **link=&vm->alarms;
    while(*link) {
      struct dvm_alarm *a=*link;
      if(a->token && rt_get_int(vm,a->token,"cancelled")) {
        *link=a->next;
        alarm_free(vm,a);
        continue;
      }
      int64_t now=a->type<2 ? wall_ms : elapsed_ms;
      if(now>=a->when && elapsed_ms>=a->min_elapsed)break;
      link=&a->next;
    }
    struct dvm_alarm *a=*link;
    if(!a)break;
    dvm_ref token=a->token,listener=a->listener,handler=a->handler;
    if(token)dvm_pin(vm,token);
    if(listener)dvm_pin(vm,listener);
    if(handler)dvm_pin(vm,handler);
    int64_t now=a->type<2 ? wall_ms : elapsed_ms;
    int64_t count=a->interval>0 ? 1+(now-a->when)/a->interval : 1;
    if(a->interval>0 && now<INT64_MAX) {
      int64_t increment=a->interval-(now-a->when)%a->interval;
      a->when=now>INT64_MAX-increment ? INT64_MAX : now+increment;
      a->min_elapsed=0;
    } else {
      *link=a->next;
      alarm_free(vm,a);
    }
    bool ok=token ? pending_send_token(vm,token,count>INT_MAX ? INT_MAX : (int)count)
            : alarm_queue_listener(vm,listener,handler);
    if(!ok) {
      struct dvm_class *error=dvm_object_class(vm,dvm_exception(vm));
      fprintf(stderr,"[alarm] unable to enqueue delivery: %s\n",error ? error->name : "queue unavailable");
      dvm_clear_exception(vm);
    }
    if(token)dvm_unpin(vm,token);
    if(listener)dvm_unpin(vm,listener);
    if(handler)dvm_unpin(vm,handler);
  }
}
void dvm_alarm_poll(struct dvm *vm)
{
  if(!vm || !vm->alarms)return;
  dvm_alarm_poll_at(vm,(int64_t)(luna_os_realtime_ns()/1000000),
                    (int64_t)(luna_os_boottime_ns()/1000000));
}
static bool alarm_can_exact(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)vm;
  (void)self;
  (void)args;
  (void)nargs;
  RETI(lunaria_app_target_sdk()<31 || arm_exec_guest_uid()<10000 ||
       manifest_has_permission("android.permission.SCHEDULE_EXACT_ALARM"));
}
static bool alarm_set(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  (void)out;
  struct dvm_method *method=dvm__builtin_method(vm);
  const char *name=method->name,*sig=method->sig;
  bool repeating=!strcmp(name,"setRepeating") || !strcmp(name,"setInexactRepeating");
  bool window=!strcmp(name,"setWindow"),direct=strstr(sig,"OnAlarmListener;")!=NULL;
  int operation_index=(repeating || window) ? 3 : 2;
  dvm_ref operation=direct ? 0 : ARG(operation_index).l;
  dvm_ref listener=direct ? ARG(nargs-2).l : 0,handler=direct ? ARG(nargs-1).l : 0;
  if(!operation && !listener)RETV(); /* AlarmManagerService's invalid-pair contract. */
  bool exact=!strcmp(name,"setExact") || !strcmp(name,"setExactAndAllowWhileIdle") ||
             (window && ARG(2).j==0) || (!strcmp(name,"set") && lunaria_app_target_sdk()<19);
  union dvm_value permitted= {0};
  if(exact && (!alarm_can_exact(vm,0,NULL,0,&permitted) || !permitted.i)) {
    dvm__throw(vm,"java/lang/SecurityException","SCHEDULE_EXACT_ALARM permission required");
    return false;
  }
  int type=ARG(0).i;
  if(type<0 || type>3) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","Invalid alarm type %d",type);
    return false;
  }
  dvm_ref token=operation ? pending_field(vm,operation,"token","Landroid/app/PendingIntent;") : 0;
  if(operation && (!token || rt_get_int(vm,token,"cancelled")))RETV();
  int64_t wall=(int64_t)(luna_os_realtime_ns()/1000000),elapsed=(int64_t)(luna_os_boottime_ns()/1000000);
  int64_t futurity=arm_exec_guest_uid()<10000 ? 0 : 5000;
  int64_t minimum=(type<2 ? wall : elapsed)+futurity;
  int64_t when=ARG(1).j;
  if(when<minimum)when=minimum;
  int64_t interval=repeating ? ARG(2).j : 0;
  if(interval<0)interval=0;
  if(interval>0 && interval<60000)interval=60000;
  if(interval>INT64_C(31536000000))interval=INT64_C(31536000000);
  size_t count=0;
  bool replacement=false;
  for(struct dvm_alarm *a=vm->alarms; a; a=a->next) {
    ++count;
    replacement |= (token && a->token==token) || (listener && a->listener==listener);
  }
  if(count>=500 && !replacement) {
    dvm__throw(vm,"java/lang/IllegalStateException","Maximum concurrent alarms reached");
    return false;
  }
  struct dvm_alarm *a=calloc(1,sizeof *a);
  if(!a) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","AlarmManager record");
    return false;
  }
  *a=(struct dvm_alarm) {
    NULL,token,listener,handler,type,when,interval,elapsed+futurity
  };
  if(token)dvm_pin(vm,token);
  if(listener)dvm_pin(vm,listener);
  if(handler)dvm_pin(vm,handler);
  alarm_remove(vm,token,listener);
  a->next=vm->alarms;
  vm->alarms=a;
  RETV();
}
static bool alarm_cancel(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  (void)nargs;
  const struct dvm_method *method=dvm__builtin_method(vm);
  bool direct=strstr(method->sig,"OnAlarmListener;")!=NULL;
  if(!ARG(0).l) {
    if(direct || lunaria_app_target_sdk()>=24) {
      dvm__throw(vm,"java/lang/NullPointerException","cancel called with null operation");
      return false;
    }
    RETV();
  }
  alarm_remove(vm,direct ? 0 : pending_field(vm,ARG(0).l,"token","Landroid/app/PendingIntent;"),direct ? ARG(0).l : 0);
  RETV();
}
static const struct rt_field rt_alarm_delivery_fields[]= {{"listener","Landroid/app/AlarmManager$OnAlarmListener;"},F_END};
static const struct rt_method rt_alarm_delivery[]= {M("run","()V",alarm_listener_run),M_END};
static const struct rt_method rt_alarm_listener[]= {{"onAlarm","()V",NULL,DEX_ACC_PUBLIC|DEX_ACC_ABSTRACT},M_END};
static const struct rt_field rt_alarm_static[]= {
  {"RTC_WAKEUP","I"},{"RTC","I"},{"ELAPSED_REALTIME_WAKEUP","I"},{"ELAPSED_REALTIME","I"},
  {"INTERVAL_FIFTEEN_MINUTES","J"},{"INTERVAL_HALF_HOUR","J"},{"INTERVAL_HOUR","J"},{"INTERVAL_HALF_DAY","J"},{"INTERVAL_DAY","J"},F_END
};
static const struct rt_method rt_alarm_manager[]= {
  M("set","(IJLandroid/app/PendingIntent;)V",alarm_set),
  M("setExact","(IJLandroid/app/PendingIntent;)V",alarm_set),
  M("setAndAllowWhileIdle","(IJLandroid/app/PendingIntent;)V",alarm_set),
  M("setExactAndAllowWhileIdle","(IJLandroid/app/PendingIntent;)V",alarm_set),
  M("setRepeating","(IJJLandroid/app/PendingIntent;)V",alarm_set),
  M("setInexactRepeating","(IJJLandroid/app/PendingIntent;)V",alarm_set),
  M("setWindow","(IJJLandroid/app/PendingIntent;)V",alarm_set),
  M("set","(IJLjava/lang/String;Landroid/app/AlarmManager$OnAlarmListener;Landroid/os/Handler;)V",alarm_set),
  M("setExact","(IJLjava/lang/String;Landroid/app/AlarmManager$OnAlarmListener;Landroid/os/Handler;)V",alarm_set),
  M("setWindow","(IJJLjava/lang/String;Landroid/app/AlarmManager$OnAlarmListener;Landroid/os/Handler;)V",alarm_set),
  M("cancel","(Landroid/app/PendingIntent;)V",alarm_cancel),
  M("cancel","(Landroid/app/AlarmManager$OnAlarmListener;)V",alarm_cancel),
  M("canScheduleExactAlarms","()Z",alarm_can_exact),M_END
};

/* SQLiteQueryBuilder composes SQL; execution and binding belong to SQLiteDatabase. */
static bool qb_field(struct dvm *vm,dvm_ref self,const char *name,const char *type,union dvm_value *value)
{
  return (dvm_get_field)(vm,self,name,type,value);
}
static bool qb_property(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  const char *method=builtin_name(vm);
  const char *name=dvm_streq(method,"setProjectionMap") ? "projection" :
                   strstr(method,"Distinct") ? "distinct" : "tables";
  const char *type=!strcmp(name,"projection") ? "Ljava/util/Map;" :
                   !strcmp(name,"distinct") ? "Z" : "Ljava/lang/String;";
  if(!strncmp(method,"set",3)) {
    (dvm_set_field)(vm,self,name,type,ARG(0));
    RETV();
  }
  return qb_field(vm,self,name,type,out);
}
static bool qb_append_where(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  const char *method=builtin_name(vm);
  bool escape=dvm_streq(method,"appendWhereEscapeString"),standalone=dvm_streq(method,"appendWhereStandalone");
  union dvm_value previous= {0},chunk= {0};
  if(!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","where");
    return false;
  }
  if(!am_vcall(vm,ARG(0).l,"toString","()Ljava/lang/String;",NULL,0,&chunk))return false;
  qb_field(vm,self,"where","Ljava/lang/String;",&previous);
  const char *old=dvm_string_utf8(vm,previous.l),*text=dvm_string_utf8(vm,chunk.l);
  struct rt_bytes b= {0};
  bool good=bytes_printf(&b,"%s",old ? old : "");
  if(standalone)good &= bytes_printf(&b,"%s(",old && *old ? " AND " : "");
  if(escape) {
    good &= bytes_append(&b,"'",1);
    for(const char *p=text; good && p && *p; ++p) {
      good &= bytes_append(&b,p,1);
      if(*p=='\'')good &= bytes_append(&b,p,1);
    }
    good &= bytes_append(&b,"'",1);
  } else good &= bytes_printf(&b,"%s",text ? text : "");
  if(standalone)good &= bytes_append(&b,")",1);
  if(good) {
    chunk.l=dvm_new_string_n(vm,(const char *)b.p,b.len);
    good=chunk.l && (dvm_set_field)(vm,self,"where","Ljava/lang/String;",chunk);
  }
  free(b.p);
  if(!good)return false;
  RETV();
}
static bool qb_limit_valid(const char *s)
{
  if(!s || !*s)return true;
  const unsigned char *p=(const unsigned char *)s;
  if(*p<'0' || *p>'9')return false;
  while(*p>='0' && *p<='9')++p;
  if(!*p)return true;
  while(*p && strchr(" \t\n\r\f\v",*p))++p;
  if(*p++!=',')return false;
  while(*p && strchr(" \t\n\r\f\v",*p))++p;
  if(*p<'0' || *p>'9')return false;
  while(*p>='0' && *p<='9')++p;
  return !*p;
}
static bool qb_build_sql(struct dvm *vm,bool distinct,dvm_ref tables,dvm_ref projection,
                         const char *where,dvm_ref group,dvm_ref having,dvm_ref order,dvm_ref limit,union dvm_value *out)
{
  const char *g=dvm_string_utf8(vm,group),*h=dvm_string_utf8(vm,having),*l=dvm_string_utf8(vm,limit);
  if(h && *h && (!g || !*g)) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","HAVING requires GROUP BY");
    return false;
  }
  if(!qb_limit_valid(l)) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","Invalid LIMIT");
    return false;
  }
  struct rt_bytes b= {0};
  bool good=bytes_printf(&b,"SELECT %s",distinct ? "DISTINCT " : "");
  uint32_t count=projection ? dvm_array_length(vm,projection) : 0;
  if(count) {
    dvm_ref *columns=dvm_array_data(vm,projection);
    bool first=true;
    for(uint32_t i=0; good && i<count; ++i)if(columns[i]) {
        good &= bytes_printf(&b,"%s%s",first ? "" : ", ",dvm_string_utf8(vm,columns[i]));
        first=false;
      }
  } else good &= bytes_append(&b,"*",1);
  const char *table=dvm_string_utf8(vm,tables);
  good &= bytes_printf(&b," FROM %s",table ? table : "null");
  const char *o=dvm_string_utf8(vm,order);
  const char *clauses[]= {where,g,h,o,l},*names[]= {" WHERE "," GROUP BY "," HAVING "," ORDER BY "," LIMIT "};
  for(unsigned i=0; good && i<5; ++i)if(clauses[i] && *clauses[i])good &= bytes_printf(&b,"%s%s",names[i],clauses[i]);
  if(good)out->l=dvm_new_string_n(vm,(const char *)b.p,b.len);
  free(b.p);
  if(!good) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","SQL query");
    return false;
  }
  return out->l!=0;
}
static bool qb_projection(struct dvm *vm,dvm_ref mapping,dvm_ref input,dvm_ref *output)
{
  *output=input;
  if(!mapping)return true;
  union dvm_value r= {0};
  if(input && dvm_array_length(vm,input)) {
    uint32_t n=dvm_array_length(vm,input);
    *output=dvm_new_array(vm,'L',"Ljava/lang/String;",n);
    if(!*output)return false;
    dvm_pin(vm,*output);
    bool good=true;
    for(uint32_t i=0; good && i<n; ++i) {
      union dvm_value key= {.l=((dvm_ref *)dvm_array_data(vm,input))[i]};
      good=am_vcall(vm,mapping,"get","(Ljava/lang/Object;)Ljava/lang/Object;",&key,1,&r);
      if(good && !r.l) {
        const char *column=dvm_string_utf8(vm,key.l);
        if(column && (strstr(column," AS ") || strstr(column," as ")))r=key;
        else {
          dvm__throw(vm,"java/lang/IllegalArgumentException","Invalid projection %s",column ? column : "null");
          good=false;
        }
      }
      if(good)((dvm_ref *)dvm_array_data(vm,*output))[i]=r.l;
    }
    dvm_unpin(vm,*output);
    return good;
  }
  if(!am_vcall(vm,mapping,"entrySet","()Ljava/util/Set;",NULL,0,&r))return false;
  if(!am_vcall(vm,r.l,"iterator","()Ljava/util/Iterator;",NULL,0,&r))return false;
  dvm_ref iterator=r.l;
  dvm_pin(vm,iterator);
  dvm_ref columns=coll_new_list(vm,"Ljava/util/ArrayList;");
  dvm_pin(vm,columns);
  bool good=columns!=0;
  while(good) {
    good=am_vcall(vm,iterator,"hasNext","()Z",NULL,0,&r);
    if(!good || !r.i)break;
    good=am_vcall(vm,iterator,"next","()Ljava/lang/Object;",NULL,0,&r);
    if(!good)break;
    dvm_ref entry=r.l;
    union dvm_value key= {0};
    good=am_vcall(vm,entry,"getKey","()Ljava/lang/Object;",NULL,0,&key);
    const char *name=dvm_string_utf8(vm,key.l);
    if(name && !strcmp(name,"_count"))continue;
    good=good && am_vcall(vm,entry,"getValue","()Ljava/lang/Object;",NULL,0,&r);
    union dvm_value ignored= {0};
    if(good)good=list_add(vm,columns,&r,1,&ignored);
  }
  if(good) {
    union dvm_value array= {.l=dvm_new_array(vm,'L',"Ljava/lang/String;",0)};
    good=list_toArray(vm,columns,&array,1,&r);
    if(good)*output=r.l;
  }
  dvm_unpin(vm,columns);
  dvm_unpin(vm,iterator);
  return good;
}
static bool qb_build(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  union dvm_value tables= {0},distinct= {0},where= {0},mapping= {0};
  qb_field(vm,self,"tables","Ljava/lang/String;",&tables);
  qb_field(vm,self,"distinct","Z",&distinct);
  qb_field(vm,self,"where","Ljava/lang/String;",&where);
  qb_field(vm,self,"projection","Ljava/util/Map;",&mapping);
  dvm_ref projection=0;
  if(!qb_projection(vm,mapping.l,ARG(0).l,&projection))return false;
  dvm_pin(vm,projection);
  const char *fixed=dvm_string_utf8(vm,where.l),*selection=dvm_string_utf8(vm,ARG(1).l);
  struct rt_bytes combined= {0};
  bool good=true;
  if(fixed && *fixed)good &= bytes_printf(&combined,"(%s)",fixed);
  if(selection && *selection)good &= bytes_printf(&combined,"%s(%s)",combined.len ? " AND " : "",selection);
  if(good)good=bytes_append(&combined,"",1);
  if(good)good=qb_build_sql(vm,distinct.i,tables.l,projection,(const char *)combined.p,ARG(2).l,ARG(3).l,ARG(4).l,ARG(5).l,out);
  free(combined.p);
  dvm_unpin(vm,projection);
  return good;
}
static bool qb_query(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value tables= {0};
  qb_field(vm,self,"tables","Ljava/lang/String;",&tables);
  if(!tables.l)RETL(0);
  union dvm_value build[]= {ARG(1),ARG(2),ARG(4),ARG(5),ARG(6),{0}};
  if(nargs>7)build[5]=ARG(7);
  union dvm_value sql= {0};
  if(!qb_build(vm,self,build,6,&sql))return false;
  union dvm_value query[]= {sql,ARG(3)};
  return am_vcall(vm,ARG(0).l,"rawQuery","(Ljava/lang/String;[Ljava/lang/String;)Landroid/database/Cursor;",query,2,out);
}
static bool qb_build_static(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  (void)nargs;
  return qb_build_sql(vm,ARG(0).i,ARG(1).l,ARG(2).l,dvm_string_utf8(vm,ARG(3).l),ARG(4).l,ARG(5).l,ARG(6).l,ARG(7).l,out);
}
static const struct rt_field rt_query_builder_fields[]= {
  {"tables","Ljava/lang/String;"},{"where","Ljava/lang/String;"},{"distinct","Z"},{"projection","Ljava/util/Map;"},F_END
};
static const struct rt_method rt_query_builder[]= {
  M("<init>","()V",empty_void),
  M("setTables","(Ljava/lang/String;)V",qb_property),M("getTables","()Ljava/lang/String;",qb_property),
  M("setDistinct","(Z)V",qb_property),M("isDistinct","()Z",qb_property),
  M("setProjectionMap","(Ljava/util/Map;)V",qb_property),
  M("appendWhere","(Ljava/lang/CharSequence;)V",qb_append_where),
  M("appendWhereEscapeString","(Ljava/lang/String;)V",qb_append_where),
  M("appendWhereStandalone","(Ljava/lang/CharSequence;)V",qb_append_where),
  M("buildQuery","([Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",qb_build),
  SM("buildQueryString","(ZLjava/lang/String;[Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",qb_build_static),
  M("query","(Landroid/database/sqlite/SQLiteDatabase;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;",qb_query),
  M("query","(Landroid/database/sqlite/SQLiteDatabase;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;",qb_query),M_END
};

/* ======== merged from dvm_extras_notification.h ======== */
/* android.app.Notification and Notification.Builder.
 *
 * A Notification is plain data (title, text, flags, group, extras); posting it
 * is NotificationManager's business.  The Builder collects settings and
 * build() returns a Notification carrying them, with the title/text/etc. in
 * `extras` under the same keys AOSP uses, since apps read them back from there.
 * Included from dvm_runtime.c after the Bundle and NotificationManager code. */

static const struct {
  const char *name, *value;
} notification_extras_keys[] = {
  { "EXTRA_TITLE", "android.title" },
  { "EXTRA_TEXT", "android.text" },
  { "EXTRA_BIG_TEXT", "android.bigText" },
  { "EXTRA_SUB_TEXT", "android.subText" },
  { "EXTRA_SUMMARY_TEXT", "android.summaryText" },
  { "EXTRA_TITLE_BIG", "android.title.big" },
  { "EXTRA_SHOW_WHEN", "android.showWhen" },
  { "EXTRA_SHOW_CHRONOMETER", "android.showChronometer" },
  { "EXTRA_PROGRESS", "android.progress" },
  { "EXTRA_PROGRESS_MAX", "android.progressMax" },
  { "EXTRA_PROGRESS_INDETERMINATE", "android.progressIndeterminate" },
  { "EXTRA_SMALL_ICON", "android.icon" },
  { "EXTRA_LARGE_ICON", "android.largeIcon" },
  { "CATEGORY_MESSAGE", "msg" },
  { "CATEGORY_REMINDER", "reminder" },
  { "CATEGORY_EVENT", "event" },
  { "CATEGORY_ALARM", "alarm" },
  { "CATEGORY_PROMO", "promo" },
  { "CATEGORY_SERVICE", "service" },
  { "CATEGORY_STATUS", "status" },
  { NULL, NULL }
};
static const struct rt_field rt_notification_sfields[] = {
  { "EXTRA_TITLE", "Ljava/lang/String;" }, { "EXTRA_TEXT", "Ljava/lang/String;" },
  { "EXTRA_BIG_TEXT", "Ljava/lang/String;" }, { "EXTRA_SUB_TEXT", "Ljava/lang/String;" },
  { "EXTRA_SUMMARY_TEXT", "Ljava/lang/String;" }, { "EXTRA_TITLE_BIG", "Ljava/lang/String;" },
  { "EXTRA_SHOW_WHEN", "Ljava/lang/String;" }, { "EXTRA_SHOW_CHRONOMETER", "Ljava/lang/String;" },
  { "EXTRA_PROGRESS", "Ljava/lang/String;" }, { "EXTRA_PROGRESS_MAX", "Ljava/lang/String;" },
  { "EXTRA_PROGRESS_INDETERMINATE", "Ljava/lang/String;" }, { "EXTRA_SMALL_ICON", "Ljava/lang/String;" },
  { "EXTRA_LARGE_ICON", "Ljava/lang/String;" },
  { "CATEGORY_MESSAGE", "Ljava/lang/String;" }, { "CATEGORY_REMINDER", "Ljava/lang/String;" },
  { "CATEGORY_EVENT", "Ljava/lang/String;" }, { "CATEGORY_ALARM", "Ljava/lang/String;" },
  { "CATEGORY_PROMO", "Ljava/lang/String;" }, { "CATEGORY_SERVICE", "Ljava/lang/String;" },
  { "CATEGORY_STATUS", "Ljava/lang/String;" }, F_END
};

static const struct rt_field rt_notification_fields[] = {
  { "when", "J" }, { "number", "I" }, { "flags", "I" }, { "defaults", "I" },
  { "priority", "I" }, { "extras", "Landroid/os/Bundle;" },
  { "group", "Ljava/lang/String;" }, { "sortKey", "Ljava/lang/String;" },
  { "channelId", "Ljava/lang/String;" }, { "category", "Ljava/lang/String;" },
  { "tickerText", "Ljava/lang/CharSequence;" }, { "contentIntent", "Landroid/app/PendingIntent;" },
  { "deleteIntent", "Landroid/app/PendingIntent;" },
  { "icon", "I" },
  { "iconLevel", "I" },
  { "contentView", "Landroid/widget/RemoteViews;" },
  { "fullScreenIntent", "Landroid/app/PendingIntent;" },
  { "publicVersion", "Landroid/app/Notification;" },
  { "actions", "[Landroid/app/Notification$Action;" },
  F_END
};

/* The Builder keeps exactly the fields a Notification has, so build() copies
 * them across by name. */
#define NOTIFICATION_COPY_FIELDS(X) \
   X("when", "J") X("number", "I") X("flags", "I") X("defaults", "I") X("priority", "I") \
   X("group", "Ljava/lang/String;") X("sortKey", "Ljava/lang/String;") \
   X("channelId", "Ljava/lang/String;") X("category", "Ljava/lang/String;") \
   X("tickerText", "Ljava/lang/CharSequence;") X("contentIntent", "Landroid/app/PendingIntent;") \
   X("deleteIntent", "Landroid/app/PendingIntent;") \
   X("icon", "I") \
   X("iconLevel", "I") \
   X("contentView", "Landroid/widget/RemoteViews;") \
   X("fullScreenIntent", "Landroid/app/PendingIntent;") \
   X("publicVersion", "Landroid/app/Notification;") \
   X("actions", "[Landroid/app/Notification$Action;")

static dvm_ref notification_extras(struct dvm *vm, dvm_ref obj)
{
  union dvm_value ex = { 0 }, ignored = { 0 };
  (void)(dvm_get_field)(vm, obj, "extras", "Landroid/os/Bundle;", &ex);
  if (ex.l) return ex.l;
  struct dvm_class *bc = dvm__class_by_desc(vm, "Landroid/os/Bundle;");
  ex.l = bc ? dvm_new_object(vm, bc) : 0;
  if (!ex.l) return 0;
  (void)map_init(vm, ex.l, NULL, 0, &ignored);
  (void)(dvm_set_field)(vm, obj, "extras", "Landroid/os/Bundle;", ex);
  return ex.l;
}

static bool notification_put_extra(struct dvm *vm, dvm_ref obj, const char *key,
                                   const char *name, const char *sig, union dvm_value v)
{
  dvm_ref ex = notification_extras(vm, obj);
  if (!ex) return false;
  union dvm_value a[2] = { { .l = dvm_new_string(vm, key) }, v }, ignored = { 0 };
  return am_vcall(vm, ex, name, sig, a, 2, &ignored);
}

static bool notification_init(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                              int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  (void)notification_extras(vm, self);
  RETV();
}

static bool notification_get_extras(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                    int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETL(notification_extras(vm, self));
}

#define NOTIFICATION_GETTER(fn, field, desc, ret) \
static bool fn(struct dvm *vm, dvm_ref self, const union dvm_value *args, \
               int nargs, union dvm_value *out) \
{ \
   union dvm_value v = { 0 }; \
   (void)args; (void)nargs; \
   (void)(dvm_get_field)(vm, self, field, desc, &v); \
   ret(v.l); \
}
NOTIFICATION_GETTER(notification_get_group, "group", "Ljava/lang/String;", RETL)
NOTIFICATION_GETTER(notification_get_sort_key, "sortKey", "Ljava/lang/String;", RETL)
NOTIFICATION_GETTER(notification_get_channel_id, "channelId", "Ljava/lang/String;", RETL)

static bool notification_get_when(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                  int nargs, union dvm_value *out)
{
  union dvm_value v = { 0 };
  (void)args;
  (void)nargs;
  (void)(dvm_get_field)(vm, self, "when", "J", &v);
  RETJ(v.j);
}

static const struct rt_method rt_notification[] = {
  M("<init>", "()V", notification_init),
  M("getGroup", "()Ljava/lang/String;", notification_get_group),
  M("getSortKey", "()Ljava/lang/String;", notification_get_sort_key),
  M("getChannelId", "()Ljava/lang/String;", notification_get_channel_id),
  M("getExtras", "()Landroid/os/Bundle;", notification_get_extras),
  M("getWhen", "()J", notification_get_when),
  M_END,
};

/* ---------------------------------------------------------------- Builder */

static bool nb_init(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                    int nargs, union dvm_value *out)
{
  (void)out;
  (void)notification_extras(vm, self);
  /* Builder(Context, String channelId) */
  if (nargs > 1 && args[1].l)
    (void)(dvm_set_field)(vm, self, "channelId", "Ljava/lang/String;", args[1]);
  union dvm_value now = { .j = (int64_t)time(NULL) * 1000 };
  (void)(dvm_set_field)(vm, self, "when", "J", now);
  RETV();
}

/* One setter per (method, field): store the argument and return the builder so
 * calls chain. */
#define NB_SET(fn, field, desc) \
static bool fn(struct dvm *vm, dvm_ref self, const union dvm_value *args, \
               int nargs, union dvm_value *out) \
{ \
   (void)(dvm_set_field)(vm, self, field, desc, ARG(0)); \
   RETL(self); \
}
#define NB_EXTRA(fn, key, call, sig) \
static bool fn(struct dvm *vm, dvm_ref self, const union dvm_value *args, \
               int nargs, union dvm_value *out) \
{ \
   if (!notification_put_extra(vm, self, key, call, sig, ARG(0))) return false; \
   RETL(self); \
}
NB_SET(nb_set_when, "when", "J")
NB_SET(nb_set_number, "number", "I")
NB_SET(nb_set_group, "group", "Ljava/lang/String;")
NB_SET(nb_set_sort_key, "sortKey", "Ljava/lang/String;")
NB_SET(nb_set_channel, "channelId", "Ljava/lang/String;")
NB_SET(nb_set_category, "category", "Ljava/lang/String;")
NB_SET(nb_set_ticker, "tickerText", "Ljava/lang/CharSequence;")
NB_SET(nb_set_content_intent, "contentIntent", "Landroid/app/PendingIntent;")
NB_SET(nb_set_delete_intent, "deleteIntent", "Landroid/app/PendingIntent;")
NB_SET(nb_set_defaults, "defaults", "I")
NB_SET(nb_set_priority, "priority", "I")
NB_SET(nb_set_content, "contentView", "Landroid/widget/RemoteViews;")
NB_SET(nb_set_public_version, "publicVersion", "Landroid/app/Notification;")
NB_EXTRA(nb_set_info, "android.infoText", "putCharSequence", "(Ljava/lang/String;Ljava/lang/CharSequence;)V")
NB_EXTRA(nb_set_chronometer, "android.showChronometer", "putBoolean", "(Ljava/lang/String;Z)V")
NB_EXTRA(nb_set_history, "android.remoteInputHistory", "putCharSequenceArray", "(Ljava/lang/String;[Ljava/lang/CharSequence;)V")

NB_EXTRA(nb_set_title, "android.title", "putCharSequence", "(Ljava/lang/String;Ljava/lang/CharSequence;)V")
NB_EXTRA(nb_set_text, "android.text", "putCharSequence", "(Ljava/lang/String;Ljava/lang/CharSequence;)V")
NB_EXTRA(nb_set_sub_text, "android.subText", "putCharSequence", "(Ljava/lang/String;Ljava/lang/CharSequence;)V")
NB_EXTRA(nb_set_show_when, "android.showWhen", "putBoolean", "(Ljava/lang/String;Z)V")

/* Flags are single bits of Notification.flags. */
static bool nb_flag(struct dvm *vm, dvm_ref self, int32_t bit, bool on)
{
  union dvm_value f = { 0 };
  (void)(dvm_get_field)(vm, self, "flags", "I", &f);
  f.i = on ? (f.i | bit) : (f.i & ~bit);
  return (dvm_set_field)(vm, self, "flags", "I", f);
}
#define NB_FLAG(fn, bit) \
static bool fn(struct dvm *vm, dvm_ref self, const union dvm_value *args, \
               int nargs, union dvm_value *out) \
{ \
   (void)nb_flag(vm, self, bit, ARG(0).i != 0); \
   RETL(self); \
}
NB_FLAG(nb_set_auto_cancel, 0x10)
NB_FLAG(nb_set_ongoing, 0x2)
NB_FLAG(nb_set_only_alert_once, 0x8)
NB_FLAG(nb_set_group_summary, 0x200)
NB_FLAG(nb_set_local_only, 0x100)

static bool nb_small_icon(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)dvm_set_field(vm, self, "icon", "I", ARG(0));
  if (nargs > 1) (void)dvm_set_field(vm, self, "iconLevel", "I", ARG(1));
  RETL(self);
}

static bool nb_full_screen(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, union dvm_value *out)
{
  (void)dvm_set_field(vm, self, "fullScreenIntent", "Landroid/app/PendingIntent;", ARG(0));
  (void)nb_flag(vm, self, 0x80, ARG(1).i != 0);
  RETL(self);
}


/* Settings with no visible effect on this device are accepted and chained. */
static bool nb_ignore(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  (void)vm;
  (void)args;
  (void)nargs;
  RETL(self);
}

static bool nb_set_style(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  /* BigTextStyle.bigText() supplies the expanded text. */
  union dvm_value text = { 0 };
  if (ARG(0).l) {
    (void)(dvm_get_field)(vm, ARG(0).l, "bigText", "Ljava/lang/CharSequence;", &text);
    if (text.l && !notification_put_extra(vm, self, "android.bigText", "putCharSequence",
                                          "(Ljava/lang/String;Ljava/lang/CharSequence;)V", text))
      return false;
  }
  RETL(self);
}

static bool nb_get_extras(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETL(notification_extras(vm, self));
}

static bool nb_set_extras(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  if (ARG(0).l) {
    union dvm_value ignored = { 0 };
    dvm_ref mine = notification_extras(vm, self);
    if (mine && !am_vcall(vm, mine, "putAll", "(Landroid/os/Bundle;)V", args, 1, &ignored))
      return false;
  }
  RETL(self);
}

static bool nb_build(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct dvm_class *nc = dvm__class_by_desc(vm, "Landroid/app/Notification;");
  dvm_ref n = nc ? dvm_new_object(vm, nc) : 0;
  if (!n) {
    dvm__throw(vm, "java/lang/OutOfMemoryError", "Notification");
    return false;
  }
  union dvm_value v = { 0 };
#define X(name, desc) \
   (void)(dvm_get_field)(vm, self, name, desc, &v); (void)(dvm_set_field)(vm, n, name, desc, v);
  NOTIFICATION_COPY_FIELDS(X)
#undef X
  /* The notification owns a copy of the extras, not the builder's Bundle. */
  union dvm_value ignored = { 0 };
  dvm_ref extras = notification_extras(vm, n);
  dvm_ref mine = notification_extras(vm, self);
  if (extras && mine &&
      !am_vcall(vm, extras, "putAll", "(Landroid/os/Bundle;)V",
  &(union dvm_value) {
  .l = mine
}, 1, &ignored))
  return false;
  RETL(n);
}

static const struct rt_field notification_action_fields[] = {
  { "icon", "I" }, { "title", "Ljava/lang/CharSequence;" },
  { "actionIntent", "Landroid/app/PendingIntent;" }, { "extras", "Landroid/os/Bundle;" },
  { "allowGeneratedReplies", "Z" }, { "semanticAction", "I" }, F_END
};

static bool action_init(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)dvm_set_field(vm, self, "icon", "I", ARG(0));
  (void)dvm_set_field(vm, self, "title", "Ljava/lang/CharSequence;", ARG(1));
  (void)dvm_set_field(vm, self, "actionIntent", "Landroid/app/PendingIntent;", ARG(2));
  (void)dvm_set_field(vm, self, "allowGeneratedReplies", "Z", (union dvm_value){ .i = 1 });
  (void)notification_extras(vm, self);
  RETV();
}
NB_SET(action_set_replies, "allowGeneratedReplies", "Z")
NB_SET(action_set_semantic, "semanticAction", "I")
static bool action_build(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  dvm_ref action = dvm_new_object(vm, dvm__class_by_desc(vm, "Landroid/app/Notification$Action;"));
  if (!action) return false;
  for (size_t i = 0; notification_action_fields[i].name; ++i) {
    const struct rt_field *field = &notification_action_fields[i];
    union dvm_value value = {0};
    if (!strcmp(field->name, "extras")) continue;
    if (!(dvm_get_field)(vm, self, field->name, field->type, &value) ||
        !(dvm_set_field)(vm, action, field->name, field->type, value)) return false;
  }
  union dvm_value extras = { .l = notification_extras(vm, self) }, ignored = {0};
  if (!nb_set_extras(vm, action, &extras, 1, &ignored)) return false;
  RETL(action);
}
static const struct rt_method notification_action_builder[] = {
  M("<init>", "(ILjava/lang/CharSequence;Landroid/app/PendingIntent;)V", action_init),
  M("addExtras", "(Landroid/os/Bundle;)Landroid/app/Notification$Action$Builder;", nb_set_extras),
  M("setAllowGeneratedReplies", "(Z)Landroid/app/Notification$Action$Builder;", action_set_replies),
  M("setSemanticAction", "(I)Landroid/app/Notification$Action$Builder;", action_set_semantic),
  M("build", "()Landroid/app/Notification$Action;", action_build), M_END
};
static const struct rt_method notification_action[] = {
  M("<init>", "(ILjava/lang/CharSequence;Landroid/app/PendingIntent;)V", action_init),
  M("getExtras", "()Landroid/os/Bundle;", nb_get_extras), M_END
};

static bool nb_add_action(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  const char *type = "[Landroid/app/Notification$Action;";
  union dvm_value old = {0};
  (void)dvm_get_field(vm, self, "actions", type, &old);
  uint32_t count = old.l ? dvm_array_length(vm, old.l) : 0;
  dvm_ref list = dvm_new_array(vm, 'L', type + 1, count + 1);
  if (!list) return false;
  dvm_ref *items = dvm_array_data(vm, list);
  if (count) memcpy(items, dvm_array_data(vm, old.l), count * sizeof(*items));
  items[count] = ARG(0).l;
  (void)dvm_set_field(vm, self, "actions", type, (union dvm_value){ .l = list });
  RETL(self);
}

static const struct rt_method rt_notification_builder[] = {
  M("<init>", "(Landroid/content/Context;)V", nb_init),
  M("<init>", "(Landroid/content/Context;Ljava/lang/String;)V", nb_init),
  M("setContentTitle", "(Ljava/lang/CharSequence;)Landroid/app/Notification$Builder;", nb_set_title),
  M("setContentText", "(Ljava/lang/CharSequence;)Landroid/app/Notification$Builder;", nb_set_text),
  M("setSubText", "(Ljava/lang/CharSequence;)Landroid/app/Notification$Builder;", nb_set_sub_text),
  M("setTicker", "(Ljava/lang/CharSequence;)Landroid/app/Notification$Builder;", nb_set_ticker),
  M("setWhen", "(J)Landroid/app/Notification$Builder;", nb_set_when),
  M("setShowWhen", "(Z)Landroid/app/Notification$Builder;", nb_set_show_when),
  M("setNumber", "(I)Landroid/app/Notification$Builder;", nb_set_number),
  M("setAutoCancel", "(Z)Landroid/app/Notification$Builder;", nb_set_auto_cancel),
  M("setOngoing", "(Z)Landroid/app/Notification$Builder;", nb_set_ongoing),
  M("setOnlyAlertOnce", "(Z)Landroid/app/Notification$Builder;", nb_set_only_alert_once),
  M("setGroup", "(Ljava/lang/String;)Landroid/app/Notification$Builder;", nb_set_group),
  M("setGroupSummary", "(Z)Landroid/app/Notification$Builder;", nb_set_group_summary),
  M("setSortKey", "(Ljava/lang/String;)Landroid/app/Notification$Builder;", nb_set_sort_key),
  M("setChannelId", "(Ljava/lang/String;)Landroid/app/Notification$Builder;", nb_set_channel),
  M("setCategory", "(Ljava/lang/String;)Landroid/app/Notification$Builder;", nb_set_category),
  M("setDefaults", "(I)Landroid/app/Notification$Builder;", nb_set_defaults),
  M("setPriority", "(I)Landroid/app/Notification$Builder;", nb_set_priority),
  M("setContentIntent", "(Landroid/app/PendingIntent;)Landroid/app/Notification$Builder;", nb_set_content_intent),
  M("setDeleteIntent", "(Landroid/app/PendingIntent;)Landroid/app/Notification$Builder;", nb_set_delete_intent),
  M("setStyle", "(Landroid/app/Notification$Style;)Landroid/app/Notification$Builder;", nb_set_style),
  M("setExtras", "(Landroid/os/Bundle;)Landroid/app/Notification$Builder;", nb_set_extras),
  M("addExtras", "(Landroid/os/Bundle;)Landroid/app/Notification$Builder;", nb_set_extras),
  M("getExtras", "()Landroid/os/Bundle;", nb_get_extras),
  M("setSmallIcon", "(I)Landroid/app/Notification$Builder;", nb_small_icon),
  M("setSmallIcon", "(II)Landroid/app/Notification$Builder;", nb_small_icon),
  M("setContent", "(Landroid/widget/RemoteViews;)Landroid/app/Notification$Builder;", nb_set_content),
  M("setTicker", "(Ljava/lang/CharSequence;Landroid/widget/RemoteViews;)Landroid/app/Notification$Builder;", nb_set_ticker),
  M("setContentInfo", "(Ljava/lang/CharSequence;)Landroid/app/Notification$Builder;", nb_set_info),
  M("setFullScreenIntent", "(Landroid/app/PendingIntent;Z)Landroid/app/Notification$Builder;", nb_full_screen),
  M("setUsesChronometer", "(Z)Landroid/app/Notification$Builder;", nb_set_chronometer),
  M("setLocalOnly", "(Z)Landroid/app/Notification$Builder;", nb_set_local_only),
  M("setPublicVersion", "(Landroid/app/Notification;)Landroid/app/Notification$Builder;", nb_set_public_version),
  M("setRemoteInputHistory", "([Ljava/lang/CharSequence;)Landroid/app/Notification$Builder;", nb_set_history),
  M("addAction", "(Landroid/app/Notification$Action;)Landroid/app/Notification$Builder;", nb_add_action),
  /* Presentation-only settings: nothing on this device draws a status bar. */
  M("setSound", "(Landroid/net/Uri;Landroid/media/AudioAttributes;)Landroid/app/Notification$Builder;", nb_ignore),
  M("setSound", "(Landroid/net/Uri;I)Landroid/app/Notification$Builder;", nb_ignore),
  M("setBadgeIconType", "(I)Landroid/app/Notification$Builder;", nb_ignore),
  M("setShortcutId", "(Ljava/lang/String;)Landroid/app/Notification$Builder;", nb_ignore),
  M("setGroupAlertBehavior", "(I)Landroid/app/Notification$Builder;", nb_ignore),
  M("setLargeIcon", "(Landroid/graphics/Bitmap;)Landroid/app/Notification$Builder;", nb_ignore),
  M("setLargeIcon", "(Landroid/graphics/drawable/Icon;)Landroid/app/Notification$Builder;", nb_ignore),
  M("setSettingsText", "(Ljava/lang/CharSequence;)Landroid/app/Notification$Builder;", nb_ignore),
  M("setAllowSystemGeneratedContextualActions", "(Z)Landroid/app/Notification$Builder;", nb_ignore),
  M("setBubbleMetadata", "(Landroid/app/Notification$BubbleMetadata;)Landroid/app/Notification$Builder;", nb_ignore),
  M("setColor", "(I)Landroid/app/Notification$Builder;", nb_ignore),
  M("setVisibility", "(I)Landroid/app/Notification$Builder;", nb_ignore),
  M("setSound", "(Landroid/net/Uri;)Landroid/app/Notification$Builder;", nb_ignore),
  M("setVibrate", "([J)Landroid/app/Notification$Builder;", nb_ignore),
  M("setLights", "(III)Landroid/app/Notification$Builder;", nb_ignore),
  M("setTimeoutAfter", "(J)Landroid/app/Notification$Builder;", nb_ignore),
  M("setProgress", "(IIZ)Landroid/app/Notification$Builder;", nb_ignore),
  M("build", "()Landroid/app/Notification;", nb_build),
  M_END,
};

/* BigTextStyle: only the expanded text is read back, by setStyle(). */
static bool bts_big_text(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  (void)(dvm_set_field)(vm, self, "bigText", "Ljava/lang/CharSequence;", ARG(0));
  RETL(self);
}
static const struct rt_field rt_big_text_style_fields[] = {
  { "bigText", "Ljava/lang/CharSequence;" }, F_END
};
static const struct rt_method rt_big_text_style[] = {
  M("<init>", "()V", empty_void),
  M("bigText", "(Ljava/lang/CharSequence;)Landroid/app/Notification$BigTextStyle;", bts_big_text),
  M("setBigContentTitle", "(Ljava/lang/CharSequence;)Landroid/app/Notification$BigTextStyle;", nb_ignore),
  M("setSummaryText", "(Ljava/lang/CharSequence;)Landroid/app/Notification$BigTextStyle;", nb_ignore),
  M_END,
};

/* ---- ShortcutInfo (was dvm_shortcut.h) ---- */

/* ShortcutInfo values and builder. Included by dvm_runtime.c. */
static const struct rt_field rt_shortcut_fields[] = {
  {"id","Ljava/lang/String;"}, {"package","Ljava/lang/String;"},
  {"shortLabel","Ljava/lang/CharSequence;"}, {"longLabel","Ljava/lang/CharSequence;"},
  {"disabledMessage","Ljava/lang/CharSequence;"}, {"icon","Landroid/graphics/drawable/Icon;"},
  {"activity","Landroid/content/ComponentName;"}, {"intents","[Landroid/content/Intent;"},
  {"rank","I"}, {"categories","Ljava/util/Set;"},
  {"extras","Landroid/os/PersistableBundle;"}, {"persons","[Landroid/app/Person;"},
  {"locusId","Landroid/content/LocusId;"}, {"longLived","Z"}, F_END
};

static bool shortcut_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                           int nargs,union dvm_value *out)
{
  (void)nargs;
  if (!ARG(0).l || !ARG(1).l) {
    dvm__throw(vm,"java/lang/NullPointerException","context and id are required"); return false;
  }
  const char *id=dvm_string_utf8(vm,ARG(1).l);
  if (!id || !*id) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","id cannot be empty"); return false;
  }
  union dvm_value package={0};
  if (!am_vcall(vm,ARG(0).l,"getPackageName","()Ljava/lang/String;",NULL,0,&package)) return false;
  (dvm_set_field)(vm,self,"id","Ljava/lang/String;",ARG(1));
  (dvm_set_field)(vm,self,"package","Ljava/lang/String;",package);
  RETV();
}

/* Neither callers' Intent objects nor returned arrays may mutate the value. */
static dvm_ref shortcut_intents_copy(struct dvm *vm,dvm_ref array,bool validate)
{
  if (!array) return 0;
  struct dvm_object *source=dvm__obj(vm,array);
  if (!source || source->kind!=DVM_OBJ_ARRAY) return 0;
  dvm_ref copy=dvm_new_array(vm,'L',"Landroid/content/Intent;",source->length);
  if (!copy) return 0;
  dvm_ref *items=source->data,*dest=dvm_array_data(vm,copy);
  for (uint32_t i=0;i<source->length;++i) {
    union dvm_value action={0};
    if (!items[i] || (validate && (!intent_getAction(vm,items[i],NULL,0,&action) || !action.l))) {
      dvm__throw(vm,"java/lang/NullPointerException","intent and action are required"); return 0;
    }
    dest[i]=dvm_new_object(vm,dvm_find_class(vm,"android/content/Intent"));
    if (!dest[i] || !intent_copy_into(vm,dest[i],items[i],false)) return 0;
  }
  return copy;
}

static bool shortcut_set_intents(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                                 int nargs,union dvm_value *out)
{
  (void)nargs;
  if (!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","intents"); return false;
  }
  dvm_ref source=ARG(0).l;
  if (builtin_is("setIntent")) {
    source=dvm_new_array(vm,'L',"Landroid/content/Intent;",1);
    if (!source) return false;
    ((dvm_ref *)dvm_array_data(vm,source))[0]=ARG(0).l;
  }
  dvm_ref copy=shortcut_intents_copy(vm,source,true);
  if (!copy) return false;
  (dvm_set_field)(vm,self,"intents","[Landroid/content/Intent;",(union dvm_value){.l=copy});
  RETL(self);
}

static bool shortcut_property(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                               int nargs,union dvm_value *out)
{
  (void)nargs;
  const char *name=builtin_name(vm);
  char field[64];
  snprintf(field,sizeof field,"%s",name+3);
  field[0]=(char)tolower((unsigned char)field[0]);
  const struct rt_field *f=rt_shortcut_fields;
  for (;f->name && strcmp(f->name,field);++f) {}
  if (!f->name) return false;
  if (name[0]=='g') return (dvm_get_field)(vm,self,f->name,f->type,out);
  if (!strcmp(f->type,"Ljava/lang/CharSequence;")) {
    union dvm_value length={0};
    if (!ARG(0).l || !am_vcall(vm,ARG(0).l,"length","()I",NULL,0,&length) || !length.i) {
      if (!dvm_exception(vm)) dvm__throw(vm,"java/lang/IllegalArgumentException","label cannot be empty");
      return false;
    }
  }
  if (!strcmp(field,"rank") && ARG(0).i<0) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","rank must be nonnegative"); return false;
  }
  if (!(dvm_set_field)(vm,self,f->name,f->type,ARG(0))) return false;
  RETL(self);
}

static bool shortcut_build(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                            int nargs,union dvm_value *out)
{
  (void)args; (void)nargs;
  dvm_ref value=dvm_new_object(vm,dvm_find_class(vm,"android/content/pm/ShortcutInfo"));
  if (!value) return false;
  for (const struct rt_field *f=rt_shortcut_fields;f->name;++f) {
    union dvm_value v={0};
    if (!(dvm_get_field)(vm,self,f->name,f->type,&v)) return false;
    if (!strcmp(f->name,"intents") && v.l) {
      v.l=shortcut_intents_copy(vm,v.l,false);
      if (!v.l) return false;
    } else if (!strcmp(f->name,"categories") && v.l) {
      dvm_ref copy=dvm_new_object(vm,dvm_find_class(vm,"java/util/HashSet"));
      union dvm_value ignored={0};
      if (!copy || !am_vcall(vm,copy,"<init>","(Ljava/util/Collection;)V",&v,1,&ignored)) return false;
      v.l=copy;
    } else if (!strcmp(f->name,"persons") && v.l) {
      struct dvm_object *source=dvm__obj(vm,v.l);
      dvm_ref copy=dvm_new_array(vm,'L',"Landroid/app/Person;",source->length);
      if (!copy) return false;
      memcpy(dvm_array_data(vm,copy),source->data,(size_t)source->length*sizeof(dvm_ref));
      v.l=copy;
    }
    if (!(dvm_set_field)(vm,value,f->name,f->type,v)) return false;
  }
  RETL(value);
}

static bool shortcut_get_intents(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                                  int nargs,union dvm_value *out)
{
  (void)args; (void)nargs;
  union dvm_value v={0};
  (dvm_get_field)(vm,self,"intents","[Landroid/content/Intent;",&v);
  if (!v.l) RETL(0);
  dvm_ref copy=shortcut_intents_copy(vm,v.l,false);
  if (!copy) return false;
  if (builtin_is("getIntent")) {
    struct dvm_object *array=dvm__obj(vm,copy);
    RETL(array->length ? ((dvm_ref *)array->data)[array->length-1] : 0);
  }
  RETL(copy);
}

#define SC_SET(n,s) M(n,"(" s ")Landroid/content/pm/ShortcutInfo$Builder;",shortcut_property)
static const struct rt_method rt_shortcut_builder[] = {
  M("<init>","(Landroid/content/Context;Ljava/lang/String;)V",shortcut_init),
  SC_SET("setShortLabel","Ljava/lang/CharSequence;"),SC_SET("setLongLabel","Ljava/lang/CharSequence;"),
  SC_SET("setDisabledMessage","Ljava/lang/CharSequence;"),SC_SET("setIcon","Landroid/graphics/drawable/Icon;"),
  SC_SET("setActivity","Landroid/content/ComponentName;"),SC_SET("setRank","I"),
  SC_SET("setCategories","Ljava/util/Set;"),SC_SET("setExtras","Landroid/os/PersistableBundle;"),
  SC_SET("setPersons","[Landroid/app/Person;"),SC_SET("setLocusId","Landroid/content/LocusId;"),
  SC_SET("setLongLived","Z"),
  M("setIntents","([Landroid/content/Intent;)Landroid/content/pm/ShortcutInfo$Builder;",shortcut_set_intents),
  M("setIntent","(Landroid/content/Intent;)Landroid/content/pm/ShortcutInfo$Builder;",shortcut_set_intents),
  M("build","()Landroid/content/pm/ShortcutInfo;",shortcut_build), M_END
};
#undef SC_SET
static const struct rt_method rt_shortcut_info[] = {
  M("getId","()Ljava/lang/String;",shortcut_property),M("getPackage","()Ljava/lang/String;",shortcut_property),
  M("getShortLabel","()Ljava/lang/CharSequence;",shortcut_property),M("getLongLabel","()Ljava/lang/CharSequence;",shortcut_property),
  M("getDisabledMessage","()Ljava/lang/CharSequence;",shortcut_property),M("getRank","()I",shortcut_property),
  M("getActivity","()Landroid/content/ComponentName;",shortcut_property),
  M("getCategories","()Ljava/util/Set;",shortcut_property),
  M("getExtras","()Landroid/os/PersistableBundle;",shortcut_property),
  M("getIntent","()Landroid/content/Intent;",shortcut_get_intents),
  M("getIntents","()[Landroid/content/Intent;",shortcut_get_intents), M_END
};
