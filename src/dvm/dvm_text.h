/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Android text direction and java.text formatting.
 * * Implementation section of dvm_runtime.c; shared helpers remain in that
 * * translation unit. Keep registration tables in dvm_runtime.c.
 */
#include <locale.h>
#include <fenv.h>

/* Boundary offsets use the CharacterIterator's UTF-16 index space, including
 * its nonzero begin index. Compute boundaries once when the text changes. */
struct rt_break_cursor {
  int begin, end, position;
  unsigned mask;
  unsigned char *boundaries;
};

static void break_cursor_destroy(void *data)
{
  struct rt_break_cursor *cursor=data;
  free(cursor->boundaries);
  free(cursor);
}

static const struct rt_field rt_break_fields[]={{"localeTag","Ljava/lang/String;"},F_END};

static bool break_clone(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  if(!o_clone(vm,self,args,nargs,out) || !out->l) return false;
  struct rt_break_cursor *src=dvm__obj(vm,self)->data;
  if(!src) return true;
  struct rt_break_cursor *copy=malloc(sizeof *copy);
  if(copy) {
    *copy=*src;
    if(src->boundaries) {
      size_t size=(size_t)(src->end-src->begin)+1;
      copy->boundaries=malloc(size);
      if(!copy->boundaries) { free(copy); copy=NULL; }
      else memcpy(copy->boundaries,src->boundaries,size);
    }
  }
  if(!copy) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","BreakIterator clone");
    return false;
  }
  struct dvm_object *obj=dvm__obj(vm,out->l);
  obj->data=copy;
  obj->data_destroy=break_cursor_destroy;
  return true;
}

static bool break_factory(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  union dvm_value locale=ARG(0),tag={0};
  if(!nargs && !loc_getDefault(vm,0,NULL,0,&locale)) return false;
  if(!locale.l) {
    dvm__throw(vm,"java/lang/NullPointerException","locale");
    return false;
  }
  if(!loc_toLanguageTag(vm,locale.l,NULL,0,&tag)) return false;
  dvm_ref ref=dvm_new_object(vm,dvm_find_class(vm,"java/text/BreakIterator"));
  if(!ref || !dvm_set_field(vm,ref,"localeTag","Ljava/lang/String;",tag)) return false;
  struct rt_break_cursor *cursor=calloc(1,sizeof *cursor);
  if(!cursor) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","BreakIterator");
    return false;
  }
  cursor->mask=builtin_is("getCharacterInstance") ? 2 : 1;
  struct dvm_object *obj=dvm__obj(vm,ref);
  obj->data=cursor;
  obj->data_destroy=break_cursor_destroy;
  RETL(ref);
}

static bool break_set_text(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  dvm_ref text=ARG(0).l;
  struct rt_text_units units={0};
  int begin=0;
  if(!text) {
    dvm__throw(vm,"java/lang/NullPointerException","text");
    return false;
  }
  if(!strcmp(builtin_sig(vm),"(Ljava/lang/String;)V")) {
    if(!text_read_units(vm,text,false,"java/lang/NullPointerException",&units)) return false;
  } else {
    union dvm_value first={0},end={0},ch={0};
    if(!virtual_call(vm,text,"getBeginIndex","()I",&first) ||
       !virtual_call(vm,text,"getEndIndex","()I",&end)) return false;
    begin=first.i;
    if(begin<0 || end.i<begin) {
      dvm__throw(vm,"java/lang/IllegalArgumentException","CharacterIterator range");
      return false;
    }
    units.length=(size_t)(end.i-begin);
    units.data=units.owned=calloc(units.length+1,sizeof *units.owned);
    if(!units.data) goto oom;
    struct dvm_method *next=dvm_find_method(vm,dvm_object_class(vm,text),"next","()C");
    if(!next || !virtual_call(vm,text,"first","()C",&ch)) goto fail;
    for(size_t i=0;i<units.length;++i) {
      units.owned[i]=(uint16_t)ch.i;
      if(!dvm_call(vm,next,text,NULL,0,&ch)) goto fail;
    }
    if(!virtual_call(vm,text,"first","()C",&ch)) goto fail;
  }
  union dvm_value tag={0};
  if(!dvm_get_field(vm,self,"localeTag","Ljava/lang/String;",&tag)) goto fail;
  unsigned char *boundaries=malloc(units.length+1);
  if(!boundaries) goto oom;
  if(!luna_overlay_text_breaks(units.data,units.length,dvm_string_utf8(vm,tag.l),boundaries)) {
    free(boundaries);
    goto oom;
  }
  struct rt_break_cursor *cursor=dvm__obj(vm,self)->data;
  free(cursor->boundaries);
  cursor->boundaries=boundaries;
  cursor->position=cursor->begin=begin;
  cursor->end=begin+(int)units.length;
  free(units.owned);
  RETV();
oom:
  dvm__throw(vm,"java/lang/OutOfMemoryError","text boundaries");
fail:
  free(units.owned);
  return false;
}

static bool break_move(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  struct rt_break_cursor *c=dvm__obj(vm,self)->data;
  const char *name=builtin_name(vm);
  if(dvm_streq(name,"first")) RETI(c->position=c->begin);
  if(dvm_streq(name,"last")) RETI(c->position=c->end);
  if(dvm_streq(name,"current")) RETI(c->position);
  bool boundary=dvm_streq(name,"isBoundary");
  bool offset=boundary || dvm_streq(name,"following") || dvm_streq(name,"preceding");
  int steps=dvm_streq(name,"previous") || dvm_streq(name,"preceding") ? -1 : 1;
  if(offset) {
    int at=ARG(0).i;
    if(at<c->begin || at>c->end) {
      dvm__throw(vm,"java/lang/IllegalArgumentException","offset %d",at);
      return false;
    }
    c->position=at;
    if(boundary && (at==c->begin || at==c->end || (c->boundaries[at-c->begin]&c->mask))) RETI(1);
  } else if(nargs) steps=ARG(0).i;
  while(steps) {
    int dir=steps<0 ? -1 : 1;
    if(c->position==(dir<0 ? c->begin : c->end)) RETI(-1);
    do {
      c->position+=dir;
    } while(c->position!=c->begin && c->position!=c->end &&
            !(c->boundaries[c->position-c->begin]&c->mask));
    steps-=dir;
  }
  RETI(boundary ? 0 : c->position);
}

static const struct rt_method rt_break_methods[]={
  M("clone","()Ljava/lang/Object;",break_clone),
  SM("getLineInstance","()Ljava/text/BreakIterator;",break_factory),
  SM("getLineInstance","(Ljava/util/Locale;)Ljava/text/BreakIterator;",break_factory),
  SM("getCharacterInstance","()Ljava/text/BreakIterator;",break_factory),
  SM("getCharacterInstance","(Ljava/util/Locale;)Ljava/text/BreakIterator;",break_factory),
  M("setText","(Ljava/lang/String;)V",break_set_text),
  M("setText","(Ljava/text/CharacterIterator;)V",break_set_text),
  M("first","()I",break_move),M("last","()I",break_move),M("current","()I",break_move),
  M("next","()I",break_move),M("next","(I)I",break_move),M("previous","()I",break_move),
  M("following","(I)I",break_move),M("preceding","(I)I",break_move),M("isBoundary","(I)Z",break_move),M_END
};

static const char *const decsym_interfaces[]= {"Ljava/lang/Cloneable;","Ljava/io/Serializable;",NULL};

/* Number formatting uses instance-local symbols, never the host LC_NUMERIC.
 * The locale groups below cover the numeric conventions implemented here;
 * unknown locale identifiers inherit the root decimal convention. */
static const struct rt_field rt_decimal_symbols_fields[] = {
  {"zeroDigit","C"},{"decimalSeparator","C"},{"groupingSeparator","C"},
  {"minusSign","C"},{"primaryGroup","I"},{"secondaryGroup","I"},F_END
};
static bool decsym_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value locale= {0};
  if(nargs) {
    locale=args[0];
    if(!locale.l) {
      dvm__throw(vm,"java/lang/NullPointerException","locale");
      return false;
    }
  } else if(!loc_getDefault(vm,0,NULL,0,&locale)) return false;
  const char *language=loc_field_utf8(vm,locale.l,"language");
  const char *country=loc_field_utf8(vm,locale.l,"country");
  uint16_t zero='0',decimal='.',group=',';
  int secondary=3;
  static const char *const comma_languages[]= {"de","da","el","es","id","is","it","nl","pt","ro","tr","vi",NULL};
  static const char *const space_languages[]= {"bg","cs","et","fi","hr","hu","lt","lv","nb","nn","pl","ru","sk","sl","sq","sv","uk",NULL};
  for(size_t i=0; comma_languages[i]; ++i) if(!strcmp(language,comma_languages[i])) {
      decimal=',';
      group='.';
      break;
    }
  for(size_t i=0; space_languages[i]; ++i) if(!strcmp(language,space_languages[i])) {
      decimal=',';
      group=0x00a0;
      break;
    }
  if(!strcmp(language,"fr")) {
    decimal=',';
    group=!strcmp(country,"CA") ? 0x00a0 : 0x202f;
  }
  if(!strcmp(language,"de") && (!strcmp(country,"CH") || !strcmp(country,"LI"))) {
    decimal='.';
    group=0x2019;
  }
  if(!strcmp(language,"ar") && strcmp(country,"DZ") && strcmp(country,"MA") && strcmp(country,"TN") && strcmp(country,"LY")) {
    zero=0x0660;
    decimal=0x066b;
    group=0x066c;
  }
  if(!strcmp(language,"fa")) {
    zero=0x06f0;
    decimal=0x066b;
    group=0x066c;
  }
  if(!strcmp(language,"bn")) zero=0x09e6;
  if(!strcmp(language,"mr") || !strcmp(language,"ne")) zero=0x0966;
  if(!strcmp(language,"as")) zero=0x09e6;
  if(!strcmp(language,"bn") || !strcmp(language,"as") || !strcmp(language,"hi") ||
      !strcmp(language,"mr") || !strcmp(language,"ne") ||
      ((!strcmp(language,"en") || !strcmp(language,"ta") || !strcmp(language,"te") || !strcmp(language,"kn") || !strcmp(language,"ml")) && !strcmp(country,"IN"))) secondary=2;
  (void)(dvm_set_field)(vm,self,"zeroDigit","C",(union dvm_value) {
    .i=zero
  });
  (void)(dvm_set_field)(vm,self,"decimalSeparator","C",(union dvm_value) {
    .i=decimal
  });
  (void)(dvm_set_field)(vm,self,"groupingSeparator","C",(union dvm_value) {
    .i=group
  });
  (void)(dvm_set_field)(vm,self,"minusSign","C",(union dvm_value) {
    .i='-'
  });
  rt_set_int(vm,self,"primaryGroup",3);
  rt_set_int(vm,self,"secondaryGroup",secondary);
  RETV();
}
static dvm_ref decsym_copy(struct dvm *vm,dvm_ref source)
{
  dvm_ref copy=dvm_new_object(vm,dvm_find_class(vm,"java/text/DecimalFormatSymbols"));
  if(!copy) return 0;
  for(const struct rt_field *f=rt_decimal_symbols_fields; f->name; ++f) {
    union dvm_value value= {0};
    (void)(dvm_get_field)(vm,source,f->name,f->type,&value);
    (void)(dvm_set_field)(vm,copy,f->name,f->type,value);
  }
  return copy;
}
static bool decsym_factory(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  dvm_ref symbols=dvm_new_object(vm,dvm_find_class(vm,"java/text/DecimalFormatSymbols"));
  if(!symbols) return false;
  dvm_pin(vm,symbols);
  union dvm_value ignored= {0};
  bool good=decsym_init(vm,symbols,args,nargs,&ignored);
  dvm_unpin(vm,symbols);
  if(!good) return false;
  RETL(symbols);
}
static bool decsym_clone(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETL(decsym_copy(vm,self));
}
static bool decsym_char(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  const char *name=builtin_name(vm);
  const char *field=strstr(name,"ZeroDigit") ? "zeroDigit" : strstr(name,"DecimalSeparator") ? "decimalSeparator" :
                    strstr(name,"GroupingSeparator") ? "groupingSeparator" : "minusSign";
  union dvm_value value= {0};
  if(nargs) {
    (void)(dvm_set_field)(vm,self,field,"C",args[0]);
    RETV();
  }
  (void)(dvm_get_field)(vm,self,field,"C",&value);
  *out=value;
  return true;
}
static const struct rt_method rt_decimal_symbols[]= {
  M("<init>","()V",decsym_init),M("<init>","(Ljava/util/Locale;)V",decsym_init),
  SM("getInstance","()Ljava/text/DecimalFormatSymbols;",decsym_factory),
  SM("getInstance","(Ljava/util/Locale;)Ljava/text/DecimalFormatSymbols;",decsym_factory),
  M("clone","()Ljava/lang/Object;",decsym_clone),
  M("getZeroDigit","()C",decsym_char),M("setZeroDigit","(C)V",decsym_char),
  M("getDecimalSeparator","()C",decsym_char),M("setDecimalSeparator","(C)V",decsym_char),
  M("getGroupingSeparator","()C",decsym_char),M("setGroupingSeparator","(C)V",decsym_char),
  M("getMinusSign","()C",decsym_char),M("setMinusSign","(C)V",decsym_char),M_END
};
static const struct rt_field rt_decimal_style_fields[] = {
  {"zeroDigit","C"}, {"positiveSign","C"}, {"negativeSign","C"}, {"decimalSeparator","C"}, F_END
};

static bool decimal_style_of(struct dvm *vm, dvm_ref self,
                             const union dvm_value *args, int nargs, union dvm_value *out)
{
  (void)self;
  union dvm_value symbols = {0}, zero = {0}, minus = {0}, dot = {0};
  if (!decsym_factory(vm, 0, args, nargs, &symbols)) return false;
  (void)(dvm_get_field)(vm, symbols.l, "zeroDigit", "C", &zero);
  (void)(dvm_get_field)(vm, symbols.l, "minusSign", "C", &minus);
  (void)(dvm_get_field)(vm, symbols.l, "decimalSeparator", "C", &dot);
  struct dvm_class *c = dvm__class_by_desc(vm, "Ljava/time/format/DecimalStyle;");
  dvm_ref style = c ? dvm_new_object(vm, c) : 0;
  if (!style) return false;
  (void)(dvm_set_field)(vm, style, "zeroDigit", "C", zero);
  (void)(dvm_set_field)(vm, style, "positiveSign", "C", (union dvm_value){.i='+'});
  (void)(dvm_set_field)(vm, style, "negativeSign", "C", minus);
  (void)(dvm_set_field)(vm, style, "decimalSeparator", "C", dot);
  RETL(style);
}

static const struct rt_method rt_decimal_style[] = {
  SM("of", "(Ljava/util/Locale;)Ljava/time/format/DecimalStyle;", decimal_style_of),
  SM("ofDefaultLocale", "()Ljava/time/format/DecimalStyle;", decimal_style_of),
  M_END,
};

static int decfmt_symbol(struct dvm *vm,dvm_ref self,const char *name,int fallback)
{
  union dvm_value symbols= {0},value= {0};
  (void)(dvm_get_field)(vm,self,"symbols","Ljava/text/DecimalFormatSymbols;",&symbols);
  if(!symbols.l || !(dvm_get_field)(vm,symbols.l,name,"C",&value)) return fallback;
  return value.i;
}

/* java.text.DecimalFormat.  Only the pattern features that change the output
 * are modelled: the fraction-digit range and grouping. */
static const struct rt_field rt_decimal_format_fields[] = {
  { "pattern", "Ljava/lang/String;" },
  { "minFrac", "I" }, { "maxFrac", "I" }, { "minInt", "I" }, { "maxInt", "I" },
  { "primaryGroup", "I" }, { "secondaryGroup", "I" },
  { "grouping", "Z" }, { "parseIntegerOnly", "Z" }, { "symbols", "Ljava/text/DecimalFormatSymbols;" },
  { "posPrefix", "Ljava/lang/String;" }, { "posSuffix", "Ljava/lang/String;" },
  { "negPrefix", "Ljava/lang/String;" }, { "negSuffix", "Ljava/lang/String;" },
  { "multiplier", "I" }, F_END
};

