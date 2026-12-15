#!/usr/bin/env python3
"""Generate Gregorian DateFormatSymbols data from ICU using its C API.
Usage: gen-date-symbols.py src/dvm/date_symbols_data.h
ICU is needed only when regenerating the checked-in data, not at runtime.
"""
import ctypes as c
import ctypes.util
import json
import re
import sys

if len(sys.argv) != 2:
    raise SystemExit(f"Usage: {sys.argv[0]} OUTPUT")

name = ctypes.util.find_library('icui18n') or ctypes.util.find_library('icucore')
if not name:
    raise SystemExit('ICU i18n library not found')
lib = c.CDLL(name)
match = re.search(r'(?:\.so\.|\.)(\d+)(?:\.dylib)?$', name)
suffix = '_' + match.group(1) if match else ''
def fn(name, restype, args):
    try:
        f = getattr(lib, name)
    except AttributeError:
        f = getattr(lib, name + suffix)
    f.restype, f.argtypes = restype, args
    return f
errptr = c.POINTER(c.c_int)
open_date = fn('udat_open', c.c_void_p, [c.c_int,c.c_int,c.c_char_p,c.c_void_p,c.c_int,c.c_void_p,c.c_int,errptr])
close_date = fn('udat_close', None, [c.c_void_p])
get = fn('udat_getSymbols', c.c_int, [c.c_void_p,c.c_int,c.c_int,c.POINTER(c.c_uint16),c.c_int,errptr])
count = fn('uloc_countAvailable', c.c_int, [])
available = fn('uloc_getAvailable', c.c_char_p, [c.c_int])
open_resource = fn('ures_open', c.c_void_p, [c.c_char_p, c.c_char_p, errptr])
get_resource = fn('ures_getByKey', c.c_void_p, [c.c_void_p, c.c_char_p, c.c_void_p, errptr])
int_vector = fn('ures_getIntVector', errptr, [c.c_void_p, errptr, errptr])
close_resource = fn('ures_close', None, [c.c_void_p])
capitalization_fields = (
    b'month-format-except-narrow', b'month-standalone-except-narrow',
    b'day-format-except-narrow', b'day-standalone-except-narrow',
    b'era-abbr', b'era-name',
)

def capitalization(locale):
    error = c.c_int(0)
    bundle = open_resource(None, locale.encode(), c.byref(error))
    error.value = 0
    transforms = get_resource(bundle, b'contextTransforms', None, c.byref(error))
    flags = 0
    if transforms:
        for field, name in enumerate(capitalization_fields):
            error.value = 0
            entry = get_resource(transforms, name, None, c.byref(error))
            if entry:
                length = c.c_int()
                values = int_vector(entry, c.byref(length), c.byref(error))
                if length.value == 2 and error.value <= 0:
                    for context in range(2):
                        flags |= bool(values[context]) << (2 * field + context)
                close_resource(entry)
        close_resource(transforms)
    close_resource(bundle)
    return flags

locales = sorted({'root'} | {available(i).decode() for i in range(count())})
def symbols(fmt, kind, size):
    values = []
    for i in range(size):
        # Java's Gregorian month arrays reserve index 12 for UNDECIMBER.
        if kind in (1, 2) and i == 12:
            values.append('')
            continue
        error = c.c_int(0)
        buf = (c.c_uint16 * 512)()
        n = get(fmt, kind, i, buf, len(buf), c.byref(error))
        if error.value > 0 or n >= len(buf):
            raise RuntimeError((kind, i, error.value, n))
        values.append(bytes(buf)[:2*n].decode('utf-16-le' if sys.byteorder == 'little' else 'utf-16-be'))
    return values


rows, index, lookup = [], {}, {}
standalone_months = {}
weekday_rows, weekday_index, weekday_lookup = [], {}, {}
for locale in locales:
    error = c.c_int(0)
    fmt = open_date(2,2,(locale+'@calendar=gregorian').encode(),None,0,None,0,c.byref(error))
    if not fmt or error.value > 0:
        raise RuntimeError((locale, error.value))
    try:
        row = tuple(value for kind, size in enumerate([2, 13, 13, 8, 8, 2])
                    for value in symbols(fmt, kind, size))
        standalone_months[locale] = tuple(symbols(fmt, 10, 12))
        # UDAT weekday types in java.time.format.TextStyle ordinal order.
        widths = [tuple(symbols(fmt, kind, 8)[1:]) for kind in (3, 13, 4, 14, 9, 15)]
        for names in widths:
            if names not in weekday_index:
                weekday_index[names] = len(weekday_rows)
                weekday_rows.append(names)
        weekday_lookup[locale] = [weekday_index[names] for names in widths]
    finally:
        close_date(fmt)
    if row not in index:
        index[row] = len(rows)
        rows.append(row)
    lookup[locale] = index[row]
