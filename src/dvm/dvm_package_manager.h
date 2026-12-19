/* Copyright © 2026 Yuichiro Nakada / Project Lunaria
 * SPDX-License-Identifier: MPL-2.0 */
/* ---- PackageManager.PackageInfoFlags / PackageInstaller --------------------------------------------------------- */
static const struct rt_field rt_pm_flags_fields[] = { { "value", "J" }, F_END };
static bool x_pm_flags(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)nargs;
  if (builtin_is("getValue")) return (dvm_get_field)(vm, self, "value", "J", out);
  dvm_ref f = dvm_new_object(vm, dvm_find_class(vm, "android/content/pm/PackageManager$PackageInfoFlags"));
  if (!f) return false;
  (void)(dvm_set_field)(vm, f, "value", "J", ARG(0));
  RETL(f);
}
static const struct rt_method rt_pm_flags[] = {
  SM("of", "(J)Landroid/content/pm/PackageManager$PackageInfoFlags;", x_pm_flags), M("getValue", "()J", x_pm_flags), M_END,
};
/* PackageManager.ApplicationInfoFlags (API 33): Scandit's loader builds one
 * with of(...) in a ContentProvider.onCreate; with the class missing the
 * FindClass fails with NoClassDefFoundError and the provider (and with it
 * the app's Application.onCreate) dies before any activity runs.  Apps
 * compiled against newer stubs call of(long)/getFlags()J, older ones
 * of(int)/getFlags()I; the stored value is the same either way. */
static bool x_pm_app_flags(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)nargs;
  if (!builtin_is("of")) {
    union dvm_value v = { 0 };
    if (!(dvm_get_field)(vm, self, "value", "J", &v)) return false;
    RETJ(v.j);
  }
  dvm_ref f = dvm_new_object(vm, dvm_find_class(vm, "android/content/pm/PackageManager$ApplicationInfoFlags"));
  if (!f) return false;
  const char *sig = dvm__builtin_method()->sig;
  union dvm_value v = { .j = sig && sig[1] == 'I' ? (int64_t)ARG(0).i : ARG(0).j };
  (void)(dvm_set_field)(vm, f, "value", "J", v);
  RETL(f);
}
static const struct rt_method rt_pm_app_flags[] = {
  SM("of", "(I)Landroid/content/pm/PackageManager$ApplicationInfoFlags;", x_pm_app_flags),
  SM("of", "(J)Landroid/content/pm/PackageManager$ApplicationInfoFlags;", x_pm_app_flags),
  M("getFlags", "()I", x_pm_app_flags),
  M("getFlags", "()J", x_pm_app_flags),
  M("getValue", "()J", x_pm_app_flags),
  M_END,
};
/* android.content.pm.PackageInstaller: sessions that stage an app's files and
 * install them on commit.
 *
 * Play Store downloads an app by creating a session, streaming every APK into
 * it with openWrite(), and committing it with an IntentSender that is told
 * the outcome.  A session here is a directory under <data root>/system/sessions;
 * committing moves its files to <data root>/system/packages/<package>/ -- the
 * layout of /data/app/<package>/ -- makes the package known to this process,
 * and sends the status the way the system installer does.
 *
 * Included once, after the pending-intent code and dvm_framework_gaps.h. */

#define INSTALL_SESSIONS 16
#define INSTALL_STATUS_SUCCESS 0
#define INSTALL_STATUS_FAILURE_INVALID 4

struct install_session {
  int32_t id;                    /* 0: slot free */
  char package[256];
  char installer[256];
  char dir[PATH_MAX];
  bool committed;
};
static struct install_session g_install_sessions[INSTALL_SESSIONS];
static int32_t g_install_next_id = 1000;

static const struct rt_field rt_session_params_fields[] = {
  { "mode", "I" }, { "appPackageName", "Ljava/lang/String;" }, F_END,
};
static const struct rt_field rt_session_fields[] = { { "id", "I" }, F_END };
static const struct rt_field rt_session_info_fields[] = {
  { "sessionId", "I" }, { "appPackageName", "Ljava/lang/String;" }, { "committed", "Z" }, F_END,
};