/* One affix of a DecimalFormat pattern: the text outside the digit
 * placeholders of a (sub)pattern.  Quotes make characters literal ('' is a
 * quote), and an unquoted % or U+2030 (per mille) both prints itself and sets
 * the multiplier, as java.text.DecimalFormat.applyPattern does. */
static bool decfmt_is_digit_char(char c)
{
  return c=='#' || c=='0' || c==',' || c=='.';
}
static void decfmt_affix(const char *begin,const char *end,char *out,size_t capacity,int *multiplier)
{
  size_t used=0;
  bool quote=false;
  for(const char *p=begin; p<end && used+4<capacity; ++p) {
    if(*p=='\'') {
      if(p+1<end && p[1]=='\'') out[used++]=*++p;
      else quote=!quote;
      continue;
    }
    if(!quote) {
      if(*p=='%') *multiplier=100;
      else if(end-p>=3 && (unsigned char)p[0]==0xe2 && (unsigned char)p[1]==0x80 && (unsigned char)p[2]==0xb0) *multiplier=1000;
    }
    out[used++]=*p;
  }
  out[used]=0;
}
/* Splits one subpattern at its first and last digit placeholder. */
static void decfmt_subpattern(const char *begin,const char *end,char *prefix,char *suffix,size_t capacity,int *multiplier)
{
  const char *first=NULL,*last=NULL;
  bool quote=false;
  for(const char *p=begin; p<end; ++p) {
    if(*p=='\'') {
      quote=!quote;
      continue;
    }
    if(quote || !decfmt_is_digit_char(*p)) continue;
    if(!first) first=p;
    last=p;
  }
  if(!first) first=last=end-1;
  decfmt_affix(begin,first,prefix,capacity,multiplier);
  decfmt_affix(last+1,end,suffix,capacity,multiplier);
}
static void decfmt_apply_affixes(struct dvm *vm,dvm_ref self,const char *pattern)
{
  char pp[128]="",ps[128]="",np[128]="",ns[128]="";
  int multiplier=1,ignored=1;
  const char *end=pattern ? pattern+strlen(pattern) : NULL,*semi=NULL;
  bool quote=false;
  for(const char *p=pattern; p && p<end; ++p) {
    if(*p=='\'') quote=!quote;
    else if(*p==';' && !quote) {
      semi=p;
      break;
    }
  }
  if(pattern) decfmt_subpattern(pattern,semi ? semi : end,pp,ps,sizeof pp,&multiplier);
  if(semi) decfmt_subpattern(semi+1,end,np,ns,sizeof np,&ignored);
  union dvm_value v= {0};
  v.l=dvm_new_string(vm,pp);
  (void)(dvm_set_field)(vm,self,"posPrefix","Ljava/lang/String;",v);
  v.l=dvm_new_string(vm,ps);
  (void)(dvm_set_field)(vm,self,"posSuffix","Ljava/lang/String;",v);
  /* Without an explicit negative subpattern the negative form is the minus
   * sign in front of the positive prefix, and the same suffix. */
  v.l=semi ? dvm_new_string(vm,np) : 0;
  (void)(dvm_set_field)(vm,self,"negPrefix","Ljava/lang/String;",v);
  v.l=semi ? dvm_new_string(vm,ns) : 0;
  (void)(dvm_set_field)(vm,self,"negSuffix","Ljava/lang/String;",v);
  rt_set_int(vm,self,"multiplier",multiplier);
}
static void decfmt_apply(struct dvm *vm,dvm_ref self,const char *pattern)
{
  int min=0,max=0,min_integer=0,digits=0,last=-1,previous=-1;
  bool frac=false,quote=false;
  for(const char *p=pattern; p && *p; ++p) {
    if(*p=='\'') {
      quote=!quote;
      continue;
    }
    if(quote) continue;
    if(*p==';' || *p=='E') break;
    if(*p=='.') {
      frac=true;
      continue;
    }
    if(*p==',' && !frac) {
      previous=last;
      last=digits;
      continue;
    }
    if(*p=='0' || *p=='#') {
      if(frac) {
        ++max;
        if(*p=='0') ++min;
      }
      else {
        ++digits;
        if(*p=='0') ++min_integer;
      }
    }
  }
  (void)(dvm_set_field)(vm,self,"pattern","Ljava/lang/String;",(union dvm_value) {
    .l=dvm_new_string(vm,pattern ? pattern : "")
  });
  rt_set_int(vm,self,"minFrac",min);
  rt_set_int(vm,self,"maxFrac",max);
  rt_set_int(vm,self,"minInt",min_integer);
  rt_set_int(vm,self,"maxInt",309);
  rt_set_int(vm,self,"primaryGroup",last<0 ? 3 : digits-last);
  rt_set_int(vm,self,"secondaryGroup",previous<0 ? digits-last : last-previous);
  (void)(dvm_set_field)(vm,self,"grouping","Z",(union dvm_value) {
    .i=last>=0
  });
  decfmt_apply_affixes(vm,self,pattern);
}

static bool decfmt_init(struct dvm *vm, dvm_ref self,
                        const union dvm_value *args, int nargs,
                        union dvm_value *out)
{
  (void)out;
  if (nargs && !ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","pattern");
    return false;
  }
  const char *pattern = nargs ? dvm_string_utf8(vm, ARG(0).l) : "#,##0.###";
  union dvm_value symbols= {0};
  if(nargs>1) {
    if(!args[1].l) {
      dvm__throw(vm,"java/lang/NullPointerException","symbols");
      return false;
    }
    symbols.l=decsym_copy(vm,args[1].l);
  } else if(!decsym_factory(vm,0,NULL,0,&symbols)) return false;
  if(!symbols.l) return false;
  (void)(dvm_set_field)(vm,self,"symbols","Ljava/text/DecimalFormatSymbols;",symbols);
  rt_set_int(vm,self,"minInt",1);
  rt_set_int(vm,self,"maxInt",309);
  if(!nargs && rt_get_int(vm,symbols.l,"secondaryGroup")==2) pattern="#,##,##0.###";
  decfmt_apply(vm, self, pattern);
  RETV();
}

/* DecimalFormat.getDecimalFormatSymbols() hands out a copy (a change to it does not touch the
 * format); setDecimalFormatSymbols() takes a copy of the argument. */
static bool decfmt_get_symbols(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                               union dvm_value *out)
{
  (void)args; (void)nargs;
  union dvm_value symbols= {0};
  (void)(dvm_get_field)(vm,self,"symbols","Ljava/text/DecimalFormatSymbols;",&symbols);
  if(!symbols.l) RETL(0);
  RETL(decsym_copy(vm,symbols.l));
}
static bool decfmt_set_symbols(struct dvm *vm, dvm_ref self, const union dvm_value *args, int nargs,
                               union dvm_value *out)
{
  (void)nargs;
  if(!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","newSymbols");
    return false;
  }
  union dvm_value copy= {.l=decsym_copy(vm,ARG(0).l)};
  if(!copy.l) return false;
  (void)(dvm_set_field)(vm,self,"symbols","Ljava/text/DecimalFormatSymbols;",copy);
  RETV();
}
static bool decfmt_applyPattern(struct dvm *vm, dvm_ref self,
                                const union dvm_value *args, int nargs,
                                union dvm_value *out)
{
  (void)out;
  if (!nargs || !ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","pattern");
    return false;
  }
  decfmt_apply(vm, self, dvm_string_utf8(vm, ARG(0).l));
  RETV();
}

/* MPL-2.0. Included by dvm_runtime.c after NumberFormat.
 * ChoiceFormat intervals and quoting follow Android libcore. */
static dvm_ref text_from_utf16(struct dvm *vm,const uint16_t *units,size_t length)
{
  if (length>SIZE_MAX/3) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","UTF-16 text");
    return 0;
  }
  char *text=malloc(length ? length*3 : 1);
  if (!text) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","UTF-16 text");
    return 0;
  }
  size_t bytes=jcs_utf16_to_wtf8(units,length,text);
  dvm_ref result=dvm_new_string_n(vm,text,bytes);
  free(text);
  return result;
}
static bool decfmt_ascii(struct dvm *vm,dvm_ref self,const char *ascii,union dvm_value *out)
{
  uint16_t units[2048];
  size_t used=0;
  const bool negative=*ascii=='-';
  union dvm_value prefix= {0},suffix= {0};
  (void)(dvm_get_field)(vm,self,"posPrefix","Ljava/lang/String;",&prefix);
  (void)(dvm_get_field)(vm,self,"posSuffix","Ljava/lang/String;",&suffix);
  if(negative) {
    union dvm_value np= {0},ns= {0};
    (void)(dvm_get_field)(vm,self,"negPrefix","Ljava/lang/String;",&np);
    (void)(dvm_get_field)(vm,self,"negSuffix","Ljava/lang/String;",&ns);
    if(np.l) {
      prefix=np;
      if(ns.l) suffix=ns;
    } else units[used++]=(uint16_t)decfmt_symbol(vm,self,"minusSign",'-');
    ++ascii;
  }
  if(prefix.l) {
    const char *text=dvm_string_utf8(vm,prefix.l);
    if(text && used+jcs_wtf8_to_utf16(text,strlen(text),NULL)<512) used+=jcs_wtf8_to_utf16(text,strlen(text),units+used);
  }
  uint16_t zero=(uint16_t)decfmt_symbol(vm,self,"zeroDigit",'0');
  uint16_t decimal=(uint16_t)decfmt_symbol(vm,self,"decimalSeparator",'.');
  uint16_t group=(uint16_t)decfmt_symbol(vm,self,"groupingSeparator",',');
  const char *dot=strchr(ascii,'.');
  size_t digits=dot ? (size_t)(dot-ascii) : strlen(ascii);
  int min=rt_get_int(vm,self,"minInt"),max=rt_get_int(vm,self,"maxInt");
  if(min<0) min=0;
  if(min>309) min=309;
  if(max<min) max=min;
  if(max>309) max=309;
  if(digits>(size_t)max) {
    ascii+=digits-(size_t)max;
    digits=(size_t)max;
  }
  size_t padding=(size_t)min>digits ? (size_t)min-digits : 0,total=padding+digits;
  if(!min && digits==1 && ascii[0]=='0' && dot && dot[1]) total=digits=0;
  union dvm_value grouping= {0};
  (void)(dvm_get_field)(vm,self,"grouping","Z",&grouping);
  int primary=rt_get_int(vm,self,"primaryGroup"),secondary=rt_get_int(vm,self,"secondaryGroup");
  if(primary<1) primary=3;
  if(secondary<1) secondary=primary;
  for(size_t i=0; i<total; ++i) {
    size_t remaining=total-i;
    if(i && grouping.i && (remaining==(size_t)primary ||
                           (remaining>(size_t)primary && (remaining-(size_t)primary)%(size_t)secondary==0))) units[used++]=group;
    units[used++]=(uint16_t)(zero+(i<padding ? 0 : ascii[i-padding]-'0'));
  }
  if(dot && dot[1]) {
    units[used++]=decimal;
    for(const char *p=dot+1; *p; ++p) units[used++]=(uint16_t)(zero+*p-'0');
  }
  if(suffix.l) {
    const char *text=dvm_string_utf8(vm,suffix.l);
    if(text && used+jcs_wtf8_to_utf16(text,strlen(text),NULL)<sizeof units/sizeof units[0]) used+=jcs_wtf8_to_utf16(text,strlen(text),units+used);
  }
  dvm_ref text=text_from_utf16(vm,units,used);
  if(!text) return false;
  RETL(text);
}
static bool decfmt_render(struct dvm *vm,dvm_ref self,double value,union dvm_value *out)
{
  if(isnan(value)) RETL(dvm_new_string(vm,"NaN"));
  if(isinf(value)) {
    uint16_t units[2]= {(uint16_t)decfmt_symbol(vm,self,"minusSign",'-'),0x221e};
    RETL(text_from_utf16(vm,units+(value>0),value>0 ? 1 : 2));
  }
  int multiplier=rt_get_int(vm,self,"multiplier");
  if(multiplier>1) value*=multiplier;
  int min=rt_get_int(vm,self,"minFrac"),max=rt_get_int(vm,self,"maxFrac");
  if(min<0) min=0;
  if(min>340) min=340;
  if(max<min) max=min;
  if(max>340) max=340;
  /* A finite double needs at most309 integer digits. Space for340 fraction
   * digits avoids the old fixed64-byte output truncation and15-digit cap. */
  char ascii[768];
  int rounding=fegetround();
  if(rounding!=FE_TONEAREST) (void)fesetround(FE_TONEAREST);
  int length=snprintf(ascii,sizeof ascii,"%.*f",max,value);
  if(rounding!=-1 && rounding!=FE_TONEAREST) (void)fesetround(rounding);
  if(length<0 || (size_t)length>=sizeof ascii) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","formatted double");
    return false;
  }
  const char *host_decimal=localeconv()->decimal_point;
  if(host_decimal && *host_decimal && strcmp(host_decimal,".")) {
    char *point=strstr(ascii,host_decimal);
    if(point) {
      size_t n=strlen(host_decimal);
      memmove(point+1,point+n,strlen(point+n)+1);
      *point='.';
    }
  }
  char *dot=strchr(ascii,'.');
  if(dot) {
    char *end=ascii+strlen(ascii),*keep=dot+1+min;
    while(end>keep && end[-1]=='0') --end;
    if(end==dot+1) --end;
    *end=0;
  }
  return decfmt_ascii(vm,self,ascii,out);
}
static bool decfmt_format_d(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  return decfmt_render(vm,self,ARG(0).d,out);
}
static bool decfmt_format_j(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  int64_t value=ARG(0).j;
  uint64_t magnitude=value<0 ? UINT64_C(0)-(uint64_t)value : (uint64_t)value;
  char digits[20],ascii[384];
  size_t count=0,used=0;
  do {
    digits[count++]=(char)('0'+magnitude%10);
    magnitude/=10;
  }
  while(magnitude);
  if(value<0) ascii[used++]='-';
  while(count) ascii[used++]=digits[--count];
  /* The multipliers (percent, per mille) are powers of ten, so multiplying
   * an integer cannot overflow int64 if it is done on its digits. */
  for(int m=rt_get_int(vm,self,"multiplier"); m>1 && m%10==0; m/=10) ascii[used++]='0';
  int min=rt_get_int(vm,self,"minFrac");
  if(min<0) min=0;
  if(min>340) min=340;
  if(min) {
    ascii[used++]='.';
    memset(ascii+used,'0',(size_t)min);
    used+=(size_t)min;
  }
  ascii[used]=0;
  return decfmt_ascii(vm,self,ascii,out);
}

static bool decfmt_set_max_frac(struct dvm *vm, dvm_ref self,
                                const union dvm_value *args, int nargs,
                                union dvm_value *out)
{
  (void)out;
  int digits=ARG(0).i<0 ? 0 : ARG(0).i;
  rt_set_int(vm, self, "maxFrac", digits);
  if (rt_get_int(vm, self, "minFrac") > digits)
    rt_set_int(vm, self, "minFrac", digits);
  RETV();
}

static bool decfmt_set_min_frac(struct dvm *vm, dvm_ref self,
                                const union dvm_value *args, int nargs,
                                union dvm_value *out)
{
  (void)out;
  int digits=ARG(0).i<0 ? 0 : ARG(0).i;
  rt_set_int(vm, self, "minFrac", digits);
  if (rt_get_int(vm, self, "maxFrac") < digits)
    rt_set_int(vm, self, "maxFrac", digits);
  RETV();
}

static bool decfmt_set_grouping(struct dvm *vm, dvm_ref self,
                                const union dvm_value *args, int nargs,
                                union dvm_value *out)
{
  (void)out;
  union dvm_value v = { .i = ARG(0).i };
  (void)(dvm_set_field)(vm, self, "grouping", "Z", v);
  RETV();
}

static bool decfmt_toPattern(struct dvm *vm, dvm_ref self,
                             const union dvm_value *args, int nargs,
                             union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value v = { 0 };
  (void)(dvm_get_field)(vm, self, "pattern", "Ljava/lang/String;", &v);
  RETL(v.l ? v.l : dvm_new_string(vm, ""));
}

