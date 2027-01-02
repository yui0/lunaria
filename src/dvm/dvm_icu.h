/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/* android.icu.text.DateFormat and NumberingSystem */

static void icu_date_locale_name(struct dvm *vm, dvm_ref locale, char name[256])
{
  const char *language = loc_field_utf8(vm, locale, "language");
  const char *script = loc_field_utf8(vm, locale, "script");
  const char *country = loc_field_utf8(vm, locale, "country");
  const char *variant = loc_field_utf8(vm, locale, "variant");
  snprintf(name, 256, "%s%s%s%s%s%s%s", *language ? language : *country ? "und" : "root",
           *script ? "_" : "", script, *country ? "_" : "", country,
           *variant ? "_" : "", variant);
}

static const struct icu_date_locale *icu_date_lookup(const char *name)
{
  size_t lo = 0, hi = sizeof icu_date_locales / sizeof *icu_date_locales;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    const int cmp = strcmp(name, icu_date_locales[mid].name);
    if (!cmp) return &icu_date_locales[mid];
    if (cmp < 0) hi = mid;
    else lo = mid + 1;
  }
  return NULL;
}

static bool icu_date_parent(char name[256], const struct icu_date_locale *locale)
{
  if (!strcmp(name, "root")) return false;
  if (locale && locale->parent) {
    snprintf(name, 256, "%s", locale->parent);
  } else {
    char *sep = strrchr(name, '_');
    if (sep) *sep = 0;
    else strcpy(name, "root");
  }
  return true;
}

static const char *icu_numbering_default(const char *locale)
{
  char name[256];
  snprintf(name, sizeof name, "%s", locale);
  do {
    const struct icu_date_locale *entry = icu_date_lookup(name);
    if (entry && entry->numbering) return entry->numbering;
    if (!icu_date_parent(name, entry)) return "latn";
  } while (true);
}

static const char *icu_numbering_name(struct dvm *vm, dvm_ref locale, const char *name)
{
  union dvm_value tag = {0};
  if (locale && ulocale_read_tag(vm, locale, NULL, 0, &tag)) {
    const char *language_tag = dvm_string_utf8(vm, tag.l);
    const char *keyword = language_tag ? strstr(language_tag, "-u-") : NULL;
    while (keyword) {
      const char *part = keyword + 3;
      const size_t length = strcspn(part, "-");
      if (length <= 1) break;
      if (length == 2 && !strncmp(part, "nu", 2) && part[length] == '-') {
        const char *value = part + length + 1;
        const size_t size = strcspn(value, "-");
        for (size_t i = 0; i < sizeof icu_numbering_systems / sizeof *icu_numbering_systems; ++i)
          if (strlen(icu_numbering_systems[i].name) == size && !memcmp(value, icu_numbering_systems[i].name, size))
            return icu_numbering_systems[i].name;
        break;
      }
      if (!part[length]) break;
      keyword = part + length - 2;
    }
  }
  return icu_numbering_default(name);
}

static bool icu_numbering_instance(struct dvm *vm, dvm_ref self,
                                   const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  const char *name;
  if (builtin_is("getInstanceByName")) {
    name = dvm_string_utf8(vm, args[0].l);
    if (!name) RETL(0);
  } else {
    union dvm_value locale = {0};
    if (!cal_java_locale(vm, args[0].l, &locale)) return false;
    char buffer[256];
    icu_date_locale_name(vm, locale.l, buffer);
    name = icu_numbering_name(vm, args[0].l, buffer);
  }
  for (size_t i = 0; i < sizeof icu_numbering_systems / sizeof *icu_numbering_systems; ++i) {
    if (strcmp(name, icu_numbering_systems[i].name)) continue;
    dvm_ref instance = dvm_new_object(vm, dvm__builtin_method(vm)->cls);
    if (!instance) return false;
    const dvm_ref value = dvm_new_string(vm, icu_numbering_systems[i].name);
    if (!value || !(dvm_set_field)(vm, instance, "name", "Ljava/lang/String;", (union dvm_value){.l=value}))
      return false;
    RETL(instance);
  }
  RETL(0);
}

static bool icu_numbering_get_name(struct dvm *vm, dvm_ref self,
                                   const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  return (dvm_get_field)(vm, self, "name", "Ljava/lang/String;", out);
}

static const struct rt_field rt_icu_numbering_fields[] = {{"name", "Ljava/lang/String;"}, F_END};
static const struct rt_method rt_icu_numbering[] = {
  SM("getInstance", "(Landroid/icu/util/ULocale;)Landroid/icu/text/NumberingSystem;", icu_numbering_instance),
  SM("getInstanceByName", "(Ljava/lang/String;)Landroid/icu/text/NumberingSystem;", icu_numbering_instance),
  M("getName", "()Ljava/lang/String;", icu_numbering_get_name), M_END
};

