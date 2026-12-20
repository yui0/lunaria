#!/usr/bin/env python3
"""Generate committed C data from Unicode 15.0 UCD.zip and Python's RFC3454 tables.
Usage: python3 scripts/generate-unicode-tables.py /path/to/UCD.zip
No Unicode library is required when building or running Lunaria.
"""
import sys, zipfile, stringprep
from fractions import Fraction
from pathlib import Path
z=zipfile.ZipFile(sys.argv[1])
N=0x110000
cats=('Cn','Lu','Ll','Lt','Lm','Lo','Mn','Me','Mc','Nd','Nl','No','Zs','Zl','Zp','Cc','Cf','Co','Cs','Pd','Ps','Pe','Pc','Po','Sm','Sc','Sk','So','Pi','Pf')
category=bytearray(N); flags=bytearray(N); combining=bytearray(N)
cases={}; title_cases={}; decomps={}
def lines(name):
 for l in z.read(name).decode().splitlines():
  l=l.split('#')[0].strip()
  if l: yield [s.strip() for s in l.split(';')]
def points(s):
 r=s.split('..'); return range(int(r[0],16),int(r[-1],16)+1)
first=None
for row in lines('UnicodeData.txt'):
 cp=int(row[0],16); cat=cats.index(row[2]); ccc=int(row[3])
 if row[1].endswith(', First>'): first=cp; continue
 if row[1].endswith(', Last>'):
  for c in range(first,cp+1): category[c]=cat; combining[c]=ccc
  first=None; continue
 category[cp]=cat; combining[cp]=ccc
 upper=int(row[12],16) if row[12] else cp
 lower=int(row[13],16) if row[13] else cp
 title=int(row[14],16) if row[14] else cp
 if (upper,lower)!=(cp,cp): cases[cp]=(upper,lower)
 if title!=upper: title_cases[cp]=title
 if row[5]:
  seq=row[5].split(); compat=seq[0].startswith('<')
  if compat: seq=seq[1:]
  decomps[cp]=(compat,[int(s,16) for s in seq])
properties=('Alphabetic','Ideographic','Lowercase','Uppercase','Case_Ignorable')
for name in ('DerivedCoreProperties.txt','PropList.txt'):
 for row in lines(name):
  if row[1] in properties:
   bit=properties.index(row[1])
   for cp in points(row[0]): flags[cp]|=1<<bit
exclude=set()
for row in lines('DerivedNormalizationProps.txt'):
 if row[1]=='Full_Composition_Exclusion': exclude.update(points(row[0]))
compose=sorted((seq[0],seq[1],cp) for cp,(compat,seq) in decomps.items() if not compat and len(seq)==2 and cp not in exclude)
def ranges(values):
 result=[]; start=0; last=values(0)
 for cp in range(1,N):
  value=values(cp)
  if value!=last:
   if any(last):result.append((start,cp-1,*last))
   start=cp;last=value
 if any(last):result.append((start,N-1,*last))
 return result
out=['/* Generated from Unicode 15.0.0 UCD. License: LICENSE.unicode. */',
 'static const struct uc_range { uint32_t first,last; uint8_t category,flags,ccc; } uc_ranges[]={']
out+=['{%#x,%#x,%d,%d,%d},'%r for r in ranges(lambda cp:(category[cp],flags[cp],combining[cp]))];out+=['};','static const struct uc_range uc_ascii[128]={']
out+=['{%#x,%#x,%d,%d,%d},'%(cp,cp,category[cp],flags[cp],combining[cp]) for cp in range(128)];out+=['};']
out+=['static const struct uc_case { uint32_t cp,upper,lower; } uc_cases[]={']
out+=['{%#x,%#x,%#x},'%(cp,*v) for cp,v in sorted(cases.items())];out+=['};']
out+=['static const struct uc_title_case { uint32_t cp,title; } uc_title_cases[]={']
out+=['{%#x,%#x},'%(cp,v) for cp,v in sorted(title_cases.items())];out+=['};']
pool=[];rows=[]
for cp,(compat,seq) in sorted(decomps.items()):
 rows.append((cp,len(pool),len(seq),int(compat)));pool+=seq
