/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * java.util date/calendar/time-zone, java.text date formatting and java.time.
 * Implementation section included by dvm_runtime.c in declaration order.
 * Shared helpers and class registration remain in that translation unit.
 */
/* ------------------------------------------------------------------------ *
 * java.util.Date / Calendar / TimeZone, java.text.SimpleDateFormat
 *
 * Calendar.getInstance() answered null through the stub layer, so the very
 * first getTime() on it threw inside a <clinit> — and an exception out of a
 * static initialiser has nowhere to be caught, which took Session.initialize()
 * down with it.  Time is kept as epoch milliseconds and rendered through the
 * host's own calendar routines.
 * ------------------------------------------------------------------------ */

static int64_t now_millis(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int64_t time_millis(struct dvm *vm, dvm_ref self)
{
  union dvm_value v = { 0 };
  (void)(dvm_get_field)(vm, self, "millis", "J", &v);
  return v.j;
}

static void time_set_millis(struct dvm *vm, dvm_ref self, int64_t ms)
{
  union dvm_value v = { .j = ms };
  (void)(dvm_set_field)(vm, self, "millis", "J", v);
}

/* The zone a Calendar/DateFormat renders in.  An empty id means the host's
 * local zone, which is what getDefault() reports. */
static bool time_zone_of(struct dvm *vm, dvm_ref self, char *buf, size_t sz)
{
  union dvm_value v = { 0 };
  (void)(dvm_get_field)(vm, self, "zone", "Ljava/lang/String;", &v);
  const char *s = v.l ? dvm_string_utf8(vm, v.l) : NULL;
  snprintf(buf, sz, "%s", s ? s : "");
  return buf[0] != '\0';
}

/* Breaks `ms` down in the named zone.  TZ is swapped around the call because
 * the host's only zone-aware breakdown is localtime_r. */
#ifdef _WIN32
static _Thread_local int32_t time_zone_offset;
static _Thread_local char time_zone_display[128];
#endif
static const char *time_zone_label(const struct tm *tm)
{
#ifdef _WIN32
  (void)tm;
  return time_zone_display[0] ? time_zone_display : "UTC";
#else
  return tm->tm_zone ? tm->tm_zone : "UTC";
#endif
}
static time_t time_utc(struct tm *tm)
{
#ifdef _WIN32
  int64_t ms;
  return luna_calendar_assemble(tm, "UTC", 0, &ms) == 0 ? (time_t)(ms / 1000) : (time_t)-1;
#else
  return timegm(tm);
#endif
}

static void time_break(int64_t ms, const char *zone, struct tm *tm)
{
#ifdef _WIN32
  if (!zone || !*zone) zone = arm_exec_device_timezone();
  if (luna_calendar_break(ms, zone, tm, &time_zone_offset,
                          time_zone_display, sizeof time_zone_display) != 0) {
    if (luna_calendar_break(ms, "UTC", tm, &time_zone_offset,
                            time_zone_display, sizeof time_zone_display) != 0) {
      memset(tm, 0, sizeof *tm);
      time_zone_offset = 0;
      strcpy(time_zone_display, "UTC");
    }
  }
#else

  time_t secs = (time_t)(ms / 1000);
  if (ms < 0 && ms % 1000) --secs;
  if (!zone || !*zone) zone = arm_exec_device_timezone();
  if (!strcmp(zone, "UTC") || !strcmp(zone, "GMT")) {
    gmtime_r(&secs, tm);
    /* gmtime names its zone "GMT" whichever of the two was asked for. */
    if (zone[0] == 'U') tm->tm_zone = "UTC";
    return;
  }
  /* TZ and tzset() are process-global POSIX state.  This emulates a
   * zone-specific conversion API; serialize it with native localtime/mktime
   * so a Java formatter can never expose its temporary zone to bionic. */
  arm_exec_timezone_lock();
  char *old = getenv("TZ");
  char saved[128] = "";
  if (old) snprintf(saved, sizeof saved, "%s", old);
  setenv("TZ", zone, 1);
  tzset();
  localtime_r(&secs, tm);
  if (old) setenv("TZ", saved, 1);
  else unsetenv("TZ");
  tzset();
  arm_exec_timezone_unlock();
#endif
}

/* Seconds east of UTC at `ms`, in the given zone. */
static int32_t time_offset(int64_t ms, const char *zone)
{
  struct tm tm;
  time_break(ms, zone, &tm);
#ifdef _WIN32
  return time_zone_offset;
#else
  return (int32_t)tm.tm_gmtoff;
#endif
}

/* Wall-clock fields in `zone` (NULL: the device zone) to epoch milliseconds.
 * Out-of-range fields roll over the way java.util.Date's deprecated
 * constructors do; mktime normalises them identically. */
static int64_t time_from_local(struct tm *tm, const char *zone)
{
  if (!zone || !*zone) zone = arm_exec_device_timezone();
  tm->tm_isdst = -1;
#ifdef _WIN32
  int64_t millis;
  if (luna_calendar_assemble(tm, zone, 0, &millis)) return -1000;
  time_break(millis, zone, tm);
  return millis;
#else
  arm_exec_timezone_lock();
  char *old = getenv("TZ");
  char saved[128] = "";
  if (old) snprintf(saved, sizeof saved, "%s", old);
  setenv("TZ", zone, 1);
  tzset();
  time_t t = mktime(tm);
  if (old) setenv("TZ", saved, 1);
  else unsetenv("TZ");
  tzset();
  arm_exec_timezone_unlock();
  return (int64_t)t * 1000;
#endif
}

/* --- java.util.Date ----------------------------------------------------- */

static bool date_parse(struct dvm *,dvm_ref,const union dvm_value *,int,union dvm_value *);
static bool jt_toEpochMilli(struct dvm *,dvm_ref,const union dvm_value *,int,union dvm_value *);
static bool date_init(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  if(nargs && strstr(builtin_sig(vm),"Ljava/lang/String;")) {
    union dvm_value parsed= {0};
    if(!date_parse(vm,0,args,1,&parsed))return false;
    time_set_millis(vm,self,parsed.j);
    RETV();
  }
  (void)out;
  if (nargs >= 3) {
    /* Date(year-1900, month, date[, hrs, min[, sec]]) */
    struct tm tm = {0};
    tm.tm_year = ARG(0).i;
    tm.tm_mon = ARG(1).i;
    tm.tm_mday = ARG(2).i;
    if (nargs >= 5) { tm.tm_hour = ARG(3).i; tm.tm_min = ARG(4).i; }
    if (nargs >= 6) tm.tm_sec = ARG(5).i;
    time_set_millis(vm, self, time_from_local(&tm, NULL));
    RETV();
  }
  time_set_millis(vm, self, nargs >= 1 ? ARG(0).j : now_millis());
  RETV();
}

static bool date_getTime(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETJ(time_millis(vm, self));
}

static bool date_setTime(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  (void)nargs;
  (void)out;
  time_set_millis(vm, self, ARG(0).j);
  RETV();
}

static bool date_before(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs,
                        union dvm_value *out)
{
  (void)nargs;
  RETI(ARG(0).l && time_millis(vm, self) < time_millis(vm, ARG(0).l));
}

static bool date_after(struct dvm *vm, dvm_ref self,
                       const union dvm_value *args, int nargs,
                       union dvm_value *out)
{
  (void)nargs;
  RETI(ARG(0).l && time_millis(vm, self) > time_millis(vm, ARG(0).l));
}

static bool date_compareTo(struct dvm *vm, dvm_ref self,
                           const union dvm_value *args, int nargs,
                           union dvm_value *out)
{
  (void)nargs;
  if (!ARG(0).l) RETI(0);
  int64_t a = time_millis(vm, self), b = time_millis(vm, ARG(0).l);
  RETI(a < b ? -1 : a > b ? 1 : 0);
}

static bool date_equals(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs,
                        union dvm_value *out)
{
  (void)nargs;
  RETI(ARG(0).l && time_millis(vm, self) == time_millis(vm, ARG(0).l));
}

static bool date_toString(struct dvm *vm, dvm_ref self,
                          const union dvm_value *args, int nargs,
                          union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct tm tm;
  time_break(time_millis(vm, self), "", &tm);
  char buf[64];
  strftime(buf, sizeof buf, "%a %b %d %H:%M:%S %Z %Y", &tm);
  RETL(dvm_new_string(vm, buf));
}

/* --- java.util.TimeZone ------------------------------------------------- */

static dvm_ref zone_make(struct dvm *vm, const char *id)
{
  struct dvm_class *c = dvm__class_by_desc(vm, "Ljava/util/TimeZone;");
  dvm_ref z = c ? dvm_new_object(vm, c) : 0;
  if (z) {
    union dvm_value v = { .l = dvm_new_string(vm, id ? id : "") };
    (void)(dvm_set_field)(vm, z, "zone", "Ljava/lang/String;", v);
  }
  return z;
}

static bool tz_getDefault(struct dvm *vm, dvm_ref self,
                          const union dvm_value *args, int nargs,
                          union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  RETL(zone_make(vm, arm_exec_device_timezone()));
}

static bool tz_getTimeZone(struct dvm *vm, dvm_ref self,
                           const union dvm_value *args, int nargs,
                           union dvm_value *out)
{
  (void)self;
  (void)nargs;
  const char *id = ARG(0).l ? dvm_string_utf8(vm, ARG(0).l) : NULL;
  RETL(zone_make(vm, id));
}

/* TimeZone.getAvailableIDs(): every zone and alias the host's tz database
 * (the one getTimeZone() resolves against) defines, from the `Z name` and
 * `L target alias` lines of its tzdata.zi source. */
static bool tz_getAvailableIDs(struct dvm *vm, dvm_ref self,
                               const union dvm_value *args, int nargs,
                               union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  FILE *f = fopen("/usr/share/zoneinfo/tzdata.zi", "r");
  char **ids = NULL;
  size_t count = 0, cap = 0;
  char line[512];
  while (f && fgets(line, sizeof line, f)) {
    char *name = NULL;
    if (line[0] == 'Z' && line[1] == ' ') name = line + 2;
    else if (line[0] == 'L' && line[1] == ' ') {
      name = strchr(line + 2, ' ');
      if (name) ++name;
    }
    if (!name) continue;
    name[strcspn(name, " \t\r\n")] = '\0';
    if (!*name) continue;
    if (count == cap) {
      char **grown = realloc(ids, (cap = cap ? cap * 2 : 256) * sizeof *ids);
      if (!grown) break;
      ids = grown;
    }
    if (!(ids[count] = strdup(name))) break;
    ++count;
  }
  if (f) fclose(f);
  dvm_ref array = dvm_new_array(vm, 'L', "Ljava/lang/String;", (uint32_t)count);
  for (size_t i = 0; i < count; ++i) {
    if (array) ((dvm_ref *)dvm__obj(vm, array)->data)[i] = dvm_new_string(vm, ids[i]);
    free(ids[i]);
  }
  free(ids);
  RETL(array);
}

/* getID() has to name a real zone even when this one tracks the host's local
 * zone, since callers put it in log payloads. */
static bool tz_getID(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  char zone[128];
  if (time_zone_of(vm, self, zone, sizeof zone)) RETL(dvm_new_string(vm, zone));
  const char *env = getenv("TZ");
  if (env && *env) RETL(dvm_new_string(vm, env));
  struct tm tm;
  time_break(now_millis(), "", &tm);
  RETL(dvm_new_string(vm, time_zone_label(&tm)));
}

static bool tz_inDaylightTime(struct dvm *vm, dvm_ref self,
                              const union dvm_value *args, int nargs,
                              union dvm_value *out)
{
  (void)nargs;
  char zone[128];
  (void)time_zone_of(vm, self, zone, sizeof zone);
  struct tm tm;
  time_break(ARG(0).l ? time_millis(vm, ARG(0).l) : now_millis(), zone, &tm);
  RETI(tm.tm_isdst > 0);
}

static bool tz_getDisplayName(struct dvm *vm, dvm_ref self,
                              const union dvm_value *args, int nargs,
                              union dvm_value *out)
{
  (void)args;
  (void)nargs;
  char zone[128];
  (void)time_zone_of(vm, self, zone, sizeof zone);
  struct tm tm;
  time_break(now_millis(), zone, &tm);
  RETL(dvm_new_string(vm, time_zone_label(&tm)));
}

/* --- java.util.Calendar ------------------------------------------------- */

/* Java Calendar aliases share the C core's field numbers. */
#include "dvm_lib.h"
enum {
  CAL_ERA = LC_ERA, CAL_YEAR = LC_YEAR, CAL_MONTH = LC_MONTH,
  CAL_WEEK_OF_YEAR = LC_WEEK_OF_YEAR, CAL_WEEK_OF_MONTH = LC_WEEK_OF_MONTH,
  CAL_DATE = LC_DATE, CAL_DAY_OF_YEAR = LC_DAY_OF_YEAR,
  CAL_DAY_OF_WEEK = LC_DAY_OF_WEEK, CAL_DAY_OF_WEEK_IN_MONTH = LC_DAY_OF_WEEK_IN_MONTH,
  CAL_AM_PM = LC_AM_PM, CAL_HOUR = LC_HOUR, CAL_HOUR_OF_DAY = LC_HOUR_OF_DAY,
  CAL_MINUTE = LC_MINUTE, CAL_SECOND = LC_SECOND, CAL_MILLISECOND = LC_MILLISECOND,
  CAL_ZONE_OFFSET = LC_ZONE_OFFSET, CAL_DST_OFFSET = LC_DST_OFFSET,
};

/* Android Calendar adapters over the shared C calendar state. */
#include "calendar_data.h"
struct cal_zone_context {
  char id[128];
  bool fixed;
  int32_t offset;
};
static bool cal_fixed_id(const char *id,int32_t *offset)
{
  if(!strcmp(id,"UTC") || !strcmp(id,"GMT") || !strcmp(id,"Etc/UTC") || !strcmp(id,"Etc/GMT") || !strcmp(id,"Etc/Unknown")) {
    *offset=0;
    return true;
  }
  if(strncmp(id,"GMT",3) || (id[3]!='+' && id[3]!='-')) return false;
  const char *p=id+4;
  int h=0,m=0,n=0;
  while(*p>='0' && *p<='9' && n<4) {
    h=h*10+*p++-'0';
    ++n;
  }
  if(!n) return false;
  if(*p==':') {
    ++p;
    if(p[0]<'0' || p[0]>'9' || p[1]<'0' || p[1]>'9') return false;
    m=(p[0]-'0')*10+p[1]-'0';
    p+=2;
  }
  else if(n>2) {
    m=h%100;
    h/=100;
  }
  if(*p || h>23 || m>59) return false;
  *offset=(h*60+m)*60000*(id[3]=='-' ? -1 : 1);
  return true;
}
static bool cal_host_offset(void *arg,int64_t millis,int32_t *raw,int32_t *dst)
{
  const struct cal_zone_context *z=arg;
  if(z->fixed) {
    *raw=z->offset;
    *dst=0;
    return true;
  }
  struct tm tm;
  time_break(millis,z->id,&tm);
#ifdef _WIN32
  int total=time_zone_offset;
  int32_t west;
  int daylight;
  char names[2][32];
  if(luna_calendar_timezone(z->id,millis,&west,&daylight,names)) return false;
  *raw=-west*1000;
  *dst=total*1000-*raw;
#else
  int64_t total=tm.tm_gmtoff,standard=total;
  if(tm.tm_isdst>0) {
    /* mktime with tm_isdst=0 supplies the standard offset of this rule set;
     * unlike subtracting an hour this also handles half-hour DST. */
    tm.tm_isdst=0;
    arm_exec_timezone_lock();
    const char *old=getenv("TZ");
    char *saved=old ? strdup(old) : NULL;
    if(old && !saved) {
      arm_exec_timezone_unlock();
      return false;
    }
    setenv("TZ",z->id,1);
    tzset();
    errno=0;
    time_t standard_time=mktime(&tm);
    int error=errno;
    if(saved) {
      setenv("TZ",saved,1);
      free(saved);
    }
    else unsetenv("TZ");
    tzset();
    arm_exec_timezone_unlock();
    if(error==EOVERFLOW) return false;
    int64_t delta=(int64_t)standard_time-lc_floor(millis,1000);
    standard=total-delta;
  }
  if(standard<INT32_MIN/1000 || standard>INT32_MAX/1000 || total-standard<INT32_MIN/1000 || total-standard>INT32_MAX/1000) return false;
  *raw=(int32_t)(standard*1000);
  *dst=(int32_t)((total-standard)*1000);
#endif
  return true;
}
static bool cal_host_resolve(void *arg,int64_t wall,int repeated,int skipped,bool lenient,int64_t *out)
{
  struct cal_zone_context *z=arg;
  if(z->fixed) {
    if((z->offset>0 && wall<INT64_MIN+z->offset) || (z->offset<0 && wall>INT64_MAX+z->offset)) return false;
    *out=wall-z->offset;
    return true;
  }
  int64_t candidates[3];
  unsigned count=0;
  int32_t offsets[3];
  for(int i=0; i<3; ++i) {
    int64_t sample=wall+(i-1)*INT64_C(172800000);
    int32_t raw,dst;
    if(!cal_host_offset(z,sample,&raw,&dst)) return false;
    offsets[i]=raw+dst;
    int64_t candidate=wall-offsets[i];
    if(!cal_host_offset(z,candidate,&raw,&dst)) return false;
    if((int64_t)raw+dst==offsets[i]) {
      bool duplicate=false;
      for(unsigned j=0; j<count; ++j) duplicate |= candidates[j]==candidate;
      if(!duplicate) candidates[count++]=candidate;
    }
  }
  if(count) {
    int64_t chosen=candidates[0];
    for(unsigned i=1; i<count; ++i)
      if(repeated ? candidates[i]<chosen : candidates[i]>chosen) chosen=candidates[i];
    *out=chosen;
    return true;
  }
  if(!lenient) return false;
  int32_t low=offsets[0],high=offsets[0];
  for(int i=1; i<3; ++i) {
    if(offsets[i]<low) low=offsets[i];
    if(offsets[i]>high) high=offsets[i];
  }
  if(skipped!=2) {
    *out=wall-(skipped ? high : low);
    return true;
  }
  /* Locate the transition, rather than preserving minutes inside a gap. */
  int64_t start=wall-high,end=wall-low;
  while(start+1<end) {
    int64_t mid=start+(end-start)/2;
    int32_t raw,dst;
    if(!cal_host_offset(z,mid,&raw,&dst)) return false;
    if(mid+(int64_t)raw+dst<wall) start=mid;
    else end=mid;
  }
  *out=end;
  return true;
}
static bool cal_zone_context(struct dvm *vm,dvm_ref zone,struct cal_zone_context *z)
{
  memset(z,0,sizeof *z);
  union dvm_value id= {0},fixed= {0},offset= {0};
  if(zone) {
    (dvm_get_field)(vm,zone,"rules","Ljava/lang/String;",&id);
    if(!id.l) (dvm_get_field)(vm,zone,"zone","Ljava/lang/String;",&id);
    (dvm_get_field)(vm,zone,"fixed","Z",&fixed);
    (dvm_get_field)(vm,zone,"rawOffset","I",&offset);
  }
  const char *text=id.l ? dvm_string_utf8(vm,id.l) : arm_exec_device_timezone();
  if(!text || strlen(text)>=sizeof z->id) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","Time zone ID");
    return false;
  }
  strcpy(z->id,text);
  z->fixed=fixed.i!=0;
  z->offset=offset.i;
  if(!z->fixed) z->fixed=cal_fixed_id(z->id,&z->offset);
  return true;
}
static dvm_ref cal_zone_new(struct dvm *vm, struct dvm_class *cls, const char *id,
                            bool fixed, int32_t offset)
{
  dvm_ref result=dvm_new_object(vm,cls);
  if(!result) return 0;
  (dvm_set_field)(vm,result,"zone","Ljava/lang/String;",(union dvm_value) {
    .l=dvm_new_string(vm,id)
  });
  union dvm_value rules= {0};
  (dvm_get_field)(vm,result,"zone","Ljava/lang/String;",&rules);
  (dvm_set_field)(vm,result,"rules","Ljava/lang/String;",rules);
  (dvm_set_field)(vm,result,"fixed","Z",(union dvm_value) {
    .i=fixed
  });
  (dvm_set_field)(vm,result,"rawOffset","I",(union dvm_value) {
    .i=offset
  });
  return result;
}
static dvm_ref cal_zone_make(struct dvm *vm,const char *id,bool icu)
{
  int32_t offset=0;
  bool fixed=cal_fixed_id(id,&offset),known=fixed;
  if(!known && *id && id[0]!='/' && !strstr(id,"..") && strlen(id)<100) {
#ifdef _WIN32
    int32_t west;
    int daylight;
    char names[2][32];
    known=luna_calendar_timezone(id,now_millis(),&west,&daylight,names)==0;
#else
    bool safe=true;
    for(const unsigned char *p=(const unsigned char *)id; *p; ++p)
      safe &= (*p>='a' && *p<='z') || (*p>='A' && *p<='Z') || (*p>='0' && *p<='9') || strchr("_/-+",*p)!=NULL;
    char path[256];
    snprintf(path,sizeof path,"/usr/share/zoneinfo/%s",id);
    struct stat st;
    known=safe && stat(path,&st)==0 && S_ISREG(st.st_mode);
#endif
  }
  if(!known) {
    id=icu ? "Etc/Unknown" : "GMT";
    offset=0;
    fixed=true;
  }
  const char *type = icu ? (fixed ? "android/icu/util/SimpleTimeZone" : "android/icu/impl/OlsonTimeZone")
                         : "java/util/TimeZone";
  return cal_zone_new(vm,dvm_find_class(vm,type),id,fixed,offset);
}
static const struct cal_region *cal_locale_region(struct dvm *vm,dvm_ref locale)
{
  const char *country=loc_field_utf8(vm,locale,"country"),*language=loc_field_utf8(vm,locale,"language");
  if(!*country) {
    if(!*language) language="und";
    size_t lo=0,hi=sizeof cal_language_regions/sizeof cal_language_regions[0];
    while(lo<hi) {
      size_t m=lo+(hi-lo)/2;
      int cmp=strcmp(language,cal_language_regions[m].language);
      if(!cmp) {
        country=cal_language_regions[m].region;
        break;
      }
      if(cmp>0) lo=m+1;
      else hi=m;
    }
  }
  for(size_t i=0; i<sizeof cal_regions/sizeof cal_regions[0]; ++i) if(!strcmp(country,cal_regions[i].region)) return cal_regions+i;
  return cal_regions; /* sorted first entry is the world default, 001 */
}
static bool cal_icu(struct dvm *vm,dvm_ref self)
{
  const struct dvm_class *c=dvm_object_class(vm,self);
  return c && c->name && !strncmp(c->name,"android/icu/",12);
}
static bool cal_error(struct dvm *vm,int error)
{
  if(!error) return true;
  dvm__throw(vm,error==LC_FIELD_ERROR ? "java/lang/ArrayIndexOutOfBoundsException" : error==LC_UNSUPPORTED ? "java/lang/UnsupportedOperationException" : "java/lang/IllegalArgumentException",
             error==LC_UNSUPPORTED ? "Calendar field operation not implemented" : "Invalid calendar field or time");
  return false;
}
static struct lc_calendar *cal_state(struct dvm *vm,dvm_ref self,struct cal_zone_context *context,struct lc_zone *zone)
{
  struct dvm_object *o=dvm__obj(vm,self);
  if(!o || !o->data) {
    dvm__throw(vm,"java/lang/IllegalStateException","Calendar not initialized");
    return NULL;
  }
  union dvm_value tz= {0};
  (dvm_get_field)(vm,self,"timeZone","Ljava/lang/Object;",&tz);
  if(!cal_zone_context(vm,tz.l,context)) return NULL;
  *zone=(struct lc_zone) {
    context,cal_host_offset,cal_host_resolve
  };
  return o->data;
}
static bool cal_initialize(struct dvm *vm,dvm_ref self,dvm_ref tz,dvm_ref locale,bool buddhist)
{
  if(!locale) {
    dvm__throw(vm,"java/lang/NullPointerException","locale");
    return false;
  }
  bool icu=cal_icu(vm,self);
  if(!tz) tz=cal_zone_make(vm,arm_exec_device_timezone(),icu);
  if(!tz) return false;
  const struct cal_region *region=cal_locale_region(vm,locale);
  struct lc_calendar *state=calloc(1,sizeof *state);
  if(!state) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","Calendar state");
    return false;
  }
  lc_init(state,icu,buddhist,region->first,region->minimal);
  lc_set_millis(state,now_millis());
  struct dvm_object *o=dvm__obj(vm,self);
  if(o->data_destroy) o->data_destroy(o->data);
  else free(o->data);
  o->data=state;
  o->data_destroy=free;
  (dvm_set_field)(vm,self,"timeZone","Ljava/lang/Object;",(union dvm_value) {
    .l=tz
  });
  return true;
}
static bool cal_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  const struct dvm_method *method=dvm__builtin_method(vm);
  dvm_ref tz=0,locale=0;
  union dvm_value def= {0};
  if(!loc_getDefault(vm,0,NULL,0,&def)) return false;
  locale=def.l;
  bool date_ctor=method && nargs>=3 && method->sig[1]=='I';
  if(nargs && !date_ctor) {
    bool zone_arg=method && strstr(method->sig,"TimeZone;");
    if(!args[0].l || (nargs>1 && !args[1].l)) {
      dvm__throw(vm,"java/lang/NullPointerException",zone_arg ? "zone" : "locale");
      return false;
    }
    if(zone_arg) {
      tz=args[0].l;
      if(nargs>1) locale=args[1].l;
    }
    else locale=args[0].l;
  }
  const struct dvm_class *cls=dvm_object_class(vm,self);
  bool buddhist=cls && cls->name && strstr(cls->name,"BuddhistCalendar");
  if(!cal_initialize(vm,self,tz,locale,buddhist)) return false;
  if(date_ctor) {
    struct cal_zone_context context;
    struct lc_zone zone;
    struct lc_calendar *c=cal_state(vm,self,&context,&zone);
    if(!c) return false;
    lc_clear(c,&zone,-1);
    const int fields[]= {LC_YEAR,LC_MONTH,LC_DATE,LC_HOUR_OF_DAY,LC_MINUTE,LC_SECOND};
    for(int i=0; i<nargs; ++i) if(!cal_error(vm,lc_set(c,&zone,fields[i],args[i].i))) return false;
  }
  RETV();
}
static bool cal_java_locale(struct dvm *vm,dvm_ref ulocale,union dvm_value *locale)
{
  if (!ulocale) {
    dvm__throw(vm,"java/lang/NullPointerException","locale");
    return false;
  }
  union dvm_value tag = {0};
  return ulocale_read_tag(vm,ulocale,NULL,0,&tag) &&
    loc_forLanguageTag(vm,0,&tag,1,locale);
}
static dvm_ref cal_for_locale(struct dvm *vm,dvm_ref tz,dvm_ref locale,bool icu)
{
  const struct cal_region *region = cal_locale_region(vm,locale);
  const bool buddhist = !strcmp(region->type,"buddhist");
  if (icu && strcmp(region->type,"gregorian") && !buddhist) {
    dvm__throw(vm,"java/lang/UnsupportedOperationException",region->type);
    return 0;
  }
  const char *name = icu ? buddhist ? "android/icu/util/BuddhistCalendar" :
    "android/icu/util/GregorianCalendar" : "java/util/GregorianCalendar";
  dvm_ref result = dvm_new_object(vm,dvm_find_class(vm,name));
  return result && cal_initialize(vm,result,tz,locale,icu && buddhist) ? result : 0;
}
static bool cal_getInstance(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  const struct dvm_method *method=dvm__builtin_method(vm);
  bool icu=method && method->cls && !strncmp(method->cls->name,"android/icu/",12);
  dvm_ref tz=0,locale=0;
  union dvm_value def= {0};
  if(!loc_getDefault(vm,0,NULL,0,&def)) return false;
  locale=def.l;
  if(nargs) {
    if(!args[0].l || (nargs>1 && !args[1].l)) {
      dvm__throw(vm,"java/lang/NullPointerException","zone or locale");
      return false;
    }
    if(method && strstr(method->sig,"TimeZone;")) {
      tz=args[0].l;
      if(nargs>1) locale=args[1].l;
    }
    else locale=args[0].l;
    if (method && strstr(method->sig,"Landroid/icu/util/ULocale;")) {
      if (!cal_java_locale(vm,locale,&def)) return false;
      locale=def.l;
    }
  }
  dvm_ref result = cal_for_locale(vm,tz,locale,icu);
  if (!result) return false;
  RETL(result);
}
#define CAL_STATE() struct cal_zone_context context;struct lc_zone zone;struct lc_calendar *c=cal_state(vm,self,&context,&zone);if(!c) return false
static bool cal_getTimeInMillis(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  CAL_STATE();
  int64_t millis;
  if(!cal_error(vm,lc_get_millis(c,&zone,&millis))) return false;
  RETJ(millis);
}
static bool cal_setTimeInMillis(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  CAL_STATE();
  if(!cal_error(vm,lc_set_millis(c,ARG(0).j))) return false;
  RETV();
}
static bool cal_getTime(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value value= {0};
  if(!cal_getTimeInMillis(vm,self,args,nargs,&value)) return false;
  dvm_ref date=dvm_new_object(vm,dvm_find_class(vm,"java/util/Date"));
  if(date) time_set_millis(vm,date,value.j);
  RETL(date);
}
static bool cal_setTime(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","date");
    return false;
  }
  union dvm_value value= {.j=time_millis(vm,ARG(0).l)};
  return cal_setTimeInMillis(vm,self,&value,1,out);
}
static bool cal_get(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  struct dvm_object *object=dvm__obj(vm,self);
  struct lc_calendar *cached=object ? object->data : NULL;
  if(cached && cached->fields_valid) {
    int field=ARG(0).i;
    if(field<0 || field>=(cached->icu ? LC_COUNT : 17)) return cal_error(vm,LC_FIELD_ERROR);
    RETI(cached->fields[field]);
  }
  CAL_STATE();
  int32_t value;
  if(!cal_error(vm,lc_get(c,&zone,ARG(0).i,&value))) return false;
  RETI(value);
}
static bool cal_set(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{ CAL_STATE();
  if(nargs==2) {
    if(!cal_error(vm,lc_set(c,&zone,ARG(0).i,ARG(1).i))) return false;
  }
  else {
    const int fields[]= {LC_YEAR,LC_MONTH,LC_DATE,LC_HOUR_OF_DAY,LC_MINUTE,LC_SECOND};
    for(int i=0; i<nargs && i<6; ++i) if(!cal_error(vm,lc_set(c,&zone,fields[i],args[i].i))) return false;
  }
  RETV();
}
static bool cal_add(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  CAL_STATE();
  if(!cal_error(vm,lc_add(c,&zone,ARG(0).i,ARG(1).i))) return false;
  RETV();
}
static bool cal_roll(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  CAL_STATE();
  const struct dvm_method *m=dvm__builtin_method(vm);
  int32_t amount=m && !strcmp(m->sig,"(IZ)V") ? ARG(1).i ? 1 : -1 : ARG(1).i;
  if(!cal_error(vm,lc_roll(c,&zone,ARG(0).i,amount))) return false;
  RETV();
}
static bool cal_clear(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  CAL_STATE();
  if(!cal_error(vm,lc_clear(c,&zone,nargs ? ARG(0).i : -1))) return false;
  RETV();
}
static bool cal_isSet(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  CAL_STATE();
  if(ARG(0).i<0 || ARG(0).i>=(c->icu ? LC_COUNT : 17)) return cal_error(vm,LC_FIELD_ERROR);
  RETI(lc_is_set(c,ARG(0).i));
}
static bool cal_attribute(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  CAL_STATE();
  const struct dvm_method *m=dvm__builtin_method(vm);
  bool set=m->name[0]=='s';
  int32_t value=nargs ? args[0].i : 0;
  if(strstr(m->name,"Lenient")) {
    if(set) c->lenient=value!=0;
    else RETI(c->lenient);
  }
  else if(strstr(m->name,"WallTime")) {
    bool repeated=strstr(m->name,"Repeated")!=NULL;
    if(set) {
      if(value<0 || value>(repeated ? 1 : 2)) return cal_error(vm,LC_RANGE_ERROR);
      if(repeated) c->repeated=value;
      else c->skipped=value;
    }
    else RETI(repeated ? c->repeated : c->skipped);
  }
  else {
    bool first=strstr(m->name,"FirstDay")!=NULL;
    if(set) {
      if(value<1 || value>7) return cal_error(vm,LC_RANGE_ERROR);
      if(first) c->first_day=(unsigned)value;
      else c->min_days=(unsigned)value;
      c->fields_valid=false;
    }
    else RETI(first ? c->first_day : c->min_days);
  }
  RETV();
}
static bool cal_limit(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  CAL_STATE();
  const struct dvm_method *m=dvm__builtin_method(vm);
  const char *names[]= {"getMinimum","getMaximum","getGreatestMinimum","getLeastMaximum","getActualMinimum","getActualMaximum"};
  int kind=0;
  while(kind<6 && strcmp(m->name,names[kind])) ++kind;
  int32_t value;
  if(!cal_error(vm,lc_limit(c,&zone,ARG(0).i,kind,&value))) return false;
  RETI(value);
}
static bool cal_getTimeZone(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value tz= {0};
  (dvm_get_field)(vm,self,"timeZone","Ljava/lang/Object;",&tz);
  if(cal_icu(vm,self)) RETL(tz.l);
  return o_clone(vm,tz.l,NULL,0,out);
}
static bool cal_setTimeZone(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","zone");
    return false;
  }
  CAL_STATE();
  c->fields_valid=false;
  (dvm_set_field)(vm,self,"timeZone","Ljava/lang/Object;",ARG(0));
  RETV();
}
static bool cal_clone(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  CAL_STATE();
  union dvm_value clone= {0};
  if(!o_clone(vm,self,args,nargs,&clone) || !clone.l) return false;
  struct lc_calendar *copy=malloc(sizeof *copy);
  if(!copy) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","Calendar clone");
    return false;
  }
  *copy=*c;
  struct dvm_object *o=dvm__obj(vm,clone.l);
  o->data=copy;
  o->data_destroy=free;
  union dvm_value tz= {0},newtz= {0};
  (dvm_get_field)(vm,self,"timeZone","Ljava/lang/Object;",&tz);
  if(!o_clone(vm,tz.l,NULL,0,&newtz)) return false;
  (dvm_set_field)(vm,clone.l,"timeZone","Ljava/lang/Object;",newtz);
  RETL(clone.l);
}
static bool cal_type(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  CAL_STATE();
  RETL(dvm_new_string(vm,c->buddhist ? "buddhist" : "gregorian"));
}
static bool cal_java_type(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value cls = {0};
  return o_getClass(vm,self,args,nargs,&cls) && cls.l &&
    cl_getName(vm,cls.l,NULL,0,out);
}
static bool cal_gregorian_type(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  RETL(dvm_new_string(vm,"gregory"));
}
static bool cal_tz_factory(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  const char *id=nargs ? dvm_string_utf8(vm,ARG(0).l) : arm_exec_device_timezone();
  if(!id) {
    dvm__throw(vm,"java/lang/NullPointerException","time zone ID");
    return false;
  }
  RETL(cal_zone_make(vm,id,true));
}
static bool cal_tz_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!ARG(1).l) {
    dvm__throw(vm,"java/lang/NullPointerException","time zone ID");
    return false;
  }
  (dvm_set_field)(vm,self,"zone","Ljava/lang/String;",ARG(1));
  (dvm_set_field)(vm,self,"fixed","Z",(union dvm_value) {
    .i=1
  });
  (dvm_set_field)(vm,self,"rawOffset","I",ARG(0));
  RETV();
}
static bool cal_tz_offset(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  struct cal_zone_context z;
  if(!cal_zone_context(vm,self,&z)) return false;
  int32_t raw,dst;
  int64_t at=nargs ? ARG(0).j : now_millis();
  if(!cal_host_offset(&z,at,&raw,&dst)) return cal_error(vm,LC_ZONE_ERROR);
  RETI(nargs ? raw+dst : raw);
}
static bool cal_tz_setID(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  union dvm_value frozen = {0};
  if ((dvm_get_field)(vm, self, "frozen", "Z", &frozen) && frozen.i) {
    dvm__throw(vm, "java/lang/UnsupportedOperationException", "frozen time zone");
    return false;
  }
  if(!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","time zone ID");
    return false;
  }
  (dvm_set_field)(vm,self,"zone","Ljava/lang/String;",ARG(0));
  RETV();
}
static bool cal_tz_frozen(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  if (builtin_is("freeze")) {
    (void)(dvm_set_field)(vm, self, "frozen", "Z", (union dvm_value){.i=1});
    RETL(self);
  }
  union dvm_value frozen = {0};
  (void)(dvm_get_field)(vm, self, "frozen", "Z", &frozen);
  RETI(frozen.i);
}