# Standard Java DateFormat date styles: FULL, LONG, MEDIUM, SHORT.
pattern = fn('udat_toPattern',c.c_int,[c.c_void_p,c.c_int,c.POINTER(c.c_uint16),c.c_int,errptr])
number_open = fn('unum_open',c.c_void_p,[c.c_int,c.c_void_p,c.c_int,c.c_char_p,c.c_void_p,errptr])
number_symbol = fn('unum_getSymbol',c.c_int,[c.c_void_p,c.c_int,c.POINTER(c.c_uint16),c.c_int,errptr])
number_close = fn('unum_close',None,[c.c_void_p])
patterns,pattern_index,pattern_lookup=[],{},{}
for locale in locales:
    values=[]
    for style in range(4):
        error=c.c_int(0)
        fmt=open_date(-1,style,(locale+'@calendar=gregorian').encode(),None,0,None,0,c.byref(error))
        if not fmt or error.value>0: raise RuntimeError((locale,style,error.value))
        try:
            buf=(c.c_uint16*512)()
            n=pattern(fmt,0,buf,len(buf),c.byref(error))
            if error.value>0 or n>=len(buf): raise RuntimeError((locale,style,error.value,n))
            values.append(bytes(buf)[:2*n].decode('utf-16-le' if sys.byteorder=='little' else 'utf-16-be'))
        finally: close_date(fmt)
    error=c.c_int(0)
    number=number_open(1,None,0,locale.encode(),None,c.byref(error))
    if not number or error.value>0: raise RuntimeError((locale,error.value))
    try:
        buf=(c.c_uint16*8)()
        n=number_symbol(number,4,buf,len(buf),c.byref(error))
        if error.value>0 or n>=len(buf): raise RuntimeError((locale,error.value,n))
        zero=bytes(buf)[:2*n].decode('utf-16-le' if sys.byteorder=='little' else 'utf-16-be')
        if len(zero)!=1: raise RuntimeError((locale,zero))
        values.append(ord(zero))
    finally: number_close(number)
    row=tuple(values)
    if row not in pattern_index:
        pattern_index[row]=len(patterns);patterns.append(row)
    pattern_lookup[locale] = pattern_index[row]


def write_data(out, rows, lookup, patterns, pattern_lookup, standalone_months):
    def quote(text):
        return json.dumps(text, ensure_ascii=False)

    # Nonnegative references reuse the 12 full month names in a symbol row.
    # Negative references encode -row-1 in the table of standalone-only rows.
    formatted_index = {row[2:14]: i for i, row in enumerate(rows)}
    standalone_rows, standalone_index, standalone_lookup = [], {}, {}
    for locale, months in sorted(standalone_months.items()):
        if months in formatted_index:
            standalone_lookup[locale] = formatted_index[months]
        else:
            if months not in standalone_index:
                standalone_index[months] = len(standalone_rows)
                standalone_rows.append(months)
            standalone_lookup[locale] = -1 - standalone_index[months]

    out.write('/* Generated by scripts/gen-date-symbols.py from ICU/CLDR. Gregorian symbols. */\n#pragma once\n')
    out.write('static const char *const date_symbol_rows[][46] = {\n')
    for row in rows:
        out.write(' {' + ','.join(map(quote, row)) + '},\n')
    out.write('};\n')
    out.write('static const struct { const char *styles[4]; unsigned zero; } date_pattern_rows[] = {\n')
    for row in patterns:
        out.write(' {{' + ','.join(map(quote, row[:4])) + '},' + str(row[4]) + '},\n')
    out.write('};\n')
    out.write('static const struct date_symbol_locale {\n'
              '  const char *locale;\n'
              '  unsigned short symbols, patterns;\n'
              '} date_symbol_locales[] = {\n')
    for locale in sorted(lookup):
        out.write(f' {{{quote(locale)},{lookup[locale]},{pattern_lookup[locale]}}},\n')
    out.write('};\n')
    out.write('static const char *const date_standalone_month_rows[][12] = {\n')
    for row in standalone_rows:
        out.write(' {' + ','.join(map(quote, row)) + '},\n')
    out.write('};\n')
    out.write('/* A negative row selects standalone months at -row-1. Other rows reuse date_symbol_rows. */\n')
    out.write('static const struct { const char *locale; short row; } date_standalone_month_locales[] = {\n')
    for locale, row in standalone_lookup.items():
        out.write(f' {{{quote(locale)},{row}}},\n')
    out.write('};\n')
    out.write('static const char *const date_weekday_rows[][7] = {\n')
    for row in weekday_rows:
        out.write(' {' + ','.join(map(quote, row)) + '},\n')
    out.write('};\n')
    out.write('static const struct { const char *locale; unsigned short widths[6], caps; } date_weekday_locales[] = {\n')
    for locale, widths in weekday_lookup.items():
        out.write(f' {{{quote(locale)},{{{",".join(map(str, widths))}}},{capitalization(locale)}}},\n')
    out.write('};\n')
    return len(standalone_rows)


with open(sys.argv[1], 'w', encoding='utf-8') as out:
    standalone_count = write_data(out, rows, lookup, patterns, pattern_lookup, standalone_months)
print(f'{len(locales)} locales, {len(rows)} symbol sets, {len(patterns)} pattern sets, '
      f'{standalone_count} standalone-only month sets')