/* MPL-2.0. FieldPosition state shared by Format subclasses. */
static const struct rt_field rt_field_position_fields[]= {
  {"field","I"},{"attribute","Ljava/text/Format$Field;"},{"beginIndex","I"},{"endIndex","I"},F_END
};
static bool field_position_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  bool attribute=dvm__builtin_method(vm)->sig[1]=='L';
  rt_set_int(vm,self,"field",attribute ? nargs>1 ? args[1].i : -1 : args[0].i);
  (dvm_set_field)(vm,self,"attribute","Ljava/text/Format$Field;",(union dvm_value) {
    .l=attribute ? args[0].l : 0
  });
  rt_set_int(vm,self,"beginIndex",0);
  rt_set_int(vm,self,"endIndex",0);
  RETV();
}
static bool field_position_access(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  const char *name=dvm__builtin_method(vm)->name;
  if (!strcmp(name,"getFieldAttribute")) {
    union dvm_value value= {0};
    (dvm_get_field)(vm,self,"attribute","Ljava/text/Format$Field;",&value);
    RETL(value.l);
  }
  const char *field=strstr(name,"Begin") ? "beginIndex" : strstr(name,"End") ? "endIndex" : "field";
  if (nargs) {
    rt_set_int(vm,self,field,args[0].i);
    RETV();
  }
  RETI(rt_get_int(vm,self,field));
}
static bool field_position_equals(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  struct dvm_class *other=dvm_object_class(vm,args[0].l);
  if (!other || !dvm__class_assignable(vm,other,dvm_find_class(vm,"java/text/FieldPosition"))) RETI(0);
  union dvm_value a= {0},b= {0},equal= {0};
  (dvm_get_field)(vm,self,"attribute","Ljava/text/Format$Field;",&a);
  (dvm_get_field)(vm,args[0].l,"attribute","Ljava/text/Format$Field;",&b);
  if (a.l!=b.l) {
    if (!a.l || !b.l) RETI(0);
    struct dvm_method *method=dvm_find_method(vm,dvm_object_class(vm,a.l),"equals","(Ljava/lang/Object;)Z");
    if (!method || !dvm_call(vm,method,a.l,&b,1,&equal)) return false;
    if (!equal.i) RETI(0);
  }
  RETI(rt_get_int(vm,self,"field")==rt_get_int(vm,args[0].l,"field") &&
       rt_get_int(vm,self,"beginIndex")==rt_get_int(vm,args[0].l,"beginIndex") && rt_get_int(vm,self,"endIndex")==rt_get_int(vm,args[0].l,"endIndex"));
}
static bool field_position_hash(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETI((int32_t)(((uint32_t)rt_get_int(vm,self,"field")<<24)|((uint32_t)rt_get_int(vm,self,"beginIndex")<<16)|(uint32_t)rt_get_int(vm,self,"endIndex")));
}
static const struct rt_method rt_field_position[]= {
  M("<init>","(I)V",field_position_init),M("<init>","(Ljava/text/Format$Field;)V",field_position_init),
  M("<init>","(Ljava/text/Format$Field;I)V",field_position_init),
  M("getField","()I",field_position_access),M("getFieldAttribute","()Ljava/text/Format$Field;",field_position_access),
  M("getBeginIndex","()I",field_position_access),M("getEndIndex","()I",field_position_access),
  M("setBeginIndex","(I)V",field_position_access),M("setEndIndex","(I)V",field_position_access),
  M("equals","(Ljava/lang/Object;)Z",field_position_equals),M("hashCode","()I",field_position_hash),M_END
};

static bool numfmt_string(struct dvm *vm,dvm_ref self,union dvm_value number,bool integral,union dvm_value *out)
{
  dvm_ref buffer=dvm_new_object(vm,dvm_find_class(vm,"java/lang/StringBuffer"));
  dvm_ref position=dvm_new_object(vm,dvm_find_class(vm,"java/text/FieldPosition"));
  union dvm_value ignored= {0};
  if (!buffer || !position || !sb_init(vm,buffer,NULL,0,&ignored)) return false;
  union dvm_value arguments[3]= {number,{.l=buffer},{.l=position}};
  struct dvm_method *format=dvm_find_method(vm,dvm_object_class(vm,self),"format",integral ?
                            "(JLjava/lang/StringBuffer;Ljava/text/FieldPosition;)Ljava/lang/StringBuffer;" :
                            "(DLjava/lang/StringBuffer;Ljava/text/FieldPosition;)Ljava/lang/StringBuffer;");
  if (!format || !dvm_call(vm,format,self,arguments,3,&ignored)) return false;
  return sb_toString(vm,buffer,NULL,0,out);
}
static bool numfmt_primitive(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  return numfmt_string(vm,self,args[0],dvm__builtin_method(vm)->sig[1]=='J',out);
}
static bool decfmt_buffer(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  bool integral=dvm__builtin_method(vm)->sig[1]=='J';
  union dvm_value text= {0},length= {0};
  if (!args[1].l) {
    dvm__throw(vm,"java/lang/NullPointerException","toAppendTo");
    return false;
  }
  if (!(integral ? decfmt_format_j(vm,self,args,1,&text) : decfmt_format_d(vm,self,args,1,&text))) return false;
  if (!sb_length(vm,args[1].l,NULL,0,&length)) return false;
  if (args[2].l) {
    size_t n=0;
    const char *s=sdata(vm,text.l,&n);
    size_t first=n && s[0]=='-' ? 1 : 0,end=first;
    while(end<n && (s[end]==',' || (s[end]>='0' && s[end]<='9'))) ++end;
    int field=rt_get_int(vm,args[2].l,"field");
    rt_set_int(vm,args[2].l,"beginIndex",0);
    rt_set_int(vm,args[2].l,"endIndex",0);
    if (field==0 && end>first) {
      rt_set_int(vm,args[2].l,"beginIndex",length.i+(int32_t)first);
      rt_set_int(vm,args[2].l,"endIndex",length.i+(int32_t)end);
    } else if (field==1 && end<n && s[end]=='.' && end+1<n) {
      rt_set_int(vm,args[2].l,"beginIndex",length.i+(int32_t)end+1);
      rt_set_int(vm,args[2].l,"endIndex",length.i+(int32_t)n);
    }
  }
  return sb_append_str(vm,args[1].l,&text,1,out);
}
/* Number subclasses can implement conversion without using boxed slots. */
static bool numfmt_format_object(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  struct dvm_class *cls=dvm_object_class(vm,args[0].l);
  if (!cls || !dvm__class_assignable(vm,cls,dvm_find_class(vm,"java/lang/Number"))) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","Cannot format given Object as a Number");
    return false;
  }
  bool integral=!strcmp(cls->name,"java/lang/Long") || !strcmp(cls->name,"java/lang/Integer") ||
                !strcmp(cls->name,"java/lang/Short") || !strcmp(cls->name,"java/lang/Byte") ||
                !strcmp(cls->name,"java/util/concurrent/atomic/AtomicInteger") || !strcmp(cls->name,"java/util/concurrent/atomic/AtomicLong");
  if (dvm__class_assignable(vm,cls,dvm_find_class(vm,"java/math/BigInteger"))) {
    struct dvm_method *bits=dvm_find_method(vm,cls,"bitLength","()I");
    union dvm_value length= {0};
    if (!bits || !dvm_call(vm,bits,args[0].l,NULL,0,&length)) return false;
    integral=length.i<64;
  }
  struct dvm_method *convert=dvm_find_method(vm,cls,integral ? "longValue" : "doubleValue",integral ? "()J" : "()D");
  union dvm_value number= {0};
  if (!convert || !dvm_call(vm,convert,args[0].l,NULL,0,&number)) return false;
  if (nargs==1) return numfmt_string(vm,self,number,integral,out);
  struct dvm_method *format=dvm_find_method(vm,dvm_object_class(vm,self),"format",integral ?
                            "(JLjava/lang/StringBuffer;Ljava/text/FieldPosition;)Ljava/lang/StringBuffer;" :
                            "(DLjava/lang/StringBuffer;Ljava/text/FieldPosition;)Ljava/lang/StringBuffer;");
  union dvm_value arguments[3]= {number,args[1],args[2]};
  return format && dvm_call(vm,format,self,arguments,3,out);
}
/* CLDR percentFormat: the percent sign follows the number, separated by a
 * no-break space in the languages that write it that way, and Turkish puts it
 * in front.  Everything else (English, Japanese, ...) is "#,##0%". */