static bool cal_tz_clone(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  union dvm_value frozen = {0}, copy = {0};
  (void)(dvm_get_field)(vm, self, "frozen", "Z", &frozen);
  if (frozen.i && builtin_is("clone")) RETL(self);
  if (!o_clone(vm, self, args, nargs, &copy) || !copy.l) return false;
  (void)(dvm_set_field)(vm, copy.l, "frozen", "Z", (union dvm_value){.i=0});
  RETL(copy.l);
}
#undef CAL_STATE
static const struct rt_field rt_cal_fields[]= {{"timeZone","Ljava/lang/Object;"},F_END};
static const struct rt_field rt_cal_tz_fields[]= {
  {"zone","Ljava/lang/String;"},{"rules","Ljava/lang/String;"},{"fixed","Z"},{"rawOffset","I"},{"frozen","Z"},F_END
};
static const struct rt_field rt_icu_timezone_sfields[] = {
  {"GMT_ZONE","Landroid/icu/util/TimeZone;"},{"UNKNOWN_ZONE","Landroid/icu/util/TimeZone;"},
  {"UNKNOWN_ZONE_ID","Ljava/lang/String;"},F_END
};
static const struct rt_method rt_icu_timezone[]= {
  SM("getDefault","()Landroid/icu/util/TimeZone;",cal_tz_factory),SM("getTimeZone","(Ljava/lang/String;)Landroid/icu/util/TimeZone;",cal_tz_factory),
  M("getID","()Ljava/lang/String;",tz_getID),M("setID","(Ljava/lang/String;)V",cal_tz_setID),M("getOffset","(J)I",cal_tz_offset),
  M("getRawOffset","()I",cal_tz_offset),
  M("isFrozen","()Z",cal_tz_frozen),M("freeze","()Landroid/icu/util/TimeZone;",cal_tz_frozen),
  M("clone","()Ljava/lang/Object;",cal_tz_clone),
  M("cloneAsThawed","()Landroid/icu/util/TimeZone;",cal_tz_clone),M_END
};
static const struct rt_method rt_icu_simple_timezone[]= {M("<init>","(ILjava/lang/String;)V",cal_tz_init),M_END};
#define CAL_COMMON_METHODS \
 M("getTime","()Ljava/util/Date;",cal_getTime),M("setTime","(Ljava/util/Date;)V",cal_setTime), \
 M("getTimeInMillis","()J",cal_getTimeInMillis),M("setTimeInMillis","(J)V",cal_setTimeInMillis), \
 M("get","(I)I",cal_get),M("set","(II)V",cal_set),M("set","(III)V",cal_set), \
 M("set","(IIIII)V",cal_set),M("set","(IIIIII)V",cal_set),M("add","(II)V",cal_add), \
 M("roll","(II)V",cal_roll),M("roll","(IZ)V",cal_roll),M("clear","()V",cal_clear),M("clear","(I)V",cal_clear), \
 M("isSet","(I)Z",cal_isSet),M("isLenient","()Z",cal_attribute),M("setLenient","(Z)V",cal_attribute), \
 M("getFirstDayOfWeek","()I",cal_attribute),M("setFirstDayOfWeek","(I)V",cal_attribute), \
 M("getMinimalDaysInFirstWeek","()I",cal_attribute),M("setMinimalDaysInFirstWeek","(I)V",cal_attribute), \
 M("getMinimum","(I)I",cal_limit),M("getMaximum","(I)I",cal_limit),M("getGreatestMinimum","(I)I",cal_limit), \
 M("getLeastMaximum","(I)I",cal_limit),M("getActualMinimum","(I)I",cal_limit),M("getActualMaximum","(I)I",cal_limit), \
 M("clone","()Ljava/lang/Object;",cal_clone)
static const struct rt_method rt_calendar[]= {
  SM("getInstance","()Ljava/util/Calendar;",cal_getInstance),SM("getInstance","(Ljava/util/Locale;)Ljava/util/Calendar;",cal_getInstance),
  SM("getInstance","(Ljava/util/TimeZone;)Ljava/util/Calendar;",cal_getInstance),SM("getInstance","(Ljava/util/TimeZone;Ljava/util/Locale;)Ljava/util/Calendar;",cal_getInstance),
  M("getCalendarType","()Ljava/lang/String;",cal_java_type),
  M("getTimeZone","()Ljava/util/TimeZone;",cal_getTimeZone),M("setTimeZone","(Ljava/util/TimeZone;)V",cal_setTimeZone),CAL_COMMON_METHODS,M_END
};
static const struct rt_method rt_icu_calendar[]= {
  SM("getInstance","()Landroid/icu/util/Calendar;",cal_getInstance),SM("getInstance","(Ljava/util/Locale;)Landroid/icu/util/Calendar;",cal_getInstance),
  SM("getInstance","(Landroid/icu/util/ULocale;)Landroid/icu/util/Calendar;",cal_getInstance),
  SM("getInstance","(Landroid/icu/util/TimeZone;Landroid/icu/util/ULocale;)Landroid/icu/util/Calendar;",cal_getInstance),
  SM("getInstance","(Landroid/icu/util/TimeZone;)Landroid/icu/util/Calendar;",cal_getInstance),SM("getInstance","(Landroid/icu/util/TimeZone;Ljava/util/Locale;)Landroid/icu/util/Calendar;",cal_getInstance),
  M("getTimeZone","()Landroid/icu/util/TimeZone;",cal_getTimeZone),M("setTimeZone","(Landroid/icu/util/TimeZone;)V",cal_setTimeZone),
  M("getType","()Ljava/lang/String;",cal_type),M("setRepeatedWallTimeOption","(I)V",cal_attribute),M("getRepeatedWallTimeOption","()I",cal_attribute),
  M("setSkippedWallTimeOption","(I)V",cal_attribute),M("getSkippedWallTimeOption","()I",cal_attribute),CAL_COMMON_METHODS,M_END
};
#undef CAL_COMMON_METHODS
static const struct rt_method rt_gregorian_calendar[]= {
  M("<init>","()V",cal_init),M("<init>","(Ljava/util/Locale;)V",cal_init),M("<init>","(Ljava/util/TimeZone;)V",cal_init),
  M("getCalendarType","()Ljava/lang/String;",cal_gregorian_type),
  M("<init>","(Ljava/util/TimeZone;Ljava/util/Locale;)V",cal_init),M("<init>","(III)V",cal_init),M("<init>","(IIIII)V",cal_init),M("<init>","(IIIIII)V",cal_init),M_END
};
static const struct rt_method rt_icu_gregorian_calendar[]= {
  M("<init>","()V",cal_init),M("<init>","(Ljava/util/Locale;)V",cal_init),M("<init>","(Landroid/icu/util/TimeZone;)V",cal_init),
  M("<init>","(Landroid/icu/util/TimeZone;Ljava/util/Locale;)V",cal_init),M("<init>","(III)V",cal_init),M("<init>","(IIIII)V",cal_init),M("<init>","(IIIIII)V",cal_init),M_END
};

/* ---- dvm_date_parse.h ---- */
/* MPL-2.0. Legacy java.util.Date grammar, independent of host locale parsing. */
struct date_parse_word {
  const char *word;
  int kind,value;
};
static const struct date_parse_word date_parse_words[]= {
  {"am",1,0},{"pm",1,1},
  {"monday",0,0},{"tuesday",0,0},{"wednesday",0,0},{"thursday",0,0},{"friday",0,0},{"saturday",0,0},{"sunday",0,0},
  {"january",2,0},{"february",2,1},{"march",2,2},{"april",2,3},{"may",2,4},{"june",2,5},{"july",2,6},{"august",2,7},{"september",2,8},{"october",2,9},{"november",2,10},{"december",2,11},
  {"gmt",3,0},{"ut",3,0},{"utc",3,0},{"est",3,300},{"edt",3,240},{"cst",3,360},{"cdt",3,300},{"mst",3,420},{"mdt",3,360},{"pst",3,480},{"pdt",3,420}
};
static bool date_parse(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  (void)nargs;
  const unsigned char *text=(const unsigned char*)dvm_string_utf8(vm,ARG(0).l);
  size_t length=ARG(0).l ? dvm_string_utf8_length(vm,ARG(0).l) : 0,at=0;
  int32_t year=INT32_MIN,month=-1,day=-1,hour=-1,minute=-1,second=-1,offset=-1;
  int separator=0;
  if(!text)goto invalid;
  while(at<length) {
    unsigned char token=text[at++];
    if(token<=32 || token==',')continue;
    if(token=='(') {
      size_t nesting=1;
      while(at<length && nesting) {
        unsigned char c=text[at++];
        if(c=='(')++nesting;
        else if(c==')')--nesting;
      }
      continue;
    }
    if(token>='0' && token<='9') {
      uint32_t magnitude=token-'0';
      while(at<length && text[at]>='0' && text[at]<='9')magnitude=magnitude*10u+(unsigned)(text[at++]-'0');
      int32_t value=(int32_t)magnitude;
      int next=at<length ? text[at] : -1;
      if(separator=='+' || (separator=='-' && year!=INT32_MIN)) {
        if(offset!=0 && offset!=-1)goto invalid;
        if(value<24) {
          magnitude=(uint32_t)value*60u;
          if(at<length && text[at]==':') {
            ++at;
            uint32_t minutes=0;
            while(at<length && text[at]>='0' && text[at]<='9')minutes=minutes*10u+(unsigned)(text[at++]-'0');
            magnitude+=minutes;
          }
        } else magnitude=(uint32_t)(value%100)+(uint32_t)(value/100)*60u;
        offset=(int32_t)(separator=='+' ? 0u-magnitude : magnitude);
      } else if(value>=70) {
        if(year!=INT32_MIN || (next>32 && next!=',' && next!='/' && at<length))goto invalid;
        year=value;
      } else if(next==':') {
        if(hour<0)hour=(int8_t)value;
        else if(minute<0)minute=(int8_t)value;
        else goto invalid;
      } else if(next=='/') {
        if(month<0)month=(int8_t)((uint32_t)value-1u);
        else if(day<0)day=(int8_t)value;
        else goto invalid;
      } else {
        if(at<length && next!=',' && next>32 && next!='-')goto invalid;
        if(hour>=0 && minute<0)minute=(int8_t)value;
        else if(minute>=0 && second<0)second=(int8_t)value;
        else if(day<0)day=(int8_t)value;
        else if(year==INT32_MIN && month>=0 && day>=0)year=value;
        else goto invalid;
      }
      separator=0;
      continue;
    }
    if(token=='/' || token==':' || token=='+' || token=='-') {
      separator=token;
      continue;
    }
    size_t begin=at-1;
    while(at<length && ((text[at]>='a' && text[at]<='z') || (text[at]>='A' && text[at]<='Z')))++at;
    size_t count=at-begin;
    if(count<2)goto invalid;
    const struct date_parse_word *match=NULL;
    for(size_t i=sizeof date_parse_words/sizeof date_parse_words[0]; i>0; --i) {
      const struct date_parse_word *word=&date_parse_words[i-1];
      if(count<=strlen(word->word) && !strncasecmp((const char*)text+begin,word->word,count)) {
        match=word;
        break;
      }
    }
    if(!match)goto invalid;
    if(match->kind==1) {
      if(hour<1 || hour>12)goto invalid;
      if(match->value && hour<12)hour+=12;
      else if(!match->value && hour==12)hour=0;
    }
    else if(match->kind==2) {
      if(month>=0)goto invalid;
      month=match->value;
    }
    else if(match->kind==3)offset=match->value;
    separator=0;
  }
  if(year==INT32_MIN || month<0 || day<0)goto invalid;
  if(year<100) {
    if(!vm->date_parse_century_start) {
      struct tm current;
      time_break(now_millis(),NULL,&current);
      vm->date_parse_century_start=current.tm_year+1900-80;
    }
    int32_t start=vm->date_parse_century_start;
    year+=(start/100)*100;
    if(year<start)year+=100;
  }
  if(hour<0)hour=0;
  if(minute<0)minute=0;
  if(second<0)second=0;
  bool gregorian=year>=1582;
  int64_t normalized_year=(int64_t)year+lc_floor(month,12);
  unsigned normalized_month=(unsigned)(month-lc_floor(month,12)*12)+1;
  int64_t days=lc_civil_day(normalized_year,normalized_month,1,gregorian)-LC_EPOCH_JD+(int64_t)day-1;
  /* Unsigned arithmetic gives Java long/int wraparound without C overflow. */
  uint64_t wall=(uint64_t)days*UINT64_C(86400000)+(uint64_t)hour*3600000u+(uint64_t)minute*60000u+(uint64_t)second*1000u;
  if(offset!=-1) {
    int32_t correction=(int32_t)((uint32_t)offset*60000u);
    RETJ((int64_t)(wall+(uint64_t)(int64_t)correction));
  }
  union dvm_value zone= {0};
  if(!tz_getDefault(vm,0,NULL,0,&zone))return false;
  struct cal_zone_context context;
  if(!cal_zone_context(vm,zone.l,&context))return false;
  if(context.fixed)RETJ((int64_t)(wall-(uint64_t)(int64_t)context.offset));
  if((int64_t)wall<INT64_MIN+INT64_C(259200000) || (int64_t)wall>INT64_MAX-INT64_C(259200000))goto invalid;
  int64_t instant;
  if(!cal_host_resolve(&context,(int64_t)wall,0,0,true,&instant))goto invalid;
  RETJ(instant);
invalid:
  dvm__throw(vm,"java/lang/IllegalArgumentException","Invalid date");
  return false;
}