assert len(pool) <= 65536
out+=['static const uint32_t uc_decomp_data[]={'+','.join(hex(c) for c in pool)+'};',
 'static const struct uc_decomp { uint32_t cp; uint16_t offset; uint8_t length,compat; } uc_decomps[]={']
out+=['{%#x,%d,%d,%d},'%r for r in rows];out+=['};',
 'static const struct uc_pair { uint32_t first,second,composed; } uc_pairs[]={']
out+=['{%#x,%#x,%#x},'%r for r in compose];out+=['};']
# Normalization masks in Java form order (NFD, NFC, NFKD, NFKC).
# A nonstarter or a second operand must stay with the preceding sequence.
slow={cp:15 for cp,c in enumerate(combining) if c}
recomposed={cp for _,_,cp in compose}
# A canonical pair can still contain a compatibility mapping (e.g. U+0385).
def has_compat(cp):
 if cp not in decomps: return False
 compat,seq=decomps[cp]
 return compat or any(has_compat(c) for c in seq)
for cp,(compat,_) in decomps.items():
 mask=12 if compat else 5 if cp in recomposed else 15
 if cp in recomposed and has_compat(cp): mask|=8
 slow[cp]=slow.get(cp,0)|mask
for _,second,_ in compose: slow[second]=15
for cp in range(0x1161,0x1176): slow[cp]=15
for cp in range(0x11a8,0x11c3): slow[cp]=15
for cp in range(0xac00,0xd7a4): slow[cp]=5
# Deduplicate pages of 64 scalars, including the all-zero default page.
masks={}; pages=[]
for base in range(0,max(slow)+1,64):
 page=tuple(sum(1<<i for i in range(64) if slow.get(base+i,0) & (1<<form)) for form in range(4))
 pages.append(masks.setdefault(page,len(masks)))
assert len(masks)<=256
out+=['static const uint8_t uc_norm_pages[]={']
out+=[','.join(map(str,pages[i:i+32]))+',' for i in range(0,len(pages),32)]
out+=['};','static const uint64_t uc_norm_masks[][4]={']
out+=['{'+','.join(hex(m)+'ULL' for m in page)+'},' for page in masks]
out+=['};']
# RFC 3491 uses the Unicode 3.2 tables in Python's standard library.
prep=bytearray(N);mapping={}
for cp in range(N):
 c=chr(cp)
 prep[cp]=(int(stringprep.in_table_a1(c)) | (int(any(f(c) for f in (
  stringprep.in_table_c12,stringprep.in_table_c22,stringprep.in_table_c3,
  stringprep.in_table_c4,stringprep.in_table_c5,stringprep.in_table_c6,
  stringprep.in_table_c7,stringprep.in_table_c8,stringprep.in_table_c9)))<<1)
  | (int(stringprep.in_table_d1(c))<<2) | (int(stringprep.in_table_d2(c))<<3))
 if stringprep.in_table_b1(c): mapping[cp]=[]
 elif not prep[cp]&1:
  m=stringprep.map_table_b2(c)
  if m!=c:mapping[cp]=[ord(x) for x in m]
out+=['static const struct prep_range { uint32_t first,last; uint8_t flags; } prep_ranges[]={']
out+=['{%#x,%#x,%d},'%r for r in ranges(lambda cp:(prep[cp],))];out+=['};']
pool=[];rows=[]
for cp,seq in sorted(mapping.items()):rows.append((cp,len(pool),len(seq)));pool+=seq
assert len(pool) <= 65536
out+=['static const uint32_t prep_data[]={'+','.join(hex(c) for c in pool)+'};',
 'static const struct prep_map { uint32_t cp; uint16_t offset; uint8_t length; } prep_maps[]={']