static struct install_session *install_find(int32_t id)
{
  for (int i = 0; i < INSTALL_SESSIONS; ++i)
    if (id && g_install_sessions[i].id == id) return &g_install_sessions[i];
  return NULL;
}

static bool install_mkdirs(const char *path)
{
  char copy[PATH_MAX];
  snprintf(copy, sizeof copy, "%s", path);
  for (char *p = copy + 1; *p; ++p) {
    if (*p != '/') continue;
    *p = '\0';
    if (luna_file_mkdir(copy, 0777) && errno != EEXIST) return false;
    *p = '/';
  }
  return !luna_file_mkdir(copy, 0777) || errno == EEXIST;
}

static bool install_root_path(char *out, size_t cap, const char *kind, const char *name)
{
  const char *root = getenv("LUNARIA_DATA_ROOT");
  return root && *root && snprintf(out, cap, "%s/system/%s/%s", root, kind, name) < (int)cap;
}

/* Calls `visit` for each file name in `dir`. */
static void install_each_file(const char *dir, void (*visit)(const char *name, void *arg), void *arg)
{
  luna_directory *d = luna_directory_open(dir);
  luna_directory_entry *e;
  if (!d) return;
  while ((e = luna_directory_read(d)))
    if (e->d_name[0] != '.') visit(e->d_name, arg);
  luna_directory_close(d);
}

struct install_dirs { const char *from, *to; bool failed; char base[256]; };

static void install_move_one(const char *name, void *arg)
{
  struct install_dirs *m = arg;
  char from[PATH_MAX], to[PATH_MAX];
  snprintf(from, sizeof from, "%s/%s", m->from, name);
  snprintf(to, sizeof to, "%s/%s", m->to, name);
  const size_t n = strlen(name);
  if (n > 4 && !strcmp(name + n - 4, ".apk") && (!m->base[0] || !strcmp(name, "base.apk")))
    snprintf(m->base, sizeof m->base, "%s", name);
  if (luna_file_rename(from, to)) m->failed = true;
}

static void install_remove_one(const char *name, void *arg)
{
  char path[PATH_MAX];
  snprintf(path, sizeof path, "%s/%s", (const char *)arg, name);
  (void)luna_file_unlink(path);
}

static void install_forget(struct install_session *s)
{
  install_each_file(s->dir, install_remove_one, s->dir);
  (void)luna_file_unlinkat(LUNA_AT_FDCWD, s->dir, LUNA_AT_REMOVEDIR);
  memset(s, 0, sizeof *s);
}

static bool install_params_new(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                               union dvm_value *out)
{
  rt_set_int(vm, self, "mode", ARG(0).i);
  RETV();
}

static bool install_params_set_package(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                       int nargs, union dvm_value *out)
{
  (void)(dvm_set_field)(vm, self, "appPackageName", "Ljava/lang/String;", ARG(0));
  RETV();
}

static bool install_params_self(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                int nargs, union dvm_value *out)
{
  (void)vm; (void)args; (void)nargs;
  RETL(self);
}

static const struct rt_method rt_session_params[] = {
  M("<init>", "(I)V", install_params_new),
  M("setAppPackageName", "(Ljava/lang/String;)V", install_params_set_package),
  M("setSize", "(J)V", empty_void),
  M("setInstallLocation", "(I)V", empty_void),
  M("setAppLabel", "(Ljava/lang/CharSequence;)V", empty_void),
  M("setAppIcon", "(Landroid/graphics/Bitmap;)V", empty_void),
  M("setAllocateAggressive", "(Z)V", empty_void),
  M("setInstallAsVirtualPreload", "()V", empty_void),
  M("setInstallAsInstantApp", "(Z)V", empty_void),
  M("setInstallerPackageName", "(Ljava/lang/String;)V", empty_void),
  M("setInstallScenario", "(I)V", empty_void),
  M("setInstallReason", "(I)V", empty_void),
  M("setRollbackImpactLevel", "(I)V", empty_void),
  M("setRequestUpdateOwnership", "(Z)V", empty_void),
  M("setEnableRollback", "(ZI)V", empty_void),
  M("setDontKillApp", "(Z)V", empty_void),
  M("setMultiPackage", "()V", empty_void),
  M("setAutoInstallDependenciesEnabled", "(Z)V", empty_void),
  M("setDataLoaderParams", "(Landroid/content/pm/DataLoaderParams;)V", empty_void),
  M("setPermissionState", "(Ljava/lang/String;I)Landroid/content/pm/PackageInstaller$SessionParams;",
    install_params_self),
  M_END,
};