/* java.text.DateFormatSymbols: immutable CLDR data, mutable per-object copies. */
#include "dvm/date_symbols_data.h"
#include "dvm/date_time_patterns_data.h"
static const struct {
  const char *field, *get, *set;
  unsigned start, count;
} dfs_arrays[] = {
  {"eras","getEras","setEras",0,2},
  {"months","getMonths","setMonths",2,13},
  {"shortMonths","getShortMonths","setShortMonths",15,13},
  {"weekdays","getWeekdays","setWeekdays",28,8},
  {"shortWeekdays","getShortWeekdays","setShortWeekdays",36,8},
  {"ampms","getAmPmStrings","setAmPmStrings",44,2}
};
static struct date_symbol_locale dfs_locale(char *locale)
{
  for (;;) {
    size_t lo = 0, hi = sizeof(date_symbol_locales)/sizeof(date_symbol_locales[0]);
    while (lo < hi) {
      size_t mid = lo + (hi-lo)/2;
      int cmp = strcmp(locale, date_symbol_locales[mid].locale);
      if (!cmp) return date_symbol_locales[mid];
      if (cmp < 0) hi = mid;
      else lo = mid+1;
    }
    char *end = strrchr(locale, '_');
    if (end) *end = 0;
    else if (strcmp(locale, "root")) strcpy(locale, "root");
    else return (struct date_symbol_locale){0};
  }
}
static dvm_ref dfs_copy_array(struct dvm *vm, dvm_ref source)
{
  if (!source) {
    dvm__throw(vm, "java/lang/NullPointerException", "symbols");
    return 0;
  }
  struct dvm_object *a = dvm__obj(vm, source);
  if (!a || a->kind != DVM_OBJ_ARRAY) return 0;
  uint32_t length = a->length;
  dvm_ref copy = dvm_new_array(vm, 'L', "Ljava/lang/String;", length);
  a = dvm__obj(vm, source);
  struct dvm_object *b = copy ? dvm__obj(vm, copy) : NULL;
  if (!b) return 0;
  if (a->length) memcpy(b->data, a->data, a->length * sizeof(dvm_ref));
  return copy;
}
static bool dfs_init(struct dvm *vm, dvm_ref self,
                     const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)out;
  union dvm_value locale = {0}, name = {0};
  if (nargs) locale = args[0];
  else if (!loc_getDefault(vm, 0, NULL, 0, &locale)) return false;
  if (!locale.l) {
    dvm__throw(vm, "java/lang/NullPointerException", "locale");
    return false;
  }
  if (!loc_toString(vm, locale.l, NULL, 0, &name)) return false;
  const char *text = dvm_string_utf8(vm, name.l);
  char id[256];
  snprintf(id, sizeof id, "%s", text && *text ? text : "root");
  unsigned row = dfs_locale(id).symbols;
  for (unsigned k = 0; k < sizeof dfs_arrays/sizeof dfs_arrays[0]; ++k) {
    dvm_ref array = dvm_new_array(vm, 'L', "Ljava/lang/String;", dfs_arrays[k].count);
    if (!array) return false;
    (dvm_set_field)(vm, self, dfs_arrays[k].field, "[Ljava/lang/String;", (union dvm_value) {
      .l=array
    });
    for (unsigned i = 0; i < dfs_arrays[k].count; ++i) {
      dvm_ref value = dvm_new_string(vm, date_symbol_rows[row][dfs_arrays[k].start+i]);
      ((dvm_ref *)dvm__obj(vm, array)->data)[i] = value;
    }
  }
  (dvm_set_field)(vm, self, "localPatternChars", "Ljava/lang/String;",
  (union dvm_value) {
    .l=dvm_new_string(vm,"GyMdkHmsSEDFwWahKzZ")
  });
  RETV();
}
static bool dfs_array(struct dvm *vm, dvm_ref self,
                      const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)nargs;
  const struct dvm_method *m = dvm__builtin_method(vm);
  for (unsigned k = 0; m && k < sizeof dfs_arrays/sizeof dfs_arrays[0]; ++k) {
    bool set = !strcmp(m->name, dfs_arrays[k].set);
    if (!set && strcmp(m->name, dfs_arrays[k].get)) continue;
    union dvm_value v = {0};
    if (set) v = args[0];
    else (dvm_get_field)(vm, self, dfs_arrays[k].field, "[Ljava/lang/String;", &v);
    dvm_ref copy = dfs_copy_array(vm, v.l);
    if (!copy) return false;
    if (!set) RETL(copy);
    (dvm_set_field)(vm, self, dfs_arrays[k].field, "[Ljava/lang/String;", (union dvm_value) {
      .l=copy
    });
    RETV();
  }
  return false;
}
static bool dfs_pattern(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs, union dvm_value *out)
{
  if (nargs) {
    if (!args[0].l) {
      dvm__throw(vm,"java/lang/NullPointerException","pattern characters");
      return false;
    }
    (dvm_set_field)(vm,self,"localPatternChars","Ljava/lang/String;",args[0]);
    RETV();
  }
  union dvm_value v = {0};
  (dvm_get_field)(vm,self,"localPatternChars","Ljava/lang/String;",&v);
  RETL(v.l);
}
static bool dfs_instance(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)self;
  dvm_ref object = dvm_new_object(vm,dvm_find_class(vm,"java/text/DateFormatSymbols"));
  if (!object) return false;
  dvm_pin(vm,object);
  union dvm_value ignored = {0};
  bool ok = dfs_init(vm,object,args,nargs,&ignored);
  dvm_unpin(vm,object);
  if (!ok) return false;
  RETL(object);
}
static bool dfs_clone(struct dvm *vm, dvm_ref self,
                      const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value cloned = {0};
  if (!o_clone(vm,self,NULL,0,&cloned) || !cloned.l) return false;
  dvm_ref copy = cloned.l;
  dvm_pin(vm,copy);
  bool ok = true;
  for (unsigned k = 0; ok && k < sizeof dfs_arrays/sizeof dfs_arrays[0]; ++k) {
    union dvm_value v = {0};
    (dvm_get_field)(vm,self,dfs_arrays[k].field,"[Ljava/lang/String;",&v);
    v.l = dfs_copy_array(vm,v.l);
    ok = v.l != 0;
    if (ok) (dvm_set_field)(vm,copy,dfs_arrays[k].field,"[Ljava/lang/String;",v);
  }
  union dvm_value v = {0};
  (dvm_get_field)(vm,self,"localPatternChars","Ljava/lang/String;",&v);
  (dvm_set_field)(vm,copy,"localPatternChars","Ljava/lang/String;",v);
  dvm_unpin(vm,copy);
  if (!ok) return false;
  RETL(copy);
}
static const struct rt_field rt_dfs_fields[] = {
  {"eras","[Ljava/lang/String;"},{"months","[Ljava/lang/String;"},
  {"shortMonths","[Ljava/lang/String;"},{"weekdays","[Ljava/lang/String;"},
  {"shortWeekdays","[Ljava/lang/String;"},{"ampms","[Ljava/lang/String;"},
  {"localPatternChars","Ljava/lang/String;"},F_END
};
#define DFS_PAIR(name) M("get" name,"()[Ljava/lang/String;",dfs_array), M("set" name,"([Ljava/lang/String;)V",dfs_array)
static const struct rt_method rt_dfs[] = {
  M("<init>","()V",dfs_init), M("<init>","(Ljava/util/Locale;)V",dfs_init),
  SM("getInstance","()Ljava/text/DateFormatSymbols;",dfs_instance),
  SM("getInstance","(Ljava/util/Locale;)Ljava/text/DateFormatSymbols;",dfs_instance),
  DFS_PAIR("Eras"),DFS_PAIR("Months"),DFS_PAIR("ShortMonths"),
  DFS_PAIR("Weekdays"),DFS_PAIR("ShortWeekdays"),DFS_PAIR("AmPmStrings"),
  M("getLocalPatternChars","()Ljava/lang/String;",dfs_pattern),
  M("setLocalPatternChars","(Ljava/lang/String;)V",dfs_pattern),
  M("clone","()Ljava/lang/Object;",dfs_clone), M_END
};
#undef DFS_PAIR
static bool format_object_string(struct dvm *,dvm_ref,const union dvm_value *,int,union dvm_value *);
static const struct rt_method rt_format[] = {
  M("<init>","()V",o_init),M("format","(Ljava/lang/Object;)Ljava/lang/String;",format_object_string),
  M("clone","()Ljava/lang/Object;",o_clone),M_END
};

/* --- java.text.SimpleDateFormat ----------------------------------------- */

static const char *const kMonths[] = { "January", "February", "March", "April",
                                       "May", "June", "July", "August", "September", "October", "November",
                                       "December"
                                     };
static const char *const kDays[] = { "Sunday", "Monday", "Tuesday",
                                     "Wednesday", "Thursday", "Friday", "Saturday"
                                   };

static bool date_locale_name(struct dvm *vm,dvm_ref locale,char *name,size_t size)
{
  union dvm_value text= {0};
  if (!locale) {
    dvm__throw(vm,"java/lang/NullPointerException","locale");
    return false;
  }
  if (!loc_toString(vm,locale,NULL,0,&text)) return false;
  const char *value=dvm_string_utf8(vm,text.l);
  snprintf(name,size,"%s",value && *value ? value : "root");
  return true;
}

static const char *date_time_pattern(char *locale,int date_style,int time_style)
{
  for (;;) {
    size_t lo=0,hi=sizeof date_time_pattern_locales/sizeof *date_time_pattern_locales;
    while (lo<hi) {
      size_t mid=lo+(hi-lo)/2;
      int cmp=strcmp(locale,date_time_pattern_locales[mid].locale);
      if (!cmp) return date_time_pattern_rows[date_time_pattern_locales[mid].row]
                         [date_style<0 ? time_style : 4+date_style*4+time_style];
      if (cmp<0) hi=mid;
      else lo=mid+1;
    }
    char *end=strrchr(locale,'_');
    if (end) *end=0;
    else if (strcmp(locale,"root")) strcpy(locale,"root");
    else return NULL;
  }
}

static bool sdf_init(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)out;
  if (nargs && !ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","pattern");
    return false;
  }
  union dvm_value locale= {0};
  if (nargs>1) locale=args[1];
  else if (!loc_getDefault(vm,0,NULL,0,&locale)) return false;
  dvm_ref calendar=dvm_new_object(vm,dvm_find_class(vm,"java/util/GregorianCalendar"));
  if (!calendar || !cal_initialize(vm,calendar,0,locale.l,false)) return false;
  (dvm_set_field)(vm,self,"calendar","Ljava/util/Calendar;",(union dvm_value) {
    .l=calendar
  });
  (dvm_set_field)(vm,self,"locale","Ljava/util/Locale;",locale);
  union dvm_value v = {0};
  if (nargs) v=ARG(0);
  else {
    char name[256];
    if (!date_locale_name(vm,locale.l,name,sizeof name)) return false;
    const char *pattern=date_time_pattern(name,3,3);
    if (!pattern || !(v.l=dvm_new_string(vm,pattern))) return false;
  }
  (void)(dvm_set_field)(vm, self, "pattern", "Ljava/lang/String;", v);
  RETV();
}

static bool sdf_applyPattern(struct dvm *vm, dvm_ref self,
                             const union dvm_value *args, int nargs,
                             union dvm_value *out)
{
  (void)nargs;
  if (!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","pattern");
    return false;
  }
  (dvm_set_field)(vm,self,"pattern","Ljava/lang/String;",ARG(0));
  RETV();
}

/* Formats one run of a repeated pattern letter. */
static void sdf_field(struct rt_bytes *b, char c, int n, const struct tm *tm,
                      int32_t sub_ms, int32_t off_secs)
{
  char buf[64];
  /* A run longer than the widest field is a malformed pattern; clamping keeps
   * the zero padding from running off the end of buf. */
  if (n > 16) n = 16;
  switch (c) {
  case 'y': {
    int y = tm->tm_year + 1900;
    if (n == 2) snprintf(buf, sizeof buf, "%02d", y % 100);
    else snprintf(buf, sizeof buf, "%0*d", n, y);
    break;
  }
  case 'M':
    if (n >= 4) snprintf(buf, sizeof buf, "%s", kMonths[tm->tm_mon % 12]);
    else if (n == 3) snprintf(buf, sizeof buf, "%.3s", kMonths[tm->tm_mon % 12]);
    else snprintf(buf, sizeof buf, "%0*d", n, tm->tm_mon + 1);
    break;
  case 'd':
    snprintf(buf, sizeof buf, "%0*d", n, tm->tm_mday);
    break;
  case 'D':
    snprintf(buf, sizeof buf, "%0*d", n, tm->tm_yday + 1);
    break;
  case 'H':
    snprintf(buf, sizeof buf, "%0*d", n, tm->tm_hour);
    break;
  case 'k':
    snprintf(buf, sizeof buf, "%0*d", n, tm->tm_hour ? tm->tm_hour : 24);
    break;
  case 'h':
    snprintf(buf, sizeof buf, "%0*d", n, tm->tm_hour % 12 ? tm->tm_hour % 12 : 12);
    break;
  case 'K':
    snprintf(buf, sizeof buf, "%0*d", n, tm->tm_hour % 12);
    break;
  case 'm':
    snprintf(buf, sizeof buf, "%0*d", n, tm->tm_min);
    break;
  case 's':
    snprintf(buf, sizeof buf, "%0*d", n, tm->tm_sec);
    break;
  case 'S':
    snprintf(buf, sizeof buf, "%0*d", n, sub_ms);
    break;
  case 'a':
    snprintf(buf, sizeof buf, "%s", tm->tm_hour < 12 ? "AM" : "PM");
    break;
  case 'E':
    if (n >= 4) snprintf(buf, sizeof buf, "%s", kDays[tm->tm_wday % 7]);
    else snprintf(buf, sizeof buf, "%.3s", kDays[tm->tm_wday % 7]);
    break;
  case 'z':
    snprintf(buf, sizeof buf, "%s", time_zone_label(tm));
    break;
  case 'Z': {
    int m = off_secs / 60;
    snprintf(buf, sizeof buf, "%c%02d%02d", m < 0 ? '-' : '+',
             abs(m) / 60, abs(m) % 60);
    break;
  }
  case 'X': {
    int m = off_secs / 60;
    if (!m && n < 3) snprintf(buf, sizeof buf, "Z");
    else if (n >= 3) snprintf(buf, sizeof buf, "%c%02d:%02d",
                                m < 0 ? '-' : '+', abs(m) / 60, abs(m) % 60);
    else snprintf(buf, sizeof buf, "%c%02d%02d", m < 0 ? '-' : '+',
                    abs(m) / 60, abs(m) % 60);
    break;
  }
  case 'G':
    snprintf(buf, sizeof buf, "AD");
    break;
  default:
    /* An unmodelled letter renders as itself, repeated, so the output stays
     * the length the caller laid out. */
    for (int i = 0; i < n && i < (int)sizeof buf - 1; ++i) buf[i] = c;
    buf[n < (int)sizeof buf ? n : (int)sizeof buf - 1] = '\0';
    break;
  }
  bytes_append(b, buf, strlen(buf));
}

static size_t date_weekday_locale(char *id)
{
  for (;;) {
    size_t lo = 0, hi = sizeof date_weekday_locales / sizeof date_weekday_locales[0];
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      int cmp = strcmp(id, date_weekday_locales[mid].locale);
      if (!cmp) return mid;
      if (cmp < 0) hi = mid;
      else lo = mid + 1;
    }
    char *end = strrchr(id, '_');
    if (end) *end = 0;
    else if (strcmp(id, "root")) strcpy(id, "root");
    else return 0;
  }
}

static const char *const *date_standalone_months(const char *locale)
{
  char name[256];
  snprintf(name,sizeof name,"%s",locale);
  for(;;) {
    size_t lo=0,hi=sizeof date_standalone_month_locales/sizeof *date_standalone_month_locales;
    while(lo<hi) {
      size_t mid=lo+(hi-lo)/2;
      int cmp=strcmp(name,date_standalone_month_locales[mid].locale);
      if(!cmp) {
        int row=date_standalone_month_locales[mid].row;
        return row<0 ? date_standalone_month_rows[-row-1] : date_symbol_rows[row]+2;
      }
      if(cmp<0)hi=mid;
      else lo=mid+1;
    }
    char *end=strrchr(name,'_');
    if(end)*end=0;
    else if(strcmp(name,"root"))strcpy(name,"root");
    else return NULL;
  }
}
enum { DATE_CAP_NONE, DATE_CAP_MIDDLE, DATE_CAP_BEGINNING, DATE_CAP_UI, DATE_CAP_STANDALONE };

static void date_append_word(struct rt_bytes *out, const char *word, bool title)
{
  size_t bytes = strlen(word);
  if (title && bytes) {
    size_t span = 1;
    while (span < bytes && span < 4 && ((unsigned char)word[span] & 0xc0) == 0x80) ++span;
    uint16_t units[2];
    size_t n = jcs_wtf8_to_utf16(word, span, units);
    if (n == 1 && luna_uc_lowercase(units[0])) {
      units[0] = (uint16_t)luna_uc_title(units[0]);
      char utf8[4];
      n = jcs_utf16_to_wtf8(units, 1, utf8);
      bytes_append(out, utf8, n);
      word += span;
      bytes -= span;
    }
  }
  bytes_append(out, word, bytes);
}

/* Renders a broken-down time through a date/time pattern.  java.time formats
 * the same letters as SimpleDateFormat does, so both go through here. */
static void time_render(struct rt_bytes *b, const char *pat,
                        const struct tm *tm, int32_t sub_ms, int32_t off_secs,
                        const char *const *symbols,unsigned zero,int era, char *locale, int caps)
{
  bool first = true;
  size_t weekday = 0;
  unsigned flags = 0;
  if (locale) {
    char id[256];
    snprintf(id, sizeof id, "%s", locale);
    weekday = date_weekday_locale(id);
    flags = date_weekday_locales[weekday].caps;
  }
  for (const char *p = pat; p && *p;) {
    if (*p == '\'') {           /* quoted literal; '' is one quote */
      ++p;
      if (*p == '\'') {
        bytes_append(b, "'", 1);
        ++p;
        continue;
      }
      while (*p && *p != '\'') {
        bytes_append(b, p, 1);
        ++p;
      }
      if (*p) ++p;
      continue;
    }
    if (!isalpha((unsigned char)*p)) {
      bytes_append(b, p, 1);
      ++p;
      continue;
    }
    char c = *p;
    int n = 0;
    while (p[n] == c) ++n;
    const char *word = NULL;
    int field = -1;
    if ((c == 'M' || c == 'L') && n >= 3) {
      const char *const *standalone = c == 'L' && locale && n == 4 ? date_standalone_months(locale) : NULL;
      word = standalone ? standalone[tm->tm_mon] : symbols[(n >= 4 ? 2 : 15) + tm->tm_mon];
      if (n < 5) field = c == 'L' ? 1 : 0;
    } else if (c == 'E' || (locale && (c == 'e' || c == 'c') && n >= 3)) {
      if (locale) {
        int width = (n < 4 ? 2 : n == 4 ? 0 : 4) + (c == 'c');
        word = date_weekday_rows[date_weekday_locales[weekday].widths[width]][tm->tm_wday];
      } else word = symbols[(n >= 4 ? 28 : 36) + tm->tm_wday + 1];
      if (n < 5) field = c == 'c' ? 3 : 2;
    } else if (c == 'a') word = symbols[44 + (tm->tm_hour >= 12)];
    else if (c == 'G') {
      word = symbols[era != 0];
      if (n < 5) field = n == 4 ? 5 : 4;
    }
    if (word) {
      bool title = first && (caps == DATE_CAP_BEGINNING ||
        (field >= 0 && caps >= DATE_CAP_UI && (flags & (1u << (2 * field + caps - DATE_CAP_UI)))));
      date_append_word(b, word, title);
    }
    else if (zero=='0' || c=='z' || c=='Z' || c=='X')
      sdf_field(b,c=='L' ? 'M' : c,n,tm,sub_ms,off_secs);
    else {
      unsigned char storage[64];
      struct rt_bytes field= {.p=storage,.cap=sizeof storage};
      sdf_field(&field,c=='L' ? 'M' : c,n,tm,sub_ms,off_secs);
      for (size_t k=0; k<field.len; ++k) {
        unsigned ch=field.p[k];
        if (zero!='0' && ch>='0' && ch<='9' && c!='z' && c!='Z' && c!='X') {
          unsigned cp=zero+ch-'0';
          uint16_t units[2];
          size_t count=1;
          if (cp>0xffff) {
            cp-=0x10000;
            units[0]=(uint16_t)(0xd800+(cp>>10));
            units[1]=(uint16_t)(0xdc00+(cp&1023));
            count=2;
          }
          else units[0]=(uint16_t)cp;
          char text[6];
          size_t length=jcs_utf16_to_wtf8(units,count,text);
          bytes_append(b,text,length);
        } else bytes_append(b,field.p+k,1);
      }
      if (field.p!=storage) free(field.p);
    }
    first = false;
    p += n;
  }
}

static const char *sdf_calendar_desc(struct dvm *vm,dvm_ref self)
{
  return cal_icu(vm,self) ? "Landroid/icu/util/Calendar;" : "Ljava/util/Calendar;";
}
static bool sdf_format(struct dvm *vm, dvm_ref self,
                       const union dvm_value *args, int nargs,
                       union dvm_value *out)
{
  (void)nargs;
  union dvm_value pv = { 0 };
  (void)(dvm_get_field)(vm, self, "pattern", "Ljava/lang/String;", &pv);
  const char *pat = pv.l ? dvm_string_utf8(vm, pv.l) : "";
  if (!pat) pat = "";

  int64_t ms = now_millis();
  if (ARG(0).l) {
    struct dvm_class *c = dvm_object_class(vm, ARG(0).l);
    /* format(Date) and format(Long) both appear in app code. */
    if (c && (!strcmp(c->name, "java/lang/Long") ||
              !strcmp(c->name, "java/lang/Integer")))
      ms = box_get(vm, ARG(0).l).j;
    else
      ms = time_millis(vm, ARG(0).l);
  }
  union dvm_value calendar= {0};
  (dvm_get_field)(vm,self,"calendar",sdf_calendar_desc(vm,self),&calendar);
  struct cal_zone_context context;
  struct lc_zone zone;
  struct lc_calendar *state=cal_state(vm,calendar.l,&context,&zone);
  if (!state || !cal_error(vm,lc_set_millis(state,ms))) return false;
  int32_t ignored;
  if (!cal_error(vm,lc_get(state,&zone,LC_YEAR,&ignored))) return false;
  const int32_t *fields=state->fields;
  struct tm tm= {0};
  tm.tm_year=fields[LC_YEAR]-1900;
  tm.tm_mon=fields[LC_MONTH];
  tm.tm_mday=fields[LC_DATE];
  tm.tm_yday=fields[LC_DAY_OF_YEAR]-1;
  tm.tm_wday=fields[LC_DAY_OF_WEEK]-1;
  tm.tm_hour=fields[LC_HOUR_OF_DAY];
  tm.tm_min=fields[LC_MINUTE];
  tm.tm_sec=fields[LC_SECOND];
  tm.tm_isdst=fields[LC_DST_OFFSET]!=0;
  int32_t sub=fields[LC_MILLISECOND],off=(fields[LC_ZONE_OFFSET]+fields[LC_DST_OFFSET])/1000;
#ifdef _WIN32
  time_zone_offset=off;
  snprintf(time_zone_display,sizeof time_zone_display,"%s",context.id);
#else
  tm.tm_gmtoff=off;
  tm.tm_zone=context.id;
#endif

  struct rt_bytes b = { 0 };
  union dvm_value locale= {0};
  (dvm_get_field)(vm,self,"locale","Ljava/util/Locale;",&locale);
  if (!locale.l && !loc_getDefault(vm,0,NULL,0,&locale)) return false;
  char name[256];
  if (!date_locale_name(vm,locale.l,name,sizeof name)) return false;
  const struct date_symbol_locale data = dfs_locale(name);
  unsigned zero = date_pattern_rows[data.patterns].zero;
  bool icu = cal_icu(vm,self);
  int caps = DATE_CAP_NONE;
  if (icu) {
    union dvm_value digits = {0}, context_value = {0};
    if ((dvm_get_field)(vm,self,"zero","I",&digits) && digits.u) zero = digits.u;
    (void)(dvm_get_field)(vm,self,"capitalization","I",&context_value);
    caps = context_value.i;
  }
  time_render(&b,pat,&tm,sub,off,date_symbol_rows[data.symbols],zero,fields[LC_ERA],
              icu ? name : NULL,caps);
  dvm_ref s = dvm_new_string_n(vm, b.p ? (const char *)b.p : "", b.len);
  free(b.p);
  RETL(s);
}

static bool sdf_setTimeZone(struct dvm *vm, dvm_ref self,
                            const union dvm_value *args, int nargs,
                            union dvm_value *out)
{
  union dvm_value calendar= {0};
  (dvm_get_field)(vm,self,"calendar",sdf_calendar_desc(vm,self),&calendar);
  return cal_setTimeZone(vm,calendar.l,args,nargs,out);
}

static bool sdf_getTimeZone(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value calendar= {0};
  (dvm_get_field)(vm,self,"calendar",sdf_calendar_desc(vm,self),&calendar);
  return cal_getTimeZone(vm,calendar.l,args,nargs,out);
}

static bool sdf_calendar(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  if (nargs) {
    if (!ARG(0).l) {
      dvm__throw(vm,"java/lang/NullPointerException","calendar");
      return false;
    }
    (dvm_set_field)(vm,self,"calendar",sdf_calendar_desc(vm,self),ARG(0));
    RETV();
  }
  union dvm_value calendar= {0};
  (dvm_get_field)(vm,self,"calendar",sdf_calendar_desc(vm,self),&calendar);
  RETL(calendar.l);
}
static bool sdf_lenient(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value calendar= {0};
  (dvm_get_field)(vm,self,"calendar","Ljava/util/Calendar;",&calendar);
  return cal_attribute(vm,calendar.l,args,nargs,out);
}

/* parse() reads back what format() writes, for the numeric fields.  Anything
 * it cannot place is skipped, so a pattern this does not model yields the
 * fields it did recognise rather than nothing. */
static bool sdf_parse(struct dvm *vm, dvm_ref self,
                      const union dvm_value *args, int nargs,
                      union dvm_value *out)
{
  (void)nargs;
  union dvm_value pv = { 0 };
  (void)(dvm_get_field)(vm, self, "pattern", "Ljava/lang/String;", &pv);
  const char *pat = pv.l ? dvm_string_utf8(vm, pv.l) : "";
  const char *s = ARG(0).l ? dvm_string_utf8(vm, ARG(0).l) : NULL;
  const size_t slen = ARG(0).l ? dvm_string_utf8_length(vm, ARG(0).l) : 0;
  if (!pat || !s) {
    dvm__throw(vm, "java/text/ParseException", "unparseable date");
    return false;
  }

  struct tm tm;
  memset(&tm, 0, sizeof tm);
  tm.tm_year = 70;
  tm.tm_mday = 1;
  int32_t sub = 0;
  const char *in = s;
  const char *in_end = s + slen;
  for (const char *p = pat; *p && in < in_end;) {
    if (*p == '\'') {
      ++p;
      if (*p == '\'') {
        ++p;
        if (*in == '\'') ++in;
        continue;
      }
      while (*p && *p != '\'') {
        if (in < in_end) ++in;
        ++p;
      }
      if (*p) ++p;
      continue;
    }
    if (!isalpha((unsigned char)*p)) {
      ++p;
      if (*in) ++in;
      continue;
    }
    char c = *p;
    int n = 0;
    while (p[n] == c) ++n;
    p += n;

    while (in < in_end && !isdigit((unsigned char)*in) &&
           (c == 'y' || c == 'M' || c == 'd' || c == 'H' || c == 'h' ||
            c == 'm' || c == 's' || c == 'S'))
      ++in;
    const char *digits = in;
    long v = 0;
    while (in < in_end && isdigit((unsigned char)*in)) {
      const int digit = *in++ - '0';
      if (v <= (LONG_MAX - digit) / 10) v = v * 10 + digit;
      else v = LONG_MAX;
    }
    if (in == digits) {
      if (in < in_end) ++in;
      else break;
      continue;
    }
    switch (c) {
    case 'y':
      tm.tm_year = (int)(v < 100 ? v + 2000 : v) - 1900;
      break;
    case 'M':
      tm.tm_mon = (int)v - 1;
      break;
    case 'd':
      tm.tm_mday = (int)v;
      break;
    case 'H':
    case 'h':
    case 'k':
    case 'K':
      tm.tm_hour = (int)v;
      break;
    case 'm':
      tm.tm_min = (int)v;
      break;
    case 's':
      tm.tm_sec = (int)v;
      break;
    case 'S':
      sub = (int32_t)v;
      break;
    default:
      break;
    }
  }

  union dvm_value calendar= {0};
  (dvm_get_field)(vm,self,"calendar","Ljava/util/Calendar;",&calendar);
  struct cal_zone_context context;
  struct lc_zone zone;
  struct lc_calendar *state=cal_state(vm,calendar.l,&context,&zone);
  if(!state) return false;
  lc_clear(state,&zone,-1);
  const int fields[]= {LC_YEAR,LC_MONTH,LC_DATE,LC_HOUR_OF_DAY,LC_MINUTE,LC_SECOND,LC_MILLISECOND};
  const int32_t values[]= {tm.tm_year+1900,tm.tm_mon,tm.tm_mday,tm.tm_hour,tm.tm_min,tm.tm_sec,sub};
  for(unsigned i=0; i<sizeof fields/sizeof fields[0]; ++i) lc_set(state,&zone,fields[i],values[i]);
  int64_t millis;
  if(lc_get_millis(state,&zone,&millis)!=LC_OK) {
    dvm__throw(vm,"java/text/ParseException","Invalid calendar date");
    return false;
  }
  struct dvm_class *dc = dvm__class_by_desc(vm, "Ljava/util/Date;");
  dvm_ref d = dc ? dvm_new_object(vm, dc) : 0;
  if (d) time_set_millis(vm, d, millis);
  RETL(d);
}

/* Defined with the rest of java.time below; Date is the doorway into it. */
static bool date_toInstant(struct dvm *vm, dvm_ref self,
                           const union dvm_value *args, int nargs,
                           union dvm_value *out);

/* DateFormat style factories use generated CLDR data and create independent
 * mutable SimpleDateFormat/Calendar objects on every call. */