static const char *numfmt_percent_pattern(const char *language,bool indian)
{
  static const char *const spaced[]= {"de","es","ru","sv","cs","fi","nb","nn","da","sk","sl","bg","et","hr","lt","lv","sq",NULL};
  if(!language) language="";
  if(!strcmp(language,"tr")) return "%#,##0";
  if(!strcmp(language,"fr")) return "#,##0\xe2\x80\xaf%";
  for(size_t i=0; spaced[i]; ++i) if(!strcmp(language,spaced[i])) return "#,##0\xc2\xa0%";
  return indian ? "#,##,##0%" : "#,##0%";
}
/* Each factory result owns its symbols and digit settings. */
static bool numfmt_factory(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  union dvm_value symbols= {0};
  if(!decsym_factory(vm,0,args,nargs,&symbols)) return false;
  dvm_pin(vm,symbols.l);
  dvm_ref format=dvm_new_object(vm,dvm_find_class(vm,"java/text/DecimalFormat"));
  if(!format) {
    dvm_unpin(vm,symbols.l);
    return false;
  }
  dvm_pin(vm,format);
  bool good=(dvm_set_field)(vm,format,"symbols","Ljava/text/DecimalFormatSymbols;",symbols);
  if(good) {
    const char *name=builtin_name(vm);
    const bool indian=rt_get_int(vm,symbols.l,"secondaryGroup")==2;
    const char *pattern=indian ? "#,##,##0.###" : "#,##0.###";
    if(dvm_streq(name,"getIntegerInstance")) {
      pattern=indian ? "#,##,##0" : "#,##0";
      (void)(dvm_set_field)(vm,format,"parseIntegerOnly","Z",(union dvm_value) {
        .i=1
      });
    } else if(dvm_streq(name,"getPercentInstance")) {
      union dvm_value locale= {0};
      if(nargs) locale=args[0];
      else if(!loc_getDefault(vm,0,NULL,0,&locale)) good=false;
      pattern=good ? numfmt_percent_pattern(loc_field_utf8(vm,locale.l,"language"),indian) : pattern;
    }
    if(good) decfmt_apply(vm,format,pattern);
  }
  dvm_unpin(vm,format);
  dvm_unpin(vm,symbols.l);
  if(!good) return false;
  RETL(format);
}
static const struct rt_method rt_decimal_format[] = {
  SM("getInstance","()Ljava/text/NumberFormat;",numfmt_factory),
  SM("getInstance","(Ljava/util/Locale;)Ljava/text/NumberFormat;",numfmt_factory),
  SM("getNumberInstance","()Ljava/text/NumberFormat;",numfmt_factory),
  SM("getNumberInstance","(Ljava/util/Locale;)Ljava/text/NumberFormat;",numfmt_factory),
  SM("getPercentInstance","()Ljava/text/NumberFormat;",numfmt_factory),
  SM("getPercentInstance","(Ljava/util/Locale;)Ljava/text/NumberFormat;",numfmt_factory),
  SM("getIntegerInstance","()Ljava/text/NumberFormat;",numfmt_factory),
  SM("getIntegerInstance","(Ljava/util/Locale;)Ljava/text/NumberFormat;",numfmt_factory),
  M("<init>", "()V", decfmt_init),
  M("<init>", "(Ljava/lang/String;)V", decfmt_init),
  M("<init>", "(Ljava/lang/String;Ljava/text/DecimalFormatSymbols;)V", decfmt_init),
  M("getDecimalFormatSymbols", "()Ljava/text/DecimalFormatSymbols;", decfmt_get_symbols),
  M("setDecimalFormatSymbols", "(Ljava/text/DecimalFormatSymbols;)V", decfmt_set_symbols),
  M("applyPattern", "(Ljava/lang/String;)V", decfmt_applyPattern),
  M("toPattern", "()Ljava/lang/String;", decfmt_toPattern),
  M("format", "(D)Ljava/lang/String;", numfmt_primitive),
  M("format", "(J)Ljava/lang/String;", numfmt_primitive),
  M("format", "(DLjava/lang/StringBuffer;Ljava/text/FieldPosition;)Ljava/lang/StringBuffer;", decfmt_buffer),
  M("format", "(JLjava/lang/StringBuffer;Ljava/text/FieldPosition;)Ljava/lang/StringBuffer;", decfmt_buffer),
  M("format", "(Ljava/lang/Object;)Ljava/lang/String;", numfmt_format_object),
  M("format", "(Ljava/lang/Object;Ljava/lang/StringBuffer;Ljava/text/FieldPosition;)Ljava/lang/StringBuffer;", numfmt_format_object),
  M("setMaximumFractionDigits", "(I)V", decfmt_set_max_frac),
  M("setMinimumFractionDigits", "(I)V", decfmt_set_min_frac),
  M("setGroupingUsed", "(Z)V", decfmt_set_grouping),
  M_END,
};
static uint16_t *text_to_utf16(struct dvm *vm,dvm_ref string,size_t *length)
{
  size_t bytes=0;
  const char *text=sdata(vm,string,&bytes);
  if (!text) {
    dvm__throw(vm,"java/lang/NullPointerException","text");
    return NULL;
  }
  *length=jcs_wtf8_to_utf16(text,bytes,NULL);
  if (*length>SIZE_MAX/sizeof(uint16_t)) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","UTF-16 text");
    return NULL;
  }
  uint16_t *units=malloc(*length ? *length*sizeof(*units) : 1);
  if (!units) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","UTF-16 text");
    return NULL;
  }
  jcs_wtf8_to_utf16(text,bytes,units);
  return units;
}
static const struct rt_field rt_choice_fields[]= {
  {"choiceLimits","[D"},{"choiceFormats","[Ljava/lang/String;"},F_END
};
static bool choice_set(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if (!args[0].l || !args[1].l) {
    dvm__throw(vm,"java/lang/NullPointerException","choices");
    return false;
  }
  if (dvm_array_length(vm,args[0].l)!=dvm_array_length(vm,args[1].l)) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","Array and limit arrays must be of the same length");
    return false;
  }
  union dvm_value limits= {0},formats= {0};
  if (!o_clone(vm,args[0].l,NULL,0,&limits) || !limits.l || !o_clone(vm,args[1].l,NULL,0,&formats) || !formats.l) return false;
  (dvm_set_field)(vm,self,"choiceLimits","[D",limits);
  (dvm_set_field)(vm,self,"choiceFormats","[Ljava/lang/String;",formats);
  RETV();
}
static bool choice_get(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  bool limits=!strcmp(dvm__builtin_method(vm)->name,"getLimits");
  union dvm_value field= {0};
  (dvm_get_field)(vm,self,limits ? "choiceLimits" : "choiceFormats",limits ? "[D" : "[Ljava/lang/String;",&field);
  if (limits) return o_clone(vm,field.l,NULL,0,out);
  uint32_t length=dvm_array_length(vm,field.l);
  dvm_ref copy=dvm_new_array(vm,'L',"Ljava/lang/Object;",length);
  if (!copy) return false;
  if (length) memcpy(dvm_array_data(vm,copy),dvm_array_data(vm,field.l),(size_t)length*sizeof(dvm_ref));
  RETL(copy);
}
struct choice_entry {
  double limit;
  dvm_ref format;
};
static bool choice_push(struct dvm *vm,struct choice_entry **entries,size_t *count,size_t *capacity,double limit,struct rt_bytes *text)
{
  if (*count==*capacity) {
    size_t cap=*capacity ? *capacity*2 : 8;
    if (cap<*capacity || cap>SIZE_MAX/sizeof(**entries)) goto memory;
    struct choice_entry *next=realloc(*entries,cap*sizeof(*next));
    if (!next) goto memory;
    *entries=next;
    *capacity=cap;
  }
  dvm_ref format=text_from_utf16(vm,(const uint16_t *)text->p,text->len/2);
  if (!format) return false;
  (*entries)[(*count)++]=(struct choice_entry) {
    limit,format
  };
  text->len=0;
  return true;
memory:
  dvm__throw(vm,"java/lang/OutOfMemoryError","choice entries");
  return false;
}
static bool choice_apply(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  (void)out;
  size_t length=0;
  uint16_t *pattern=text_to_utf16(vm,args[0].l,&length);
  if (!pattern) return false;
  struct rt_bytes segments[2]= {{0}};
  struct choice_entry *entries=NULL;
  size_t count=0,capacity=0;
  int part=0;
  double limit=0,previous=NAN;
  bool quoted=false,good=false;
  for (size_t i=0; i<length; ++i) {
    uint16_t ch=pattern[i];
    if (ch=='\'') {
      if (i+1<length && pattern[i+1]==ch) ++i;
      else {
        quoted=!quoted;
        continue;
      }
    } else if (!quoted && (ch=='<' || ch=='#' || ch==0x2264)) {
      const uint16_t *units=(const uint16_t *)segments[0].p;
      size_t size=segments[0].len/2;
      if (!size) goto invalid;
      if (size==1 && units[0]==0x221e) limit=INFINITY;
      else if (size==2 && units[0]=='-' && units[1]==0x221e) limit=-INFINITY;
      else {
        union dvm_value parsed= {0};
        dvm_ref number=text_from_utf16(vm,units,size);
        if (!number) goto done;
        if (!fp_parse_string(vm,number,false,&parsed)) {
          struct dvm_class *exception=dvm_object_class(vm,dvm_exception(vm));
          if (!exception || strcmp(exception->name,"java/lang/NumberFormatException")) goto done;
          dvm_clear_exception(vm);
          goto invalid;
        }
        limit=parsed.d;
      }
      if (ch=='<' && isfinite(limit)) limit=nextafter(limit,INFINITY);
      if (limit<=previous) goto invalid;
      segments[0].len=0;
      part=1;
      continue;
    } else if (!quoted && ch=='|') {
      if (!choice_push(vm,&entries,&count,&capacity,limit,segments+1)) goto done;
      previous=limit;
      part=0;
      continue;
    }
    if (!bytes_append(segments+part,&ch,sizeof(ch))) goto memory;
  }
  if (part && !choice_push(vm,&entries,&count,&capacity,limit,segments+1)) goto done;
  if (count>UINT32_MAX) goto memory;
  dvm_ref limits=dvm_new_array(vm,'D',"D",(uint32_t)count),formats=dvm_new_array(vm,'L',"Ljava/lang/String;",(uint32_t)count);
  if (!limits || !formats) goto done;
  for (size_t i=0; i<count; ++i) {
    ((double *)dvm_array_data(vm,limits))[i]=entries[i].limit;
    ((dvm_ref *)dvm_array_data(vm,formats))[i]=entries[i].format;
  }
  (dvm_set_field)(vm,self,"choiceLimits","[D",(union dvm_value) {
    .l=limits
  });
  (dvm_set_field)(vm,self,"choiceFormats","[Ljava/lang/String;",(union dvm_value) {
    .l=formats
  });
  good=true;
  goto done;
memory:
  dvm__throw(vm,"java/lang/OutOfMemoryError","choice pattern");
  goto done;
invalid:
  dvm__throw(vm,"java/lang/IllegalArgumentException","Invalid ChoiceFormat intervals");
done:
  free(entries);
  free(pattern);
  free(segments[0].p);
  free(segments[1].p);
  return good;
}
static bool choice_format(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  double value=dvm__builtin_method(vm)->sig[1]=='J' ? (double)args[0].j : args[0].d;
  union dvm_value limits= {0},formats= {0};
  (dvm_get_field)(vm,self,"choiceLimits","[D",&limits);
  (dvm_get_field)(vm,self,"choiceFormats","[Ljava/lang/String;",&formats);
  uint32_t count=dvm_array_length(vm,limits.l),index=0;
  const double *values=dvm_array_data(vm,limits.l);
  while (index<count && value>=values[index]) ++index;
  if (index) --index;
  if (!count) {
    dvm__throw(vm,"java/lang/ArrayIndexOutOfBoundsException","empty choices");
    return false;
  }
  union dvm_value text= {.l=((dvm_ref *)dvm_array_data(vm,formats.l))[index]};
  if (nargs==1) {
    if (!text.l) text.l=dvm__intern(vm,"null");
    RETL(text.l);
  }
  if (!args[1].l) {
    dvm__throw(vm,"java/lang/NullPointerException","toAppendTo");
    return false;
  }
  return sb_append_str(vm,args[1].l,&text,1,out);
}
static bool choice_next(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  bool up=strcmp(dvm__builtin_method(vm)->name,"previousDouble")!=0;
  if (nargs>1) up=args[1].i!=0;
  RETD(isnan(args[0].d) ? args[0].d : nextafter(args[0].d,up ? INFINITY : -INFINITY));
}
static bool choice_pattern(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value limits= {0},formats= {0};
  (dvm_get_field)(vm,self,"choiceLimits","[D",&limits);
  (dvm_get_field)(vm,self,"choiceFormats","[Ljava/lang/String;",&formats);
  struct rt_bytes buffer= {0};
  bool good=true;
  uint32_t count=dvm_array_length(vm,limits.l);
  for (uint32_t i=0; i<count && good; ++i) {
    double limit=((double *)dvm_array_data(vm,limits.l))[i],less=nextafter(limit,-INFINITY);
    bool inclusive=fabs(remainder(limit,1))<fabs(remainder(less,1));
    char number[64];
    if (!inclusive && isinf(limit)) strcpy(number,limit<0 ? "-\xe2\x88\x9e" : "\xe2\x88\x9e");
    else box_fp_str(number,sizeof number,inclusive ? limit : less,false);
    good=(!i || bytes_append(&buffer,"|",1)) && bytes_append(&buffer,number,strlen(number)) && bytes_append(&buffer,inclusive ? "#" : "<",1);
    dvm_ref text=((dvm_ref *)dvm_array_data(vm,formats.l))[i];
    size_t length=0;
    const char *s=sdata(vm,text,&length);
    if (!s) {
      dvm__throw(vm,"java/lang/NullPointerException","choice text");
      good=false;
      break;
    }
    bool quote=memchr(s,'<',length) || memchr(s,'#',length) || memchr(s,'|',length);
    for (size_t k=0; k+2<length && !quote; ++k) quote=!memcmp(s+k,"\xe2\x89\xa4",3);
    if (quote) good=good && bytes_append(&buffer,"'",1);
    for (size_t k=0; k<length && good; ++k) {
      good=bytes_append(&buffer,s+k,1);
      if (s[k]=='\'') good=good && bytes_append(&buffer,"'",1);
    }
    if (quote) good=good && bytes_append(&buffer,"'",1);
  }
  dvm_ref result=good ? dvm_new_string_n(vm,(const char *)buffer.p,buffer.len) : 0;
  free(buffer.p);
  if (!good && !dvm_exception(vm)) dvm__throw(vm,"java/lang/OutOfMemoryError","choice pattern");
  if (!result) return false;
  RETL(result);
}
static bool choice_clone(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value clone= {0},fields[2]= {{0}},ignored= {0};
  if (!o_clone(vm,self,args,nargs,&clone) || !clone.l) return false;
  (dvm_get_field)(vm,self,"choiceLimits","[D",fields);
  (dvm_get_field)(vm,self,"choiceFormats","[Ljava/lang/String;",fields+1);
  if (!choice_set(vm,clone.l,fields,2,&ignored)) return false;
  RETL(clone.l);
}
static const struct rt_field rt_parse_position_fields[]= {
  {"index","I"},{"errorIndex","I"},F_END
};
static bool parse_position_field(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  const char *name=dvm__builtin_method(vm)->name;
  if (!strcmp(name,"<init>")) {
    rt_set_int(vm,self,"index",args[0].i);
    rt_set_int(vm,self,"errorIndex",-1);
    RETV();
  }
  const char *field=strstr(name,"Error") ? "errorIndex" : "index";
  if (nargs) {
    rt_set_int(vm,self,field,args[0].i);
    RETV();
  }
  RETI(rt_get_int(vm,self,field));
}
static bool parse_position_equals(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  struct dvm_class *other=dvm_object_class(vm,args[0].l);
  RETI(other && dvm__class_assignable(vm,other,dvm_find_class(vm,"java/text/ParsePosition")) &&
       rt_get_int(vm,self,"index")==rt_get_int(vm,args[0].l,"index") &&
       rt_get_int(vm,self,"errorIndex")==rt_get_int(vm,args[0].l,"errorIndex"));
}
static bool parse_position_hash(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETI((int32_t)(((uint32_t)rt_get_int(vm,self,"errorIndex")<<16)|(uint32_t)rt_get_int(vm,self,"index")));
}
static const struct rt_method rt_parse_position[]= {
  M("<init>","(I)V",parse_position_field),M("getIndex","()I",parse_position_field),M("setIndex","(I)V",parse_position_field),
  M("getErrorIndex","()I",parse_position_field),M("setErrorIndex","(I)V",parse_position_field),
  M("equals","(Ljava/lang/Object;)Z",parse_position_equals),M("hashCode","()I",parse_position_hash),M_END
};
static bool choice_parse(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  dvm_ref position=nargs>1 ? args[1].l : dvm_new_object(vm,dvm_find_class(vm,"java/text/ParsePosition"));
  if (!position) {
    dvm__throw(vm,"java/lang/NullPointerException","position");
    return false;
  }
  if (nargs==1) rt_set_int(vm,position,"errorIndex",-1);
  int32_t start=rt_get_int(vm,position,"index"),furthest=start;
  double best=NAN;
  union dvm_value formats= {0},limits= {0};
  (dvm_get_field)(vm,self,"choiceFormats","[Ljava/lang/String;",&formats);
  (dvm_get_field)(vm,self,"choiceLimits","[D",&limits);
  uint32_t count=dvm_array_length(vm,formats.l);
  struct dvm_object *source=dvm__obj(vm,args[0].l);
  if (count && !source) {
    dvm__throw(vm,"java/lang/NullPointerException","text");
    return false;
  }
  if (count && !string_index(vm,source)) return false;
  for (uint32_t i=0; i<count; ++i) {
    dvm_ref format=((dvm_ref *)dvm_array_data(vm,formats.l))[i];
    struct dvm_object *text=dvm__obj(vm,format);
    if (!text) {
      dvm__throw(vm,"java/lang/NullPointerException","choice text");
      return false;
    }
    if (!string_index(vm,text)) return false;
    size_t n=text->string_length;
    bool match=start>=0 && (uint32_t)start<=source->string_length && n<=source->string_length-(uint32_t)start;
    for (size_t k=0; match && k<n; ++k) {
      uint16_t a=dvm__extra(source)->string_units ? dvm__extra(source)->string_units[start+k] : (unsigned char)source->utf8[start+k];
      uint16_t b=dvm__extra(text)->string_units ? dvm__extra(text)->string_units[k] : (unsigned char)text->utf8[k];
      match=a==b;
    }
    if (match && (size_t)start+n>(size_t)furthest) {
      furthest=start+(int32_t)n;
      best=((double *)dvm_array_data(vm,limits.l))[i];
      if ((uint32_t)furthest==source->string_length) break;
    }
  }
  rt_set_int(vm,position,"index",furthest);
  if (furthest==start) rt_set_int(vm,position,"errorIndex",furthest);
  if (nargs==1 && !furthest) {
    dvm__throw(vm,"java/text/ParseException","Unparseable number");
    return false;
  }
  RETL(box_make(vm,"Ljava/lang/Double;",(union dvm_value) {
    .d=best
  }));
}
static bool choice_equals(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if (self==args[0].l) RETI(1);
  if (dvm_object_class(vm,self)!=dvm_object_class(vm,args[0].l)) RETI(0);
  union dvm_value limits[2]= {{0}},formats[2]= {{0}};
  for (int k=0; k<2; ++k) {
    dvm_ref ref=k ? args[0].l : self;
    (dvm_get_field)(vm,ref,"choiceLimits","[D",limits+k);
    (dvm_get_field)(vm,ref,"choiceFormats","[Ljava/lang/String;",formats+k);
  }
  uint32_t count=dvm_array_length(vm,limits[0].l);
  if (count!=dvm_array_length(vm,limits[1].l)) RETI(0);
  for (uint32_t i=0; i<count; ++i) {
    if (java_d2bits(((double *)dvm_array_data(vm,limits[0].l))[i],false)!=
        java_d2bits(((double *)dvm_array_data(vm,limits[1].l))[i],false)) RETI(0);
    dvm_ref a=((dvm_ref *)dvm_array_data(vm,formats[0].l))[i],b=((dvm_ref *)dvm_array_data(vm,formats[1].l))[i];
    if (a==b) continue;
    if (!a || !b) RETI(0);
    union dvm_value arg= {.l=b},equal= {0};
    struct dvm_method *method=dvm_find_method(vm,dvm_object_class(vm,a),"equals","(Ljava/lang/Object;)Z");
    if (!method || !dvm_call(vm,method,a,&arg,1,&equal)) return false;
    if (!equal.i) RETI(0);
  }
  RETI(1);
}
static bool choice_hash(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value formats= {0};
  (dvm_get_field)(vm,self,"choiceFormats","[Ljava/lang/String;",&formats);
  uint32_t count=dvm_array_length(vm,formats.l);
  union dvm_value hash= {0};
  if (count) {
    dvm_ref last=((dvm_ref *)dvm_array_data(vm,formats.l))[count-1];
    if (!last) {
      dvm__throw(vm,"java/lang/NullPointerException","choice text");
      return false;
    }
    struct dvm_method *method=dvm_find_method(vm,dvm_object_class(vm,last),"hashCode","()I");
    if (!method || !dvm_call(vm,method,last,NULL,0,&hash)) return false;
  }
  RETI((int32_t)(count^(uint32_t)hash.i));
}
static const struct rt_method rt_choice[]= {
  M("<init>","(Ljava/lang/String;)V",choice_apply),M("<init>","([D[Ljava/lang/String;)V",choice_set),
  M("applyPattern","(Ljava/lang/String;)V",choice_apply),M("toPattern","()Ljava/lang/String;",choice_pattern),
  M("setChoices","([D[Ljava/lang/String;)V",choice_set),M("getLimits","()[D",choice_get),M("getFormats","()[Ljava/lang/Object;",choice_get),
  M("format","(D)Ljava/lang/String;",numfmt_primitive),M("format","(J)Ljava/lang/String;",numfmt_primitive),
  M("format","(DLjava/lang/StringBuffer;Ljava/text/FieldPosition;)Ljava/lang/StringBuffer;",choice_format),
  M("format","(JLjava/lang/StringBuffer;Ljava/text/FieldPosition;)Ljava/lang/StringBuffer;",choice_format),
  M("clone","()Ljava/lang/Object;",choice_clone),
  M("equals","(Ljava/lang/Object;)Z",choice_equals),M("hashCode","()I",choice_hash),
  M("parse","(Ljava/lang/String;Ljava/text/ParsePosition;)Ljava/lang/Number;",choice_parse),
  M("parse","(Ljava/lang/String;)Ljava/lang/Number;",choice_parse),
  M("parseObject","(Ljava/lang/String;Ljava/text/ParsePosition;)Ljava/lang/Object;",choice_parse),
  M("parseObject","(Ljava/lang/String;)Ljava/lang/Object;",choice_parse),
  SM("nextDouble","(D)D",choice_next),SM("nextDouble","(DZ)D",choice_next),SM("previousDouble","(D)D",choice_next),M_END
};
/* MPL-2.0. MessageFormat's literal/index/type/style state machine.
 * Contract: Android libcore java/text/MessageFormat.applyPattern/makeFormat.
 * Formats are compiled once; repeated formatting need not parse the pattern. */