/* A skeleton omits the locale's punctuation and field ordering. */
static unsigned icu_skeleton_field(unsigned c)
{
  switch (c) {
  case 'L': return 'M';
  case 'c': case 'e': return 'E';
  case 'k': return 'H';
  case 'K': return 'h';
  case 'b': case 'B': return 'a';
  case 'O': case 'v': case 'V': case 'X': case 'x': case 'Z': return 'z';
  default: return c;
  }
}

static bool icu_skeleton_time(unsigned c)
{
  return c && strchr("abBhHKkjJCmsSAzZOvVXx", (int)c);
}

static void icu_skeleton_widths(const char *skeleton, unsigned widths[128])
{
  for (const unsigned char *p = (const unsigned char *)skeleton; *p && *p < 128; ++p)
    ++widths[icu_skeleton_field(*p)];
}

static const char *icu_date_best(const char *locale, const char *skeleton, const char **match)
{
  unsigned wanted[128] = {0};
  icu_skeleton_widths(skeleton, wanted);
  unsigned best = UINT_MAX;
  const char *pattern = NULL;
  char name[256];
  snprintf(name, sizeof name, "%s", locale);
  do {
    const struct icu_date_locale *entry = icu_date_lookup(name);
    for (unsigned i = 0; entry && i < entry->count; ++i) {
      const char *id = icu_date_patterns[entry->start + i].skeleton;
      unsigned have[128] = {0}, score = 0;
      icu_skeleton_widths(id, have);
      for (unsigned c = 'A'; c <= 'z'; ++c) {
        if (!wanted[c] != !have[c]) score += 100;
        else if (wanted[c] != have[c]) score += wanted[c] > have[c] ? wanted[c] - have[c] : have[c] - wanted[c];
      }
      if (score >= best || score >= 100) continue;
      pattern = icu_date_patterns[entry->start + i].pattern;
      *match = id;
      best = score;
      if (!best) return pattern;
    }
    if (!icu_date_parent(name, entry)) break;
  } while (true);
  return pattern;
}

static bool icu_date_render_pattern(const char *locale, const char *skeleton, struct rt_bytes *out)
{
  const char *matched = NULL;
  const char *pattern = icu_date_best(locale, skeleton, &matched);
  if (!pattern) {
    /* Resolve smaller groups when CLDR lacks a combined skeleton. */
    const size_t length = strlen(skeleton);
    size_t split = 1;
    while (split < length && skeleton[split] == skeleton[0]) ++split;
    if (split == length) return bytes_append(out, skeleton, length);
    char first[128];
    memcpy(first, skeleton, split);
    first[split] = 0;
    return icu_date_render_pattern(locale, first, out) && bytes_append(out, " ", 1) &&
      icu_date_render_pattern(locale, skeleton + split, out);
  }
  unsigned wanted[128] = {0}, have[128] = {0};
  icu_skeleton_widths(skeleton, wanted);
  icu_skeleton_widths(matched, have);
  const bool hour_zero_to_eleven = strchr(skeleton, 'K') != NULL;
  const bool hour_one_to_twenty_four = strchr(skeleton, 'k') != NULL;
  bool quoted = false;
  for (const unsigned char *p = (const unsigned char *)pattern; *p;) {
    const unsigned c = *p;
    const unsigned field = icu_skeleton_field(c);
    if (c == '\'') quoted = !quoted;
    if (quoted || c >= 128 || !wanted[field]) {
      if (!bytes_append(out, p++, 1)) return false;
      continue;
    }
    const unsigned char *end = p + 1;
    while (*end == c) ++end;
    const unsigned char letter = field == 'h' && hour_zero_to_eleven ? 'K' :
      field == 'H' && hour_one_to_twenty_four ? 'k' :
      field == 'h' || field == 'H' ? (unsigned char)field : (unsigned char)c;
    /* A locale may use numeric months followed by a month marker even for MMM. */
    const unsigned width = wanted[field] == have[field] || (c == 'M' && end - p < 3 && have[field] >= 3) ?
      (unsigned)(end - p) : wanted[field];
    for (unsigned i = 0; i < width; ++i)
      if (!bytes_append(out, &letter, 1)) return false;
    p = end;
  }
  return true;
}