static dvm_ref install_new_session_object(struct dvm *vm, int32_t id)
{
  dvm_ref s = dvm_new_object(vm, dvm_find_class(vm, "android/content/pm/PackageInstaller$Session"));
  if (s) rt_set_int(vm, s, "id", id);
  return s;
}

static dvm_ref install_new_info(struct dvm *vm, const struct install_session *s)
{
  dvm_ref info = dvm_new_object(vm, dvm_find_class(vm, "android/content/pm/PackageInstaller$SessionInfo"));
  if (!info) return 0;
  rt_set_int(vm, info, "sessionId", s->id);
  rt_set_int(vm, info, "committed", s->committed);
  (void)(dvm_set_field)(vm, info, "appPackageName", "Ljava/lang/String;",
                        (union dvm_value) { .l = s->package[0] ? dvm_new_string(vm, s->package) : 0 });
  return info;
}

static bool installer_create_session(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                     int nargs, union dvm_value *out)
{
  (void)self; (void)nargs;
  struct install_session *s = install_find(0);
  for (int i = 0; i < INSTALL_SESSIONS && !s; ++i)
    if (!g_install_sessions[i].id) s = &g_install_sessions[i];
  union dvm_value pkg = { 0 };
  if (ARG(0).l) (void)(dvm_get_field)(vm, ARG(0).l, "appPackageName", "Ljava/lang/String;", &pkg);
  const char *name = pkg.l ? dvm_string_utf8(vm, pkg.l) : NULL;
  if (!s) {
    dvm__throw(vm, "java/lang/IllegalStateException", "Too many active sessions");
    return false;
  }
  memset(s, 0, sizeof *s);
  const char *caller = getenv("ANDROID_PACKAGE_NAME");
  if (caller) snprintf(s->installer, sizeof s->installer, "%s", caller);
  s->id = g_install_next_id++;
  snprintf(s->package, sizeof s->package, "%s", name ? name : "");
  char id[16];
  snprintf(id, sizeof id, "%d", s->id);
  if (!install_root_path(s->dir, sizeof s->dir, "sessions", id) || !install_mkdirs(s->dir)) {
    memset(s, 0, sizeof *s);
    dvm__throw(vm, "java/io/IOException", "cannot create the session directory");
    return false;
  }
  RETI(s->id);
}

static bool installer_open_session(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                   int nargs, union dvm_value *out)
{
  (void)self; (void)nargs;
  if (!install_find(ARG(0).i)) {
    dvm__throw(vm, "java/lang/SecurityException", "Session %d does not exist", ARG(0).i);
    return false;
  }
  RETL(install_new_session_object(vm, ARG(0).i));
}

static bool installer_abandon_session(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                      int nargs, union dvm_value *out)
{
  struct install_session *s = install_find(ARG(0).i);
  (void)self; (void)vm;
  if (s) install_forget(s);
  RETV();
}

static bool installer_session_info(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                   int nargs, union dvm_value *out)
{
  (void)self; (void)nargs;
  struct install_session *s = install_find(ARG(0).i);
  RETL(s ? install_new_info(vm, s) : 0);
}