struct segment {
  uint16_t *data;
  size_t length, capacity;
};
static bool append(struct segment *s, uint16_t ch)
{
  if (s->length == s->capacity) {
    size_t capacity=s->capacity ? s->capacity*2 : 32;
    if (capacity<s->capacity || capacity>SIZE_MAX/sizeof(*s->data)) return false;
    uint16_t *data=realloc(s->data,capacity*sizeof(*data));
    if (!data) return false;
    s->data=data;
    s->capacity=capacity;
  }
  s->data[s->length++]=ch;
  return true;
}
void luna_message_free(struct luna_message_pattern *p)
{
  for (size_t i=0; i<p->count; ++i) free(p->elements[i].style);
  free(p->elements);
  free(p->literal);
  memset(p,0,sizeof(*p));
}
static bool argument_index(const struct segment *s, int32_t *out)
{
  size_t i=0;
  bool negative=false;
  if (s->length && (s->data[0]=='+' || s->data[0]=='-')) {
    negative=s->data[0]=='-';
    ++i;
  }
  if (i==s->length) return false;
  int32_t value=0;
  for (; i<s->length; ++i) {
    /* Integer.parseInt reads UTF-16 chars, including non-ASCII decimal
     * digits. Supplementary digits consist of surrogates and are rejected. */
    uint16_t ch=s->data[i];
    int digit=ch>='0' && ch<='9' ? ch-'0' :
              luna_uc_digit(ch) ? luna_uc_numeric_value(ch) : -1;
    if (digit<0 || digit>9 || value>(INT32_MAX-digit)/10) return false;
    value=value*10+digit;
  }
  if (negative && value) return false;
  *out=value;
  return true;
}
static int format_type(const struct segment *s)
{
  static const char *const types[]= {"","number","date","time","choice"};
  size_t start=0,end=s->length;
  /* Java String.trim(), not Unicode whitespace. */
  while (start<end && s->data[start]<=0x20) ++start;
  while (end>start && s->data[end-1]<=0x20) --end;
  for (int type=0; type<5; ++type) {
    if (strlen(types[type])!=end-start) continue;
    bool equal=true;
    for (size_t i=start; i<end; ++i) {
      uint16_t ch=s->data[i];
      if (ch>='A' && ch<='Z') ch+='a'-'A';
      if (ch!=(unsigned char)types[type][i-start]) {
        equal=false;
        break;
      }
    }
    if (equal) return type;
  }
  return -1;
}
static enum luna_message_error add_element(struct luna_message_pattern *p,
    size_t *capacity, struct segment s[4])
{
  int32_t argument;
  if (!argument_index(s+1,&argument)) return LUNA_MESSAGE_ARGUMENT;
  int type=format_type(s+2);
  if (type<0) return LUNA_MESSAGE_TYPE;
  if (p->count==*capacity) {
    size_t cap=*capacity ? *capacity*2 : 8;
    if (cap<*capacity || cap>SIZE_MAX/sizeof(*p->elements)) return LUNA_MESSAGE_MEMORY;
    struct luna_message_element *elements=realloc(p->elements,cap*sizeof(*elements));
    if (!elements) return LUNA_MESSAGE_MEMORY;
    p->elements=elements;
    *capacity=cap;
  }
  p->elements[p->count++]=(struct luna_message_element) {
    .offset=s[0].length,.argument=argument,.type=(enum luna_message_type)type,
                                           .style=s[3].data,.style_length=s[3].length
  };
  s[3]=(struct segment) {
    0
  }; /* transfer ownership */
  s[1].length=s[2].length=0;
  return LUNA_MESSAGE_OK;
}
enum luna_message_error luna_message_compile(const uint16_t *text, size_t length,
    struct luna_message_pattern *out)
{
  if (!text) return LUNA_MESSAGE_NULL;
  struct luna_message_pattern compiled= {0};
  struct segment segments[4]= {{0}};
  size_t part=0,depth=0,capacity=0;
  bool quoted=false;
  enum luna_message_error error=LUNA_MESSAGE_OK;
  for (size_t i=0; i<length; ++i) {
    uint16_t ch=text[i];
    if (!part) {
      if (ch=='\'') {
        if (i+1<length && text[i+1]=='\'') ++i;
        else {
          quoted=!quoted;
          continue;
        }
      } else if (ch=='{' && !quoted) {
        part=1;
        continue;
      }
    } else if (quoted) {
      if (ch=='\'') quoted=false;
    } else {
      if (ch==',') {
        if (part<3) {
          ++part;
          continue;
        }
      } else if (ch=='{') {
        ++depth;
      } else if (ch=='}') {
        if (!depth) {
          error=add_element(&compiled,&capacity,segments);
          if (error) goto done;
          part=0;
          continue;
        }
        --depth;
      } else if (ch==' ' && part==2 && !segments[2].length) {
        continue;
      } else if (ch=='\'') {
        quoted=true;
      }
    }
    if (!append(segments+part,ch)) {
      error=LUNA_MESSAGE_MEMORY;
      goto done;
    }
  }
  /* Match Android's state machine: an unclosed quote in literal text closes
   * implicitly; a simple unclosed format element is an error. Android also
   * discards an unfinished element with unmatched nested opening braces. */
  if (!depth && part) {
    error=LUNA_MESSAGE_BRACES;
    goto done;
  }
  compiled.literal=segments[0].data;
  compiled.literal_length=segments[0].length;
  segments[0]=(struct segment) {
    0
  };
  luna_message_free(out);
  *out=compiled;
  compiled=(struct luna_message_pattern) {
    0
  };
done:
  for (size_t i=0; i<4; ++i) free(segments[i].data);
  luna_message_free(&compiled);
  return error;
}

/* MPL-2.0. MessageFormat runtime, included after the primitive Format classes.
 * Compiled syntax lives in ordinary VM Strings/arrays; no untraced C handles. */
static bool message_call(struct dvm *vm,dvm_ref self,const char *owner,const char *name,
                         const char *sig,const union dvm_value *args,int nargs,union dvm_value *out)
{
  struct dvm_class *cls=self ? dvm_object_class(vm,self) : dvm_find_class(vm,owner);
  struct dvm_method *method=cls ? dvm_find_method(vm,cls,name,sig) : NULL;
  if (!method) {
    dvm__throw(vm,"java/lang/NoSuchMethodError","%s.%s%s",cls ? cls->name : owner,name,sig);
    return false;
  }
  return dvm_call(vm,method,self,args,nargs,out);
}
static bool format_object_string(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  dvm_ref buffer=dvm_new_object(vm,dvm_find_class(vm,"java/lang/StringBuffer"));
  dvm_ref position=dvm_new_object(vm,dvm_find_class(vm,"java/text/FieldPosition"));
  union dvm_value ignored= {0},rendered= {0};
  if (!buffer || !position || !sb_init(vm,buffer,NULL,0,&ignored)) return false;
  union dvm_value a[3]= {args[0],{.l=buffer},{.l=position}};
  if (!message_call(vm,self,NULL,"format","(Ljava/lang/Object;Ljava/lang/StringBuffer;Ljava/text/FieldPosition;)Ljava/lang/StringBuffer;",a,3,&rendered)) return false;
  if (!rendered.l) {
    dvm__throw(vm,"java/lang/NullPointerException","format result");
    return false;
  }
  return message_call(vm,rendered.l,NULL,"toString","()Ljava/lang/String;",NULL,0,out);
}
static const struct rt_field rt_message_format_fields[]= {
  {"pattern","Ljava/lang/String;"},{"offsets","[I"},{"argumentNumbers","[I"},
  {"formats","[Ljava/text/Format;"},{"locale","Ljava/util/Locale;"},F_END
};
static const char *const rt_format_ifaces[]= {"Ljava/io/Serializable;","Ljava/lang/Cloneable;",NULL};
static int message_keyword(const uint16_t *style,size_t n,const char *const *keywords,size_t count)
{
  size_t begin=0;
  while(begin<n && style[begin]<=32) ++begin;
  while(n>begin && style[n-1]<=32) --n;
  for(size_t i=0; i<count; ++i) {
    if(strlen(keywords[i])!=n-begin) continue;
    size_t k=begin;
    for(; k<n; ++k) {
      uint16_t c=style[k];
      if(c>='A' && c<='Z') c+='a'-'A';
      if(c!=(unsigned char)keywords[i][k-begin]) break;
    }
    if(k==n) return (int)i;
  }
  return -1;
}
static bool message_subformat(struct dvm *vm,const struct luna_message_element *element,dvm_ref locale,union dvm_value *out)
{
  out->l=0;
  if(element->type==LUNA_MESSAGE_OBJECT) return true;
  const char *owner=NULL,*signature=NULL,*factory=NULL;
  union dvm_value a[2]= {{0}};
  int nargs=0;
  if(element->type==LUNA_MESSAGE_NUMBER) {
    static const char *const styles[]= {"","currency","percent","integer"};
    static const char *const factories[]= {"getInstance","getCurrencyInstance","getPercentInstance","getIntegerInstance"};
    int style=message_keyword(element->style,element->style_length,styles,4);
    if(style>=0) {
      a[0].l=locale;
      return message_call(vm,0,"java/text/NumberFormat",factories[style],"(Ljava/util/Locale;)Ljava/text/NumberFormat;",a,1,out);
    }
    union dvm_value symbols= {0};
    a[0].l=locale;
    if(!message_call(vm,0,"java/text/DecimalFormatSymbols","getInstance","(Ljava/util/Locale;)Ljava/text/DecimalFormatSymbols;",a,1,&symbols)) return false;
    owner="java/text/DecimalFormat";
    signature="(Ljava/lang/String;Ljava/text/DecimalFormatSymbols;)V";
    a[1]=symbols;
    nargs=2;
  } else if(element->type==LUNA_MESSAGE_DATE || element->type==LUNA_MESSAGE_TIME) {
    static const char *const styles[]= {"","short","medium","long","full"};
    static const int values[]= {2,3,2,1,0};
    int style=message_keyword(element->style,element->style_length,styles,5);
    if(style>=0) {
      factory=element->type==LUNA_MESSAGE_DATE ? "getDateInstance" : "getTimeInstance";
      a[0].i=values[style];
      a[1].l=locale;
      return message_call(vm,0,"java/text/DateFormat",factory,"(ILjava/util/Locale;)Ljava/text/DateFormat;",a,2,out);
    }
    owner="java/text/SimpleDateFormat";
    signature="(Ljava/lang/String;Ljava/util/Locale;)V";
    a[1].l=locale;
    nargs=2;
  } else {
    owner="java/text/ChoiceFormat";
    signature="(Ljava/lang/String;)V";
    nargs=1;
  }
  a[0].l=text_from_utf16(vm,element->style,element->style_length);
  dvm_ref object=dvm_new_object(vm,dvm_find_class(vm,owner));
  union dvm_value ignored= {0};
  if(!a[0].l || !object || !message_call(vm,object,NULL,"<init>",signature,a,nargs,&ignored)) return false;
  out->l=object;
  return true;
}
static bool message_apply(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  (void)out;
  size_t length=0;
  uint16_t *input=text_to_utf16(vm,args[0].l,&length);
  if(!input) return false;
  struct luna_message_pattern pattern= {0};
  enum luna_message_error error=luna_message_compile(input,length,&pattern);
  free(input);
  if(error) {
    dvm__throw(vm,error==LUNA_MESSAGE_MEMORY ? "java/lang/OutOfMemoryError" : "java/lang/IllegalArgumentException","MessageFormat pattern error %d",error);
    return false;
  }
  bool good=false;
  union dvm_value locale= {0};
  if(pattern.count>INT32_MAX || pattern.literal_length>INT32_MAX) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","MessageFormat pattern");
    goto done;
  }
  (dvm_get_field)(vm,self,"locale","Ljava/util/Locale;",&locale);
  dvm_ref literal=text_from_utf16(vm,pattern.literal,pattern.literal_length);
  dvm_ref offsets=dvm_new_array(vm,'I',"I",(uint32_t)pattern.count);
  dvm_ref arguments=dvm_new_array(vm,'I',"I",(uint32_t)pattern.count);
  dvm_ref formats=dvm_new_array(vm,'L',"Ljava/text/Format;",(uint32_t)pattern.count);
  if(!literal || !offsets || !arguments || !formats) goto done;
  for(size_t i=0; i<pattern.count; ++i) {
    union dvm_value format= {0};
    if(!message_subformat(vm,pattern.elements+i,locale.l,&format)) goto done;
    ((int32_t *)dvm_array_data(vm,offsets))[i]=(int32_t)pattern.elements[i].offset;
    ((int32_t *)dvm_array_data(vm,arguments))[i]=pattern.elements[i].argument;
    ((dvm_ref *)dvm_array_data(vm,formats))[i]=format.l;
  }
  (dvm_set_field)(vm,self,"pattern","Ljava/lang/String;",(union dvm_value) {
    .l=literal
  });
  (dvm_set_field)(vm,self,"offsets","[I",(union dvm_value) {
    .l=offsets
  });
  (dvm_set_field)(vm,self,"argumentNumbers","[I",(union dvm_value) {
    .l=arguments
  });
  (dvm_set_field)(vm,self,"formats","[Ljava/text/Format;",(union dvm_value) {
    .l=formats
  });
  good=true;