static dvm_ref icu_date_pattern(struct dvm *vm, const char *locale, const char *skeleton)
{
  char date[128], time[128], locale_copy[256];
  snprintf(locale_copy, sizeof locale_copy, "%s", locale);
  const char *short_time = date_time_pattern(locale_copy, -1, 3);
  const char *hour = short_time ? strpbrk(short_time, "hHKk") : NULL;
  const unsigned fallback_hour = hour ? (unsigned char)*hour : 'H';
  size_t d = 0, t = 0;
  bool quoted = false;
  for (const unsigned char *p = (const unsigned char *)skeleton; *p; ++p) {
    unsigned c = *p;
    if (c == '\'') {
      quoted = !quoted;
      continue;
    }
    /* DateTimePatternGenerator also accepts a pattern and extracts its fields. */
    if (quoted || ((c < 'A' || c > 'Z') && (c < 'a' || c > 'z'))) continue;
    if (c == 'j' || c == 'J' || c == 'C') c = fallback_hour;
    if (icu_skeleton_time(c)) {
      if (t == sizeof time - 1) return 0;
      time[t++] = (char)c;
    } else {
      if (d == sizeof date - 1) return 0;
      date[d++] = (char)c;
    }
  }
  if (quoted) {
    dvm__throw(vm, "java/lang/IllegalArgumentException", "Unterminated date pattern quote");
    return 0;
  }
  date[d] = time[t] = 0;
  struct rt_bytes output = {0}, day = {0}, clock = {0};
  bool ok = true;
  if (d && t) {
    const char *glue = NULL;
    snprintf(locale_copy, sizeof locale_copy, "%s", locale);
    do {
      const struct icu_date_locale *entry = icu_date_lookup(locale_copy);
      if (entry) glue = entry->glue;
      if (glue || !icu_date_parent(locale_copy, entry)) break;
    } while (true);
    ok = icu_date_render_pattern(locale, date, &day) && icu_date_render_pattern(locale, time, &clock);
    for (const char *p = glue ? glue : "{1} {0}"; ok && *p; ++p) {
      if (!strncmp(p, "{0}", 3) || !strncmp(p, "{1}", 3)) {
        const struct rt_bytes *part = p[1] == '0' ? &clock : &day;
        ok = bytes_append(&output, part->p, part->len);
        p += 2;
      } else ok = bytes_append(&output, p, 1);
    }
  } else if (d || t) {
    ok = icu_date_render_pattern(locale, d ? date : time, &output);
  }
  dvm_ref result = ok ? dvm_new_string_n(vm, output.p ? (const char *)output.p : "", output.len) : 0;
  free(clock.p);
  free(day.p);
  free(output.p);
  return result;
}

static bool icu_date_factory(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  (void)self;
  const bool java_locale = builtin_is("getInstanceForSkeleton");
  const bool skeleton = java_locale || builtin_is("getPatternInstance");
  const bool time_only = builtin_is("getTimeInstance");
  const bool date_time = builtin_is("getDateTimeInstance");
  const dvm_ref ulocale = args[nargs - 1].l;
  union dvm_value locale = {0};
  if (java_locale) {
    if (!ulocale) {
      dvm__throw(vm, "java/lang/NullPointerException", "locale");
      return false;
    }
    locale.l = ulocale;
  } else if (!cal_java_locale(vm, ulocale, &locale)) return false;
  char name[256], lookup[256];
  icu_date_locale_name(vm, locale.l, name);
  snprintf(lookup, sizeof lookup, "%s", name);
  dvm_ref pattern = 0;
  if (skeleton) {
    const char *input = dvm_string_utf8(vm, args[nargs - 2].l);
    if (!input) {
      dvm__throw(vm, "java/lang/NullPointerException", "skeleton");
      return false;
    }
    pattern = icu_date_pattern(vm, name, input);
  } else {
    const int date = time_only ? -1 : args[0].i;
    const int time = date_time ? args[1].i : args[0].i;
    if (args[0].i < 0 || args[0].i > 3 || time < 0 || time > 3) {
      dvm__throw(vm, "java/lang/IllegalArgumentException", "Invalid date/time style");
      return false;
    }
    const char *text = time_only || date_time ? date_time_pattern(lookup, date, time) :
      date_pattern_rows[dfs_locale(lookup).patterns].styles[date];
    if (text) pattern = dvm_new_string(vm, text);
  }
  if (!pattern) {
    if (!dvm_exception(vm)) dvm__throw(vm, "java/lang/IllegalArgumentException", "Invalid date/time pattern");
    return false;
  }
  dvm_ref calendar = skeleton && nargs == 3 ? args[0].l : 0;
  if (!calendar) calendar = cal_for_locale(vm, 0, locale.l, true);
  if (!calendar) return false;
  dvm_ref formatter = dvm_new_object(vm, dvm_find_class(vm, "android/icu/text/SimpleDateFormat"));
  if (!formatter) return false;
  const char *numbering = icu_numbering_name(vm, ulocale, name);
  unsigned zero = 0;
  for (size_t i = 0; i < sizeof icu_numbering_systems / sizeof *icu_numbering_systems; ++i)
    if (!strcmp(numbering, icu_numbering_systems[i].name)) { zero = icu_numbering_systems[i].zero; break; }
  if (!(dvm_set_field)(vm, formatter, "pattern", "Ljava/lang/String;", (union dvm_value){.l=pattern}) ||
      !(dvm_set_field)(vm, formatter, "calendar", "Landroid/icu/util/Calendar;", (union dvm_value){.l=calendar}) ||
      !(dvm_set_field)(vm, formatter, "locale", "Ljava/util/Locale;", locale) ||
      !(dvm_set_field)(vm, formatter, "zero", "I", (union dvm_value){.u=zero})) return false;
  RETL(formatter);
}