static bool installer_session_list(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                   int nargs, union dvm_value *out)
{
  (void)self; (void)args; (void)nargs;
  dvm_ref list = coll_new_list(vm, "Ljava/util/ArrayList;");
  if (!list) return false;
  for (int i = 0; i < INSTALL_SESSIONS; ++i) {
    if (!g_install_sessions[i].id || g_install_sessions[i].committed) continue;
    union dvm_value item = { .l = install_new_info(vm, &g_install_sessions[i]) }, ignored;
    if (!item.l || !list_add(vm, list, &item, 1, &ignored)) return false;
  }
  RETL(list);
}

static bool installer_empty_list(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                 int nargs, union dvm_value *out)
{
  (void)self; (void)args; (void)nargs;
  RETL(coll_new_list(vm, "Ljava/util/ArrayList;"));
}

static bool installer_new(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                          union dvm_value *out)
{
  (void)self; (void)args; (void)nargs;
  RETL(dvm_new_object(vm, dvm_find_class(vm, "android/content/pm/PackageInstaller")));
}

/* PackageManager.getApplicationIcon(package): an installed package has an icon, and an unknown one is a
 * NameNotFoundException.  Another package's resources are not loaded in this process, so the icon is
 * the empty drawable the platform answers with for a package that declares none. */
static bool pm_application_icon(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  const char *name = args[0].l ? dvm_string_utf8(vm, args[0].l) : NULL;
  const char *running = getenv("ANDROID_PACKAGE_NAME");
  struct lunaria_android_package record;
  if (!name || !((running && !strcmp(name, running)) || lunaria_android_package_find(name, &record))) {
    dvm__throw(vm, "android/content/pm/PackageManager$NameNotFoundException", "%s", name ? name : "null");
    return false;
  }
  RETL(dx_new(vm, "Landroid/graphics/drawable/ColorDrawable;"));
}

static const struct rt_method rt_gap_pm_installer[] = {
  M("getApplicationIcon", "(Ljava/lang/String;)Landroid/graphics/drawable/Drawable;", pm_application_icon),
  M("getPackageInstaller", "()Landroid/content/pm/PackageInstaller;", installer_new), M_END,
};

static const struct rt_method rt_package_installer[] = {
  M("createSession", "(Landroid/content/pm/PackageInstaller$SessionParams;)I", installer_create_session),
  M("openSession", "(I)Landroid/content/pm/PackageInstaller$Session;", installer_open_session),
  M("abandonSession", "(I)V", installer_abandon_session),
  M("getSessionInfo", "(I)Landroid/content/pm/PackageInstaller$SessionInfo;", installer_session_info),
  M("getAllSessions", "()Ljava/util/List;", installer_session_list),
  M("getMySessions", "()Ljava/util/List;", installer_session_list),
  M("getStagedSessions", "()Ljava/util/List;", installer_empty_list),
  M("registerSessionCallback", "(Landroid/content/pm/PackageInstaller$SessionCallback;)V", empty_void),
  M("registerSessionCallback", "(Landroid/content/pm/PackageInstaller$SessionCallback;Landroid/os/Handler;)V", empty_void),
  M("unregisterSessionCallback", "(Landroid/content/pm/PackageInstaller$SessionCallback;)V", empty_void),
  M_END,
};

static bool install_info_get(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                             union dvm_value *out)
{
  (void)args; (void)nargs;
  if (builtin_is("getSessionId")) RETI(rt_get_int(vm, self, "sessionId"));
  if (builtin_is("isCommitted")) RETI(rt_get_int(vm, self, "committed"));
  union dvm_value name = { 0 };
  (void)(dvm_get_field)(vm, self, "appPackageName", "Ljava/lang/String;", &name);
  RETL(name.l);
}

static const struct rt_method rt_session_info[] = {
  M("getSessionId", "()I", install_info_get),
  M("getAppPackageName", "()Ljava/lang/String;", install_info_get),
  M("isCommitted", "()Z", install_info_get),
  M("isStaged", "()Z", ret_zero),
  M("isMultiPackage", "()Z", ret_zero),
  M_END,
};