static bool date_instance(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                          int nargs,union dvm_value *out)
{
  (void)self;
  int style=nargs ? ARG(0).i : 2;
  if (style<0 || style>3) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","Invalid date style %d",style);
    return false;
  }
  union dvm_value locale= {0};
  if (nargs>1) locale=ARG(1);
  else if (!loc_getDefault(vm,0,NULL,0,&locale)) return false;
  char name[256];
  if (!date_locale_name(vm,locale.l,name,sizeof name)) return false;
  unsigned row=dfs_locale(name).patterns;
  dvm_ref format=dvm_new_object(vm,dvm_find_class(vm,"java/text/SimpleDateFormat"));
  if (!format) return false;
  dvm_pin(vm,format);
  union dvm_value init[]= {{.l=dvm_new_string(vm,date_pattern_rows[row].styles[style])},locale};
  bool good=init[0].l && sdf_init(vm,format,init,2,out);
  dvm_unpin(vm,format);
  if (!good) return false;
  RETL(format);
}
static bool date_time_instance_impl(struct dvm *vm,int date_style,int time_style,
                                    dvm_ref locale,union dvm_value *out)
{
  if (date_style < -1 || date_style>3 || time_style<0 || time_style>3) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","Invalid date/time style");
    return false;
  }
  char name[256];
  if (!date_locale_name(vm,locale,name,sizeof name)) return false;
  const char *pattern=date_time_pattern(name,date_style,time_style);
  if (!pattern) return false;
  dvm_ref format=dvm_new_object(vm,dvm_find_class(vm,"java/text/SimpleDateFormat"));
  if (!format) return false;
  dvm_pin(vm,format);
  union dvm_value init[]= {{.l=dvm_new_string(vm,pattern)},{.l=locale}};
  bool good=init[0].l && sdf_init(vm,format,init,2,out);
  dvm_unpin(vm,format);
  if (!good) return false;
  RETL(format);
}
static bool time_instance(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                          int nargs,union dvm_value *out)
{
  (void)self;
  union dvm_value locale= {0};
  if (nargs>1) locale=ARG(1);
  else if (!loc_getDefault(vm,0,NULL,0,&locale)) return false;
  return date_time_instance_impl(vm,-1,nargs ? ARG(0).i : 2,locale.l,out);
}
static bool date_time_instance(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                               int nargs,union dvm_value *out)
{
  (void)self;
  union dvm_value locale= {0};
  if (nargs>2) locale=ARG(2);
  else if (!loc_getDefault(vm,0,NULL,0,&locale)) return false;
  int date_style=nargs ? ARG(0).i : 2;
  if (date_style<0) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","Invalid date style");
    return false;
  }
  return date_time_instance_impl(vm,date_style,nargs ? ARG(1).i : 2,locale.l,out);
}
static bool date_default_instance(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                                  int nargs,union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  union dvm_value locale= {0};
  if (!loc_getDefault(vm,0,NULL,0,&locale)) return false;
  return date_time_instance_impl(vm,3,3,locale.l,out);
}
static bool am_vcall(struct dvm *, dvm_ref, const char *, const char *,
                     const union dvm_value *, int, union dvm_value *);
static const char *rt_charseq_utf8(struct dvm *vm, dvm_ref cs);
/* The locale of a Context's Configuration, else the default one. */
static bool android_context_locale(struct dvm *vm,dvm_ref context,union dvm_value *locale)
{
  if (!context) {
    dvm__throw(vm,"java/lang/NullPointerException","context");
    return false;
  }
  union dvm_value resources= {0},configuration= {0};
  *locale=(union dvm_value) {0};
  if (!am_vcall(vm,context,"getResources","()Landroid/content/res/Resources;",NULL,0,&resources) ||
      !am_vcall(vm,resources.l,"getConfiguration","()Landroid/content/res/Configuration;",NULL,0,&configuration)) return false;
  (dvm_get_field)(vm,configuration.l,"locale","Ljava/util/Locale;",locale);
  return locale->l || loc_getDefault(vm,0,NULL,0,locale);
}
/* DateFormat.format(pattern, time): android.text.format.DateFormat's pattern
 * letters are SimpleDateFormat's (a h H k K m s y M L d E c z Z, 'quotes'), so the
 * pattern is run through one, in the default locale as the platform does. */
/* Formats `millis` with a SimpleDateFormat pattern in the default locale. */
static bool android_format_millis(struct dvm *vm,const char *pattern,int64_t millis,union dvm_value *out)
{
  union dvm_value date= {0},locale= {0};
  dvm_ref d=dvm_new_object(vm,dvm_find_class(vm,"java/util/Date"));
  if (!d) return false;
  dvm_pin(vm,d);
  union dvm_value ms= {.j=millis},ignored= {0};
  const bool made=am_vcall(vm,d,"<init>","(J)V",&ms,1,&ignored);
  dvm_unpin(vm,d);
  if (!made) return false;
  date.l=d;
  dvm_pin(vm,d);
  bool ok=loc_getDefault(vm,0,NULL,0,&locale);
  dvm_ref format=ok ? dvm_new_object(vm,dvm_find_class(vm,"java/text/SimpleDateFormat")) : 0;
  if (format) dvm_pin(vm,format);
  union dvm_value init[]= {{.l=format ? dvm_new_string(vm,pattern) : 0},locale};
  ok=format && init[0].l && sdf_init(vm,format,init,2,&ignored);
  union dvm_value text= {0};
  if (ok) ok=am_vcall(vm,format,"format","(Ljava/util/Date;)Ljava/lang/String;",&date,1,&text);
  if (format) dvm_unpin(vm,format);
  dvm_unpin(vm,d);
  if (!ok) return false;
  out->l=text.l;
  return true;
}
/* DateFormat.format(pattern, time): android.text.format.DateFormat's pattern
 * letters are SimpleDateFormat's (a h H k K m s y M L d E c z Z, 'quotes'), so the
 * pattern is run through one, in the default locale as the platform does. */
static bool android_date_format_text(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                                     int nargs,union dvm_value *out)
{
  (void)self;
  (void)nargs;
  const char *pattern=ARG(0).l ? rt_charseq_utf8(vm,ARG(0).l) : NULL;
  const char *sig=builtin_sig(vm);
  const bool millis=strstr(sig,";J)")!=NULL;
  if (!pattern || (!millis && !ARG(1).l)) {
    dvm__throw(vm,"java/lang/NullPointerException",pattern ? "inDate" : "inFormat");
    return false;
  }
  if (millis) return android_format_millis(vm,pattern,ARG(1).j,out);
  union dvm_value date=ARG(1),ms= {0};
  if (strstr(sig,"Calendar;)") && !am_vcall(vm,ARG(1).l,"getTime","()Ljava/util/Date;",NULL,0,&date)) return false;
  if (!am_vcall(vm,date.l,"getTime","()J",NULL,0,&ms)) return false;
  return android_format_millis(vm,pattern,ms.j,out);
}
/* is24HourFormat(): the "time_12_24" setting, else what the locale's own short
 * time pattern uses (H or k for a 24-hour clock). */
static bool android_is_24_hour(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                               int nargs,union dvm_value *out)
{
  (void)self;
  (void)nargs;
  union dvm_value locale= {0},time_format= {0};
  if (!android_context_locale(vm,ARG(0).l,&locale)) return false;
  const int style=3;
  if (!date_time_instance_impl(vm,-1,style,locale.l,&time_format)) return false;
  union dvm_value pattern= {0};
  if (!am_vcall(vm,time_format.l,"toPattern","()Ljava/lang/String;",NULL,0,&pattern)) return false;
  const char *p=pattern.l ? dvm_string_utf8(vm,pattern.l) : NULL;
  bool in_quote=false,h24=false;
  for (; p && *p; ++p) {
    if (*p=='\'') in_quote=!in_quote;
    else if (!in_quote && (*p=='H' || *p=='k')) h24=true;
  }
  RETI(h24);
}
/* getTimeFormat(Context): the locale's short time pattern. */
static bool android_clock_format(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                                 int nargs,union dvm_value *out)
{
  (void)self;
  (void)nargs;
  union dvm_value locale= {0};
  if (!android_context_locale(vm,ARG(0).l,&locale)) return false;
  return date_time_instance_impl(vm,-1,3,locale.l,out);
}
static bool android_date_instance(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                                  int nargs,union dvm_value *out)
{
  (void)self;
  (void)nargs;
  union dvm_value locale= {0};
  if (!android_context_locale(vm,ARG(0).l,&locale)) return false;
  const char *name=builtin_name(vm);
  union dvm_value factory[]= {{.i=strstr(name,"Medium") ? 2 : strstr(name,"Long") ? 1 : 3},locale};
  return date_instance(vm,0,factory,2,out);
}
static bool sdf_toPattern(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                          int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  return (dvm_get_field)(vm,self,"pattern","Ljava/lang/String;",out);
}
static const struct rt_method rt_android_date_format[]= {
  SM("getDateFormat","(Landroid/content/Context;)Ljava/text/DateFormat;",android_date_instance),
  SM("getMediumDateFormat","(Landroid/content/Context;)Ljava/text/DateFormat;",android_date_instance),
  SM("getLongDateFormat","(Landroid/content/Context;)Ljava/text/DateFormat;",android_date_instance),
  SM("getTimeFormat","(Landroid/content/Context;)Ljava/text/DateFormat;",android_clock_format),
  SM("is24HourFormat","(Landroid/content/Context;)Z",android_is_24_hour),
  SM("format","(Ljava/lang/CharSequence;J)Ljava/lang/CharSequence;",android_date_format_text),
  SM("format","(Ljava/lang/CharSequence;Ljava/util/Date;)Ljava/lang/CharSequence;",android_date_format_text),
  SM("format","(Ljava/lang/CharSequence;Ljava/util/Calendar;)Ljava/lang/CharSequence;",android_date_format_text),
  M_END,
};

static const struct rt_field rt_time_fields[] = {
  { "millis", "J" }, { "zone", "Ljava/lang/String;" }, F_END
};

static const struct rt_field rt_sdf_fields[] = {
  { "pattern", "Ljava/lang/String;" },
  { "calendar", "Ljava/util/Calendar;" }, { "locale", "Ljava/util/Locale;" }, F_END
};

static bool date_from(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  if (!args[0].l) {
    dvm__throw(vm, "java/lang/NullPointerException", "instant");
    return false;
  }
  union dvm_value ms = {0};
  if (!jt_toEpochMilli(vm, args[0].l, NULL, 0, &ms)) return false;
  struct dvm_class *dc = dvm__class_by_desc(vm, "Ljava/util/Date;");
  dvm_ref d = dc ? dvm_new_object(vm, dc) : 0;
  if (!d) return false;
  time_set_millis(vm, d, ms.j);
  RETL(d);
}

static const struct rt_method rt_date[] = {
  SM("from","(Ljava/time/Instant;)Ljava/util/Date;",date_from),
  SM("parse","(Ljava/lang/String;)J",date_parse),
  M("<init>","(Ljava/lang/String;)V",date_init),
  M("<init>", "()V", date_init),
  M("<init>", "(J)V", date_init),
  M("<init>", "(III)V", date_init),
  M("<init>", "(IIIII)V", date_init),
  M("<init>", "(IIIIII)V", date_init),
  M("getTime", "()J", date_getTime),
  M("setTime", "(J)V", date_setTime),
  M("before", "(Ljava/util/Date;)Z", date_before),
  M("after", "(Ljava/util/Date;)Z", date_after),
  M("compareTo", "(Ljava/util/Date;)I", date_compareTo),
  M("compareTo", "(Ljava/lang/Object;)I", date_compareTo),
  M("equals", "(Ljava/lang/Object;)Z", date_equals),
  M("toString", "()Ljava/lang/String;", date_toString),
  M("toInstant", "()Ljava/time/Instant;", date_toInstant),
  M_END,
};

static const struct rt_method rt_timezone[] = {
  SM("getDefault", "()Ljava/util/TimeZone;", tz_getDefault),
  SM("getTimeZone", "(Ljava/lang/String;)Ljava/util/TimeZone;", tz_getTimeZone),
  SM("getAvailableIDs", "()[Ljava/lang/String;", tz_getAvailableIDs),
  M("getID", "()Ljava/lang/String;", tz_getID),
  M("getOffset", "(J)I", cal_tz_offset),
  M("getRawOffset", "()I", cal_tz_offset),
  M("inDaylightTime", "(Ljava/util/Date;)Z", tz_inDaylightTime),
  M("getDisplayName", "()Ljava/lang/String;", tz_getDisplayName),
  M("getDisplayName", "(ZI)Ljava/lang/String;", tz_getDisplayName),
  M_END,
};

static const struct rt_method rt_sdf[] = {
  SM("getInstance","()Ljava/text/DateFormat;",date_default_instance),
  SM("getTimeInstance","()Ljava/text/DateFormat;",time_instance),
  SM("getTimeInstance","(I)Ljava/text/DateFormat;",time_instance),
  SM("getTimeInstance","(ILjava/util/Locale;)Ljava/text/DateFormat;",time_instance),
  SM("getDateTimeInstance","()Ljava/text/DateFormat;",date_time_instance),
  SM("getDateTimeInstance","(II)Ljava/text/DateFormat;",date_time_instance),
  SM("getDateTimeInstance","(IILjava/util/Locale;)Ljava/text/DateFormat;",date_time_instance),
  SM("getDateInstance","()Ljava/text/DateFormat;",date_instance),
  SM("getDateInstance","(I)Ljava/text/DateFormat;",date_instance),
  SM("getDateInstance","(ILjava/util/Locale;)Ljava/text/DateFormat;",date_instance),
  M("toPattern","()Ljava/lang/String;",sdf_toPattern),
  M("<init>", "()V", sdf_init),
  M("<init>", "(Ljava/lang/String;)V", sdf_init),
  M("<init>", "(Ljava/lang/String;Ljava/util/Locale;)V", sdf_init),
  M("applyPattern", "(Ljava/lang/String;)V", sdf_applyPattern),
  M("format", "(Ljava/util/Date;)Ljava/lang/String;", sdf_format),
  M("format", "(Ljava/lang/Object;)Ljava/lang/String;", sdf_format),
  M("parse", "(Ljava/lang/String;)Ljava/util/Date;", sdf_parse),
  M("setTimeZone", "(Ljava/util/TimeZone;)V", sdf_setTimeZone),
  M("getTimeZone", "()Ljava/util/TimeZone;", sdf_getTimeZone),
  M("getCalendar", "()Ljava/util/Calendar;", sdf_calendar),
  M("setCalendar", "(Ljava/util/Calendar;)V", sdf_calendar),
  M("isLenient", "()Z", sdf_lenient),
  M("setLenient", "(Z)V", sdf_lenient),
  M_END,
};

/* ------------------------------------------------------------------------ *
 * java.time
 *
 * Firebase's HeartBeatInfoStorage.getFormattedDate() takes the API-24 branch on
 * this device, and that branch is one chain:
 *
 *   new Date(ms).toInstant().atOffset(ZoneOffset.UTC).toLocalDateTime()
 *   → DateTimeFormatter.ISO_LOCAL_DATE.format(…)
 *
 * With Date.toInstant() unresolved the chain answered null and the heartbeat
 * store wrote a null date into its own state.  Netmarble's Utils takes the same
 * LocalDateTime.format() step.
 *
 * Temporal values retain seconds, nanoseconds and an offset. LocalDateTime
 * keeps its wall-clock fields through that offset; arithmetic never scales
 * the entire supported date range to milliseconds.
 * ------------------------------------------------------------------------ */

static const struct rt_field rt_temporal_fields[] = {
  { "seconds", "J" }, { "nano", "I" }, { "offset", "I" }, F_END
};

static const struct rt_field rt_zone_offset_fields[] = {
  { "seconds", "I" }, F_END
};

static const struct rt_field rt_dtf_fields[] = {
  { "pattern", "Ljava/lang/String;" }, { "locale", "Ljava/util/Locale;" },
  { "decimalStyle", "Ljava/time/format/DecimalStyle;" }, F_END
};

static dvm_ref jt_new_parts(struct dvm *vm, const char *desc, int64_t seconds,
                            int32_t nano, int32_t off)
{
  struct dvm_class *c = dvm__class_by_desc(vm, desc);
  dvm_ref r = c ? dvm_new_object(vm, c) : 0;
  if (!r) return 0;
  (void)(dvm_set_field)(vm, r, "seconds", "J", (union dvm_value) {
    .j=seconds
  });
  (void)(dvm_set_field)(vm, r, "nano", "I", (union dvm_value) {
    .i=nano
  });
  (void)(dvm_set_field)(vm, r, "offset", "I", (union dvm_value) {
    .i=off
  });
  return r;
}

/* Millisecond sources (Date, the host clock) enter the same precise model. */
static dvm_ref jt_new(struct dvm *vm, const char *desc, int64_t ms, int32_t off)
{
  int64_t seconds = lc_floor(ms, 1000);
  int32_t nano = (int32_t)(ms % 1000);
  if (nano < 0) nano += 1000;
  return jt_new_parts(vm, desc, seconds, nano * 1000000, off);
}

static int64_t jt_seconds(struct dvm *vm, dvm_ref self)
{
  union dvm_value v = {0};
  (void)(dvm_get_field)(vm, self, "seconds", "J", &v);
  return v.j;
}

static int32_t jt_nano(struct dvm *vm, dvm_ref self)
{
  union dvm_value v = {0};
  (void)(dvm_get_field)(vm, self, "nano", "I", &v);
  return v.i;
}

static int32_t jt_offset(struct dvm *vm, dvm_ref self)
{
  union dvm_value v = {0};
  (void)(dvm_get_field)(vm, self, "offset", "I", &v);
  return v.i;
}

/* java.time uses the proleptic Gregorian calendar at every year, including
 * year zero. No host time_t or millisecond range limits enter this path. */
static void jt_break(struct dvm *vm, dvm_ref self, struct tm *tm,
                     int32_t *sub_ms, int32_t *off_secs)
{
  int32_t off = jt_offset(vm, self);
  int64_t wall = jt_seconds(vm, self) + off;
  int64_t day = lc_floor(wall, 86400);
  int64_t year;
  unsigned month, date;
  lc_day_civil(day + LC_EPOCH_JD, true, &year, &month, &date);
  int32_t tod = (int32_t)(wall - day * 86400);
  memset(tm, 0, sizeof *tm);
  tm->tm_year = (int)(year - 1900);
  tm->tm_mon = (int)month - 1;
  tm->tm_mday = (int)date;
  tm->tm_hour = tod / 3600;
  tm->tm_min = tod / 60 % 60;
  tm->tm_sec = tod % 60;
  tm->tm_yday = (int)(day + LC_EPOCH_JD - lc_civil_day(year, 1, 1, true));
  tm->tm_wday = (int)((day + 4) % 7);
  if (tm->tm_wday < 0) tm->tm_wday += 7;
  *sub_ms = jt_nano(vm, self) / 1000000;
  *off_secs = off;
}

static void jt_locale_id(struct dvm *vm, dvm_ref locale, char *id, size_t size)
{
  const char *language = locale ? loc_field_utf8(vm, locale, "language") : "";
  const char *script = locale ? loc_field_utf8(vm, locale, "script") : "";
  const char *region = locale ? loc_field_utf8(vm, locale, "country") : "";
  snprintf(id, size, "%s%s%s%s%s", *language ? language : "root",
           *script ? "_" : "", script, *region ? "_" : "", region);
}

static void jt_write_number(struct rt_bytes *out, const char *text, size_t size,
                            int zero, int positive, int negative)
{
  if (zero == '0' && positive == '+' && negative == '-') {
    bytes_append(out, text, size);
    return;
  }
  for (size_t i = 0; i < size; ++i) {
    unsigned char c = (unsigned char)text[i];
    uint16_t value = c >= '0' && c <= '9' ? (uint16_t)(zero + c - '0') :
                     c == '+' ? (uint16_t)positive : c == '-' ? (uint16_t)negative : c;
    char utf8[4];
    size_t n = jcs_utf16_to_wtf8(&value, 1, utf8);
    bytes_append(out, utf8, n);
  }
}

static dvm_ref jt_render(struct dvm *vm, dvm_ref temporal, dvm_ref formatter)
{
  if (!temporal || !formatter) {
    dvm__throw(vm, "java/lang/NullPointerException", "temporal or formatter");
    return 0;
  }
  union dvm_value pattern = {0}, locale = {0}, decimal = {0};
  (void)(dvm_get_field)(vm, formatter, "pattern", "Ljava/lang/String;", &pattern);
  (void)(dvm_get_field)(vm, formatter, "locale", "Ljava/util/Locale;", &locale);
  (void)(dvm_get_field)(vm, formatter, "decimalStyle", "Ljava/time/format/DecimalStyle;", &decimal);
  struct tm tm;
  int32_t sub = 0, off = 0;
  jt_break(vm, temporal, &tm, &sub, &off);
  int zero = '0', positive = '+', negative = '-';
  if (decimal.l) {
    union dvm_value digit = {0}, plus = {0}, minus = {0};
    (void)(dvm_get_field)(vm, decimal.l, "zeroDigit", "C", &digit);
    (void)(dvm_get_field)(vm, decimal.l, "positiveSign", "C", &plus);
    (void)(dvm_get_field)(vm, decimal.l, "negativeSign", "C", &minus);
    zero = digit.i;
    positive = plus.i;
    negative = minus.i;
  }
  char id[128];
  jt_locale_id(vm, locale.l, id, sizeof id);
  struct rt_bytes b = {0};
  const char *p = pattern.l ? dvm_string_utf8(vm, pattern.l) : "";
  while (p && *p) {
    if (*p == '\'') {
      ++p;
      if (*p == '\'') {
        bytes_append(&b, "'", 1);
        ++p;
        continue;
      }
      while (*p && *p != '\'') bytes_append(&b, p++, 1);
      if (*p) ++p;
      continue;
    }
    if (!isalpha((unsigned char)*p)) {
      bytes_append(&b, p++, 1);
      continue;
    }
    char c = *p;
    int n = 0;
    while (p[n] == c) ++n;
    const char *word = NULL;
    if ((c == 'M' || c == 'L') && n >= 3) {
      const char *const *names = c == 'L' && n >= 4 ? date_standalone_months(id) : NULL;
      if (!names) {
        char key[128];
        snprintf(key, sizeof key, "%s", id);
        names = date_symbol_rows[dfs_locale(key).symbols] + (n >= 4 ? 2 : 15);
      }
      word = names[tm.tm_mon];
    } else if (c == 'E' || ((c == 'e' || c == 'c') && n >= 3)) {
      int style = (n < 4 ? 2 : n == 4 ? 0 : 4) + (c == 'c');
      char key[128];
      snprintf(key, sizeof key, "%s", id);
      word = date_weekday_rows[date_weekday_locales[date_weekday_locale(key)].widths[style]][tm.tm_wday];
    } else if (c == 'a' || c == 'G') {
      char key[128];
      snprintf(key, sizeof key, "%s", id);
      unsigned row = dfs_locale(key).symbols;
      word = date_symbol_rows[row][c == 'a' ? 44 + (tm.tm_hour >= 12) : (tm.tm_year + 1900 > 0)];
    }

    if (word) bytes_append(&b, word, strlen(word));
    else if (c == 'S') {
      if (n > 9) {
        free(b.p);
        dvm__throw(vm, "java/lang/IllegalArgumentException", "fraction width");
        return 0;
      }
      char fraction[16];
      snprintf(fraction, sizeof fraction, "%09d", jt_nano(vm, temporal));
      jt_write_number(&b, fraction, (size_t)n, zero, positive, negative);
    } else if (c == 'u' || c == 'y') {
      int year = tm.tm_year + 1900;
      if (c == 'y' && year <= 0) year = 1 - year;
      char text[32];
      if (n == 2) snprintf(text, sizeof text, "%02d", abs(year) % 100);
      else {
        unsigned width = (unsigned)n;
        if (width > 16) width = 16;
        snprintf(text, sizeof text, "%s%0*d",
                 year < 0 ? "-" : (width >= 4 && year > 9999 ? "+" : ""), (int)width, abs(year));
      }
      jt_write_number(&b, text, strlen(text), zero, positive, negative);
    } else if (zero == '0' || !strchr("MLdDHkhKms", c)) {
      sdf_field(&b, c == 'L' ? 'M' : c, n, &tm, sub, off);
    } else {
      unsigned char storage[64];
      struct rt_bytes field = {.p=storage,.cap=sizeof storage};
      sdf_field(&field, c == 'L' ? 'M' : c, n, &tm, sub, off);
      jt_write_number(&b, (const char *)field.p, field.len, zero, positive, negative);
      if (field.p != storage) free(field.p);
    }
    p += n;
  }
  dvm_ref result = dvm_new_string_n(vm, b.p ? (const char *)b.p : "", b.len);
  free(b.p);
  return result;
}

static bool jt_format(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                      int nargs, union dvm_value *out)
{
  (void)nargs;
  dvm_ref text = jt_render(vm, self, ARG(0).l);
  if (!text) return false;
  RETL(text);
}

static bool dtf_format(struct dvm *vm, dvm_ref self,
                       const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)nargs;
  dvm_ref text = jt_render(vm, ARG(0).l, self);
  if (!text) return false;
  RETL(text);
}

static bool dtf_ofPattern(struct dvm *vm, dvm_ref self,
                          const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)self;
  union dvm_value locale = {0};
  if (nargs >= 2) locale = ARG(1);
  else if (!loc_getDefault(vm, 0, NULL, 0, &locale)) return false;
  if (!ARG(0).l || !locale.l) {
    dvm__throw(vm, "java/lang/NullPointerException", "pattern or locale");
    return false;
  }
  struct dvm_class *c = dvm__class_by_desc(vm, "Ljava/time/format/DateTimeFormatter;");
  dvm_ref formatter = c ? dvm_new_object(vm, c) : 0;
  if (!formatter) return false;
  (void)(dvm_set_field)(vm, formatter, "pattern", "Ljava/lang/String;", ARG(0));
  (void)(dvm_set_field)(vm, formatter, "locale", "Ljava/util/Locale;", locale);
  RETL(formatter);
}

static bool dtf_withDecimalStyle(struct dvm *vm, dvm_ref self,
                                 const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)nargs;
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "decimalStyle");
    return false;
  }
  union dvm_value style = {0}, pattern = {0}, locale = {0};
  (void)(dvm_get_field)(vm, self, "decimalStyle", "Ljava/time/format/DecimalStyle;", &style);
  if (style.l == ARG(0).l) RETL(self);
  (void)(dvm_get_field)(vm, self, "pattern", "Ljava/lang/String;", &pattern);
  (void)(dvm_get_field)(vm, self, "locale", "Ljava/util/Locale;", &locale);
  struct dvm_class *c = dvm_object_class(vm, self);
  dvm_ref formatter = c ? dvm_new_object(vm, c) : 0;
  if (!formatter) return false;
  (void)(dvm_set_field)(vm, formatter, "pattern", "Ljava/lang/String;", pattern);
  (void)(dvm_set_field)(vm, formatter, "locale", "Ljava/util/Locale;", locale);
  (void)(dvm_set_field)(vm, formatter, "decimalStyle", "Ljava/time/format/DecimalStyle;", ARG(0));
  RETL(formatter);
}