#define DISPLAY_CONTEXT(name) {#name, "Landroid/icu/text/DisplayContext;"},
static const struct rt_field rt_icu_display_context_sfields[] = {
  DISPLAY_CONTEXT(STANDARD_NAMES) DISPLAY_CONTEXT(DIALECT_NAMES)
  DISPLAY_CONTEXT(CAPITALIZATION_NONE) DISPLAY_CONTEXT(CAPITALIZATION_FOR_MIDDLE_OF_SENTENCE)
  DISPLAY_CONTEXT(CAPITALIZATION_FOR_BEGINNING_OF_SENTENCE)
  DISPLAY_CONTEXT(CAPITALIZATION_FOR_UI_LIST_OR_MENU) DISPLAY_CONTEXT(CAPITALIZATION_FOR_STANDALONE)
  DISPLAY_CONTEXT(LENGTH_FULL) DISPLAY_CONTEXT(LENGTH_SHORT)
  DISPLAY_CONTEXT(SUBSTITUTE) DISPLAY_CONTEXT(NO_SUBSTITUTE)
  F_END
};
#undef DISPLAY_CONTEXT
static const struct rt_field rt_icu_display_context_type_sfields[] = {
  {"DIALECT_HANDLING","Landroid/icu/text/DisplayContext$Type;"},
  {"CAPITALIZATION","Landroid/icu/text/DisplayContext$Type;"},
  {"DISPLAY_LENGTH","Landroid/icu/text/DisplayContext$Type;"},
  {"SUBSTITUTE_HANDLING","Landroid/icu/text/DisplayContext$Type;"},
  F_END
};

static bool icu_display_context_property(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                          int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  int ordinal = jt_enum_ordinal(vm, self);
  int group = ordinal < 2 ? 0 : ordinal < 7 ? 1 : ordinal < 9 ? 2 : 3;
  static const int starts[] = {0, 2, 7, 9};
  if (builtin_is("value")) RETI(ordinal - starts[group]);
  struct dvm_class *c = dvm__class_by_desc(vm, "Landroid/icu/text/DisplayContext$Type;");
  RETL(c && c->sslots ? c->sslots[group].l : 0);
}

static const struct rt_method rt_icu_display_context[] = {
  SM("values","()[Landroid/icu/text/DisplayContext;",builtin_enum_values),
  SM("valueOf","(Ljava/lang/String;)Landroid/icu/text/DisplayContext;",builtin_enum_values),
  M("type","()Landroid/icu/text/DisplayContext$Type;",icu_display_context_property),
  M("value","()I",icu_display_context_property),
  M_END
};
BUILTIN_ENUM_TABLE(rt_icu_display_context_type, "Landroid/icu/text/DisplayContext$Type;")

static bool icu_date_setContext(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                int nargs, union dvm_value *out)
{
  (void)nargs;
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "context");
    return false;
  }
  int index = jt_enum_ordinal(vm, ARG(0).l) - 2;
  if (index >= DATE_CAP_NONE && index <= DATE_CAP_STANDALONE)
    (void)(dvm_set_field)(vm, self, "capitalization", "I", (union dvm_value){.i=index});
  RETV();
}

static bool icu_date_getContext(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                int nargs, union dvm_value *out)
{
  (void)nargs;
  int context = DATE_CAP_NONE;
  if (ARG(0).l && jt_enum_ordinal(vm, ARG(0).l) == 1) {
    union dvm_value v = {0};
    (void)(dvm_get_field)(vm, self, "capitalization", "I", &v);
    context = v.i;
  }
  struct dvm_class *c = dvm__class_by_desc(vm, "Landroid/icu/text/DisplayContext;");
  RETL(c && c->sslots ? c->sslots[context + 2].l : 0);
}