static struct install_session *install_of(struct dvm *vm, dvm_ref session)
{
  struct install_session *s = install_find(rt_get_int(vm, session, "id"));
  if (!s) dvm__throw(vm, "java/lang/SecurityException", "Session does not exist");
  return s;
}

/* openWrite(name, offsetBytes, lengthBytes): a FileOutputStream on the staged file.  A
 * stream cannot seek, so writing resumes only from the start. */
static bool session_open_write(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                               union dvm_value *out)
{
  (void)nargs;
  struct install_session *s = install_of(vm, self);
  const char *name = ARG(0).l ? dvm_string_utf8(vm, ARG(0).l) : NULL;
  if (!s) return false;
  if (!name || !*name || strpbrk(name, "/\\\r\n") || name[0] == '.') {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "Invalid name: %s", name ? name : "null");
    return false;
  }
  if (s->committed) {
    dvm__throw(vm, "java/lang/SecurityException", "Session %d is not open", s->id);
    return false;
  }
  if (ARG(1).j) {
    dvm__throw(vm, "java/io/IOException", "writing at offset %lld is not supported", (long long)ARG(1).j);
    return false;
  }
  char path[PATH_MAX];
  const int length = snprintf(path, sizeof path, "%s/%s", s->dir, name);
  if (length < 0 || (size_t)length >= sizeof path) {
    dvm__throw(vm, "java/io/IOException", "Session file path is too long");
    return false;
  }
  struct dvm_class *fc = dvm__class_by_desc(vm, "Ljava/io/FileOutputStream;");
  struct dvm_method *ctor = fc ? dvm_find_method(vm, fc, "<init>", "(Ljava/lang/String;)V") : NULL;
  dvm_ref stream = fc ? dvm_new_object(vm, fc) : 0;
  union dvm_value path_arg = { .l = dvm_new_string(vm, path) }, ignored;
  if (!stream || !ctor || !dvm_call(vm, ctor, stream, &path_arg, 1, &ignored)) return false;
  RETL(stream);
}

static bool session_fsync(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                          union dvm_value *out)
{
  (void)self; (void)nargs;
  union dvm_value ignored;
  if (ARG(0).l && !am_vcall(vm, ARG(0).l, "flush", "()V", NULL, 0, &ignored)) return false;
  RETV();
}

static void install_name_count(const char *name, void *arg)
{
  (void)name;
  ++*(uint32_t *)arg;
}

struct install_names { struct dvm *vm; dvm_ref *data; uint32_t at; };
static void install_name_store(const char *name, void *arg)
{
  struct install_names *n = arg;
  n->data[n->at++] = dvm_new_string(n->vm, name);
}

static bool session_get_names(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                              union dvm_value *out)
{
  (void)args; (void)nargs;
  struct install_session *s = install_of(vm, self);
  if (!s) return false;
  uint32_t count = 0;
  install_each_file(s->dir, install_name_count, &count);
  dvm_ref array = dvm_new_array(vm, 'L', "Ljava/lang/String;", count);
  if (!array) return false;
  struct install_names names = { vm, dvm_array_data(vm, array), 0 };
  if (count) install_each_file(s->dir, install_name_store, &names);
  RETL(array);
}