done:
  luna_message_free(&pattern);
  return good;
}
static bool message_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value locale= {0};
  if(nargs>1) locale=args[1];
  else if(!loc_getDefault(vm,0,NULL,0,&locale)) return false;
  (dvm_set_field)(vm,self,"locale","Ljava/util/Locale;",locale);
  return message_apply(vm,self,args,1,out);
}
static bool message_locale(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  if(nargs) {
    (dvm_set_field)(vm,self,"locale","Ljava/util/Locale;",args[0]);
    RETV();
  }
  union dvm_value locale= {0};
  (dvm_get_field)(vm,self,"locale","Ljava/util/Locale;",&locale);
  RETL(locale.l);
}
static bool message_formats(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  const char *name=dvm__builtin_method(vm)->name;
  bool by_argument=strstr(name,"ByArgumentIndex")!=NULL;
  union dvm_value formats= {0},indices= {0};
  (dvm_get_field)(vm,self,"formats","[Ljava/text/Format;",&formats);
  (dvm_get_field)(vm,self,"argumentNumbers","[I",&indices);
  uint32_t count=dvm_array_length(vm,formats.l);
  if(!nargs) {
    uint32_t length=count;
    if(by_argument) {
      int32_t maximum=-1;
      const int32_t *numbers=dvm_array_data(vm,indices.l);
      for(uint32_t i=0; i<count; ++i) if(numbers[i]>maximum) maximum=numbers[i];
      if(maximum==INT32_MAX) {
        dvm__throw(vm,"java/lang/NegativeArraySizeException","MessageFormat argument indices");
        return false;
      }
      length=(uint32_t)(maximum+1);
    }
    dvm_ref copy=dvm_new_array(vm,'L',"Ljava/text/Format;",length);
    if(!copy) return false;
    for(uint32_t i=0; i<count; ++i) {
      uint32_t index=by_argument ? (uint32_t)((int32_t *)dvm_array_data(vm,indices.l))[i] : i;
      ((dvm_ref *)dvm_array_data(vm,copy))[index]=((dvm_ref *)dvm_array_data(vm,formats.l))[i];
    }
    RETL(copy);
  }
  bool single=!strcmp(name,"setFormat") || !strcmp(name,"setFormatByArgumentIndex");
  if(single && !by_argument && (args[0].i<0 || (uint32_t)args[0].i>=count)) {
    dvm__throw(vm,"java/lang/ArrayIndexOutOfBoundsException","MessageFormat element index %d",args[0].i);
    return false;
  }
  if(!single && !args[0].l) {
    dvm__throw(vm,"java/lang/NullPointerException","formats");
    return false;
  }
  uint32_t length=single ? 0 : dvm_array_length(vm,args[0].l);
  for(uint32_t i=0; i<count; ++i) {
    int32_t index=by_argument ? ((int32_t *)dvm_array_data(vm,indices.l))[i] : (int32_t)i;
    if(single) {
      if(index==args[0].i) ((dvm_ref *)dvm_array_data(vm,formats.l))[i]=args[1].l;
    }
    else if((uint32_t)index<length) ((dvm_ref *)dvm_array_data(vm,formats.l))[i]=((dvm_ref *)dvm_array_data(vm,args[0].l))[index];
  }
  RETV();
}
static bool message_buffer(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!args[1].l) {
    dvm__throw(vm,"java/lang/NullPointerException","result");
    return false;
  }
  struct dvm_object *array=dvm__obj(vm,args[0].l);
  if(array && (array->kind!=DVM_OBJ_ARRAY || array->elem_kind!='L')) {
    dvm__throw(vm,"java/lang/ClassCastException","MessageFormat requires Object[]");
    return false;
  }
  union dvm_value fields[5]= {{0}};
  const char *const names[]= {"pattern","offsets","argumentNumbers","formats","locale"};
  const char *const types[]= {"Ljava/lang/String;","[I","[I","[Ljava/text/Format;","Ljava/util/Locale;"};
  for(int i=0; i<5; ++i) {
    (dvm_get_field)(vm,self,names[i],types[i],fields+i);
    dvm_pin(vm,fields[i].l);
  }
  size_t length=0;
  uint16_t *literal=text_to_utf16(vm,fields[0].l,&length);
  char *scratch=literal && length<=SIZE_MAX/3 ? malloc(length ? length*3 : 1) : NULL;
  bool good=false;
  if(!literal || !scratch) {
    if(!dvm_exception(vm)) dvm__throw(vm,"java/lang/OutOfMemoryError","MessageFormat literal");
    goto done;
  }
  uint32_t count=dvm_array_length(vm,fields[1].l);
  size_t previous=0;
  for(uint32_t i=0; i<count; ++i) {
    size_t offset=(uint32_t)((int32_t *)dvm_array_data(vm,fields[1].l))[i];
    size_t n=jcs_utf16_to_wtf8(literal+previous,offset-previous,scratch);
    sb_append(vm,args[1].l,scratch,n);
    if(dvm_exception(vm)) goto done;
    previous=offset;
    int32_t index=((int32_t *)dvm_array_data(vm,fields[2].l))[i];
    if(!args[0].l || (uint32_t)index>=dvm_array_length(vm,args[0].l)) {
      char missing[32];
      int bytes=snprintf(missing,sizeof missing,"{%d}",index);
      sb_append(vm,args[1].l,missing,(size_t)bytes);
      if(dvm_exception(vm)) goto done;
      continue;
    }
    dvm_ref item=((dvm_ref *)dvm_array_data(vm,args[0].l))[index];
    union dvm_value text= {0};
    dvm_ref format=((dvm_ref *)dvm_array_data(vm,fields[3].l))[i];
    if(!item) text.l=dvm__intern(vm,"null");
    else {
      struct dvm_class *cls=dvm_object_class(vm,item);
      if(!format && dvm__class_assignable(vm,cls,dvm_find_class(vm,"java/lang/Number"))) {
        union dvm_value locale=fields[4],made= {0};
        if(!message_call(vm,0,"java/text/NumberFormat","getInstance","(Ljava/util/Locale;)Ljava/text/NumberFormat;",&locale,1,&made)) goto done;
        format=made.l;
      } else if(!format && dvm__class_assignable(vm,cls,dvm_find_class(vm,"java/util/Date"))) {
        union dvm_value a[3]= {{.i=3},{.i=3},fields[4]},made= {0};
        if(!message_call(vm,0,"java/text/DateFormat","getDateTimeInstance","(IILjava/util/Locale;)Ljava/text/DateFormat;",a,3,&made)) goto done;
        format=made.l;
      }
      if(format) {
        union dvm_value one= {.l=item};
        if(!message_call(vm,format,NULL,"format","(Ljava/lang/Object;)Ljava/lang/String;",&one,1,&text)) goto done;
        struct dvm_class *fc=dvm_object_class(vm,format);
        size_t bytes=0;
        const char *selected=sdata(vm,text.l,&bytes);
        if(dvm__class_assignable(vm,fc,dvm_find_class(vm,"java/text/ChoiceFormat")) && selected && memchr(selected,'{',bytes)) {
          dvm_ref nested=dvm_new_object(vm,dvm_find_class(vm,"java/text/MessageFormat"));
          union dvm_value init[2]= {text,fields[4]},ignored= {0};
          if(!nested || !message_call(vm,nested,NULL,"<init>","(Ljava/lang/String;Ljava/util/Locale;)V",init,2,&ignored)) goto done;
          union dvm_value nested_args[3]= {args[0],{.l=args[1].l},{.l=0}};
          if(!message_call(vm,nested,NULL,"format","([Ljava/lang/Object;Ljava/lang/StringBuffer;Ljava/text/FieldPosition;)Ljava/lang/StringBuffer;",nested_args,3,&ignored)) goto done;
          continue;
        }
      } else {
        union dvm_value one= {.l=item};
        if(!s_valueOf_obj(vm,0,&one,1,&text)) goto done;
      }
    }
    if(!text.l) text.l=dvm__intern(vm,"null");
    if(!sb_append_str(vm,args[1].l,&text,1,&(union dvm_value) {
    0
  })) goto done;
  }
  sb_append(vm,args[1].l,scratch,jcs_utf16_to_wtf8(literal+previous,length-previous,scratch));
  good=!dvm_exception(vm);
done:
  free(scratch);
  free(literal);
  for(int i=0; i<5; ++i) dvm_unpin(vm,fields[i].l);
  if(!good) return false;
  RETL(args[1].l);
}
static bool message_static_format(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  (void)nargs;
  dvm_ref format=dvm_new_object(vm,dvm_find_class(vm,"java/text/MessageFormat"));
  union dvm_value ignored= {0};
  if(!format || !message_init(vm,format,args,1,&ignored)) return false;
  return format_object_string(vm,format,args+1,1,out);
}
static bool message_clone(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value copy= {0};
  if(!o_clone(vm,self,args,nargs,&copy) || !copy.l) return false;
  const char *const fields[]= {"offsets","argumentNumbers","formats"};
  const char *const types[]= {"[I","[I","[Ljava/text/Format;"};
  for(int k=0; k<3; ++k) {
    union dvm_value source= {0},array= {0};
    (dvm_get_field)(vm,self,fields[k],types[k],&source);
    if(!o_clone(vm,source.l,NULL,0,&array) || !array.l) return false;
    (dvm_set_field)(vm,copy.l,fields[k],types[k],array);
    if(k==2) for(uint32_t i=0; i<dvm_array_length(vm,array.l); ++i) {
        dvm_ref item=((dvm_ref *)dvm_array_data(vm,array.l))[i];
        if(!item) continue;
        union dvm_value cloned= {0};
        if(!message_call(vm,item,NULL,"clone","()Ljava/lang/Object;",NULL,0,&cloned)) return false;
        ((dvm_ref *)dvm_array_data(vm,array.l))[i]=cloned.l;
      }
  }
  RETL(copy.l);
}
static const struct rt_method rt_message_format[]= {
  M("<init>","(Ljava/lang/String;)V",message_init),M("<init>","(Ljava/lang/String;Ljava/util/Locale;)V",message_init),
  M("applyPattern","(Ljava/lang/String;)V",message_apply),M("getLocale","()Ljava/util/Locale;",message_locale),M("setLocale","(Ljava/util/Locale;)V",message_locale),
  M("getFormats","()[Ljava/text/Format;",message_formats),M("getFormatsByArgumentIndex","()[Ljava/text/Format;",message_formats),
  M("setFormats","([Ljava/text/Format;)V",message_formats),M("setFormatsByArgumentIndex","([Ljava/text/Format;)V",message_formats),
  M("setFormat","(ILjava/text/Format;)V",message_formats),M("setFormatByArgumentIndex","(ILjava/text/Format;)V",message_formats),
  M("format","([Ljava/lang/Object;Ljava/lang/StringBuffer;Ljava/text/FieldPosition;)Ljava/lang/StringBuffer;",message_buffer),
  M("format","(Ljava/lang/Object;Ljava/lang/StringBuffer;Ljava/text/FieldPosition;)Ljava/lang/StringBuffer;",message_buffer),
  SM("format","(Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/String;",message_static_format),
  M("clone","()Ljava/lang/Object;",message_clone),M_END
};


/* Android paragraph-direction heuristics, with Unicode data shared
 * with Character. Isolate contents do not determine the outer direction. */
static int td_strong(uint32_t cp)
{
  int d=luna_uc_directionality((int32_t)cp);
  if(d==0) return 0;
  if(d==1 || d==2) return 1;
  if(d!=-1) return -1;
  if((cp>=0x590 && cp<=0x8ff) || (cp>=0xfb1d && cp<=0xfdcf) ||
      (cp>=0xfdf0 && cp<=0xfdff) || (cp>=0xfe70 && cp<=0xfeff) ||
      (cp>=0x10800 && cp<=0x10fff) || (cp>=0x1e800 && cp<=0x1efff)) return 1;
  if((cp>=0x2065 && cp<=0x2069) || (cp>=0xfff0 && cp<=0xfff8) ||
      (cp>=0xe0000 && cp<=0xe0fff) || (cp>=0xfdd0 && cp<=0xfdef) ||
      (cp&0xfffe)==0xfffe || (cp>=0x20a0 && cp<=0x20cf) ||
      (cp>=0xd800 && cp<=0xdfff)) return -1;
  return 0;
}

static bool td_unit(struct dvm *vm,dvm_ref text,struct dvm_method *char_at,
                    const uint16_t *units,const char *ascii,int32_t at,uint16_t *unit)
{
  if(units) {
    *unit=units[at];
    return true;
  }
  if(ascii) {
    *unit=(unsigned char)ascii[at];
    return true;
  }
  union dvm_value index= {.i=at},value= {0};
  if(!dvm_call(vm,char_at,text,&index,1,&value)) return false;
  *unit=(uint16_t)value.i;
  return true;
}

static bool td_is_rtl(struct dvm *vm,dvm_ref self,const union dvm_value *args,
                      int nargs,union dvm_value *out)
{
  (void)nargs;
  dvm_ref text=ARG(0).l;
  int32_t start=ARG(1).i,count=ARG(2).i,length=0;
  const uint16_t *units=NULL;
  const char *ascii=NULL;
  struct dvm_method *char_at=NULL;
  struct dvm_object *o=dvm__obj(vm,text);
  bool array=builtin_sig(vm)[1]=='[';
  if(!o) {
    if(array) {
      dvm__throw(vm,"java/lang/NullPointerException","array == null");
      return false;
    }
    goto invalid;
  }
  if(array) {
    if(o->kind!=DVM_OBJ_ARRAY || o->elem_kind!='C') goto invalid;
    length=(int32_t)o->length;
    units=o->data;
  } else if(o->kind==DVM_OBJ_STRING) {
    if(!string_index(vm,o)) return false;
    length=(int32_t)o->string_length;
    units=dvm__extra(o)->string_units;
    ascii=units ? NULL : o->utf8;
  } else {
    struct dvm_class *c=dvm_object_class(vm,text);
    struct dvm_method *len=dvm_find_method(vm,c,"length","()I");
    char_at=dvm_find_method(vm,c,"charAt","(I)C");
    union dvm_value value= {0};
    if(!len || !char_at) goto invalid;
    if(!dvm_call(vm,len,text,NULL,0,&value)) return false;
    length=value.i;
  }
  if(start<0 || count<0 || length<count || start>length-count) goto invalid;
  int mode=rt_get_int(vm,self,"mode");
  if(mode==0 || mode==1) RETI(mode);
  if(mode==5) {
    union dvm_value locale= {0};
    if(!loc_getDefault(vm,0,NULL,0,&locale)) return false;
    RETI(locale_is_rtl(vm,locale.l));
  }
  unsigned isolates=0;
  for(int32_t i=start,end=start+count; i<end; ++i) {
    uint16_t hi,lo;
    if(!td_unit(vm,text,char_at,units,ascii,i,&hi)) return false;
    uint32_t cp=hi;
    /* Character.codePointAt examines the full sequence, even if the
     * requested subrange ends between a surrogate pair. */
    if(hi>=0xd800 && hi<=0xdbff && i+1<length) {
      if(!td_unit(vm,text,char_at,units,ascii,i+1,&lo)) return false;
      if(lo>=0xdc00 && lo<=0xdfff) {
        cp=0x10000+((hi-0xd800)<<10)+(lo-0xdc00);
        ++i;
      }
    }
    if(cp>=0x2066 && cp<=0x2068) {
      ++isolates;
      continue;
    }
    if(cp==0x2069) {
      if(isolates) --isolates;
      continue;
    }
    if(isolates) continue;
    int strong=td_strong(cp);
    if(strong<0) continue;
    if(mode==4) {
      if(strong) RETI(1);
    }
    else RETI(strong);
  }
  RETI(mode==3);
invalid:
  dvm__throw(vm,"java/lang/IllegalArgumentException","invalid text range");
  return false;
}
static const struct rt_method rt_td_methods[]= {
  M("isRtl","(Ljava/lang/CharSequence;II)Z",td_is_rtl),
  M("isRtl","([CII)Z",td_is_rtl),M_END
};
static const struct rt_field rt_td_fields[]= {{"mode","I"},F_END};
static const char *const rt_td_ifaces[]= {"Landroid/text/TextDirectionHeuristic;",NULL};
static const struct rt_field rt_td_statics[]= {
  {"LTR","Landroid/text/TextDirectionHeuristic;"},
  {"RTL","Landroid/text/TextDirectionHeuristic;"},
  {"FIRSTSTRONG_LTR","Landroid/text/TextDirectionHeuristic;"},
  {"FIRSTSTRONG_RTL","Landroid/text/TextDirectionHeuristic;"},
  {"ANYRTL_LTR","Landroid/text/TextDirectionHeuristic;"},
  {"LOCALE","Landroid/text/TextDirectionHeuristic;"},F_END
};
static bool text_layout_direction(struct dvm *vm,struct textview_layout *layout,size_t start,size_t end)
{
  layout->paragraph_direction=1;
  if(!layout->source) return true;
  union dvm_value heuristic= {.l=layout->direction},result= {0};
  if(!heuristic.l) dvm_get_static(vm,dvm_find_class(vm,"android/text/TextDirectionHeuristics"),
                                    "FIRSTSTRONG_LTR","Landroid/text/TextDirectionHeuristic;",&heuristic);
  struct dvm_class *c=dvm_object_class(vm,heuristic.l);
  struct dvm_method *m=c ? dvm_find_method(vm,c,"isRtl","(Ljava/lang/CharSequence;II)Z") : NULL;
  if(!m) {
    dvm__throw(vm,"java/lang/NullPointerException","text direction");
    return false;
  }
  union dvm_value a[]= {{.l=layout->source},{.i=layout->source_start+(int32_t)start},{.i=(int32_t)(end-start)}};
  if(!dvm_call(vm,m,heuristic.l,a,3,&result)) return false;
  layout->paragraph_direction=result.i ? 2 : 1;
  return true;
}

/* Unwrapped paragraph width, using the same font shaper as Layout drawing.
 * Newlines separate paragraphs; tabs advance to the default 20-pixel stops. */
static bool layout_desired_width(struct dvm *vm,dvm_ref self,
                                 const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  struct rt_text_units text= {0};
  if(!text_read_units(vm,ARG(0).l,false,"java/lang/NullPointerException",&text)) return false;
  int64_t start=nargs==2 ? 0 : ARG(1).i,end=nargs==2 ? (int64_t)text.length : ARG(2).i;
  dvm_ref paint=ARG(nargs==2 ? 1 : 3).l;
  if(start<0 || end<start || (uint64_t)end>text.length) {
    free(text.owned);
    dvm__throw(vm,"java/lang/IndexOutOfBoundsException","text range");
    return false;
  }
  if(!paint) {
    free(text.owned);
    dvm__throw(vm,"java/lang/NullPointerException","paint");
    return false;
  }
  union dvm_value scale= {0};
  (dvm_get_field)(vm,paint,"textScaleX","F",&scale);
  struct textview_layout context= {
    .source=ARG(0).l,.paint=paint,.text=text,.direction=nargs>=5 ? ARG(4).l : 0
  };
  float widest=0,limit=nargs==6 ? ARG(5).f : INFINITY;
  size_t paragraph=(size_t)start;
  bool good=true;
  while(paragraph<=(size_t)end) {
    size_t stop=paragraph;
    while(stop<(size_t)end && text.data[stop]!='\n') ++stop;
    if(!text_layout_direction(vm,&context,paragraph,stop)) {
      good=false;
      break;
    }
    float width=0;
    size_t segment=paragraph;
    while(segment<stop) {
      size_t next=segment;
      while(next<stop && text.data[next]!='\t') ++next;
      struct luna_text_run run= {0};
      good=text_shape_sizes(vm,&context,segment,next,&run,NULL,NULL);
      if(!good) break;
      width+=run.width*scale.f;
      free(run.glyphs);
      if(next<stop) width=(floorf(width/20)+1)*20;
      segment=next<stop ? next+1 : next;
    }
    if(!good) break;
    if(width>limit) {
      widest=limit;
      break;
    }
    widest=fmaxf(widest,width);
    if(stop==(size_t)end) break;
    paragraph=stop+1;
  }
  free(text.owned);
  if(!good) return false;
  RETF(widest);
}