static const struct rt_field rt_icu_date_fields[] = {
  {"pattern", "Ljava/lang/String;"}, {"calendar", "Landroid/icu/util/Calendar;"},
  {"locale", "Ljava/util/Locale;"}, {"zero", "I"}, {"capitalization", "I"}, F_END
};
static const struct rt_method rt_icu_date_format[] = {
  SM("getDateInstance", "(ILandroid/icu/util/ULocale;)Landroid/icu/text/DateFormat;", icu_date_factory),
  SM("getTimeInstance", "(ILandroid/icu/util/ULocale;)Landroid/icu/text/DateFormat;", icu_date_factory),
  SM("getDateTimeInstance", "(IILandroid/icu/util/ULocale;)Landroid/icu/text/DateFormat;", icu_date_factory),
  SM("getPatternInstance", "(Ljava/lang/String;Landroid/icu/util/ULocale;)Landroid/icu/text/DateFormat;", icu_date_factory),
  SM("getInstanceForSkeleton", "(Ljava/lang/String;Ljava/util/Locale;)Landroid/icu/text/DateFormat;", icu_date_factory),
  M("setContext", "(Landroid/icu/text/DisplayContext;)V", icu_date_setContext),
  M("getContext", "(Landroid/icu/text/DisplayContext$Type;)Landroid/icu/text/DisplayContext;", icu_date_getContext),
  SM("getPatternInstance", "(Landroid/icu/util/Calendar;Ljava/lang/String;Landroid/icu/util/ULocale;)Landroid/icu/text/DateFormat;", icu_date_factory),
  M("getCalendar", "()Landroid/icu/util/Calendar;", sdf_calendar),
  M("setTimeZone", "(Landroid/icu/util/TimeZone;)V", sdf_setTimeZone),
  M("format", "(Ljava/util/Date;)Ljava/lang/String;", sdf_format), M_END
};
static const struct rt_method rt_icu_simple_date_format[] = {
  M("toPattern", "()Ljava/lang/String;", sdf_toPattern),
  M("toLocalizedPattern", "()Ljava/lang/String;", sdf_toPattern), M_END
};

/* android.icu.number: the NumberFormatter fluent API.  Formatters are immutable, so every
 * configuring call returns a copy.  Supported: unit (byte to terabyte, second to day, percent),
 * unit width, precision (fraction digits), rounding mode, compact notation and the en and ja
 * unit names; any other locale formats like en.  Grouping is by thousands with ',' and the
 * decimal point is '.'. */

enum { NF_NARROW, NF_SHORT, NF_FULL_NAME, NF_ISO_CODE, NF_HIDDEN };
enum { NF_SIMPLE, NF_COMPACT_SHORT, NF_COMPACT_LONG };
/* java.math.RoundingMode ordinals. */
enum { NF_UP, NF_DOWN, NF_CEILING, NF_FLOOR, NF_HALF_UP, NF_HALF_DOWN, NF_HALF_EVEN };

static const struct rt_field rt_nf_fields[]= {
  {"unit","Ljava/lang/String;"},{"width","I"},{"minFrac","I"},{"maxFrac","I"},{"rounding","I"},
  {"notation","I"},{"locale","Ljava/util/Locale;"},F_END
};
static const struct rt_field rt_nf_precision_fields[]= {{"minFrac","I"},{"maxFrac","I"},F_END};
static const struct rt_field rt_nf_notation_fields[]= {{"kind","I"},F_END};
static const struct rt_field rt_nf_unit_fields[]= {{"id","Ljava/lang/String;"},F_END};
static const struct rt_field rt_nf_formatted_fields[]= {{"text","Ljava/lang/String;"},F_END};
static const struct rt_field rt_nf_width_fields[]= {
  {"NARROW","Landroid/icu/number/NumberFormatter$UnitWidth;"},{"SHORT","Landroid/icu/number/NumberFormatter$UnitWidth;"},
  {"FULL_NAME","Landroid/icu/number/NumberFormatter$UnitWidth;"},{"ISO_CODE","Landroid/icu/number/NumberFormatter$UnitWidth;"},
  {"HIDDEN","Landroid/icu/number/NumberFormatter$UnitWidth;"},F_END
};
static const struct rt_field rt_nf_unit_sfields[]= {
  {"BYTE","Landroid/icu/util/MeasureUnit;"},{"KILOBYTE","Landroid/icu/util/MeasureUnit;"},
  {"MEGABYTE","Landroid/icu/util/MeasureUnit;"},{"GIGABYTE","Landroid/icu/util/MeasureUnit;"},
  {"TERABYTE","Landroid/icu/util/MeasureUnit;"},{"PERCENT","Landroid/icu/util/MeasureUnit;"},
  {"SECOND","Landroid/icu/util/TimeUnit;"},{"MINUTE","Landroid/icu/util/TimeUnit;"},
  {"HOUR","Landroid/icu/util/TimeUnit;"},{"DAY","Landroid/icu/util/TimeUnit;"},F_END
};
BUILTIN_ENUM_TABLE(rt_enum_nf_width,"Landroid/icu/number/NumberFormatter$UnitWidth;")