/* Tells the commit's IntentSender how it went, with the extras the installer sends. */
static bool install_report(struct dvm *vm, const struct install_session *s, dvm_ref sender,
                           int status, const char *message)
{
  if (!sender) return true;
  dvm_ref token = pending_field(vm, pending_field(vm, sender, "pending", "Landroid/app/PendingIntent;"),
                                "token", "Landroid/app/PendingIntent;");
  dvm_ref fill = dvm_new_object(vm, dvm_find_class(vm, "android/content/Intent"));
  if (!token || !fill) return true;
  dvm_pin(vm, fill);
  union dvm_value ignored;
  struct { const char *key; const char *text; int number; } extras[] = {
    { "android.content.pm.extra.STATUS", NULL, status },
    { "android.content.pm.extra.SESSION_ID", NULL, s->id },
    { "android.content.pm.extra.STATUS_MESSAGE", message, 0 },
    { "android.content.pm.extra.PACKAGE_NAME", s->package, 0 },
  };
  for (size_t i = 0; i < sizeof extras / sizeof extras[0]; ++i) {
    if (!extras[i].text) {
      intent_put_int(vm, fill, extras[i].key, extras[i].number);
      continue;
    }
    union dvm_value kv[2] = { { .l = dvm_new_string(vm, extras[i].key) },
                              { .l = dvm_new_string(vm, extras[i].text) } };
    (void)map_put(vm, fill, kv, 2, &ignored);
  }
  const bool ok = pending_send_filled(vm, token, 0, fill);
  dvm_unpin(vm, fill);
  return ok;
}

/* commit(IntentSender): installs what was staged, then reports. */
static bool session_commit(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                           union dvm_value *out)
{
  (void)nargs;
  struct install_session *s = install_of(vm, self);
  if (!s) return false;
  if (s->committed) {
    dvm__throw(vm, "java/lang/SecurityException", "Session %d is not open", s->id);
    return false;
  }
  s->committed = true;
  struct install_dirs move = { .from = s->dir };
  char target[PATH_MAX];
  int status = INSTALL_STATUS_FAILURE_INVALID;
  const char *message = "INSTALL_FAILED_INVALID_APK: no APK was staged";
  if (s->package[0] && s->package[0] != '.' && !strpbrk(s->package, "/\\") &&
      install_root_path(target, sizeof target, "packages", s->package) &&
      install_mkdirs(target)) {
    move.to = target;
    install_each_file(s->dir, install_move_one, &move);
    if (!move.failed && move.base[0]) {
      char apk[PATH_MAX];
      const int length = snprintf(apk, sizeof apk, "%s/%s", target, move.base);
      if (length >= 0 && (size_t)length < sizeof apk) {
        char source[PATH_MAX];
        message = "INSTALL_FAILED_INVALID_APK: cannot register package";
        if ((size_t)snprintf(source, sizeof source, "%s/.install-source", target) < sizeof source &&
            lunaria_android_package_install(s->package, 10000 + dvm_fnv1a(s->package) % 9000, apk) >= 0) {
          FILE *f = luna_file_fopen(source, "wb");
          if (f) {
            bool written = fprintf(f, "%s\n%s\n", s->installer, move.base) > 0;
            if (!fclose(f) && written) {
              status = INSTALL_STATUS_SUCCESS;
              message = "INSTALL_SUCCEEDED";
            } else (void)luna_file_unlink(source);
          }
        }
      } else message = "INSTALL_FAILED_INVALID_APK: APK path is too long";
    }
  }
  fprintf(stderr, "[installer] session %d: %s -> %s\n", s->id, s->package, message);
  const struct install_session done = *s;
  install_forget(s);
  return install_report(vm, &done, ARG(0).l, status, message);
}

static bool session_abandon(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                            union dvm_value *out)
{
  (void)args; (void)nargs;
  struct install_session *s = install_find(rt_get_int(vm, self, "id"));
  if (s) install_forget(s);
  RETV();
}

static const struct rt_method rt_session[] = {
  M("openWrite", "(Ljava/lang/String;JJ)Ljava/io/OutputStream;", session_open_write),
  M("fsync", "(Ljava/io/OutputStream;)V", session_fsync),
  M("getNames", "()[Ljava/lang/String;", session_get_names),
  M("commit", "(Landroid/content/IntentSender;)V", session_commit),
  M("abandon", "()V", session_abandon),
  M("close", "()V", empty_void),
  M("setStagingProgress", "(F)V", empty_void),
  M("addChildSessionId", "(I)V", empty_void),
  M("removeSplit", "(Ljava/lang/String;)V", empty_void),
  M("isMultiPackage", "()Z", ret_zero),
  M_END,
};