#define LINE_BREAK_CONFIG "Landroid/graphics/text/LineBreakConfig;"
#define LINE_BREAK_BUILDER "Landroid/graphics/text/LineBreakConfig$Builder;"

static const struct rt_field rt_line_break_config_fields[] = {
  { "lineBreakStyle", "I" }, { "lineBreakWordStyle", "I" }, F_END
};

static bool line_break_builder_set(struct dvm *vm, dvm_ref self,
                                   const union dvm_value *args, int nargs,
                                   union dvm_value *out)
{
  (void)nargs;
  rt_set_int(vm, self, builtin_is("setLineBreakStyle") ? "lineBreakStyle" : "lineBreakWordStyle", ARG(0).i);
  RETL(self);
}

static bool line_break_builder_build(struct dvm *vm, dvm_ref self,
                                     const union dvm_value *args, int nargs,
                                     union dvm_value *out)
{
  (void)args;
  (void)nargs;
  dvm_ref config = dvm_new_object(vm, dvm__class_by_desc(vm, LINE_BREAK_CONFIG));
  if (!config) return false;
  rt_set_int(vm, config, "lineBreakStyle", rt_get_int(vm, self, "lineBreakStyle"));
  rt_set_int(vm, config, "lineBreakWordStyle", rt_get_int(vm, self, "lineBreakWordStyle"));
  RETL(config);
}

static bool line_break_config_get(struct dvm *vm, dvm_ref self,
                                  const union dvm_value *args, int nargs,
                                  union dvm_value *out)
{
  (void)args;
  (void)nargs;
  RETI(rt_get_int(vm, self, builtin_is("getLineBreakStyle") ? "lineBreakStyle" : "lineBreakWordStyle"));
}

static bool line_break_config_value(struct dvm *vm, dvm_ref self,
                                    const union dvm_value *args, int nargs,
                                    union dvm_value *out)
{
  (void)nargs;
  const int32_t style = rt_get_int(vm, self, "lineBreakStyle");
  const int32_t word = rt_get_int(vm, self, "lineBreakWordStyle");
  if (builtin_is("hashCode")) RETI((int32_t)(31u * (31u + (uint32_t)style) + (uint32_t)word));
  RETI(dvm_object_class(vm, ARG(0).l) == dvm_object_class(vm, self) &&
       style == rt_get_int(vm, ARG(0).l, "lineBreakStyle") &&
       word == rt_get_int(vm, ARG(0).l, "lineBreakWordStyle"));
}

static const struct rt_method rt_line_break_config[] = {
  M("getLineBreakStyle", "()I", line_break_config_get),
  M("getLineBreakWordStyle", "()I", line_break_config_get),
  M("equals", "(Ljava/lang/Object;)Z", line_break_config_value),
  M("hashCode", "()I", line_break_config_value),
  M_END
};
static const struct rt_method rt_line_break_builder[] = {
  M("<init>", "()V", empty_void),
  M("setLineBreakStyle", "(I)" LINE_BREAK_BUILDER, line_break_builder_set),
  M("setLineBreakWordStyle", "(I)" LINE_BREAK_BUILDER, line_break_builder_set),
  M("build", "()" LINE_BREAK_CONFIG, line_break_builder_build),
  M_END
};

/* StaticLayout builders own VM references in fields; each build owns a new
 * snapshot of UTF-16 units and shaped lines, independently of any TextView. */
static const struct rt_field rt_static_builder_fields[]= {
  {"source","Ljava/lang/CharSequence;"},{"paint","Landroid/text/TextPaint;"},
  {"start","I"},{"end","I"},{"width","I"},{"maxLines","I"},
  {"spacingAdd","F"},{"spacingMult","F"},{"includePad","Z"},
  {"direction","Landroid/text/TextDirectionHeuristic;"},
  {"alignment","Landroid/text/Layout$Alignment;"},
  {"ellipsize","Landroid/text/TextUtils$TruncateAt;"},{"ellipsizedWidth","I"},
  {"breakStrategy","I"},{"hyphenation","I"},{"justification","I"},
  {"fallbackSpacing","Z"},{"leftIndents","[I"},{"rightIndents","[I"},
  {"lineBreakConfig",LINE_BREAK_CONFIG},F_END
};

static bool static_builder_obtain(struct dvm *vm,dvm_ref self,
                                  const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  (void)nargs;
  dvm_ref b=dvm_new_object(vm,dvm_find_class(vm,"android/text/StaticLayout$Builder"));
  if(!b) return false;
  dvm_pin(vm,b);
  (dvm_set_field)(vm,b,"source","Ljava/lang/CharSequence;",ARG(0));
  (dvm_set_field)(vm,b,"start","I",ARG(1));
  (dvm_set_field)(vm,b,"end","I",ARG(2));
  (dvm_set_field)(vm,b,"paint","Landroid/text/TextPaint;",ARG(3));
  (dvm_set_field)(vm,b,"width","I",ARG(4));
  (dvm_set_field)(vm,b,"ellipsizedWidth","I",ARG(4));
  (dvm_set_field)(vm,b,"maxLines","I",(union dvm_value) {
    .i=INT_MAX
  });
  (dvm_set_field)(vm,b,"spacingMult","F",(union dvm_value) {
    .f=1
  });
  (dvm_set_field)(vm,b,"includePad","Z",(union dvm_value) {
    .i=1
  });
  union dvm_value v= {0};
  dvm_get_static(vm,dvm_find_class(vm,"android/text/TextDirectionHeuristics"),"FIRSTSTRONG_LTR","Landroid/text/TextDirectionHeuristic;",&v);
  (dvm_set_field)(vm,b,"direction","Landroid/text/TextDirectionHeuristic;",v);
  dvm_get_static(vm,dvm_find_class(vm,"android/text/Layout$Alignment"),"ALIGN_NORMAL","Landroid/text/Layout$Alignment;",&v);
  (dvm_set_field)(vm,b,"alignment","Landroid/text/Layout$Alignment;",v);
  dvm_unpin(vm,b);
  RETL(b);
}
static bool static_builder_set(struct dvm *vm,dvm_ref self,
                               const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  static const struct {
    const char *method,*field,*type;
  } map[]= {
    {"setTextDirection","direction","Landroid/text/TextDirectionHeuristic;"},
    {"setAlignment","alignment","Landroid/text/Layout$Alignment;"},
    {"setMaxLines","maxLines","I"},{"setEllipsize","ellipsize","Landroid/text/TextUtils$TruncateAt;"},
    {"setEllipsizedWidth","ellipsizedWidth","I"},{"setIncludePad","includePad","Z"},
    {"setBreakStrategy","breakStrategy","I"},{"setHyphenationFrequency","hyphenation","I"},
    {"setJustificationMode","justification","I"},{"setUseLineSpacingFromFallbacks","fallbackSpacing","Z"},
    {"setWidth","width","I"},{"setPaint","paint","Landroid/text/TextPaint;"},
    {"setLineBreakConfig","lineBreakConfig",LINE_BREAK_CONFIG}
  };
  const char *name=builtin_name(vm);
  if(dvm_streq(name,"setLineBreakConfig") && !ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","lineBreakConfig");
    return false;
  }
  for(size_t i=0; i<sizeof map/sizeof *map; ++i) if(!strcmp(name,map[i].method)) {
      if(!(dvm_set_field)(vm,self,map[i].field,map[i].type,ARG(0))) return false;
      if(dvm_streq(name,"setWidth")) {
        union dvm_value ellipsis= {0};
        (dvm_get_field)(vm,self,"ellipsize","Landroid/text/TextUtils$TruncateAt;",&ellipsis);
        if(!ellipsis.l) (dvm_set_field)(vm,self,"ellipsizedWidth","I",ARG(0));
      }
      RETL(self);
    }
  if(dvm_streq(name,"setLineSpacing")) {
    (dvm_set_field)(vm,self,"spacingAdd","F",ARG(0));
    (dvm_set_field)(vm,self,"spacingMult","F",ARG(1));
  } else {
    (dvm_set_field)(vm,self,"leftIndents","[I",ARG(0));
    (dvm_set_field)(vm,self,"rightIndents","[I",ARG(1));
  }
  RETL(self);
}
/* Android's Layout ellipsis: when the last allowed line cannot show all the
 * text that belongs to it (more text follows, or the line is wider than the
 * ellipsized width), that line shows as much as fits beside an ellipsis,
 * kept from the start (END), the end (START) or both ends (MIDDLE).  The
 * line keeps its source range; only what it paints changes. */
static bool layout_units_width(struct dvm *vm,struct textview_layout *layout,
                               size_t start,size_t count,float *width,
                               struct luna_text_run *keep)
{
  struct luna_text_run run= {0};
  if(!count) {
    *width=0;
    if(keep) *keep=run;
    return true;
  }
  if(!text_shape_sizes(vm,layout,start,start+count,&run,NULL,NULL)) return false;
  *width=run.width*layout->scale;
  if(keep) *keep=run;
  else free(run.glyphs);
  return true;
}
/* The most units of `units[0..count)` (from its end when `from_end`) that fit
 * `budget`, never splitting a surrogate pair. */
static bool layout_fit_units(struct dvm *vm,struct textview_layout *layout,
                             size_t start,size_t count,float budget,bool from_end,size_t *kept)
{
  size_t low=0,high=count;
  while(low<high) {
    size_t mid=low+(high-low+1)/2;
    size_t offset=from_end ? start+count-mid : start;
    const uint16_t *at=layout->text.data+offset;
    bool split=mid<count && (from_end ? (at[0]>=0xdc00 && at[0]<=0xdfff) : (at[mid-1]>=0xd800 && at[mid-1]<=0xdbff));
    float width=0;
    if(!split && !layout_units_width(vm,layout,offset,mid,&width,NULL)) return false;
    if(!split && width<=budget) low=mid;
    else high=mid-1;
  }
  *kept=low;
  return true;
}
static bool static_layout_ellipsize(struct dvm *vm,struct textview_layout *layout,
                                    const char *where,float avail)
{
  if(!layout->count || !strcmp(where,"MARQUEE")) return true;
  struct textview_line *line=&layout->lines[layout->count-1];
  size_t total=layout->text.length,from=line->start;
  while(total>from && (layout->text.data[total-1]=='\n' || layout->text.data[total-1]=='\r')) --total;
  const uint16_t *src=layout->text.data+from;
  size_t n=total-from;
  float width;
  if(!layout_units_width(vm,layout,from,n,&width,NULL)) return false;
  if(width<=avail) return true;
  static const uint16_t ellipsis[1]= {0x2026};
  float ellipsis_width;
  struct textview_layout marker=*layout;
  marker.text=(struct rt_text_units){.data=ellipsis,.length=1};
  marker.source=0;
  if(!layout_units_width(vm,&marker,0,1,&ellipsis_width,NULL)) return false;
  float budget=avail-ellipsis_width;
  size_t left=0,right=0;
  if(budget>0) {
    if(!strcmp(where,"START")) {
      if(!layout_fit_units(vm,layout,from,n,budget,true,&right)) return false;
    } else if(!strcmp(where,"MIDDLE")) {
      float right_width=0;
      if(!layout_fit_units(vm,layout,from,n,budget/2,true,&right) ||
          !layout_units_width(vm,layout,total-right,right,&right_width,NULL) ||
          !layout_fit_units(vm,layout,from,n-right,budget-right_width,false,&left)) return false;
    } else if(!layout_fit_units(vm,layout,from,n,budget,false,&left)) return false;
  }
  uint16_t *shown=malloc((left+1+right)*sizeof *shown);
  if(!shown) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","ellipsized line");
    return false;
  }
  memcpy(shown,src,left*sizeof *shown);
  shown[left]=ellipsis[0];
  memcpy(shown+left+1,src+n-right,right*sizeof *shown);
  struct luna_text_run run= {0};
  dvm_ref spans=0;
  bool good=text_size_spans(vm,layout->source,layout->source_start+(int)from,layout->source_start+(int)total,&spans);
  if (good && !dvm_array_length(vm,spans)) {
    good=paint_shape_units_direction(vm,layout->paint,shown,left+1+right,layout->paragraph_direction,&run);
  } else if (good) {
    struct luna_text_run parts[3]={{0}};
    marker.source=layout->source;
    marker.source_start=layout->source_start+(int)(from+left);
    good=text_shape_sizes(vm,layout,from,from+left,&parts[0],NULL,NULL) &&
         text_shape_sizes(vm,&marker,0,1,&parts[1],NULL,NULL) &&
         text_shape_sizes(vm,layout,total-right,total,&parts[2],NULL,NULL);
    const size_t count=parts[0].count+parts[1].count+parts[2].count;
    if (good && count && (count>SIZE_MAX/sizeof *run.glyphs ||
        !(run.glyphs=malloc(count*sizeof *run.glyphs)))) {
      dvm__throw(vm,"java/lang/OutOfMemoryError","Ellipsized text glyphs");
      good=false;
    }
    const size_t shifts[]={0,left,left+1};
    for (int i=0; good && i<3; ++i) {
      int part=layout->paragraph_direction==2 ? 2-i : i;
      for (size_t j=0;j<parts[part].count;++j) {
        struct luna_text_glyph glyph=parts[part].glyphs[j];
        glyph.cluster+=(uint32_t)shifts[part];
        glyph.x+=run.width;
        run.glyphs[run.count++]=glyph;
      }
      run.width+=parts[part].width;
      run.ascent=fminf(run.ascent,parts[part].ascent);
      run.descent=fmaxf(run.descent,parts[part].descent);
      run.missing|=parts[part].missing;
    }
    for (int i=0;i<3;++i) free(parts[i].glyphs);
  }
  free(shown);
  if(!good) return false;
  free(line->run.glyphs);
  line->run=run;
  line->shaped_end=total;
  line->end=line->end>total ? line->end : total;
  line->visible_width=run.width;
  line->ellipsis_start=left;
  line->ellipsis_count=n-left-right;
  layout->widest=0;
  for(size_t i=0; i<layout->count; ++i) layout->widest=fmaxf(layout->widest,layout->lines[i].visible_width*layout->scale);
  return true;
}
/* A ReplacementSpan draws itself in place of its text, so a layout asks it
 * for its size while measuring (StaticLayout does so through
 * MeasuredParagraph).  Compose's placeholder spans take their width and height
 * from this call and refuse to answer until it has happened.  Only the call
 * is made here: the shaper lays the replaced characters out as text. */