static bool dtf_withLocale(struct dvm *vm, dvm_ref self,
                           const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)nargs;
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "locale");
    return false;
  }
  union dvm_value pattern = {0}, locale = {0}, style = {0};
  (void)(dvm_get_field)(vm, self, "pattern", "Ljava/lang/String;", &pattern);
  (void)(dvm_get_field)(vm, self, "locale", "Ljava/util/Locale;", &locale);
  (void)(dvm_get_field)(vm, self, "decimalStyle", "Ljava/time/format/DecimalStyle;", &style);
  if (locale.l == ARG(0).l) RETL(self);
  struct dvm_class *c = dvm_object_class(vm, self);
  dvm_ref formatter = c ? dvm_new_object(vm, c) : 0;
  if (!formatter) return false;
  (void)(dvm_set_field)(vm, formatter, "pattern", "Ljava/lang/String;", pattern);
  (void)(dvm_set_field)(vm, formatter, "locale", "Ljava/util/Locale;", ARG(0));
  if (style.l) (void)(dvm_set_field)(vm, formatter, "decimalStyle", "Ljava/time/format/DecimalStyle;", style);
  RETL(formatter);
}

static bool dtf_withResolverStyle(struct dvm *vm, dvm_ref self,
                                  const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)vm; (void)args; (void)nargs;
  RETL(self);
}

static bool date_toInstant(struct dvm *vm, dvm_ref self,
                           const union dvm_value *args, int nargs,
                           union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETL(jt_new(vm, "Ljava/time/Instant;", time_millis(vm, self), 0));
}

static bool instant_now(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs,
                        union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  RETL(jt_new(vm, "Ljava/time/Instant;", now_millis(), 0));
}

static bool instant_ofEpochMilli(struct dvm *vm, dvm_ref self,
                                 const union dvm_value *args, int nargs,
                                 union dvm_value *out)
{
  (void)self;
  (void)nargs;
  RETL(jt_new(vm, "Ljava/time/Instant;", ARG(0).j, 0));
}

static bool instant_ofEpochSecond(struct dvm *vm, dvm_ref self,
                                  const union dvm_value *args, int nargs,
                                  union dvm_value *out)
{
  (void)self;
  int64_t adjustment = nargs > 1 ? ARG(1).j : 0;
  int64_t extra = lc_floor(adjustment, 1000000000);
  if ((extra > 0 && ARG(0).j > INT64_MAX - extra) ||
      (extra < 0 && ARG(0).j < INT64_MIN - extra)) {
    dvm__throw(vm, "java/lang/ArithmeticException", "instant seconds overflow");
    return false;
  }
  int64_t seconds = ARG(0).j + extra;
  if (seconds < INT64_C(-31557014167219200) || seconds > INT64_C(31556889864403199)) {
    dvm__throw(vm, "java/time/DateTimeException", "instant out of range");
    return false;
  }
  int32_t nano = (int32_t)(adjustment % 1000000000);
  if (nano < 0) nano += 1000000000;
  RETL(jt_new_parts(vm, "Ljava/time/Instant;", seconds, nano, 0));
}

static bool jt_toEpochMilli(struct dvm *vm, dvm_ref self,
                            const union dvm_value *args, int nargs,
                            union dvm_value *out)
{
  (void)args;
  (void)nargs;
  int64_t seconds = jt_seconds(vm, self), fraction = jt_nano(vm, self) / 1000000;
  /* Move a negative fraction into the preceding multiplication's range. */
  int64_t scaled = seconds < 0 ? seconds + 1 : seconds;
  if (seconds < 0) fraction -= 1000;
  if (scaled > INT64_MAX / 1000 || scaled < INT64_MIN / 1000) goto overflow;
  int64_t value = scaled * 1000;
  if ((fraction > 0 && value > INT64_MAX - fraction) ||
      (fraction < 0 && value < INT64_MIN - fraction)) goto overflow;
  RETJ(value + fraction);
overflow:
  dvm__throw(vm, "java/lang/ArithmeticException", "epoch milliseconds overflow");
  return false;
}

static bool jt_getEpochSecond(struct dvm *vm, dvm_ref self,
                              const union dvm_value *args, int nargs,
                              union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETJ(jt_seconds(vm, self));
}

static bool jt_getNano(struct dvm *vm, dvm_ref self,
                       const union dvm_value *args, int nargs,
                       union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETI(jt_nano(vm, self));
}

static bool jt_order(struct dvm *vm, dvm_ref self, dvm_ref other, int *order)
{
  if (!other) {
    dvm__throw(vm, "java/lang/NullPointerException", "other");
    return false;
  }
  struct dvm_class *c = dvm_object_class(vm, self);
  bool local = c && !strcmp(c->name, "java/time/LocalDateTime");
  int64_t a = jt_seconds(vm, self), b = jt_seconds(vm, other);
  if (local) {
    a += jt_offset(vm, self);
    b += jt_offset(vm, other);
  }
  int32_t na = jt_nano(vm, self), nb = jt_nano(vm, other);
  *order = a < b ? -1 : a > b ? 1 : na < nb ? -1 : na > nb ? 1 : 0;
  return true;
}

static bool jt_compareTo(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  (void)nargs;
  int order;
  if (!jt_order(vm, self, ARG(0).l, &order)) return false;
  RETI(order);
}

static bool jt_isBefore(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs,
                        union dvm_value *out)
{
  (void)nargs;
  int order;
  if (!jt_order(vm, self, ARG(0).l, &order)) return false;
  RETI(order < 0);
}

static bool jt_isAfter(struct dvm *vm, dvm_ref self,
                       const union dvm_value *args, int nargs,
                       union dvm_value *out)
{
  (void)nargs;
  int order;
  if (!jt_order(vm, self, ARG(0).l, &order)) return false;
  RETI(order > 0);
}

static dvm_ref zone_offset_new(struct dvm *vm, int32_t seconds)
{
  struct dvm_class *c = dvm__class_by_desc(vm, "Ljava/time/ZoneOffset;");
  dvm_ref z = c ? dvm_new_object(vm, c) : 0;
  if (z) {
    union dvm_value v = { .i = seconds };
    (void)(dvm_set_field)(vm, z, "seconds", "I", v);
  }
  return z;
}

static bool zoff_ofHours(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  (void)self;
  (void)nargs;
  if (ARG(0).i < -18 || ARG(0).i > 18) {
    dvm__throw(vm, "java/time/DateTimeException", "offset hours out of range");
    return false;
  }
  RETL(zone_offset_new(vm, ARG(0).i * 3600));
}

static bool zoff_ofTotalSeconds(struct dvm *vm, dvm_ref self,
                                const union dvm_value *args, int nargs,
                                union dvm_value *out)
{
  (void)self;
  (void)nargs;
  if (ARG(0).i < -64800 || ARG(0).i > 64800) {
    dvm__throw(vm, "java/time/DateTimeException", "offset seconds out of range");
    return false;
  }
  RETL(zone_offset_new(vm, ARG(0).i));
}

static int32_t zone_offset_seconds(struct dvm *vm, dvm_ref zone)
{
  union dvm_value v = { 0 };
  if (zone) (void)(dvm_get_field)(vm, zone, "seconds", "I", &v);
  return v.i;
}

static bool zoff_getTotalSeconds(struct dvm *vm, dvm_ref self,
                                 const union dvm_value *args, int nargs,
                                 union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETI(zone_offset_seconds(vm, self));
}

static void jt_offset_text(char *buf, size_t cap, int32_t off)
{
  if (!off) {
    snprintf(buf, cap, "Z");
    return;
  }
  int seconds = abs(off);
  int n = snprintf(buf, cap, "%c%02d:%02d", off < 0 ? '-' : '+', seconds / 3600, seconds / 60 % 60);
  if (seconds % 60 && n >= 0 && (size_t)n < cap)
    snprintf(buf + n, cap - (size_t)n, ":%02d", seconds % 60);
}

static bool zoff_toString(struct dvm *vm, dvm_ref self,
                          const union dvm_value *args, int nargs,
                          union dvm_value *out)
{
  (void)args;
  (void)nargs;
  char buf[20];
  jt_offset_text(buf, sizeof buf, zone_offset_seconds(vm, self));
  RETL(dvm_new_string(vm, buf));
}

/* Bounds are wall-clock seconds for -999999999-01-01 through
 * +999999999-12-31. Check before adding the offset to avoid C overflow. */
static bool jt_local_range(struct dvm *vm, int64_t seconds, int32_t off)
{
  int64_t min = (lc_civil_day(-999999999, 1, 1, true) - LC_EPOCH_JD) * 86400;
  int64_t max = (lc_civil_day(999999999, 12, 31, true) - LC_EPOCH_JD) * 86400 + 86399;
  if (seconds < min - off || seconds > max - off) {
    dvm__throw(vm, "java/time/DateTimeException", "local date-time out of range");
    return false;
  }
  return true;
}

static bool instant_atOffset(struct dvm *vm, dvm_ref self,
                             const union dvm_value *args, int nargs,
                             union dvm_value *out)
{
  (void)nargs;
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "offset");
    return false;
  }
  if (!jt_local_range(vm, jt_seconds(vm, self), zone_offset_seconds(vm, ARG(0).l))) return false;
  RETL(jt_new_parts(vm, "Ljava/time/OffsetDateTime;", jt_seconds(vm, self), jt_nano(vm, self),
                    zone_offset_seconds(vm, ARG(0).l)));
}

static bool odt_toInstant(struct dvm *vm, dvm_ref self,
                          const union dvm_value *args, int nargs,
                          union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETL(jt_new_parts(vm, "Ljava/time/Instant;", jt_seconds(vm, self), jt_nano(vm, self), 0));
}

/* toLocalDateTime() drops the offset from the value's identity but keeps the
 * wall-clock fields it produced, so the offset has to travel with it. */
static bool odt_toLocalDateTime(struct dvm *vm, dvm_ref self,
                                const union dvm_value *args, int nargs,
                                union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETL(jt_new_parts(vm, "Ljava/time/LocalDateTime;", jt_seconds(vm, self), jt_nano(vm, self),
                    jt_offset(vm, self)));
}

static bool odt_getOffset(struct dvm *vm, dvm_ref self,
                          const union dvm_value *args, int nargs,
                          union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETL(zone_offset_new(vm, jt_offset(vm, self)));
}

static bool ldt_ofEpochSecond(struct dvm *vm, dvm_ref self,
                              const union dvm_value *args, int nargs,
                              union dvm_value *out)
{
  (void)self;
  (void)nargs;
  if (!ARG(2).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "offset");
    return false;
  }
  if (ARG(1).i < 0 || ARG(1).i > 999999999) {
    dvm__throw(vm, "java/time/DateTimeException", "nano-of-second out of range");
    return false;
  }
  int32_t off = zone_offset_seconds(vm, ARG(2).l);
  if (!jt_local_range(vm, ARG(0).j, off)) return false;
  RETL(jt_new_parts(vm, "Ljava/time/LocalDateTime;", ARG(0).j, ARG(1).i, off));
}

static bool ldt_toEpochSecond(struct dvm *vm, dvm_ref self,
                              const union dvm_value *args, int nargs,
                              union dvm_value *out)
{
  (void)nargs;
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "offset");
    return false;
  }
  RETJ(jt_seconds(vm, self) + jt_offset(vm, self) - zone_offset_seconds(vm, ARG(0).l));
}

static bool ldt_toInstant(struct dvm *vm, dvm_ref self,
                          const union dvm_value *args, int nargs,
                          union dvm_value *out)
{
  union dvm_value seconds = {0};
  if (!ldt_toEpochSecond(vm, self, args, nargs, &seconds)) return false;
  RETL(jt_new_parts(vm, "Ljava/time/Instant;", seconds.j, jt_nano(vm, self), 0));
}

/* Month constants use the shared Enum allocation/identity machinery. */
#define JT_MONTHS(X) \
   X(JANUARY) X(FEBRUARY) X(MARCH) X(APRIL) X(MAY) X(JUNE) \
   X(JULY) X(AUGUST) X(SEPTEMBER) X(OCTOBER) X(NOVEMBER) X(DECEMBER)
#define JT_MONTH_FIELD(name) { #name, "Ljava/time/Month;" },
static const struct rt_field rt_month_sfields[] = { JT_MONTHS(JT_MONTH_FIELD) F_END };
#undef JT_MONTH_FIELD
#undef JT_MONTHS

static bool month_of(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                     int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  int month = ARG(0).i;
  if (month < 1 || month > 12) {
    dvm__throw(vm, "java/time/DateTimeException", "month out of range");
    return false;
  }
  struct dvm_class *c = dvm__class_by_desc(vm, "Ljava/time/Month;");
  RETL(c && c->sslots ? c->sslots[month - 1].l : 0);
}

static int month_number(struct dvm *vm, dvm_ref self)
{
  union dvm_value ordinal = {0};
  (void)(dvm_get_field)(vm, self, "ordinal", "I", &ordinal);
  return ordinal.i + 1;
}

static bool month_getValue(struct dvm *vm, dvm_ref self,
                           const union dvm_value *args, int nargs,
                           union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETI(month_number(vm, self));
}

static bool month_shift(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs,
                        union dvm_value *out)
{
  (void)nargs;
  int shift = (int)(ARG(0).j % 12);
  if (builtin_is("minus")) shift = -shift;
  int index = (month_number(vm, self) - 1 + shift + 12) % 12;
  union dvm_value value = {.i = index + 1};
  return month_of(vm, 0, &value, 1, out);
}

static bool month_length(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  static const int days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
  int month = month_number(vm, self);
  const char *method = builtin_name(vm);
  bool leap = dvm_streq(method,"maxLength") || (nargs && ARG(0).i);
  if (dvm_streq(method,"minLength")) leap = false;
  if (dvm_streq(method,"firstDayOfYear")) {
    int day = 1;
    for (int i = 1; i < month; ++i) day += days[i - 1] + (i == 2 && leap);
    RETI(day);
  }
  RETI(days[month - 1] + (month == 2 && leap));
}

static bool month_firstQuarter(struct dvm *vm, dvm_ref self,
                               const union dvm_value *args, int nargs,
                               union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value value = {.i = (month_number(vm, self) - 1) / 3 * 3 + 1};
  return month_of(vm, 0, &value, 1, out);
}

static const struct rt_method rt_month[] = {
  SM("of", "(I)Ljava/time/Month;", month_of),
  SM("values", "()[Ljava/time/Month;", builtin_enum_values),
  SM("valueOf", "(Ljava/lang/String;)Ljava/time/Month;", builtin_enum_values),
  M("getValue", "()I", month_getValue),
  M("plus", "(J)Ljava/time/Month;", month_shift),
  M("minus", "(J)Ljava/time/Month;", month_shift),
  M("length", "(Z)I", month_length),
  M("minLength", "()I", month_length),
  M("maxLength", "()I", month_length),
  M("firstDayOfYear", "(Z)I", month_length),
  M("firstMonthOfQuarter", "()Ljava/time/Month;", month_firstQuarter),
  M_END,
};

/* java.time uses ISO weekdays, Monday=1 through Sunday=7. */
#define JT_WEEKDAYS(X) \
  X(MONDAY) X(TUESDAY) X(WEDNESDAY) X(THURSDAY) X(FRIDAY) X(SATURDAY) X(SUNDAY)
#define JT_WEEKDAY_FIELD(name) { #name, "Ljava/time/DayOfWeek;" },
static const struct rt_field rt_day_of_week_sfields[] = {
  JT_WEEKDAYS(JT_WEEKDAY_FIELD) F_END
};
#undef JT_WEEKDAY_FIELD
#undef JT_WEEKDAYS

#define JT_TEXT_STYLE_FIELD(name) { #name, "Ljava/time/format/TextStyle;" },
static const struct rt_field rt_text_style_sfields[] = {
  JT_TEXT_STYLE_FIELD(FULL) JT_TEXT_STYLE_FIELD(FULL_STANDALONE)
  JT_TEXT_STYLE_FIELD(SHORT) JT_TEXT_STYLE_FIELD(SHORT_STANDALONE)
  JT_TEXT_STYLE_FIELD(NARROW) JT_TEXT_STYLE_FIELD(NARROW_STANDALONE)
  F_END
};
#undef JT_TEXT_STYLE_FIELD

static int jt_enum_ordinal(struct dvm *vm, dvm_ref value)
{
  union dvm_value ordinal = {0};
  (void)(dvm_get_field)(vm, value, "ordinal", "I", &ordinal);
  return ordinal.i;
}

static dvm_ref day_of_week_value(struct dvm *vm, int day)
{
  struct dvm_class *c = dvm__class_by_desc(vm, "Ljava/time/DayOfWeek;");
  return c && c->sslots ? c->sslots[day - 1].l : 0;
}

static bool day_of_week_of(struct dvm *vm, dvm_ref self,
                           const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  int day = ARG(0).i;
  if (day < 1 || day > 7) {
    dvm__throw(vm, "java/time/DateTimeException", "day of week out of range");
    return false;
  }
  RETL(day_of_week_value(vm, day));
}

static bool day_of_week_getValue(struct dvm *vm, dvm_ref self,
                                const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETI(jt_enum_ordinal(vm, self) + 1);
}

static bool day_of_week_getDisplayName(struct dvm *vm, dvm_ref self,
                                      const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)nargs;
  dvm_ref style = ARG(0).l, locale = ARG(1).l;
  if (!style || !locale) {
    dvm__throw(vm, "java/lang/NullPointerException", "style or locale");
    return false;
  }
  char id[128];
  jt_locale_id(vm, locale, id, sizeof id);
  unsigned row = date_weekday_locales[date_weekday_locale(id)].widths[jt_enum_ordinal(vm, style)];
  int day = jt_enum_ordinal(vm, self);
  RETL(dvm_new_string(vm, date_weekday_rows[row][(day + 1) % 7]));
}

static const struct rt_method rt_day_of_week[] = {
  SM("of", "(I)Ljava/time/DayOfWeek;", day_of_week_of),
  SM("values", "()[Ljava/time/DayOfWeek;", builtin_enum_values),
  SM("valueOf", "(Ljava/lang/String;)Ljava/time/DayOfWeek;", builtin_enum_values),
  M("getValue", "()I", day_of_week_getValue),
  M("getDisplayName", "(Ljava/time/format/TextStyle;Ljava/util/Locale;)Ljava/lang/String;", day_of_week_getDisplayName),
  M_END,
};

static const struct rt_method rt_text_style[] = {
  SM("values", "()[Ljava/time/format/TextStyle;", builtin_enum_values),
  SM("valueOf", "(Ljava/lang/String;)Ljava/time/format/TextStyle;", builtin_enum_values),
  M_END,
};

#define JT_CHRONO_UNITS(X) \
  X(NANOS) X(MICROS) X(MILLIS) X(SECONDS) X(MINUTES) X(HOURS) X(HALF_DAYS) \
  X(DAYS) X(WEEKS) X(MONTHS) X(YEARS) X(DECADES) X(CENTURIES) X(MILLENNIA) \
  X(ERAS) X(FOREVER)
#define JT_CHRONO_UNIT_FIELD(name) { #name, "Ljava/time/temporal/ChronoUnit;" },
static const struct rt_field rt_chrono_unit_sfields[] = {
  JT_CHRONO_UNITS(JT_CHRONO_UNIT_FIELD) F_END
};
#undef JT_CHRONO_UNIT_FIELD
#undef JT_CHRONO_UNITS
static const struct rt_method rt_chrono_unit[] = {
  SM("values", "()[Ljava/time/temporal/ChronoUnit;", builtin_enum_values),
  SM("valueOf", "(Ljava/lang/String;)Ljava/time/temporal/ChronoUnit;", builtin_enum_values),
  M_END,
};

#define JT_RESOLVER_STYLE_FIELD(name) { #name, "Ljava/time/format/ResolverStyle;" },
static const struct rt_field rt_resolver_style_sfields[] = {
  JT_RESOLVER_STYLE_FIELD(STRICT) JT_RESOLVER_STYLE_FIELD(SMART)
  JT_RESOLVER_STYLE_FIELD(LENIENT) F_END
};
#undef JT_RESOLVER_STYLE_FIELD
static const struct rt_method rt_resolver_style[] = {
  SM("values", "()[Ljava/time/format/ResolverStyle;", builtin_enum_values),
  SM("valueOf", "(Ljava/lang/String;)Ljava/time/format/ResolverStyle;", builtin_enum_values),
  M_END,
};

static const struct rt_field rt_week_fields_fields[] = {
  {"firstDayOfWeek", "Ljava/time/DayOfWeek;"}, {"minimalDays", "I"}, F_END
};
static const struct rt_field rt_week_fields_sfields[] = {
  {"ISO", "Ljava/time/temporal/WeekFields;"},
  {"SUNDAY_START", "Ljava/time/temporal/WeekFields;"},
  {"instances", "[Ljava/time/temporal/WeekFields;"}, F_END
};

static dvm_ref week_fields_make(struct dvm *vm, struct dvm_class *c, int first, int minimal)
{
  dvm_ref cache = c->sslots[2].l;
  if (!cache) return 0;
  int index = (first - 1) * 7 + minimal - 1;
  dvm_ref *entries = dvm_array_data(vm, cache);
  if (entries[index]) return entries[index];
  dvm_ref day = day_of_week_value(vm, first);
  dvm_ref ref = dvm_new_object(vm, c);
  if (!day || !ref) return 0;
  (void)(dvm_set_field)(vm, ref, "firstDayOfWeek", "Ljava/time/DayOfWeek;", (union dvm_value){.l = day});
  (void)(dvm_set_field)(vm, ref, "minimalDays", "I", (union dvm_value){.i = minimal});
  entries = dvm_array_data(vm, cache);
  return entries[index] = ref;
}

/* Locale.forLanguageTag preserves its source for Unicode extension lookups. */
static int week_fields_locale_first_day(struct dvm *vm, dvm_ref locale)
{
  static const char names[][4] = {"mon", "tue", "wed", "thu", "fri", "sat", "sun"};
  const char *part = loc_field_utf8(vm, locale, "languageTag");
  bool unicode = false;
  for (part = strchr(part, '-'); part && *++part; part = strchr(part, '-')) {
    size_t len = strcspn(part, "-");
    if (len == 1) {
      if (tolower((unsigned char)*part) == 'x') break;
      unicode = tolower((unsigned char)*part) == 'u';
    } else if (unicode && len == 2 && !strncasecmp(part, "fw", 2)) {
      const char *value = part + len;
      if (*value != '-' || strcspn(++value, "-") != 3) break;
      const char *next = value + 3;
      if (*next && strcspn(next + 1, "-") > 2) break;
      for (int day = 0; day < 7; ++day)
        if (!strncasecmp(value, names[day], 3)) return day + 1;
      break;
    }
  }
  return 0;
}

static bool week_fields_of(struct dvm *vm, dvm_ref self,
                           const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)self;
  dvm_ref value = ARG(0).l;
  if (!value) {
    dvm__throw(vm, "java/lang/NullPointerException", "locale or first day");
    return false;
  }
  int first, minimal;
  if (nargs == 1) {
    const struct cal_region *region = cal_locale_region(vm, value);
    first = week_fields_locale_first_day(vm, value);
    if (!first) first = region->first == 1 ? 7 : region->first - 1;
    minimal = region->minimal;
  } else {
    first = jt_enum_ordinal(vm, value) + 1;
    minimal = ARG(1).i;
    if (minimal < 1 || minimal > 7) {
      dvm__throw(vm, "java/lang/IllegalArgumentException", "minimal days out of range");
      return false;
    }
  }
  struct dvm_class *c = dvm__class_by_desc(vm, "Ljava/time/temporal/WeekFields;");
  dvm_ref ref = c && c->sslots ? week_fields_make(vm, c, first, minimal) : 0;
  if (!ref) return false;
  RETL(ref);
}

static bool week_fields_get(struct dvm *vm, dvm_ref self,
                            const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  bool first = builtin_is("getFirstDayOfWeek");
  return (dvm_get_field)(vm, self, first ? "firstDayOfWeek" : "minimalDays",
                        first ? "Ljava/time/DayOfWeek;" : "I", out);
}

static const struct rt_method rt_week_fields[] = {
  SM("of", "(Ljava/util/Locale;)Ljava/time/temporal/WeekFields;", week_fields_of),
  SM("of", "(Ljava/time/DayOfWeek;I)Ljava/time/temporal/WeekFields;", week_fields_of),
  M("getFirstDayOfWeek", "()Ljava/time/DayOfWeek;", week_fields_get),
  M("getMinimalDaysInFirstWeek", "()I", week_fields_get),
  M_END,
};

static bool ldt_getMonth(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct tm tm;
  int32_t sub, off;
  jt_break(vm, self, &tm, &sub, &off);
  union dvm_value value = {.i = tm.tm_mon + 1};
  return month_of(vm, 0, &value, 1, out);
}

static bool ldt_now(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                    int nargs, union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  int64_t ms = now_millis();
  RETL(jt_new(vm, "Ljava/time/LocalDateTime;", ms, time_offset(ms, "")));
}

static bool odt_now(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                    int nargs, union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  int64_t ms = now_millis();
  RETL(jt_new(vm, "Ljava/time/OffsetDateTime;", ms, time_offset(ms, "")));
}

#define JT_FIELD(fn, expr)                                                    \
   static bool fn(struct dvm *vm, dvm_ref self, const union dvm_value *args,  \
                  int nargs, union dvm_value *out)                            \
   {                                                                          \
      (void)args; (void)nargs;                                                \
      struct tm tm; int32_t sub = 0, off = 0;                                 \
      jt_break(vm, self, &tm, &sub, &off);                                    \
      RETI(expr);                                                             \
   }

JT_FIELD(ldt_getYear,       tm.tm_year + 1900)
JT_FIELD(ldt_getMonthValue, tm.tm_mon + 1)
JT_FIELD(ldt_getDayOfMonth, tm.tm_mday)
JT_FIELD(ldt_getHour,       tm.tm_hour)
JT_FIELD(ldt_getMinute,     tm.tm_min)
JT_FIELD(ldt_getSecond,     tm.tm_sec)
#undef JT_FIELD

/* ISO toString retains subsecond precision; LocalTime omits zero seconds,
 * while Instant always writes seconds and a UTC suffix. */