out+=['{%#x,%d,%d},'%r for r in rows];out+=['};']
Path(__file__).resolve().parents[1].joinpath('src/unicode/character_data.h').write_text('\n'.join(out)+'\n')

# Java numeric values include Unihan-derived values as well as UnicodeData.
numeric={}
for row in lines('extracted/DerivedNumericValues.txt'):
 value=Fraction(row[3])
 result=int(value) if value.denominator==1 and 0<=value<=0x7fffffff else -2
 for cp in points(row[0]): numeric[cp]=result
out=['/* Generated from Unicode 15.0.0 UCD. License: LICENSE.unicode. */',
 'static const struct uc_numeric { uint32_t cp; int32_t value; } uc_numeric_values[]={']
out+=['{%#x,%d},'%(cp,value) for cp,value in sorted(numeric.items())]
out+=['};']
Path(__file__).resolve().parents[1].joinpath('src/unicode/numeric_data.h').write_text('\n'.join(out)+'\n')

# UAX #14/#29 boundary properties and official conformance fixtures.
root = Path(__file__).resolve().parents[1]
archive = z
count = 0x110000
lb_names = 'XX AI AL B2 BA BB BK CB CJ CL CM CP CR EB EM EX GL H2 H3 HL HY ID IN IS JL JT JV LF NL NS NU OP PO PR QU RI SA SG SP SY WJ ZW ZWJ'.split()
gb_names = 'Other CR LF Control Extend ZWJ Regional_Indicator Prepend SpacingMark L V T LV LVT'.split()
lb = bytearray(count)
gb = bytearray(count)
flags = bytearray(count)

def rows(name):
    for line in archive.read(name).decode().splitlines():
        line = line.split('#')[0].strip()
        if line:
            code, value = map(str.strip, line.split(';')[:2])
            ends = code.split('..')
            yield int(ends[0], 16), int(ends[-1], 16), value

for first, last, value in rows('LineBreak.txt'):
    lb[first:last + 1] = bytes([lb_names.index(value)]) * (last + 1 - first)
for first, last, value in rows('auxiliary/GraphemeBreakProperty.txt'):
    gb[first:last + 1] = bytes([gb_names.index(value)]) * (last + 1 - first)
for name, accepted, bit in [('emoji/emoji-data.txt', ['Extended_Pictographic'], 1),
                            ('EastAsianWidth.txt', ['F', 'W', 'H'], 2)]:
    for first, last, value in rows(name):
        if value in accepted:
            for cp in range(first, last + 1):
                flags[cp] |= bit
out = ['/* Generated from Unicode 15.0.0 UCD. License: LICENSE.unicode. */',
       'enum uc_lb { ' + ', '.join('LB_' + x for x in lb_names) + ' };',
       'enum uc_gb { ' + ', '.join('GB_' + x for x in gb_names) + ' };',
       'static const struct uc_break_range { uint32_t first, last; uint8_t lb, gb, flags; } uc_break_ranges[] = {']
start = 0
previous = (lb[0], gb[0], flags[0])
for cp in range(1, count + 1):
    current = (lb[cp], gb[cp], flags[cp]) if cp < count else None
    if current != previous:
        out.append('{0x%x,0x%x,%d,%d,%d},' % (start, cp - 1, *previous))
        start, previous = cp, current
out.append('};')
out.append('static const struct uc_break_range uc_break_ascii[] = {')
for cp in range(128):
    out.append('{0x%x,0x%x,%d,%d,%d},' % (cp, cp, lb[cp], gb[cp], flags[cp]))
out.append('};')
(root / 'src/unicode/break_data.h').write_text('\n'.join(out) + '\n')
fixtures = root / 'test/unicode-breaks'
fixtures.mkdir(exist_ok=True)
for name in ['GraphemeBreakTest.txt', 'LineBreakTest.txt']:
    (fixtures / name).write_bytes(archive.read('auxiliary/' + name))