/* A fresh formatter of `cls` with the settings of `from` (all unset when 0). */
static dvm_ref nf_clone(struct dvm *vm,dvm_ref from,const char *cls)
{
  dvm_ref copy=dvm_new_object(vm,dvm_find_class(vm,cls));
  if(!copy) return 0;
  static const char *const ints[]= {"width","minFrac","maxFrac","rounding","notation"};
  for(int i=0; i<5; ++i) {
    const int32_t unset=!strcmp(ints[i],"width") ? NF_SHORT : !strcmp(ints[i],"rounding") ? NF_HALF_EVEN :
                        !strcmp(ints[i],"notation") ? NF_SIMPLE : -1;
    rt_set_int(vm,copy,ints[i],from ? rt_get_int(vm,from,ints[i]) : unset);
  }
  union dvm_value v= {0};
  if(from && (dvm_get_field)(vm,from,"unit","Ljava/lang/String;",&v))
    (dvm_set_field)(vm,copy,"unit","Ljava/lang/String;",v);
  v.l=0;
  if(from && (dvm_get_field)(vm,from,"locale","Ljava/util/Locale;",&v))
    (dvm_set_field)(vm,copy,"locale","Ljava/util/Locale;",v);
  return copy;
}
static bool nf_with(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self; (void)args; (void)nargs;
  dvm_ref f=nf_clone(vm,0,"android/icu/number/UnlocalizedNumberFormatter");
  if(!f) return false;
  RETL(f);
}
/* unit, unitWidth, precision, roundingMode, notation: copy, then set the one setting. */
static bool nf_configure(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  const char *name=builtin_name(vm);
  struct dvm_object *o=dvm__obj(vm,self);
  dvm_ref copy=nf_clone(vm,self,o && o->cls ? o->cls->name : "android/icu/number/UnlocalizedNumberFormatter");
  if(!copy) return false;
  if(!args[0].l) {
    dvm__throw(vm,"java/lang/NullPointerException","%s",name);
    return false;
  }
  if(dvm_streq(name,"unit")) {
    union dvm_value id= {0};
    (dvm_get_field)(vm,args[0].l,"id","Ljava/lang/String;",&id);
    (dvm_set_field)(vm,copy,"unit","Ljava/lang/String;",id);
  } else if(dvm_streq(name,"unitWidth")) rt_set_int(vm,copy,"width",path_enum_ordinal(vm,args[0].l));
  else if(dvm_streq(name,"roundingMode")) rt_set_int(vm,copy,"rounding",path_enum_ordinal(vm,args[0].l));
  else if(dvm_streq(name,"precision")) {
    rt_set_int(vm,copy,"minFrac",rt_get_int(vm,args[0].l,"minFrac"));
    rt_set_int(vm,copy,"maxFrac",rt_get_int(vm,args[0].l,"maxFrac"));
  } else if(dvm_streq(name,"notation")) rt_set_int(vm,copy,"notation",rt_get_int(vm,args[0].l,"kind"));
  RETL(copy);
}
static bool nf_locale(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  dvm_ref copy=nf_clone(vm,self,"android/icu/number/LocalizedNumberFormatter");
  if(!copy) return false;
  (dvm_set_field)(vm,copy,"locale","Ljava/util/Locale;",args[0]);
  RETL(copy);
}
static bool nf_precision(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self; (void)nargs;
  const char *name=builtin_name(vm);
  int32_t min=0,max=-1;
  if(dvm_streq(name,"integer")) max=0;
  else if(dvm_streq(name,"fixedFraction")) min=max=args[0].i;
  else if(dvm_streq(name,"maxFraction")) max=args[0].i;
  else if(dvm_streq(name,"minFraction")) min=args[0].i;
  else if(dvm_streq(name,"minMaxFraction")) {
    min=args[0].i;
    max=args[1].i;
  }
  if(max>=0 && min>max) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","Fraction length must be between 0 and 999");
    return false;
  }
  dvm_ref p=dvm_new_object(vm,dvm_find_class(vm,"android/icu/number/FractionPrecision"));
  if(!p) return false;
  rt_set_int(vm,p,"minFrac",min);
  rt_set_int(vm,p,"maxFrac",max);
  RETL(p);
}
static bool nf_notation(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self; (void)args; (void)nargs;
  const char *name=builtin_name(vm);
  dvm_ref n=dvm_new_object(vm,dvm_find_class(vm,"android/icu/number/Notation"));
  if(!n) return false;
  rt_set_int(vm,n,"kind",dvm_streq(name,"compactShort") ? NF_COMPACT_SHORT : dvm_streq(name,"compactLong") ? NF_COMPACT_LONG : NF_SIMPLE);
  RETL(n);
}
static double nf_round(double x,int mode)
{
  const double f=floor(x),frac=x-f;
  switch(mode) {
  case NF_UP: return x<0 ? floor(x) : ceil(x);
  case NF_DOWN: return trunc(x);
  case NF_CEILING: return ceil(x);
  case NF_FLOOR: return f;
  case NF_HALF_UP: return x<0 ? -floor(-x+.5) : floor(x+.5);
  case NF_HALF_DOWN: return x<0 ? -ceil(-x-.5) : ceil(x-.5);
  default:
    if(frac<.5) return f;
    if(frac>.5) return f+1;
    return fmod(f,2)==0 ? f : f+1;
  }
}
/* The digits of `v` with at most `max` (-1: no limit, 6 used) and at least `min` fraction digits. */
static void nf_digits(double v,int min,int max,int mode,char *out,size_t size)
{
  const int limit=max<0 ? 6 : max;
  const double scale=pow(10,limit);
  const double rounded=nf_round(fabs(v)*scale,mode)/scale;
  char raw[96];
  snprintf(raw,sizeof raw,"%.*f",limit,rounded);
  char *dot=strchr(raw,'.');
  if(dot) {
    char *end=raw+strlen(raw);
    const char *keep=dot+1+min;
    while(end>keep && end[-1]=='0') *--end=0;
    if(end==dot+1) *dot=0;
  }
  /* Thousands grouping on the integer part. */
  const char *point=strchr(raw,'.');
  const size_t whole=point ? (size_t)(point-raw) : strlen(raw);
  size_t n=0;
  if(v<0 && rounded!=0) out[n++]='-';
  for(size_t i=0; i<whole && n+4<size; ++i) {
    out[n++]=raw[i];
    if(i+1<whole && (whole-i-1)%3==0) out[n++]=',';
  }
  snprintf(out+n,size-n,"%s",point ? point : "");
}
struct nf_unit_text {
  const char *id,*narrow,*shortened,*one,*other;
};
static const struct nf_unit_text nf_units_en[]= {
  {"byte","B"," byte"," byte"," bytes"},{"kilobyte","kB"," kB"," kilobyte"," kilobytes"},
  {"megabyte","MB"," MB"," megabyte"," megabytes"},{"gigabyte","GB"," GB"," gigabyte"," gigabytes"},
  {"terabyte","TB"," TB"," terabyte"," terabytes"},{"second","s"," sec"," second"," seconds"},
  {"minute","m"," min"," minute"," minutes"},{"hour","h"," hr"," hour"," hours"},
  {"day","d"," day"," day"," days"},{"percent","%","%"," percent"," percent"},{NULL,NULL,NULL,NULL,NULL}
};
static const struct nf_unit_text nf_units_ja[]= {
  {"byte","B","バイト","バイト","バイト"},{"kilobyte","kB","kB","キロバイト","キロバイト"},
  {"megabyte","MB","MB","メガバイト","メガバイト"},{"gigabyte","GB","GB","ギガバイト","ギガバイト"},
  {"terabyte","TB","TB","テラバイト","テラバイト"},{"second","秒","秒","秒","秒"},
  {"minute","分","分","分","分"},{"hour","時間","時間","時間","時間"},
  {"day","日","日","日","日"},{"percent","%","%","パーセント","パーセント"},{NULL,NULL,NULL,NULL,NULL}
};
static bool nf_format(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  const bool is_long=!strcmp(dvm__builtin_method(vm)->sig,"(J)Landroid/icu/number/FormattedNumber;");
  double v=is_long ? (double)args[0].j : args[0].d;
  const int notation=rt_get_int(vm,self,"notation");
  const int width=rt_get_int(vm,self,"width"),mode=rt_get_int(vm,self,"rounding");
  int min=rt_get_int(vm,self,"minFrac"),max=rt_get_int(vm,self,"maxFrac");
  char text[160]="",suffix[24]="";
  if(min<0) min=0;
  if(notation!=NF_SIMPLE) {
    static const char *const shortened[]= {"","K","M","B","T"};
    static const char *const longer[]= {""," thousand"," million"," billion"," trillion"};
    int step=0;
    double a=fabs(v);
    while(step<4 && a>=999.5*pow(1000,step)) ++step;
    v/=pow(1000,step);
    snprintf(suffix,sizeof suffix,"%s",notation==NF_COMPACT_SHORT ? shortened[step] : longer[step]);
    /* Without a precision, compact numbers keep two significant digits below 100. */
    if(max<0) max=fabs(v)>=10 || fabs(v)==floor(fabs(v)) ? 0 : 1;
  } else if(max<0) max=3;
  nf_digits(v,min,max,mode,text,sizeof text);
  strncat(text,suffix,sizeof text-strlen(text)-1);
  union dvm_value unit= {0},locale= {0};
  (dvm_get_field)(vm,self,"unit","Ljava/lang/String;",&unit);
  (dvm_get_field)(vm,self,"locale","Ljava/util/Locale;",&locale);
  const char *id=unit.l ? dvm_string_utf8(vm,unit.l) : NULL;
  if(id && width!=NF_HIDDEN) {
    union dvm_value lang= {0};
    const char *language=locale.l && am_vcall(vm,locale.l,"getLanguage","()Ljava/lang/String;",NULL,0,&lang) && lang.l
                         ? dvm_string_utf8(vm,lang.l) : "en";
    const struct nf_unit_text *table=!strcmp(language,"ja") ? nf_units_ja : nf_units_en;
    const bool single=!strcmp(text,"1");
    for(const struct nf_unit_text *u=table; u->id; ++u) {
      if(strcmp(u->id,id)) continue;
      const char *add=width==NF_NARROW ? u->narrow : width==NF_SHORT ? u->shortened : single ? u->one : u->other;
      /* ISO_CODE has no unit code; it reads like the short form. */
      if(width==NF_ISO_CODE) add=u->shortened;
      strncat(text,add,sizeof text-strlen(text)-1);
      break;
    }
  }
  dvm_ref formatted=dvm_new_object(vm,dvm_find_class(vm,"android/icu/number/FormattedNumber"));
  if(!formatted) return false;
  union dvm_value str= {.l=dvm_new_string(vm,text)};
  (dvm_set_field)(vm,formatted,"text","Ljava/lang/String;",str);
  RETL(formatted);
}
static bool nf_formatted_to_string(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args; (void)nargs;
  union dvm_value text= {0};
  (dvm_get_field)(vm,self,"text","Ljava/lang/String;",&text);
  RETL(text.l);
}
static bool nf_measure_unit_get(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args; (void)nargs;
  union dvm_value id= {0};
  (dvm_get_field)(vm,self,"id","Ljava/lang/String;",&id);
  RETL(id.l);
}
static const struct rt_method rt_nf_static[]= {SM("with","()Landroid/icu/number/UnlocalizedNumberFormatter;",nf_with),M_END};
static const struct rt_method rt_nf_settings[]= {
  M("unit","(Landroid/icu/util/MeasureUnit;)Landroid/icu/number/NumberFormatterSettings;",nf_configure),
  M("unitWidth","(Landroid/icu/number/NumberFormatter$UnitWidth;)Landroid/icu/number/NumberFormatterSettings;",nf_configure),
  M("precision","(Landroid/icu/number/Precision;)Landroid/icu/number/NumberFormatterSettings;",nf_configure),
  M("roundingMode","(Ljava/math/RoundingMode;)Landroid/icu/number/NumberFormatterSettings;",nf_configure),
  M("notation","(Landroid/icu/number/Notation;)Landroid/icu/number/NumberFormatterSettings;",nf_configure),M_END
};
static const struct rt_method rt_nf_unlocalized[]= {
  M("locale","(Ljava/util/Locale;)Landroid/icu/number/LocalizedNumberFormatter;",nf_locale),M_END
};
static const struct rt_method rt_nf_localized[]= {
  M("format","(D)Landroid/icu/number/FormattedNumber;",nf_format),
  M("format","(J)Landroid/icu/number/FormattedNumber;",nf_format),M_END
};
static const struct rt_method rt_nf_precision[]= {
  SM("integer","()Landroid/icu/number/FractionPrecision;",nf_precision),
  SM("fixedFraction","(I)Landroid/icu/number/FractionPrecision;",nf_precision),
  SM("maxFraction","(I)Landroid/icu/number/FractionPrecision;",nf_precision),
  SM("minFraction","(I)Landroid/icu/number/FractionPrecision;",nf_precision),
  SM("minMaxFraction","(II)Landroid/icu/number/FractionPrecision;",nf_precision),M_END
};
static const struct rt_method rt_nf_notation[]= {
  SM("compactShort","()Landroid/icu/number/CompactNotation;",nf_notation),
  SM("compactLong","()Landroid/icu/number/CompactNotation;",nf_notation),
  SM("simple","()Landroid/icu/number/SimpleNotation;",nf_notation),M_END
};
static const struct rt_method rt_nf_formatted[]= {
  M("toString","()Ljava/lang/String;",nf_formatted_to_string),M_END
};
static const struct rt_method rt_nf_measure_unit[]= {
  M("getSubtype","()Ljava/lang/String;",nf_measure_unit_get),M("getIdentifier","()Ljava/lang/String;",nf_measure_unit_get),M_END
};