static dvm_ref jt_iso_string(struct dvm *vm, dvm_ref self, int kind)
{
  struct tm tm;
  int32_t sub, off;
  jt_break(vm, self, &tm, &sub, &off);
  int year = tm.tm_year + 1900, nano = jt_nano(vm, self);
  char text[128], fraction[16], zone[20] = "";
  int length = 0;
  if (kind != 3)
    length = snprintf(text, sizeof text, "%s%04d-%02d-%02dT",
                      year < 0 ? "-" : year > 9999 ? "+" : "", abs(year),
                      tm.tm_mon + 1, tm.tm_mday);
  length += snprintf(text + length, sizeof text - (size_t)length, "%02d:%02d", tm.tm_hour, tm.tm_min);
  if (kind == 0 || tm.tm_sec || nano)
    length += snprintf(text + length, sizeof text - (size_t)length, ":%02d", tm.tm_sec);
  if (nano) {
    int width = nano % 1000000 == 0 ? 3 : nano % 1000 == 0 ? 6 : 9;
    snprintf(fraction, sizeof fraction, "%09d", nano);
    text[length++] = '.';
    memcpy(text + length, fraction, (size_t)width);
    length += width;
    text[length] = 0;
  }
  if (kind == 0 || kind == 2) {
    jt_offset_text(zone, sizeof zone, kind == 0 ? 0 : off);
    length += snprintf(text + length, sizeof text - (size_t)length, "%s", zone);
  }
  return dvm_new_string_n(vm, text, (size_t)length);
}

static bool instant_toString(struct dvm *vm, dvm_ref self,
                             const union dvm_value *args, int nargs,
                             union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETL(jt_iso_string(vm, self, 0));
}

static bool ldt_toString(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETL(jt_iso_string(vm, self, 1));
}

static bool odt_toString(struct dvm *vm, dvm_ref self,
                         const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETL(jt_iso_string(vm, self, 2));
}

static const struct rt_field rt_local_time_sfields[] = {
  {"MIN", "Ljava/time/LocalTime;"}, {"MAX", "Ljava/time/LocalTime;"},
  {"MIDNIGHT", "Ljava/time/LocalTime;"}, {"NOON", "Ljava/time/LocalTime;"}, F_END
};

static bool lt_of(struct dvm *vm, dvm_ref self,
                  const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)self;
  int hour = ARG(0).i, minute = ARG(1).i;
  int second = nargs >= 3 ? ARG(2).i : 0;
  int nano = nargs >= 4 ? ARG(3).i : 0;
  if ((unsigned)hour >= 24 || (unsigned)minute >= 60 || (unsigned)second >= 60 ||
      (unsigned)nano >= 1000000000) {
    dvm__throw(vm, "java/time/DateTimeException", "invalid local time");
    return false;
  }
  RETL(jt_new_parts(vm, "Ljava/time/LocalTime;", hour * 3600 + minute * 60 + second, nano, 0));
}

static bool lt_toString(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETL(jt_iso_string(vm, self, 3));
}

static const struct rt_method rt_local_time[] = {
  SM("of", "(II)Ljava/time/LocalTime;", lt_of),
  SM("of", "(III)Ljava/time/LocalTime;", lt_of),
  SM("of", "(IIII)Ljava/time/LocalTime;", lt_of),
  M("getHour", "()I", ldt_getHour),
  M("getMinute", "()I", ldt_getMinute),
  M("getSecond", "()I", ldt_getSecond),
  M("getNano", "()I", jt_getNano),
  M("toString", "()Ljava/lang/String;", lt_toString),
  M_END,
};

/* LocalDate stores normalized local midnight in the shared temporal fields.
 * No host timezone or millisecond conversion participates in extraction. */
static dvm_ref ld_new_day(struct dvm *vm,int64_t day)
{
  int64_t min=lc_civil_day(-999999999,1,1,true)-LC_EPOCH_JD;
  int64_t max=lc_civil_day(999999999,12,31,true)-LC_EPOCH_JD;
  if (day<min || day>max) {
    dvm__throw(vm,"java/time/DateTimeException","epoch day out of range");
    return 0;
  }
  return jt_new_parts(vm,"Ljava/time/LocalDate;",day*86400,0,0);
}

static bool ldt_toLocalDate(struct dvm *vm,dvm_ref self,
                            const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  dvm_ref date=ld_new_day(vm,lc_floor(jt_seconds(vm,self)+jt_offset(vm,self),86400));
  if (!date) return false;
  RETL(date);
}

static bool ld_ofEpochDay(struct dvm *vm,dvm_ref self,
                          const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  (void)nargs;
  dvm_ref date=ld_new_day(vm,ARG(0).j);
  if (!date) return false;
  RETL(date);
}

static bool ld_of(struct dvm *vm,dvm_ref self,
                  const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  (void)nargs;
  int year=ARG(0).i,month=ARG(1).i,day=ARG(2).i;
  if (year < -999999999 || year > 999999999 || month<1 || month>12 || day<1 || day>31) {
    dvm__throw(vm,"java/time/DateTimeException","invalid local date");
    return false;
  }
  int64_t jd=lc_civil_day(year,(unsigned)month,(unsigned)day,true),y;
  unsigned m,d;
  lc_day_civil(jd,true,&y,&m,&d);
  if (y!=year || m!=(unsigned)month || d!=(unsigned)day) {
    dvm__throw(vm,"java/time/DateTimeException","invalid day of month");
    return false;
  }
  dvm_ref date=ld_new_day(vm,jd-LC_EPOCH_JD);
  if (!date) return false;
  RETL(date);
}

static bool ld_now(struct dvm *vm,dvm_ref self,
                   const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  int64_t ms=now_millis();
  dvm_ref date=ld_new_day(vm,lc_floor(lc_floor(ms,1000)+time_offset(ms,""),86400));
  if (!date) return false;
  RETL(date);
}

static bool ld_toEpochDay(struct dvm *vm,dvm_ref self,
                          const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETJ(jt_seconds(vm,self)/86400);
}

static bool ld_add_days(struct dvm *vm,dvm_ref self,int64_t days,union dvm_value *out)
{
  if (!days) RETL(self);
  const int64_t day=jt_seconds(vm,self)/86400;
  if ((days>0 && day>INT64_MAX-days) || (days<0 && day<INT64_MIN-days)) {
    dvm__throw(vm,"java/lang/ArithmeticException","long overflow");
    return false;
  }
  dvm_ref date=ld_new_day(vm,day+days);
  if (!date) return false;
  RETL(date);
}

static bool ld_plusDays(struct dvm *vm,dvm_ref self,
                        const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  return ld_add_days(vm,self,ARG(0).j,out);
}

static bool ld_minusDays(struct dvm *vm,dvm_ref self,
                         const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  const int64_t days=ARG(0).j;
  /* For Long.MIN_VALUE libcore first adds Long.MAX_VALUE, which is outside
   * the LocalDate range for every valid starting date. */
  return ld_add_days(vm,self,days==INT64_MIN ? INT64_MAX : -days,out);
}

static bool ld_toString(struct dvm *vm,dvm_ref self,
                        const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct tm tm;
  int32_t sub,off;
  jt_break(vm,self,&tm,&sub,&off);
  int year=tm.tm_year+1900;
  char text[32];
  int n=snprintf(text,sizeof text,"%s%04d-%02d-%02d",year<0 ? "-" : year>9999 ? "+" : "",
                 abs(year),tm.tm_mon+1,tm.tm_mday);
  RETL(dvm_new_string_n(vm,text,(size_t)n));
}

static bool ld_equals(struct dvm *vm,dvm_ref self,
                      const union dvm_value *args,int nargs,union dvm_value *out)
{
  struct dvm_class *c=nargs ? dvm_object_class(vm,ARG(0).l) : NULL;
  RETI(c && !strcmp(c->name,"java/time/LocalDate") && jt_seconds(vm,self)==jt_seconds(vm,ARG(0).l));
}

static bool ld_hashCode(struct dvm *vm,dvm_ref self,
                        const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct tm tm;
  int32_t sub,off;
  jt_break(vm,self,&tm,&sub,&off);
  uint32_t y=(uint32_t)(tm.tm_year+1900);
  RETI((int32_t)((y&0xfffff800u)^(y<<11)^((uint32_t)(tm.tm_mon+1)<<6)^(uint32_t)tm.tm_mday));
}

static bool ld_getDayOfWeek(struct dvm *vm, dvm_ref self,
                            const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  int64_t shifted = jt_seconds(vm, self) / 86400 + 3;
  int day = (int)(shifted - lc_floor(shifted, 7) * 7) + 1;
  RETL(day_of_week_value(vm, day));
}

static bool ld_lengthOfMonth(struct dvm *vm, dvm_ref self,
                              const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct tm tm;
  int32_t sub, off;
  jt_break(vm, self, &tm, &sub, &off);
  int64_t year = tm.tm_year + 1900;
  RETI(lc_civil_day(year + (tm.tm_mon == 11), (unsigned)(tm.tm_mon + 1) % 12 + 1, 1, true) -
       lc_civil_day(year, (unsigned)tm.tm_mon + 1, 1, true));
}

static bool ld_plusMonths(struct dvm *vm, dvm_ref self,
                          const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)nargs;
  int64_t amount = ARG(0).j;
  if (!amount) RETL(self);
  struct tm tm;
  int32_t sub, off;
  jt_break(vm, self, &tm, &sub, &off);
  int64_t month = (int64_t)(tm.tm_year + 1900) * 12 + tm.tm_mon;
  const int64_t first = INT64_C(-999999999) * 12;
  const int64_t last = INT64_C(999999999) * 12 + 11;
  if (amount < first - month || amount > last - month) {
    dvm__throw(vm, "java/time/DateTimeException", "year out of range");
    return false;
  }
  month += amount;
  int64_t year = lc_floor(month, 12);
  unsigned month_of_year = (unsigned)(month - year * 12) + 1;
  int64_t begin = lc_civil_day(year, month_of_year, 1, true);
  int64_t end = lc_civil_day(year + (month_of_year == 12), month_of_year % 12 + 1, 1, true);
  int64_t day = begin + tm.tm_mday - 1;
  dvm_ref date = ld_new_day(vm, (day < end ? day : end - 1) - LC_EPOCH_JD);
  if (!date) return false;
  RETL(date);
}

static bool ld_atTime(struct dvm *vm, dvm_ref self,
                      const union dvm_value *args, int nargs, union dvm_value *out)
{
  dvm_ref time = nargs ? ARG(0).l : 0;
  if (nargs && !time) {
    dvm__throw(vm, "java/lang/NullPointerException", "time");
    return false;
  }
  int64_t seconds = jt_seconds(vm, self);
  if (time) seconds += jt_seconds(vm, time);
  RETL(jt_new_parts(vm, "Ljava/time/LocalDateTime;", seconds, time ? jt_nano(vm, time) : 0, 0));
}

static const struct rt_method rt_local_date[]= {
  SM("now","()Ljava/time/LocalDate;",ld_now),
  SM("of","(III)Ljava/time/LocalDate;",ld_of),
  SM("ofEpochDay","(J)Ljava/time/LocalDate;",ld_ofEpochDay),
  M("toEpochDay","()J",ld_toEpochDay),
  M("plusMonths","(J)Ljava/time/LocalDate;",ld_plusMonths),
  M("atStartOfDay","()Ljava/time/LocalDateTime;",ld_atTime),
  M("atTime","(Ljava/time/LocalTime;)Ljava/time/LocalDateTime;",ld_atTime),
  M("plusDays","(J)Ljava/time/LocalDate;",ld_plusDays),
  M("minusDays","(J)Ljava/time/LocalDate;",ld_minusDays),
  M("getYear","()I",ldt_getYear),
  M("getMonthValue","()I",ldt_getMonthValue),
  M("getMonth","()Ljava/time/Month;",ldt_getMonth),
  M("getDayOfWeek","()Ljava/time/DayOfWeek;",ld_getDayOfWeek),
  M("lengthOfMonth","()I",ld_lengthOfMonth),
  M("getDayOfMonth","()I",ldt_getDayOfMonth),
  M("format","(Ljava/time/format/DateTimeFormatter;)Ljava/lang/String;",jt_format),
  M("compareTo","(Ljava/time/chrono/ChronoLocalDate;)I",jt_compareTo),
  M("compareTo","(Ljava/lang/Object;)I",jt_compareTo),
  M("isBefore","(Ljava/time/chrono/ChronoLocalDate;)Z",jt_isBefore),
  M("isAfter","(Ljava/time/chrono/ChronoLocalDate;)Z",jt_isAfter),
  M("isEqual","(Ljava/time/chrono/ChronoLocalDate;)Z",ld_equals),
  M("equals","(Ljava/lang/Object;)Z",ld_equals),
  M("hashCode","()I",ld_hashCode),
  M("toString","()Ljava/lang/String;",ld_toString),
  M_END,
};

static dvm_ref duration_make(struct dvm *vm, int64_t seconds, int64_t nanos)
{
  int64_t extra = lc_floor(nanos, 1000000000);
  if (__builtin_add_overflow(seconds, extra, &seconds)) {
    dvm__throw(vm, "java/lang/ArithmeticException", "long overflow");
    return 0;
  }
  return jt_new_parts(vm, "Ljava/time/Duration;", seconds,
                      (int32_t)(nanos - extra * 1000000000), 0);
}

/* ofDays/ofHours/ofMinutes/ofSeconds/ofMillis/ofNanos: the factory's unit is
 * the method name; ofSeconds(s, nanoAdjustment) carries the second argument. */
static bool duration_of(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)self;
  const char *name = builtin_name(vm);
  int64_t v = ARG(0).j, seconds = 0, nanos = 0;
  int64_t unit = dvm_streq(name,"ofDays") ? 86400 : dvm_streq(name,"ofHours") ? 3600
               : dvm_streq(name,"ofMinutes") ? 60 : 1;
  if (dvm_streq(name,"ofMillis")) {
    seconds = lc_floor(v, 1000);
    nanos = (v - seconds * 1000) * 1000000;
  } else if (dvm_streq(name,"ofNanos")) {
    seconds = lc_floor(v, 1000000000);
    nanos = v - seconds * 1000000000;
  } else {
    if (__builtin_mul_overflow(v, unit, &seconds)) {
      dvm__throw(vm, "java/lang/ArithmeticException", "long overflow");
      return false;
    }
    nanos = nargs > 1 ? ARG(1).j : 0;
  }
  dvm_ref d = duration_make(vm, seconds, nanos);
  if (!d) return false;
  RETL(d);
}

/* Seconds since the epoch of any temporal that carries seconds/nano; a
 * LocalDateTime keeps its wall clock in `seconds` and the offset aside. */
static int64_t duration_wall(struct dvm *vm, dvm_ref t)
{
  struct dvm_class *c = dvm_object_class(vm, t);
  bool local = c && !strcmp(c->name, "java/time/LocalDateTime");
  return jt_seconds(vm, t) + (local ? jt_offset(vm, t) : 0);
}

static bool duration_between(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)self; (void)nargs;
  if (!ARG(0).l || !ARG(1).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "temporal");
    return false;
  }
  dvm_ref d = duration_make(vm, duration_wall(vm, ARG(1).l) - duration_wall(vm, ARG(0).l),
                            (int64_t)jt_nano(vm, ARG(1).l) - jt_nano(vm, ARG(0).l));
  if (!d) return false;
  RETL(d);
}

static bool duration_to(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                        int nargs, union dvm_value *out)
{
  (void)args; (void)nargs;
  const char *name = builtin_name(vm);
  int64_t s = jt_seconds(vm, self), n = jt_nano(vm, self), r;
  if (dvm_streq(name,"toDays")) RETJ(s / 86400);
  if (dvm_streq(name,"toHours")) RETJ(s / 3600);
  if (dvm_streq(name,"toMinutes")) RETJ(s / 60);
  if (dvm_streq(name,"toSeconds")) RETJ(s);
  bool ovf;
  if (dvm_streq(name,"toNanos")) {
    /* A negative duration stores floor(seconds): fold the fraction in first. */
    ovf = __builtin_mul_overflow(s, 1000000000LL, &r) || __builtin_add_overflow(r, n, &r);
  } else { /* toMillis */
    int64_t t = s;
    int64_t ms = n / 1000000;
    ovf = __builtin_mul_overflow(t, 1000LL, &r) || __builtin_add_overflow(r, ms, &r);
  }
  if (ovf) {
    dvm__throw(vm, "java/lang/ArithmeticException", "long overflow");
    return false;
  }
  RETJ(r);
}

static bool duration_compareTo(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                               int nargs, union dvm_value *out)
{
  (void)nargs;
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "other");
    return false;
  }
  int64_t a = jt_seconds(vm, self), b = jt_seconds(vm, ARG(0).l);
  int32_t na = jt_nano(vm, self), nb = jt_nano(vm, ARG(0).l);
  RETI(a < b ? -1 : a > b ? 1 : na < nb ? -1 : na > nb ? 1 : 0);
}

static bool duration_equals(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  (void)nargs;
  struct dvm_class *c = ARG(0).l ? dvm_object_class(vm, ARG(0).l) : NULL;
  if (!c || strcmp(c->name, "java/time/Duration")) RETI(0);
  RETI(jt_seconds(vm, self) == jt_seconds(vm, ARG(0).l) &&
       jt_nano(vm, self) == jt_nano(vm, ARG(0).l));
}

static bool duration_hashCode(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                              int nargs, union dvm_value *out)
{
  (void)args; (void)nargs;
  int64_t s = jt_seconds(vm, self);
  RETI((int32_t)(s ^ (int64_t)((uint64_t)s >> 32)) + 51 * jt_nano(vm, self));
}

static bool duration_sign(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)args; (void)nargs;
  int64_t s = jt_seconds(vm, self);
  int32_t n = jt_nano(vm, self);
  const char *name = builtin_name(vm);
  if (dvm_streq(name,"isZero")) RETI(s == 0 && n == 0);
  RETI(s < 0);
}

static const struct rt_method rt_duration[] = {
  SM("ofDays", "(J)Ljava/time/Duration;", duration_of),
  SM("ofHours", "(J)Ljava/time/Duration;", duration_of),
  SM("ofMinutes", "(J)Ljava/time/Duration;", duration_of),
  SM("ofSeconds", "(J)Ljava/time/Duration;", duration_of),
  SM("ofSeconds", "(JJ)Ljava/time/Duration;", duration_of),
  SM("ofMillis", "(J)Ljava/time/Duration;", duration_of),
  SM("ofNanos", "(J)Ljava/time/Duration;", duration_of),
  SM("between", "(Ljava/time/temporal/Temporal;Ljava/time/temporal/Temporal;)Ljava/time/Duration;",
     duration_between),
  M("toDays", "()J", duration_to), M("toHours", "()J", duration_to),
  M("toMinutes", "()J", duration_to), M("toSeconds", "()J", duration_to),
  M("toMillis", "()J", duration_to), M("toNanos", "()J", duration_to),
  M("compareTo", "(Ljava/time/Duration;)I", duration_compareTo),
  M("compareTo", "(Ljava/lang/Object;)I", duration_compareTo),
  M("equals", "(Ljava/lang/Object;)Z", duration_equals),
  M("hashCode", "()I", duration_hashCode),
  M("isZero", "()Z", duration_sign), M("isNegative", "()Z", duration_sign),
  M("getSeconds", "()J", jt_getEpochSecond),
  M("getNano", "()I", jt_getNano),
  M_END,
};

/* ISO-8601 date-time with an offset: yyyy-MM-dd'T'HH:mm[:ss[.fraction]](Z|+hh:mm[:ss])
 * and, for ZonedDateTime, an optional trailing [Region/City].  Stored like every
 * other temporal here: epoch seconds, nanos and the offset in effect. */
static bool iso_digits(const char **p, int count, int *value)
{
  int v = 0;
  for (int i = 0; i < count; ++i, ++*p) {
    if (**p < '0' || **p > '9') return false;
    v = v * 10 + (**p - '0');
  }
  *value = v;
  return true;
}

static bool iso_parse(struct dvm *vm, dvm_ref text, int64_t *seconds, int32_t *nano,
                      int32_t *offset, char zone[64])
{
  const char *s = text ? dvm_string_utf8(vm, text) : NULL, *p = s;
  int y, mo, d, h, mi, sec = 0, sign = 1, oh = 0, om = 0, os = 0;
  int32_t frac = 0;
  zone[0] = 0;
  if (!s) {
    dvm__throw(vm, "java/lang/NullPointerException", "text");
    return false;
  }
  bool ok = iso_digits(&p, 4, &y) && *p++ == '-' && iso_digits(&p, 2, &mo) && *p++ == '-' &&
            iso_digits(&p, 2, &d) && (*p == 'T' || *p == 't') && p++ &&
            iso_digits(&p, 2, &h) && *p++ == ':' && iso_digits(&p, 2, &mi);
  if (ok && *p == ':') {
    ++p;
    ok = iso_digits(&p, 2, &sec);
  }
  if (ok && *p == '.') {
    ++p;
    int digits = 0;
    for (; *p >= '0' && *p <= '9'; ++p, ++digits)
      if (digits < 9) frac = frac * 10 + (*p - '0');
    ok = digits > 0;
    for (; ok && digits < 9; ++digits) frac *= 10;
  }
  if (ok && (*p == 'Z' || *p == 'z')) ++p;
  else if (ok && (*p == '+' || *p == '-')) {
    sign = *p++ == '-' ? -1 : 1;
    ok = iso_digits(&p, 2, &oh);
    if (ok && *p == ':') ++p;
    if (ok && *p >= '0' && *p <= '9') ok = iso_digits(&p, 2, &om);
    if (ok && *p == ':') {
      ++p;
      ok = iso_digits(&p, 2, &os);
    }
  } else ok = false;
  if (ok && *p == '[') {
    const char *end = strchr(p + 1, ']');
    if (end && end - p - 1 < 63) {
      memcpy(zone, p + 1, (size_t)(end - p - 1));
      zone[end - p - 1] = 0;
      p = end + 1;
    }
  }
  if (!ok || *p || mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || sec > 59 || oh > 18 || om > 59 || os > 59) {
    dvm__throw(vm, "java/time/format/DateTimeParseException", "Text '%s' could not be parsed", s);
    return false;
  }
  int64_t day = lc_civil_day(y, (unsigned)mo, (unsigned)d, true) - LC_EPOCH_JD;
  *offset = sign * (oh * 3600 + om * 60 + os);
  *seconds = day * 86400 + h * 3600 + mi * 60 + sec - *offset;
  *nano = frac;
  return true;
}

static bool odt_parse_as(struct dvm *vm, const union dvm_value *args, union dvm_value *out,
                         const char *desc)
{
  int64_t seconds;
  int32_t nano, offset;
  char zone[64];
  if (!iso_parse(vm, args[0].l, &seconds, &nano, &offset, zone)) return false;
  dvm_ref r = jt_new_parts(vm, desc, seconds, nano, offset);
  if (!r) return false;
  if (!strcmp(desc, "Ljava/time/ZonedDateTime;") && zone[0])
    (void)(dvm_set_field)(vm, r, "zone", "Ljava/lang/String;", (union dvm_value) {
    .l = dvm_new_string(vm, zone)
  });
  RETL(r);
}

static bool odt_parse(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                      union dvm_value *out)
{
  (void)self;
  (void)nargs;
  return odt_parse_as(vm, args, out, "Ljava/time/OffsetDateTime;");
}
static bool zdt_parse(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                      union dvm_value *out)
{
  (void)self;
  (void)nargs;
  return odt_parse_as(vm, args, out, "Ljava/time/ZonedDateTime;");
}

/* ZoneId: an offset ("Z", "+09:00") or a region name the host zone database knows.
 * A region keeps its id; its offset at an instant comes from that database. */
static const char *zone_id_text(struct dvm *vm, dvm_ref zone, char buf[64])
{
  struct dvm_class *c = dvm_object_class(vm, zone), *off = dvm__class_by_desc(vm, "Ljava/time/ZoneOffset;");
  if (c && off && dvm__class_assignable(vm, c, off)) {
    int32_t t = zone_offset_seconds(vm, zone);
    jt_offset_text(buf,64,t);
    return buf;
  }
  union dvm_value id = {0};
  (void)(dvm_get_field)(vm, zone, "id", "Ljava/lang/String;", &id);
  const char *t = id.l ? dvm_string_utf8(vm, id.l) : NULL;
  snprintf(buf, 64, "%s", t ? t : "");
  return buf;
}

static bool zoneid_of(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                      union dvm_value *out)
{
  (void)self;
  (void)nargs;
  const char *id = ARG(0).l ? dvm_string_utf8(vm, ARG(0).l) : NULL;
  if (!id) {
    dvm__throw(vm, "java/lang/NullPointerException", "zoneId");
    return false;
  }
  if (!strcmp(id, "Z") || id[0] == '+' || id[0] == '-') {
    int sign = id[0] == '-' ? -1 : 1, h = 0, m = 0, s = 0;
    const char *p = id + 1;
    bool valid=true;
    if (id[0]!='Z') {
      size_t length=strlen(p);
      valid=iso_digits(&p,length==1 ? 1 : 2,&h);
      bool colon=*p==':';
      if (*p && valid) {
        if (colon) ++p;
        valid=iso_digits(&p,2,&m);
      }
      if (*p && valid) {
        if (colon) { if (*p==':') ++p; else valid=false; }
        if (valid) valid=iso_digits(&p,2,&s);
      }
      valid=valid && !*p && m<60 && s<60 && h<=18 && (h!=18 || (!m && !s));
    }
    if (!valid) {
      dvm__throw(vm, "java/time/DateTimeException", "Invalid ID for ZoneOffset: %s", id);
      return false;
    }
    RETL(zone_offset_new(vm, sign * (h * 3600 + m * 60 + s)));
  }
  /* A region id is Area/Location (or a short name such as UTC/GMT): letters, digits, / _ - + only. */
  bool valid = *id != 0;
  for (const char *q = id; *q && valid; ++q)
    valid = isalnum((unsigned char)*q) || *q == '/' || *q == '_' || *q == '-' || *q == '+';
  if (!valid) {
    dvm__throw(vm, "java/time/DateTimeException", "Invalid ID for region-based ZoneId, invalid format: %s", id);
    return false;
  }
  struct dvm_class *c = dvm__class_by_desc(vm, "Ljava/time/ZoneId;");
  dvm_ref z = c ? dvm_new_object(vm, c) : 0;
  if (!z) return false;
  (void)(dvm_set_field)(vm, z, "id", "Ljava/lang/String;", (union dvm_value) {
    .l = ARG(0).l
  });
  RETL(z);
}

static bool zoneid_systemDefault(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                                 union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  const char *tz = getenv("TZ");
  union dvm_value id = { .l = dvm_new_string(vm, tz && *tz ? tz : "UTC") }, a[1] = { id };
  return zoneid_of(vm, 0, a, 1, out);
}

static bool zoneid_getId(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                         union dvm_value *out)
{
  (void)args;
  (void)nargs;
  char buf[64];
  RETL(dvm_new_string(vm, zone_id_text(vm, self, buf)));
}