static bool layout_measure_replacements(struct dvm *vm,dvm_ref source,dvm_ref paint,int start,int end)
{
  struct dvm_object *so=dvm__obj(vm,source);
  if(!so || !so->cls || !dvm_jni_class_assignable(so->cls->name,"android/text/Spanned")) return true;
  dvm_ref spans=0;
  if(!span_recipients(vm,source,start,end,"android/text/style/ReplacementSpan",&spans)) return false;
  for(uint32_t i=0; i<dvm_array_length(vm,spans); ++i) {
    dvm_ref span=((dvm_ref *)dvm_array_data(vm,spans))[i];
    union dvm_value from= {0},to= {0},ignored= {0};
    union dvm_value at[]= {{.l=span}};
    dvm_ref metrics=dvm_new_object(vm,dvm_find_class(vm,"android/graphics/Paint$FontMetricsInt"));
    if(!metrics || !am_vcall(vm,source,"getSpanStart","(Ljava/lang/Object;)I",at,1,&from) ||
        !am_vcall(vm,source,"getSpanEnd","(Ljava/lang/Object;)I",at,1,&to)) return false;
    union dvm_value args[]= {{.l=paint},{.l=source},{.i=from.i<start ? start : from.i},{.i=to.i>end ? end : to.i},{.l=metrics}};
    if(!am_vcall(vm,span,"getSize","(Landroid/graphics/Paint;Ljava/lang/CharSequence;IILandroid/graphics/Paint$FontMetricsInt;)I",args,5,&ignored)) return false;
  }
  return true;
}
static bool static_layout_build(struct dvm *vm,dvm_ref self,
                                dvm_ref result,union dvm_value *out)
{
  union dvm_value source= {0},paint= {0},add= {0},mult= {0},ellipsis= {0},left= {0},right= {0},direction= {0},alignment= {0},line_break= {0};
  (dvm_get_field)(vm,self,"source","Ljava/lang/CharSequence;",&source);
  (dvm_get_field)(vm,self,"paint","Landroid/text/TextPaint;",&paint);
  if(!source.l || !paint.l) {
    dvm__throw(vm,"java/lang/NullPointerException","text or paint");
    return false;
  }
  struct rt_text_units units= {0};
  if(!text_read_units(vm,source.l,false,"java/lang/NullPointerException",&units)) return false;
  int start=rt_get_int(vm,self,"start"),end=rt_get_int(vm,self,"end"),width=rt_get_int(vm,self,"width"),max=rt_get_int(vm,self,"maxLines");
  if(start<0 || end<start || (size_t)end>units.length || width<0 || max<0) {
    free(units.owned);
    dvm__throw(vm,"java/lang/IllegalArgumentException","layout range, width or line count");
    return false;
  }
  (dvm_get_field)(vm,self,"ellipsize","Landroid/text/TextUtils$TruncateAt;",&ellipsis);
  (dvm_get_field)(vm,self,"leftIndents","[I",&left);
  (dvm_get_field)(vm,self,"rightIndents","[I",&right);
  /* breakStrategy and hyphenationFrequency only tune where a line may break;
   * the host has no hyphenation dictionaries, so greedy breaking is the
   * answer a device without them gives too.  Indents and justification change
   * the line widths and are not modelled. */
  if(dvm_array_length(vm,left.l) || dvm_array_length(vm,right.l) ||
      rt_get_int(vm,self,"justification")) {
    free(units.owned);
    dvm__throw(vm,"java/lang/UnsupportedOperationException","StaticLayout advanced line breaking is not implemented");
    return false;
  }
  (dvm_get_field)(vm,self,"direction","Landroid/text/TextDirectionHeuristic;",&direction);
  (dvm_get_field)(vm,self,"alignment","Landroid/text/Layout$Alignment;",&alignment);
  if(!direction.l || !alignment.l) {
    free(units.owned);
    dvm__throw(vm,"java/lang/NullPointerException","direction or alignment");
    return false;
  }
  struct textview_layout *layout=calloc(1,sizeof *layout);
  if(!layout) {
    free(units.owned);
    dvm__throw(vm,"java/lang/OutOfMemoryError","StaticLayout");
    return false;
  }
  size_t count=(size_t)(end-start);
  uint16_t *copy=malloc((count+1)*sizeof *copy);
  if(!copy) {
    free(units.owned);
    free(layout);
    dvm__throw(vm,"java/lang/OutOfMemoryError","StaticLayout text");
    return false;
  }
  if(count) memcpy(copy,units.data+start,count*sizeof *copy);
  copy[count]=0;
  free(units.owned);
  (dvm_get_field)(vm,self,"spacingAdd","F",&add);
  (dvm_get_field)(vm,self,"spacingMult","F",&mult);
  (dvm_get_field)(vm,self,"lineBreakConfig",LINE_BREAK_CONFIG,&line_break);
  union dvm_value px= {0},scale= {0},face= {0},flags= {0};
  (dvm_get_field)(vm,paint.l,"textSize","F",&px);
  (dvm_get_field)(vm,paint.l,"textScaleX","F",&scale);
  (dvm_get_field)(vm,paint.l,"typeface","Landroid/graphics/Typeface;",&face);
  (dvm_get_field)(vm,paint.l,"flags","I",&flags);
  *layout=(struct textview_layout) {
    .text= {copy,copy,count},.source=source.l,.paint=paint.l,.face=face.l,
                                                             .direction=direction.l,.source_start=start,.source_end=end,
                                                                                                        .spacing_add=add.f,.spacing_mult=mult.f,.fallback_spacing=rt_get_int(vm,self,"fallbackSpacing")!=0,
                                                                                                                                                .px=px.f,.scale=scale.f,.width=width,.max_lines=max,.padding=rt_get_int(vm,self,"includePad")!=0,
    .single=result && ui_is_a(vm,result,"android/text/BoringLayout"),.ellipsized_width=width,
    .line_break_style=line_break.l ? rt_get_int(vm,line_break.l,"lineBreakStyle") : 0,
    .line_break_word_style=line_break.l ? rt_get_int(vm,line_break.l,"lineBreakWordStyle") : 0,
                                                                                                                                                                                                    .bold=(flags.i&32) || (face.l && (rt_get_int(vm,face.l,"style")&1))
  };
  if(!layout_measure_replacements(vm,source.l,paint.l,start,end)) {
    textview_layout_destroy(layout);
    return false;
  }
  if(max && !textview_layout_build(vm,layout)) {
    textview_layout_destroy(layout);
    return false;
  }
  if(ellipsis.l) {
    union dvm_value ename= {0};
    const char *where=(dvm_get_field)(vm,ellipsis.l,"name","Ljava/lang/String;",&ename) && ename.l ? dvm_string_utf8(vm,ename.l) : "END";
    int eavail=rt_get_int(vm,self,"ellipsizedWidth");
    layout->ellipsized_width=eavail;
    if(!where || !static_layout_ellipsize(vm,layout,where,(float)eavail)) {
      textview_layout_destroy(layout);
      return false;
    }
  }
  int align=rt_get_int(vm,alignment.l,"ordinal");
  for(size_t i=0; i<layout->count; ++i) {
    struct textview_line *line=&layout->lines[i];
    float remaining=width-line->visible_width*layout->scale;
    bool rtl=line->direction==2;
    line->left=align==2 ? remaining*.5f : align==4 || (align==0 && rtl) || (align==1 && !rtl) ? remaining : 0;
  }
  if(!result) result=dvm_new_object(vm,dvm_find_class(vm,"android/text/StaticLayout"));
  struct dvm_object *o=dvm__obj(vm,result);
  if(!o) {
    textview_layout_destroy(layout);
    return false;
  }
  if (o->data_destroy) o->data_destroy(o->data);
  o->data=layout;
  o->data_destroy=textview_layout_destroy;
  (dvm_set_field)(vm,result,"source","Ljava/lang/CharSequence;",source);
  (dvm_set_field)(vm,result,"displayText","Ljava/lang/CharSequence;",(union dvm_value){0});
  (dvm_set_field)(vm,result,"drawUnits","[C",(union dvm_value){0});
  (dvm_set_field)(vm,result,"paint","Landroid/text/TextPaint;",paint);
  (dvm_set_field)(vm,result,"alignment","Landroid/text/Layout$Alignment;",alignment);
  (dvm_set_field)(vm,result,"direction","Landroid/text/TextDirectionHeuristic;",direction);
  RETL(result);
}
static bool static_builder_build(struct dvm *vm,dvm_ref self,
                                 const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  return static_layout_build(vm,self,0,out);
}

/* Legacy constructors use the same shaping and line metrics as Builder. */
static bool static_layout_init(struct dvm *vm,dvm_ref self,
                               const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  struct rt_text_units text= {0};
  if(!text_read_units(vm,ARG(0).l,false,"java/lang/NullPointerException",&text)) return false;
  union dvm_value obtain[5]= {ARG(0),{.i=0},{.i=(int)text.length},ARG(1),ARG(2)},builder= {0};
  free(text.owned);
  if(!static_builder_obtain(vm,0,obtain,5,&builder)) return false;
  dvm_pin(vm,builder.l);
  bool good=(dvm_set_field)(vm,builder.l,"alignment","Landroid/text/Layout$Alignment;",ARG(3)) &&
            (dvm_set_field)(vm,builder.l,"spacingMult","F",ARG(4)) &&
            (dvm_set_field)(vm,builder.l,"spacingAdd","F",ARG(5)) &&
            (dvm_set_field)(vm,builder.l,"includePad","Z",ARG(6)) &&
            static_layout_build(vm,builder.l,self,out);
  dvm_unpin(vm,builder.l);
  if(!good) return false;
  RETV();
}

/* A BoringLayout always owns one complete LTR line. The supplied Metrics
 * determine its vertical extents; unlike StaticLayout, it never wraps. */
static bool boring_layout_init(struct dvm *vm,dvm_ref self,
    const union dvm_value *args,int nargs,union dvm_value *out)
{
  const bool make=builtin_is("make"),ctor=builtin_is("<init>");
  const bool modern=nargs==9;
  const int mi=modern ? 4 : 6,pi=mi+1,ei=mi+2;
  if (!ARG(mi).l) {dvm__throw(vm,"java/lang/NullPointerException","metrics");return false;}
  struct rt_text_units text={0};
  if (!text_read_units(vm,ARG(0).l,false,"java/lang/NullPointerException",&text)) return false;
  union dvm_value obtain[] = {ARG(0),{0},{.i=(int32_t)text.length},ARG(1),ARG(2)},builder={0};
  free(text.owned);
  if (!static_builder_obtain(vm,0,obtain,5,&builder)) return false;
  dvm_pin(vm,builder.l);
  dvm_ref result=make ? dvm_new_object(vm,dvm_find_class(vm,"android/text/BoringLayout")) : self;
  dvm_pin(vm,result);
  union dvm_value direction={0};
  dvm_get_static(vm,dvm_find_class(vm,"android/text/TextDirectionHeuristics"),"LTR","Landroid/text/TextDirectionHeuristic;",&direction);
  bool good=result && (dvm_set_field)(vm,builder.l,"alignment","Landroid/text/Layout$Alignment;",ARG(3)) &&
      (dvm_set_field)(vm,builder.l,"includePad","Z",ARG(pi)) &&
      (dvm_set_field)(vm,builder.l,"maxLines","I",(union dvm_value){.i=1});
  if (good && direction.l) (dvm_set_field)(vm,builder.l,"direction","Landroid/text/TextDirectionHeuristic;",direction);
  if (good && nargs>ei) {
    good=(dvm_set_field)(vm,builder.l,"ellipsize","Landroid/text/TextUtils$TruncateAt;",ARG(ei)) &&
        (dvm_set_field)(vm,builder.l,"ellipsizedWidth","I",ARG(ei+1));
  }
  if (good) good=static_layout_build(vm,builder.l,result,out);
  if (good) {
    struct textview_layout *layout=layout_data(vm,result);
    int top=rt_get_int(vm,ARG(mi).l,"top"),bottom=rt_get_int(vm,ARG(mi).l,"bottom");
    int ascent=rt_get_int(vm,ARG(mi).l,"ascent"),descent=rt_get_int(vm,ARG(mi).l,"descent");
    if (nargs==11 ? ARG(10).i : modern && ARG(8).i) {
      ascent=(int)fminf(ascent,floorf(layout->lines[0].run.ascent+.5f));
      descent=(int)fmaxf(descent,floorf(layout->lines[0].run.descent+.5f));
      top=top<ascent ? top : ascent;
      bottom=bottom>descent ? bottom : descent;
    }
    layout->height=(float)((int64_t)(ARG(pi).i ? bottom : descent)-(ARG(pi).i ? top : ascent));
    layout->top_padding=ARG(pi).i ? top-ascent : 0;
    layout->bottom_padding=ARG(pi).i ? bottom-descent : 0;
    layout->lines[0].top=0;
    layout->lines[0].bottom=layout->height;
    layout->lines[0].descent=(float)(ARG(pi).i ? bottom : descent);
    layout->lines[0].baseline=-(float)(ARG(pi).i ? top : ascent);
    layout->fallback_spacing=nargs==11 ? ARG(10).i : modern && ARG(8).i;
    if (!layout->lines[0].ellipsis_count) {
      layout->widest=(float)rt_get_int(vm,ARG(mi).l,"width");
      if (layout->scale!=0) layout->lines[0].run.width=layout->widest/layout->scale;
      layout->lines[0].visible_width=layout->lines[0].run.width;
    }
    float remaining=layout->width-layout->widest;
    int alignment=rt_get_int(vm,ARG(3).l,"ordinal");
    layout->lines[0].left=alignment==2 ? remaining*.5f : alignment==1 || alignment==4 ? remaining : 0;
    if (layout->lines[0].ellipsis_count) {
      size_t start=layout->lines[0].ellipsis_start,count=layout->lines[0].ellipsis_count;
      uint16_t *shown=malloc(layout->text.length*sizeof *shown);
      if (!shown) {dvm__throw(vm,"java/lang/OutOfMemoryError","BoringLayout ellipsis");good=false;}
      else {
        memcpy(shown,layout->text.data,layout->text.length*sizeof *shown);
        shown[start]=0x2026;
        for (size_t i=1;i<count;++i) shown[start+i]=0xfeff;
        dvm_ref text=text_from_utf16(vm,shown,layout->text.length);
        free(shown);
        good=text!=0;
        if (good) {
          (dvm_set_field)(vm,result,"displayText","Ljava/lang/CharSequence;",(union dvm_value){.l=text});
        }
      }
    }
  }
  dvm_unpin(vm,result);
  dvm_unpin(vm,builder.l);
  if (!good) return false;
  if (ctor) RETV();
  RETL(result);
}

/* BoringLayout accepts the sentinel line used by Layout's range helpers. */
static bool boring_layout_property(struct dvm *vm,dvm_ref self,
    const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  struct textview_layout *layout=layout_data(vm,self);
  if (!layout) return false;
  const char *name=builtin_name(vm);
  if (dvm_streq(name,"getLineStart")) RETI(ARG(0).i ? layout->source_end : 0);
  if (dvm_streq(name,"getLineTop")) RETI(ARG(0).i ? (int)layout->height : 0);
  if (dvm_streq(name,"getLineDescent")) RETI((int)layout->lines[0].descent);
  if (dvm_streq(name,"getParagraphDirection")) RETI(1);
  if (dvm_streq(name,"getLineWidth")) RETF(ARG(0).i ? 0 : layout->widest);
  if (dvm_streq(name,"getLineMax")) RETF(layout->widest);
  if (dvm_streq(name,"getEllipsizedWidth")) RETI(layout->ellipsized_width);
  if (dvm_streq(name,"getEllipsisCount")) RETI(layout->lines[0].ellipsis_count);
  if (dvm_streq(name,"getEllipsisStart")) RETI(layout->lines[0].ellipsis_start);
  if (dvm_streq(name,"isFallbackLineSpacingEnabled")) RETI(layout->fallback_spacing);
  if (dvm_streq(name,"getSpacingMultiplier")) RETF(1);
  if (dvm_streq(name,"getSpacingAdd")) RETF(0);
  RETI(0);
}

static const struct rt_method rt_static_layout[]= {
  M("<init>","(Ljava/lang/CharSequence;Landroid/text/TextPaint;ILandroid/text/Layout$Alignment;FFZ)V",static_layout_init),
  M_END
};
#define SL_SET(n,s) M(n,s "Landroid/text/StaticLayout$Builder;",static_builder_set)
static const struct rt_method rt_static_builder[]= {
  SM("obtain","(Ljava/lang/CharSequence;IILandroid/text/TextPaint;I)Landroid/text/StaticLayout$Builder;",static_builder_obtain),
  SL_SET("setTextDirection","(Landroid/text/TextDirectionHeuristic;)"),SL_SET("setAlignment","(Landroid/text/Layout$Alignment;)"),
  SL_SET("setMaxLines","(I)"),SL_SET("setEllipsize","(Landroid/text/TextUtils$TruncateAt;)"),
  SL_SET("setEllipsizedWidth","(I)"),SL_SET("setLineSpacing","(FF)"),SL_SET("setIncludePad","(Z)"),
  SL_SET("setBreakStrategy","(I)"),SL_SET("setHyphenationFrequency","(I)"),SL_SET("setIndents","([I[I)"),
  SL_SET("setJustificationMode","(I)"),SL_SET("setUseLineSpacingFromFallbacks","(Z)"),
  SL_SET("setWidth","(I)"),SL_SET("setPaint","(Landroid/text/TextPaint;)"),
  SL_SET("setLineBreakConfig","(" LINE_BREAK_CONFIG ")"),
  M("build","()Landroid/text/StaticLayout;",static_builder_build),M_END
};
#undef SL_SET