static bool jt_zone_offset_at(struct dvm *vm, dvm_ref zone, const char *id,
                              int64_t seconds, int32_t *offset)
{
  struct dvm_class *cls = dvm_object_class(vm, zone);
  if (dvm__class_assignable(vm, cls, dvm_find_class(vm, "java/time/ZoneOffset"))) {
    *offset = zone_offset_seconds(vm, zone);
    return true;
  }
  int32_t fixed;
  if (cal_fixed_id(id, &fixed)) {
    *offset = fixed / 1000;
    return true;
  }
#ifdef _WIN32
  if (seconds >= INT64_MIN / 1000 && seconds <= INT64_MAX / 1000) {
    *offset = time_offset(seconds * 1000, id);
    return true;
  }
#else
  time_t epoch = (time_t)seconds;
  struct tm local;
  arm_exec_timezone_lock();
  const char *old = getenv("TZ");
  char *saved = old ? strdup(old) : NULL;
  if (old && !saved) {
    arm_exec_timezone_unlock();
    dvm__throw(vm, "java/lang/OutOfMemoryError", "timezone");
    return false;
  }
  setenv("TZ", id, 1);
  tzset();
  bool valid = (int64_t)epoch == seconds && localtime_r(&epoch, &local) != NULL;
  if (saved) { setenv("TZ", saved, 1); free(saved); }
  else unsetenv("TZ");
  tzset();
  arm_exec_timezone_unlock();
  if (valid) {
    *offset = (int32_t)local.tm_gmtoff;
    return true;
  }
#endif
  dvm__throw(vm, "java/time/DateTimeException", "instant outside host zone database range");
  return false;
}

static bool ldt_ofInstant(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)self;
  (void)nargs;
  dvm_ref instant = ARG(0).l, zone = ARG(1).l;
  if (!instant || !zone) {
    dvm__throw(vm, "java/lang/NullPointerException", "instant and zone are required");
    return false;
  }
  int64_t seconds = jt_seconds(vm, instant);
  int32_t offset;
  char id[64];
  zone_id_text(vm, zone, id);
  if (!jt_zone_offset_at(vm, zone, id, seconds, &offset) ||
      !jt_local_range(vm, seconds, offset)) return false;
  RETL(jt_new_parts(vm, "Ljava/time/LocalDateTime;", seconds, jt_nano(vm, instant), offset));
}

static dvm_ref zdt_make(struct dvm *vm, int64_t seconds, int nano, int32_t offset, const char *id)
{
  if (!jt_local_range(vm, seconds, offset)) return 0;
  dvm_ref ref = jt_new_parts(vm, "Ljava/time/ZonedDateTime;", seconds, nano, offset);
  if (ref) (void)(dvm_set_field)(vm, ref, "zone", "Ljava/lang/String;",
                               (union dvm_value){.l = dvm_new_string(vm, id)});
  return ref;
}

/* Instant.atZone and ZonedDateTime.withZoneSameInstant share the same rules. */
static bool zdt_withZoneSameInstant(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                    int nargs, union dvm_value *out)
{
  (void)nargs;
  dvm_ref zone = ARG(0).l;
  if (!zone) {
    dvm__throw(vm, "java/lang/NullPointerException", "zone");
    return false;
  }
  char id[64];
  zone_id_text(vm, zone, id);
  int64_t seconds = jt_seconds(vm, self);
  int32_t offset;
  if (!jt_zone_offset_at(vm, zone, id, seconds, &offset)) return false;
  dvm_ref ref = zdt_make(vm, seconds, jt_nano(vm, self), offset, id);
  if (!ref) return false;
  RETL(ref);
}

static const struct rt_method rt_instant[] = {
  SM("now", "()Ljava/time/Instant;", instant_now),
  SM("ofEpochMilli", "(J)Ljava/time/Instant;", instant_ofEpochMilli),
  SM("ofEpochSecond", "(J)Ljava/time/Instant;", instant_ofEpochSecond),
  SM("ofEpochSecond", "(JJ)Ljava/time/Instant;", instant_ofEpochSecond),
  M("toEpochMilli", "()J", jt_toEpochMilli),
  M("getEpochSecond", "()J", jt_getEpochSecond),
  M("getNano", "()I", jt_getNano),
  M("atZone", "(Ljava/time/ZoneId;)Ljava/time/ZonedDateTime;", zdt_withZoneSameInstant),
  M("atOffset", "(Ljava/time/ZoneOffset;)Ljava/time/OffsetDateTime;",
  instant_atOffset),
  M("compareTo", "(Ljava/time/Instant;)I", jt_compareTo),
  M("compareTo", "(Ljava/lang/Object;)I", jt_compareTo),
  M("isBefore", "(Ljava/time/Instant;)Z", jt_isBefore),
  M("isAfter", "(Ljava/time/Instant;)Z", jt_isAfter),
  M("toString", "()Ljava/lang/String;", instant_toString),
  M_END,
};

static bool zdt_getZone(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                        union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value id = {0}, a[1];
  (void)(dvm_get_field)(vm, self, "zone", "Ljava/lang/String;", &id);
  if (!id.l) RETL(zone_offset_new(vm, jt_offset(vm, self)));
  a[0] = id;
  return zoneid_of(vm, 0, a, 1, out);
}

static bool zdt_toOffsetDateTime(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                 int nargs, union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETL(jt_new_parts(vm, "Ljava/time/OffsetDateTime;", jt_seconds(vm, self), jt_nano(vm, self), jt_offset(vm, self)));
}

static bool zdt_now(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                    union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  int64_t ms = now_millis();
  RETL(jt_new(vm, "Ljava/time/ZonedDateTime;", ms, time_offset(ms, "")));
}

/* java.time.zone.ZoneRules, backed by the same host-tzset offset lookup the
 * rest of the time classes use (jt_zone_offset_at).  isFixedOffset probes
 * representative instants (winter/summer across 1900..2100); getOffset is
 * the exact lookup at the given instant. */
static bool zone_rules_offset_at(struct dvm *vm, dvm_ref self, int64_t seconds, int32_t *offset)
{
  union dvm_value zone = { 0 };
  if (!(dvm_get_field)(vm, self, "zone", "Ljava/time/ZoneId;", &zone)) return false;
  char id[64];
  zone_id_text(vm, zone.l, id);
  return jt_zone_offset_at(vm, zone.l, id, seconds, offset);
}

static dvm_ref zone_rules_new(struct dvm *vm, dvm_ref zone)
{
  struct dvm_class *cls = dvm__class_by_desc(vm, "Ljava/time/zone/ZoneRules;");
  dvm_ref rules = cls ? dvm_new_object(vm, cls) : 0;
  if (rules) {
    union dvm_value v = { .l = zone };
    (void)(dvm_set_field)(vm, rules, "zone", "Ljava/time/ZoneId;", v);
  }
  return rules;
}

static bool zoneid_getRules(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                            union dvm_value *out)
{
  (void)args;
  (void)nargs;
  dvm_ref rules = zone_rules_new(vm, self);
  if (!rules) return false;
  RETL(rules);
}

static bool zone_rules_isFixedOffset(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                                     union dvm_value *out)
{
  (void)args;
  (void)nargs;
  static const int64_t probes[] = {
    -2208988800LL, 15638400LL, 946684800LL, 962409600LL,
    1735689600LL, 1751328000LL, 4102444800LL, 4118112000LL,
  };
  int32_t first = 0;
  for (size_t i = 0; i < sizeof probes / sizeof probes[0]; ++i) {
    int32_t offset = 0;
    if (!zone_rules_offset_at(vm, self, probes[i], &offset)) return false;
    if (i == 0) first = offset;
    else if (offset != first) RETI(0);
  }
  RETI(1);
}

static bool zone_rules_getOffset(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                                 union dvm_value *out)
{
  (void)nargs;
  int32_t offset = 0;
  if (!zone_rules_offset_at(vm, self, jt_seconds(vm, ARG(0).l), &offset)) return false;
  dvm_ref z = zone_offset_new(vm, offset);
  if (!z) return false;
  RETL(z);
}

static bool zone_rules_toString(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                                union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value zone = { 0 };
  if (!(dvm_get_field)(vm, self, "zone", "Ljava/time/ZoneId;", &zone)) return false;
  char id[64];
  zone_id_text(vm, zone.l, id);
  RETL(dvm_new_string(vm, id));
}

static const struct rt_field rt_zone_rules_fields[] = { { "zone", "Ljava/time/ZoneId;" }, F_END };
static const struct rt_method rt_zone_rules[] = {
  M("isFixedOffset", "()Z", zone_rules_isFixedOffset),
  M("getOffset", "(Ljava/time/Instant;)Ljava/time/ZoneOffset;", zone_rules_getOffset),
  M("toString", "()Ljava/lang/String;", zone_rules_toString),
  M_END,
};

static const struct rt_method rt_zone_id[] = {
  SM("of", "(Ljava/lang/String;)Ljava/time/ZoneId;", zoneid_of),
  SM("systemDefault", "()Ljava/time/ZoneId;", zoneid_systemDefault),
  M("getId", "()Ljava/lang/String;", zoneid_getId),
  M("getRules", "()Ljava/time/zone/ZoneRules;", zoneid_getRules),
  M("toString", "()Ljava/lang/String;", zoneid_getId),
  M_END,
};
static const struct rt_field rt_zone_id_fields[] = { { "id", "Ljava/lang/String;" }, F_END };

/* SystemClock reads wall time, independently of the zone used to interpret it. */
static bool clock_system(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  (void)self; (void)nargs;
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "zone");
    return false;
  }
  dvm_ref clock = dvm_new_object(vm, dvm_find_class(vm, "java/time/Clock$SystemClock"));
  if (!clock) return false;
  (dvm_set_field)(vm, clock, "zone", "Ljava/time/ZoneId;", ARG(0));
  RETL(clock);
}

static bool clock_system_default(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                                 int nargs, union dvm_value *out)
{
  union dvm_value zone = {0};
  if (!zoneid_systemDefault(vm, self, args, nargs, &zone)) return false;
  return clock_system(vm, 0, &zone, 1, out);
}

static bool clock_system_utc(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                             int nargs, union dvm_value *out)
{
  (void)self; (void)args; (void)nargs;
  union dvm_value zone = { .l = zone_offset_new(vm, 0) };
  return clock_system(vm, 0, &zone, 1, out);
}

static bool clock_get_zone(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                           int nargs, union dvm_value *out)
{
  (void)args; (void)nargs;
  return (dvm_get_field)(vm, self, "zone", "Ljava/time/ZoneId;", out);
}

static bool clock_with_zone(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                            int nargs, union dvm_value *out)
{
  union dvm_value zone = {0};
  if (!ARG(0).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "zone");
    return false;
  }
  if (!clock_get_zone(vm, self, NULL, 0, &zone)) return false;
  char old_id[64], new_id[64];
  if (!strcmp(zone_id_text(vm, zone.l, old_id), zone_id_text(vm, ARG(0).l, new_id)))
    RETL(self);
  return clock_system(vm, 0, args, nargs, out);
}

static bool clock_millis(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                         int nargs, union dvm_value *out)
{
  (void)vm; (void)self; (void)args; (void)nargs;
  RETJ(now_millis());
}

static bool clock_instant(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                          int nargs, union dvm_value *out)
{
  (void)self; (void)args; (void)nargs;
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  RETL(jt_new_parts(vm, "Ljava/time/Instant;", ts.tv_sec, ts.tv_nsec, 0));
}

static const struct rt_method rt_clock[] = {
  M("<init>", "()V", nop_void),
  SM("systemDefaultZone", "()Ljava/time/Clock;", clock_system_default),
  SM("systemUTC", "()Ljava/time/Clock;", clock_system_utc),
  SM("system", "(Ljava/time/ZoneId;)Ljava/time/Clock;", clock_system),
  M_END
};
static const struct rt_method rt_system_clock[] = {
  M("getZone", "()Ljava/time/ZoneId;", clock_get_zone),
  M("withZone", "(Ljava/time/ZoneId;)Ljava/time/Clock;", clock_with_zone),
  M("millis", "()J", clock_millis),
  M("instant", "()Ljava/time/Instant;", clock_instant),
  M_END
};
static const struct rt_field rt_system_clock_fields[] = {
  { "zone", "Ljava/time/ZoneId;" }, F_END
};

static const struct rt_method rt_zone_offset[] = {
  SM("ofHours", "(I)Ljava/time/ZoneOffset;", zoff_ofHours),
  SM("ofTotalSeconds", "(I)Ljava/time/ZoneOffset;", zoff_ofTotalSeconds),
  M("getTotalSeconds", "()I", zoff_getTotalSeconds),
  M("getId", "()Ljava/lang/String;", zoff_toString),
  M("toString", "()Ljava/lang/String;", zoff_toString),
  M_END,
};

static const struct rt_method rt_offset_date_time[] = {
  SM("now", "()Ljava/time/OffsetDateTime;", odt_now),
  SM("parse", "(Ljava/lang/CharSequence;)Ljava/time/OffsetDateTime;", odt_parse),
  M("toInstant", "()Ljava/time/Instant;", odt_toInstant),
  M("toLocalDateTime", "()Ljava/time/LocalDateTime;", odt_toLocalDateTime),
  M("toLocalDate", "()Ljava/time/LocalDate;", ldt_toLocalDate),
  M("toEpochSecond", "()J", jt_getEpochSecond),
  M("getOffset", "()Ljava/time/ZoneOffset;", odt_getOffset),
  M("getYear", "()I", ldt_getYear),
  M("getMonthValue", "()I", ldt_getMonthValue),
  M("getMonth", "()Ljava/time/Month;", ldt_getMonth),
  M("getDayOfMonth", "()I", ldt_getDayOfMonth),
  M("getHour", "()I", ldt_getHour),
  M("getMinute", "()I", ldt_getMinute),
  M("getSecond", "()I", ldt_getSecond),
  M("getNano", "()I", jt_getNano),
  M("format", "(Ljava/time/format/DateTimeFormatter;)Ljava/lang/String;",
  jt_format),
  M("toString", "()Ljava/lang/String;", odt_toString),
  M_END,
};

static const struct rt_field rt_zoned_fields[] = {
  { "seconds", "J" }, { "nano", "I" }, { "offset", "I" }, { "zone", "Ljava/lang/String;" }, F_END
};
static dvm_ref zdt_resolve_local(struct dvm *vm, int64_t wall, int nano, const char *id,
                                 const int32_t *preferred)
{
  if (!strcmp(id, "Z")) return zdt_make(vm, wall, nano, 0, id);
  if (*id == '+' || *id == '-') {
    const char *p = id + 1;
    int h, m, sec = 0;
    bool valid = iso_digits(&p, 2, &h) && *p++ == ':' && iso_digits(&p, 2, &m);
    if (valid && *p == ':') {
      ++p;
      valid = iso_digits(&p, 2, &sec);
    }
    if (valid && !*p) {
      int32_t offset = (h * 3600 + m * 60 + sec) * (*id == '-' ? -1 : 1);
      return zdt_make(vm, wall - offset, nano, offset, id);
    }
    dvm__throw(vm, "java/time/DateTimeException", "invalid zone offset");
    return 0;
  }
  struct cal_zone_context zone = {0};
  snprintf(zone.id, sizeof zone.id, "%s", id);
  if (cal_fixed_id(zone.id, &zone.offset)) {
    int32_t offset = zone.offset / 1000;
    return zdt_make(vm, wall - offset, nano, offset, id);
  }
  if (wall < INT64_MIN / 1000 + 172800 || wall > INT64_MAX / 1000 - 172800) {
    dvm__throw(vm, "java/time/DateTimeException", "local time outside host zone database range");
    return 0;
  }
  int32_t raw, dst;
  if (preferred) {
    int64_t millis = (wall - *preferred) * 1000;
    if (cal_host_offset(&zone, millis, &raw, &dst) && raw + dst == *preferred * 1000)
      return zdt_make(vm, wall - *preferred, nano, *preferred, id);
  }
  /* Earlier valid offset in overlaps. Move forward by the duration of a gap. */
  int64_t millis;
  if (!cal_host_resolve(&zone, wall * 1000, 1, 0, true, &millis) ||
      !cal_host_offset(&zone, millis, &raw, &dst)) {
    dvm__throw(vm, "java/time/DateTimeException", "cannot resolve local time in zone");
    return 0;
  }
  return zdt_make(vm, lc_floor(millis, 1000), nano, (raw + dst) / 1000, id);
}

static bool zdt_of(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                    int nargs,union dvm_value *out)
{
  (void)self;
  (void)nargs;
  if (!ARG(7).l) {
    dvm__throw(vm, "java/lang/NullPointerException", "zone");
    return false;
  }
  if ((unsigned)ARG(3).i >= 24 || (unsigned)ARG(4).i >= 60 ||
      (unsigned)ARG(5).i >= 60 || (unsigned)ARG(6).i >= 1000000000) {
    dvm__throw(vm, "java/time/DateTimeException", "invalid local time");
    return false;
  }
  union dvm_value date = {0};
  if (!ld_of(vm, 0, args, 3, &date)) return false;
  int64_t wall = jt_seconds(vm, date.l) + ARG(3).i * 3600 + ARG(4).i * 60 + ARG(5).i;
  char id[64];
  zone_id_text(vm, ARG(7).l, id);
  dvm_ref ref = zdt_resolve_local(vm, wall, ARG(6).i, id, NULL);
  if (!ref) return false;
  RETL(ref);
}

static bool zdt_withDayOfMonth(struct dvm *vm, dvm_ref self, const union dvm_value *args,
                              int nargs, union dvm_value *out)
{
  (void)nargs;
  struct tm tm;
  int32_t sub, offset;
  jt_break(vm, self, &tm, &sub, &offset);
  int day = ARG(0).i;
  if (day == tm.tm_mday) RETL(self);
  union dvm_value fields[3] = {{.i=tm.tm_year + 1900}, {.i=tm.tm_mon + 1}, {.i=day}};
  union dvm_value date = {0}, zone = {0};
  if (!ld_of(vm, 0, fields, 3, &date)) return false;
  (void)(dvm_get_field)(vm, self, "zone", "Ljava/lang/String;", &zone);
  const char *id = zone.l ? dvm_string_utf8(vm, zone.l) : NULL;
  char id_copy[64];
  if (id) snprintf(id_copy, sizeof id_copy, "%s", id);
  else jt_offset_text(id_copy, sizeof id_copy, offset);
  int64_t wall = jt_seconds(vm, date.l) + tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec;
  dvm_ref ref = zdt_resolve_local(vm, wall, jt_nano(vm, self), id_copy, &offset);
  if (!ref) return false;
  RETL(ref);
}

static bool ldt_atZone(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                        int nargs,union dvm_value *out)
{
  (void)nargs;
  int64_t wall=jt_seconds(vm,self)+jt_offset(vm,self);
  int64_t day=lc_floor(wall,86400),year;
  unsigned month,date;
  lc_day_civil(day+LC_EPOCH_JD,true,&year,&month,&date);
  int time=(int)(wall-day*86400);
  union dvm_value fields[8]={{.i=(int32_t)year},{.i=(int32_t)month},{.i=(int32_t)date},
    {.i=time/3600},{.i=time/60%60},{.i=time%60},{.i=jt_nano(vm,self)},ARG(0)};
  return zdt_of(vm,0,fields,8,out);
}

static bool ldt_minusDays(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                           int nargs,union dvm_value *out)
{
  (void)nargs;
  int64_t wall=jt_seconds(vm,self)+jt_offset(vm,self);
  int64_t day=lc_floor(wall,86400),days=ARG(0).j;
  if ((days>0 && day<INT64_MIN+days) || (days<0 && day>INT64_MAX+days)) {
    dvm__throw(vm,"java/lang/ArithmeticException","epoch day overflow"); return false;
  }
  int64_t result=day-days;
  if (result<lc_civil_day(-999999999,1,1,true)-LC_EPOCH_JD ||
      result>lc_civil_day(999999999,12,31,true)-LC_EPOCH_JD) {
    dvm__throw(vm,"java/time/DateTimeException","local date-time out of range"); return false;
  }
  int64_t seconds=result*86400+(wall-day*86400)-jt_offset(vm,self);
  RETL(jt_new_parts(vm,"Ljava/time/LocalDateTime;",seconds,jt_nano(vm,self),jt_offset(vm,self)));
}

static const struct rt_method rt_zoned_date_time[] = {
  SM("of","(IIIIIIILjava/time/ZoneId;)Ljava/time/ZonedDateTime;",zdt_of),
  SM("now", "()Ljava/time/ZonedDateTime;", zdt_now),
  SM("parse", "(Ljava/lang/CharSequence;)Ljava/time/ZonedDateTime;", zdt_parse),
  M("withZoneSameInstant", "(Ljava/time/ZoneId;)Ljava/time/ZonedDateTime;", zdt_withZoneSameInstant),
  M("withDayOfMonth", "(I)Ljava/time/ZonedDateTime;", zdt_withDayOfMonth),
  M("getZone", "()Ljava/time/ZoneId;", zdt_getZone),
  M("toOffsetDateTime", "()Ljava/time/OffsetDateTime;", zdt_toOffsetDateTime),
  M("toInstant", "()Ljava/time/Instant;", odt_toInstant),
  M("toLocalDateTime", "()Ljava/time/LocalDateTime;", odt_toLocalDateTime),
  M("toLocalDate", "()Ljava/time/LocalDate;", ldt_toLocalDate),
  M("toEpochSecond", "()J", jt_getEpochSecond),
  M("getOffset", "()Ljava/time/ZoneOffset;", odt_getOffset),
  M("getYear", "()I", ldt_getYear),
  M("getMonthValue", "()I", ldt_getMonthValue),
  M("getMonth", "()Ljava/time/Month;", ldt_getMonth),
  M("getDayOfMonth", "()I", ldt_getDayOfMonth),
  M("getHour", "()I", ldt_getHour),
  M("getMinute", "()I", ldt_getMinute),
  M("getSecond", "()I", ldt_getSecond),
  M("getNano", "()I", jt_getNano),
  M("format", "(Ljava/time/format/DateTimeFormatter;)Ljava/lang/String;", jt_format),
  M("toString", "()Ljava/lang/String;", odt_toString),
  M_END,
};

static const struct rt_method rt_local_date_time[] = {
  M("atZone","(Ljava/time/ZoneId;)Ljava/time/ZonedDateTime;",ldt_atZone),
  M("minusDays","(J)Ljava/time/LocalDateTime;",ldt_minusDays),
  SM("ofInstant", "(Ljava/time/Instant;Ljava/time/ZoneId;)Ljava/time/LocalDateTime;", ldt_ofInstant),
  M("toLocalDate", "()Ljava/time/LocalDate;", ldt_toLocalDate),
  SM("now", "()Ljava/time/LocalDateTime;", ldt_now),
  SM("ofEpochSecond", "(JILjava/time/ZoneOffset;)Ljava/time/LocalDateTime;", ldt_ofEpochSecond),
  M("toEpochSecond", "(Ljava/time/ZoneOffset;)J", ldt_toEpochSecond),
  M("toInstant", "(Ljava/time/ZoneOffset;)Ljava/time/Instant;", ldt_toInstant),
  M("getYear", "()I", ldt_getYear),
  M("getMonthValue", "()I", ldt_getMonthValue),
  M("getMonth", "()Ljava/time/Month;", ldt_getMonth),
  M("getDayOfMonth", "()I", ldt_getDayOfMonth),
  M("getHour", "()I", ldt_getHour),
  M("getMinute", "()I", ldt_getMinute),
  M("getSecond", "()I", ldt_getSecond),
  M("getNano", "()I", jt_getNano),
  M("format", "(Ljava/time/format/DateTimeFormatter;)Ljava/lang/String;",
  jt_format),
  M("compareTo", "(Ljava/time/LocalDateTime;)I", jt_compareTo),
  M("compareTo", "(Ljava/time/chrono/ChronoLocalDateTime;)I", jt_compareTo),
  M("compareTo", "(Ljava/lang/Object;)I", jt_compareTo),
  M("isBefore", "(Ljava/time/chrono/ChronoLocalDateTime;)Z", jt_isBefore),
  M("isAfter", "(Ljava/time/chrono/ChronoLocalDateTime;)Z", jt_isAfter),
  M("toString", "()Ljava/lang/String;", ldt_toString),
  M_END,
};

static const struct rt_method rt_date_time_formatter[] = {
  M("withDecimalStyle", "(Ljava/time/format/DecimalStyle;)Ljava/time/format/DateTimeFormatter;", dtf_withDecimalStyle),
  M("withLocale", "(Ljava/util/Locale;)Ljava/time/format/DateTimeFormatter;", dtf_withLocale),
  M("withResolverStyle", "(Ljava/time/format/ResolverStyle;)Ljava/time/format/DateTimeFormatter;", dtf_withResolverStyle),
  SM("ofPattern", "(Ljava/lang/String;)Ljava/time/format/DateTimeFormatter;",
  dtf_ofPattern),
  SM("ofPattern",
  "(Ljava/lang/String;Ljava/util/Locale;)Ljava/time/format/DateTimeFormatter;",
  dtf_ofPattern),
  M("format", "(Ljava/time/temporal/TemporalAccessor;)Ljava/lang/String;",
  dtf_format),
  M_END,
};

/* ---- dvm_android_time.h ---- */
/* MPL-2.0. android.text.format.Time mutable wall-clock state.
 * Unlike java.util.Date, the legacy Android API deliberately uses signed
 * 32-bit epoch seconds, including truncation before narrowing in set(long).
 * Included after dvm_time.h's shared timezone helpers. */
static const struct rt_field rt_android_time_fields[]= {
  {"timezone","Ljava/lang/String;"},{"allDay","Z"},
  {"second","I"},{"minute","I"},{"hour","I"},{"monthDay","I"},
  {"month","I"},{"year","I"},{"weekDay","I"},{"yearDay","I"},
  {"isDst","I"},{"gmtoff","J"},F_END
};
static const char *const android_time_int_fields[]= {
  "second","minute","hour","monthDay","month","year","weekDay","yearDay","isDst"
};
static void android_time_int(struct dvm *vm,dvm_ref self,const char *name,int value)
{
  (dvm_set_field)(vm,self,name,"I",(union dvm_value) {
    .i=value
  });
}
static bool android_time_current_zone(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value zone= {0};
  if(!tz_getDefault(vm,self,args,nargs,&zone))return false;
  return tz_getID(vm,zone.l,NULL,0,out);
}
static void android_time_reset(struct dvm *vm,dvm_ref self,dvm_ref zone)
{
  (dvm_set_field)(vm,self,"timezone","Ljava/lang/String;",(union dvm_value) {
    .l=zone
  });
  (dvm_set_field)(vm,self,"allDay","Z",(union dvm_value) {
    .i=0
  });
  (dvm_set_field)(vm,self,"gmtoff","J",(union dvm_value) {
    .j=0
  });
  for(size_t i=0; i<sizeof android_time_int_fields/sizeof android_time_int_fields[0]; ++i)
    android_time_int(vm,self,android_time_int_fields[i],i==8 ? -1 : 0);
}
static bool android_time_copy(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","time");
    return false;
  }
  for(const struct rt_field *f=rt_android_time_fields; f->name; ++f) {
    union dvm_value value= {0};
    (dvm_get_field)(vm,ARG(0).l,f->name,f->type,&value);
    (dvm_set_field)(vm,self,f->name,f->type,value);
  }
  RETV();
}
static bool android_time_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  const char *sig=builtin_sig(vm);
  union dvm_value zone= {0};
  if(strstr(sig,"Landroid/text/format/Time;"))return android_time_copy(vm,self,args,nargs,out);
  if(nargs)zone=ARG(0);
  else if(!android_time_current_zone(vm,0,NULL,0,&zone))return false;
  if(!zone.l) {
    dvm__throw(vm,"java/lang/NullPointerException","timezoneId is null");
    return false;
  }
  android_time_reset(vm,self,zone.l);
  android_time_int(vm,self,"year",1970);
  android_time_int(vm,self,"monthDay",1);
  RETV();
}
static bool android_time_clear(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","timezone is null");
    return false;
  }
  android_time_reset(vm,self,ARG(0).l);
  RETV();
}
static bool android_time_set_fields(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value zone= {0};
  (dvm_get_field)(vm,self,"timezone","Ljava/lang/String;",&zone);
  android_time_reset(vm,self,zone.l);
  (dvm_set_field)(vm,self,"allDay","Z",(union dvm_value) {
    .i=nargs==3
  });
  for(int i=0; i<6; ++i)android_time_int(vm,self,android_time_int_fields[i],nargs==3 ? (i<3 ? 0 : ARG(i-3).i) : ARG(i).i);
  RETV();
}
static bool android_time_set_millis(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  union dvm_value zone= {0};
  (dvm_get_field)(vm,self,"timezone","Ljava/lang/String;",&zone);
  const char *id=zone.l ? dvm_string_utf8(vm,zone.l) : NULL;
  int32_t seconds=(int32_t)(uint32_t)(ARG(0).j/1000);
  int64_t millis=(int64_t)seconds*1000;
  struct tm tm;
  time_break(millis,id,&tm);
  int fields[]= {tm.tm_sec,tm.tm_min,tm.tm_hour,tm.tm_mday,tm.tm_mon,tm.tm_year+1900,tm.tm_wday,tm.tm_yday,tm.tm_isdst};
  for(size_t i=0; i<sizeof fields/sizeof fields[0]; ++i)android_time_int(vm,self,android_time_int_fields[i],fields[i]);
  (dvm_set_field)(vm,self,"gmtoff","J",(union dvm_value) {
    .j=time_offset(millis,id)
  });
  (dvm_set_field)(vm,self,"allDay","Z",(union dvm_value) {
    .i=0
  });
  RETV();
}
static bool android_time_now(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value millis= {.j=now_millis()};
  return android_time_set_millis(vm,self,&millis,1,out);
}

/* ======== merged from dvm_time_formatter.h ======== */
/* MPL-2.0. Android legacy Time format grammar. Included after dvm_time.h.
 * Android's formatter uses mutable wall fields, ASCII-only case modifiers,
 * and a final digit localization pass over the entire output (even literals).
 * This is deliberately separate from SimpleDateFormat's pattern language.
 */
/* ---- android_time_patterns.h ---- */
/* Generated by scripts/gen-time-format-resources.py.
 * AOSP frameworks/base android-12.0.0_r1 resource data, Apache-2.0.
 * https://www.apache.org/licenses/LICENSE-2.0
 */
static const struct {
  const char *locale, *patterns[3];
} android_time_patterns[]= {
  {"af",{"%-l:%M:%S %p","%d %B %Y","%-l:%M:%S %p %d %b %Y"}},
  {"am",{"%-l:%M:%S %p","%d %B %Y","%-l:%M:%S %p %b %-e %Y"}},
  {"ar",{"%-l:%M:%S %p","%-e %B، %Y","%-l:%M:%S %p %d‏/%m‏/%Y"}},
  {"ar_EG",{"%-l:%M:%S %p","%-e %B، %Y","%-l:%M:%S %p %d‏/%m‏/%Y"}},
  {"bg",{"%H:%M:%S","%d %B %Y","%H:%M:%S %d.%m.%Y"}},
  {"ca",{"%-k:%M:%S","%-e %B de %Y","%-k:%M:%S %d/%m/%Y"}},
  {"cs",{"%-k:%M:%S","%-e. %B %Y","%-k:%M:%S %-e. %-m. %Y"}},
  {"da",{"%H:%M:%S","%-e. %B %Y","%H:%M:%S, %-e. %b %Y"}},
  {"de",{"%H:%M:%S","%-e. %B %Y","%d.%m.%Y, %H:%M:%S"}},
  {"el",{"%-l:%M:%S %p","%d %B %Y","%-l:%M:%S %p %d %b %Y"}},
  {"en_AU",{"%-l:%M:%S %p","%-e %B %Y","%d/%m/%Y, %-l:%M:%S %p"}},
  {"en_CA",{"%-l:%M:%S %p","%B %-e, %Y","%Y-%m-%d, %-l:%M:%S %p"}},
  {"en_GB",{"%H:%M:%S","%-e %B %Y","%-e %b %Y, %H:%M:%S"}},
  {"en_IE",{"%H:%M:%S","%-e %B %Y","%-e %b %Y, %H:%M:%S"}},
  {"en_IN",{"%-l:%M:%S %p","%-e %B %Y","%d-%b-%Y, %-l:%M:%S %p"}},
  {"en_NZ",{"%-l:%M:%S %p","%-e %B %Y","%-e/%m/%Y, %-l:%M:%S %p"}},
  {"en_US",{"%-l:%M:%S %p","%B %-e, %Y","%b %-e, %Y, %-l:%M:%S %p"}},
  {"en_ZA",{"%-l:%M:%S %p","%d %B %Y","%d %b %Y, %-l:%M:%S %p"}},
  {"es",{"%H:%M:%S","%-e de %B de %Y","%d/%m/%Y, %H:%M:%S"}},
  {"es_CO",{"%H:%M:%S","%-e %B %Y","%-e %b %Y, %H:%M:%S"}},
  {"es_CR",{"%H:%M:%S","%-e %B %Y","%-e %b %Y, %H:%M:%S"}},
  {"es_EC",{"%H:%M:%S","%-e %B %Y","%-e %b %Y, %H:%M:%S"}},
  {"es_GT",{"%H:%M:%S","%-e %B %Y","%-e %b %Y, %H:%M:%S"}},
  {"es_HN",{"%H:%M:%S","%-e %B %Y","%-e %b %Y, %H:%M:%S"}},
  {"es_MX",{"%H:%M:%S","%-e %B %Y","%-e %b %Y, %H:%M:%S"}},
  {"es_NI",{"%H:%M:%S","%-e %B %Y","%-e %b %Y, %H:%M:%S"}},
  {"es_PA",{"%H:%M:%S","%-e %B %Y","%-e %b %Y, %H:%M:%S"}},
  {"es_PE",{"%H:%M:%S","%-e %B %Y","%-e %b %Y, %H:%M:%S"}},
  {"es_SV",{"%H:%M:%S","%-e %B %Y","%-e %b %Y, %H:%M:%S"}},
  {"es_US",{"%-l:%M:%S %p","%-e de %B de %Y","%-l:%M:%S %p %b %-e, %Y"}},
  {"fa",{"%-k:%M:%S","%-e %B %Y","%-k:%M:%S،‏ %Y/%-m/%-e"}},
  {"fi",{"%-k.%M.%S","%-e. %B %Y","%-k.%M.%S %-e.%-m.%Y"}},
  {"fi_FI",{"%-k.%M.%S","%-e. %B %Y","%-k.%M.%S %-e.%-m.%Y"}},
  {"fr",{"%H:%M:%S","%-e %B %Y","%-e %b %Y à %H:%M:%S"}},
  {"hi",{"%-l:%M:%S %p","%-e %B %Y","%-l:%M:%S %p %d-%m-%Y"}},
  {"hi_IN",{"%-l:%M:%S %p","%-e %B %Y","%-l:%M:%S %p %d-%m-%Y"}},
  {"hr",{"%H:%M:%S","%-e. %B %Y.","%H:%M:%S %-e.%b.%Y."}},
  {"hr_HR",{"%H:%M:%S","%-e. %B %Y.","%H:%M:%S %-e.%b.%Y."}},
  {"hu",{"%-k:%M:%S","%Y. %B %-e.","%-k:%M:%S %Y.%m.%d."}},
  {"hu_HU",{"%-k:%M:%S","%Y. %B %-e.","%Y.%m.%d., %-k:%M:%S"}},
  {"in",{"%H:%M:%S","%-e %B %Y","%H:%M:%S %-e %b %Y"}},
  {"in_ID",{"%H:%M:%S",NULL,"%H:%M:%S %-e %b %Y"}},
  {"it",{"%H:%M:%S","%d %B %Y","%H:%M:%S %d/%b/%Y"}},
  {"iw",{"%H:%M:%S","%-e ב%B %Y","%H:%M:%S %-e.%-m.%Y"}},
  {"ja",{"%-k:%M:%S","%Y年%-m月%-e日","%Y/%m/%d %-k:%M:%S"}},
  {"ko",{"%p %-l:%M:%S","%Y년 %-m월 %-e일","%Y년 %-m월 %-e일 %p %-l:%M:%S"}},
  {"lt",{"%H:%M:%S","%Y m. %B %-e d.","%H:%M:%S %Y.%m.%d"}},
  {"lt_LT",{"%H:%M:%S","%Y m. %B %-e d.","%H:%M:%S, %Y-%m-%d"}},
  {"lv",{"%H:%M:%S","%Y. gada %-e. %B","%H:%M:%S %Y. gada %-e. %b"}},
  {"lv_LV",{"%H:%M:%S","%Y. gada %-e. %B","%Y. gada %-e. %b, %H:%M:%S"}},
  {"nb",{"%H:%M:%S","%-e. %B %Y","%H:%M:%S %-e. %b %Y"}},
  {"nl",{"%H:%M:%S","%-e %B %Y","%H:%M:%S %-e %b %Y"}},
  {"pl",{"%H:%M:%S","%-e %B %Y","%d.%m.%Y %H:%M:%S"}},
  {"pt",{"%H:%M:%S","%-e de %B de %Y","%H:%M:%S %d/%m/%Y"}},
  {"pt_PT",{"%H:%M:%S","%-e de %B de %Y","%H:%M:%S %-e de %b de %Y"}},
  {"ro",{"%H:%M:%S","%-e %B %Y","%H:%M:%S, %d.%m.%Y"}},
  {"ro_RO",{"%H:%M:%S","%-e %B %Y","%H:%M:%S, %d.%m.%Y"}},
  {"root",{"%-l:%M:%S %p","%B %-e, %Y","%b %-e, %Y, %-l:%M:%S %p"}},
  {"ru",{"%-k:%M:%S","%-e %B %Y г.","%-k:%M:%S, %d.%m.%Y"}},
  {"sk",{"%-k:%M:%S","%-e. %B %Y","%-k:%M:%S %-e.%-m.%Y"}},
  {"sk_SK",{"%-k:%M:%S","%-e. %B %Y","%-k:%M:%S %-e. %-m. %Y"}},
  {"sl",{"%H:%M:%S","%d. %B %Y","%H:%M:%S %-e. %b. %Y"}},
  {"sl_SI",{"%H:%M:%S","%d. %B %Y","%H:%M:%S, %-e. %b %Y"}},
  {"sr",{"%H.%M.%S","%d. %B %Y.","%H.%M.%S %d.%m.%Y."}},
  {"sr_RS",{"%H.%M.%S","%d. %B %Y.","%H.%M.%S %d.%m.%Y."}},
  {"sv",{"%H:%M:%S","%-e %B %Y","%H:%M:%S %-e %b %Y"}},
  {"sw",{"%H:%M:%S","%Y %B %-e","%H:%M:%S %Y %b %-e"}},
  {"th",{"%-k:%M:%S","%-e %B %Y","%-k:%M:%S, %-e %b %Y"}},
  {"th_TH",{"%-k:%M:%S","%-e %B %Y","%-k:%M:%S, %-e %b %Y"}},
  {"tl",{"%H:%M:%S","%Y %B %-e","%H:%M:%S %Y %b %-e"}},
  {"tr",{"%H:%M:%S","%d %B %Y","%d %b %Y %H:%M:%S"}},
  {"uk",{"%H:%M:%S","%-e %B %Y р.","%H:%M:%S %-e %b %Y"}},
  {"uk_UA",{"%H:%M:%S","%-e %B %Y р.","%-e %b %Y р., %H:%M:%S"}},
  {"vi",{"%H:%M:%S","Ngày %d tháng %-m năm %Y","%d-%m-%Y %H:%M:%S"}},
  {"vi_VN",{"%H:%M:%S","Ngày %d tháng %-m năm %Y","%d-%m-%Y %H:%M:%S"}},
  {"zh_CN",{"%p %I:%M:%S","%Y 年 %-m 月 %-e 日","%Y 年 %-m 月 %-e 日%p %I:%M:%S"}},
  {"zh_TW",{"%p %I:%M:%S","%Y 年 %-m 月 %-e 日","%Y/%-m/%-e %p %I:%M:%S"}},
  {"zu",{"%-l:%M:%S %p","%-e %B %Y","%-l:%M:%S %p %-e %b %Y"}},
};
struct android_time_format {
  struct dvm *vm;
  struct rt_bytes output;
  int32_t fields[9], offset;
  dvm_ref timezone;
  const char *const *symbols;
  const char *const *standalone;
  char locale[256];
  unsigned zero;
};
static const char *android_time_pattern(const char *locale,unsigned kind)
{
  char name[256];
  snprintf(name,sizeof name,"%s",locale);
  for(;;) {
    for(size_t i=0; i<sizeof android_time_patterns/sizeof android_time_patterns[0]; ++i)
      if(!strcmp(name,android_time_patterns[i].locale) && android_time_patterns[i].patterns[kind])
        return android_time_patterns[i].patterns[kind];
    char *end=strrchr(name,'_');
    if(end)*end=0;
    else if(strcmp(name,"root"))strcpy(name,"root");
    else return "";
  }
}
static bool android_time_text(struct android_time_format *f,const char *text,int modifier)
{
  for(const unsigned char *p=(const unsigned char *)text; *p; ++p) {
    unsigned char c=*p;
    if((modifier=='^' || modifier=='#') && c>='a' && c<='z')c-=32;
    else if((modifier=='#' || modifier=='P') && c>='A' && c<='Z')c+=32;
    if(!bytes_append(&f->output,&c,1))return false;
  }
  return true;
}
static bool android_time_number(struct android_time_format *f,int32_t number,int width,int modifier,bool spaces)
{
  if(modifier=='-')return bytes_printf(&f->output,"%d",number);
  if(modifier=='_' || (spaces && modifier!='0'))return bytes_printf(&f->output,"%*d",width,number);
  return bytes_printf(&f->output,"%0*d",width,number);
}
static bool android_time_year(struct android_time_format *f,int32_t year,bool top,bool bottom,int modifier)
{
  int lead=year/100,trail=year%100;
  if(top) {
    if(!lead && trail<0) {
      if(!bytes_append(&f->output,"-0",2))return false;
    }
    else if(!android_time_number(f,lead,2,modifier,false))return false;
  }
  return !bottom || android_time_number(f,trail<0 ? -trail : trail,2,modifier,false);
}
static bool android_time_leap(int64_t year)
{
  return year%4==0 && (year%100!=0 || year%400==0);
}
static int64_t android_time_wall_seconds(const int32_t fields[9])
{
  int64_t carry=lc_floor(fields[4],12),year=(int64_t)fields[5]+carry;
  unsigned month=(unsigned)((int64_t)fields[4]-carry*12)+1;
  return (lc_civil_day(year,month,1,true)-LC_EPOCH_JD+(int64_t)fields[3]-1)*86400+
         (int64_t)fields[2]*3600+(int64_t)fields[1]*60+fields[0];
}
/* Work on the formatter's wall-time copy. %s normalizes this copy, while
 * the public Time object is never modified by format(). */
static int32_t android_time_format_seconds(struct android_time_format *f)
{
  const char *id=dvm_string_utf8(f->vm,f->timezone);
  if(!id)id="GMT";
  dvm_ref zone=cal_zone_make(f->vm,id,false);
  union dvm_value rules= {0};
  if(!zone)return -1;
  (dvm_get_field)(f->vm,zone,"rules","Ljava/lang/String;",&rules);
  id=rules.l ? dvm_string_utf8(f->vm,rules.l) : "GMT";
  struct tm tm= {0};
  tm.tm_sec=f->fields[0];
  tm.tm_min=f->fields[1];
  tm.tm_hour=f->fields[2];
  tm.tm_mday=f->fields[3];
  tm.tm_mon=f->fields[4];
  tm.tm_year=(int32_t)((uint32_t)f->fields[5]-1900u);
  tm.tm_isdst=f->fields[8]<0 ? -1 : f->fields[8]>0;
  int64_t seconds;
#ifdef _WIN32
  int64_t millis;
  if(luna_calendar_assemble(&tm,id,0,&millis))return -1;
  seconds=millis/1000;
#else
  arm_exec_timezone_lock();
  const char *old=getenv("TZ");
  char *saved=old ? strdup(old) : NULL;
  if(old && !saved) {
    arm_exec_timezone_unlock();
    return -1;
  }
  setenv("TZ",id,1);
  tzset();
  errno=0;
  time_t value=mktime(&tm);
  int error=errno;
  if(saved) {
    setenv("TZ",saved,1);
    free(saved);
  }
  else unsetenv("TZ");
  tzset();
  arm_exec_timezone_unlock();
  if(error==EOVERFLOW)return -1;
  seconds=value;
#endif
  if(seconds<INT32_MIN || seconds>INT32_MAX)return -1;
  time_break(seconds*1000,id,&tm);
  int32_t fields[]= {tm.tm_sec,tm.tm_min,tm.tm_hour,tm.tm_mday,tm.tm_mon,tm.tm_year+1900,tm.tm_wday,tm.tm_yday,tm.tm_isdst};
  /* Android WallTime with unknown DST cannot invent an instant inside a
   * skipped wall interval. Permit ordinary field overflow, but reject a host
   * mktime adjustment across a zone transition. */
  if(f->fields[8]<0 && android_time_wall_seconds(fields)!=android_time_wall_seconds(f->fields))return -1;
  memcpy(f->fields,fields,sizeof fields);
  f->offset=time_offset(seconds*1000,id);
  return (int32_t)seconds;
}
static bool android_time_format_pattern(struct android_time_format *f,const char *pattern,size_t length,unsigned depth)
{
  if(depth>8)return false;
  for(size_t i=0; i<length; ++i) {
    unsigned char token=pattern[i];
    int modifier=0;
    if(token!='%') {
      if(!bytes_append(&f->output,&token,1))return false;
      continue;
    }
    while(i+1<length) {
      token=pattern[++i];
      if(strchr("_-0^#",token) && token) {
        modifier=token;
        continue;
      }
      if(token=='E' || token=='O')continue;
      break;
    }
    int32_t *v=f->fields,number=0;
    int width=2;
    bool spaces=false;
    const char *text=NULL,*nested=NULL;
    bool numeric=false;
    switch(token) {
    case 'A':
    case 'a':
      text=v[6]<0 || v[6]>6 ? "?" : f->symbols[(token=='A' ? 29 : 37)+v[6]];
      break;
    case 'B':
    case 'b':
    case 'h':
      text=v[4]<0 || v[4]>11 ? "?" : token=='B' && modifier=='-' ? f->standalone[v[4]] : f->symbols[(token=='B' ? 2 : 15)+v[4]];
      break;
    case 'p':
    case 'P':
      text=f->symbols[44+(v[2]>=12)];
      if(token=='P')modifier='P';
      break;
    case 'C':
    case 'y':
    case 'Y':
      if(!android_time_year(f,v[5],token!='y',token!='C',modifier))return false;
      continue;
    case 'c':
      nested=android_time_pattern(f->locale,2);
      break;
    case 'x':
      nested=android_time_pattern(f->locale,1);
      break;
    case 'X':
      nested=android_time_pattern(f->locale,0);
      break;
    case 'D':
      nested="%m/%d/%y";
      break;
    case 'F':
      nested="%Y-%m-%d";
      break;
    case 'R':
      nested="%H:%M";
      break;
    case 'r':
      nested="%I:%M:%S %p";
      break;
    case 'T':
      nested="%H:%M:%S";
      break;
    case 'v':
      nested="%e-%b-%Y";
      break;
    case '+':
      nested="%a %b %e %H:%M:%S %Z %Y";
      break;
    case 'd':
    case 'e':
      number=v[3];
      spaces=token=='e';
      numeric=true;
      break;
    case 'H':
    case 'k':
      number=v[2];
      spaces=token=='k';
      numeric=true;
      break;
    case 'I':
    case 'l':
      number=v[2]%12 ? v[2]%12 : 12;
      spaces=token=='l';
      numeric=true;
      break;
    case 'j':
      number=(int32_t)((uint32_t)v[7]+1u);
      width=3;
      numeric=true;
      break;
    case 'M':
      number=v[1];
      numeric=true;
      break;
    case 'm':
      number=(int32_t)((uint32_t)v[4]+1u);
      numeric=true;
      break;
    case 'S':
      number=v[0];
      numeric=true;
      break;
    case 's':
      if(!bytes_printf(&f->output,"%d",android_time_format_seconds(f)))return false;
      continue;
    case 'U':
      number=(int32_t)((uint32_t)v[7]+7u-(uint32_t)v[6])/7;
      numeric=true;
      break;
    case 'W':
      number=(int32_t)((uint32_t)v[7]+7u-(uint32_t)(v[6] ? (int32_t)((uint32_t)v[6]-1u) : 6))/7;
      numeric=true;
      break;
    case 'u':
    case 'w':
      if(!bytes_printf(&f->output,"%d",token=='w' ? v[6] : v[6] ? v[6] : 7))return false;
      continue;
    case 'G':
    case 'g':
    case 'V': {
      int64_t year=v[5],thursday=(int64_t)v[7]+3-((int64_t)v[6]+6)%7;
      if(thursday<0) {
        --year;
        thursday+=android_time_leap(year) ? 366 : 365;
      }
      else if(thursday>=(android_time_leap(year) ? 366 : 365)) {
        thursday-=android_time_leap(year) ? 366 : 365;
        ++year;
      }
      if(token!='V') {
        if(!android_time_year(f,(int32_t)(uint32_t)year,token=='G',true,modifier))return false;
        continue;
      }
      number=(int32_t)(thursday/7+1);
      numeric=true;
      break;
    }
    case 'z': {
      if(v[8]<0)continue;
      unsigned char sign=f->offset<0 ? '-' : '+';
      if(!bytes_append(&f->output,&sign,1))return false;
      int32_t offset=f->offset<0 ? (int32_t)(0u-(uint32_t)f->offset) : f->offset;
      offset/=60;
      number=(int32_t)((uint32_t)(offset/60)*100u+(uint32_t)(offset%60));
      width=4;
      numeric=true;
      break;
    }
    case 'Z': {
      if(v[8]<0)continue;
      const char *id=dvm_string_utf8(f->vm,f->timezone);
      dvm_ref zone=cal_zone_make(f->vm,id ? id : "GMT",false);
      union dvm_value args[2]= {{.i=v[8]!=0},{.i=0}},result= {0};
      if(!zone || !tz_getDisplayName(f->vm,zone,args,2,&result))return false;
      text=result.l ? dvm_string_utf8(f->vm,result.l) : "";
      break;
    }
    case 'n':
      text="\n";
      break;
    case 't':
      text="\t";
      break;
    default:
      if(!bytes_append(&f->output,&token,1))return false;
      continue;
    }
    if(nested) {
      if(!android_time_format_pattern(f,nested,strlen(nested),depth+1))return false;
    }
    else if(text) {
      if(!android_time_text(f,text,modifier))return false;
    }
    else if(numeric && !android_time_number(f,number,width,modifier,spaces))return false;
  }
  return true;
}
static bool android_time_format(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  struct android_time_format f= {.vm=vm};
  union dvm_value value= {0},locale= {0};
  for(size_t i=0; i<9; ++i) {
    (dvm_get_field)(vm,self,android_time_int_fields[i],"I",&value);
    f.fields[i]=value.i;
  }
  (dvm_get_field)(vm,self,"gmtoff","J",&value);
  f.offset=(int32_t)(uint32_t)value.j;
  (dvm_get_field)(vm,self,"allDay","Z",&value);
  if(value.i && (f.fields[0] || f.fields[1] || f.fields[2])) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","allDay requires zero hour, minute and second");
    return false;
  }
  (dvm_get_field)(vm,self,"timezone","Ljava/lang/String;",&value);
  f.timezone=value.l;
  if(!loc_getDefault(vm,0,NULL,0,&locale) || !date_locale_name(vm,locale.l,f.locale,sizeof f.locale))return false;
  char name[256];
  snprintf(name,sizeof name,"%s",f.locale);
  const struct date_symbol_locale data=dfs_locale(name);
  f.symbols=date_symbol_rows[data.symbols];
  f.standalone=date_standalone_months(f.locale);
  f.zero=date_pattern_rows[data.patterns].zero;
  const char *pattern=ARG(0).l ? dvm_string_utf8(vm,ARG(0).l) : "%c";
  size_t length=ARG(0).l ? dvm__obj(vm,ARG(0).l)->utf8_len : 2;
  bool good=android_time_format_pattern(&f,pattern,length,0);
  if(dvm_exception(vm))good=false;
  struct rt_bytes localized= {0};
  for(size_t i=0; good && i<f.output.len; ++i) {
    unsigned char c=f.output.p[i];
    if(f.zero!='0' && c>='0' && c<='9') {
      uint32_t cp=f.zero+c-'0';
      uint16_t units[2];
      size_t count=1;
      if(cp>0xffff) {
        cp-=0x10000;
        units[0]=0xd800+(cp>>10);
        units[1]=0xdc00+(cp&1023);
        count=2;
      }
      else units[0]=(uint16_t)cp;
      char text[6];
      size_t n=jcs_utf16_to_wtf8(units,count,text);
      good=bytes_append(&localized,text,n);
    } else good=bytes_append(&localized,&c,1);
  }
  if(good)out->l=dvm_new_string_n(vm,(const char *)localized.p,localized.len);
  free(f.output.p);
  free(localized.p);
  if(!good) {
    if(!dvm_exception(vm))dvm__throw(vm,"java/lang/OutOfMemoryError","Time.format");
    return false;
  }
  return out->l!=0;
}

static const struct rt_method rt_android_time[]= {
  SM("getCurrentTimezone","()Ljava/lang/String;",android_time_current_zone),
  M("<init>","()V",android_time_init),M("<init>","(Ljava/lang/String;)V",android_time_init),
  M("<init>","(Landroid/text/format/Time;)V",android_time_init),
  M("clear","(Ljava/lang/String;)V",android_time_clear),
  M("set","(Landroid/text/format/Time;)V",android_time_copy),
  M("set","(J)V",android_time_set_millis),M("set","(III)V",android_time_set_fields),
  M("format","(Ljava/lang/String;)Ljava/lang/String;",android_time_format),
  M("set","(IIIIII)V",android_time_set_fields),M("setToNow","()V",android_time_now),M_END
};
