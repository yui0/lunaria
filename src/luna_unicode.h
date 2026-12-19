/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Portable Unicode operations; data license: LICENSE.unicode.
 */
#ifndef LUNARIA_UNICODE_H
#define LUNARIA_UNICODE_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Bounded byte span, including embedded NULs. No alignment required. */
static inline size_t luna_ascii_prefix(const uint8_t *src, size_t len)
{
    size_t i = 0;
    while (len - i >= sizeof(uint64_t)) {
        uint64_t word;
        memcpy(&word, src + i, sizeof word);
        if (word & UINT64_C(0x8080808080808080)) break;
        i += sizeof word;
    }
    while (i < len && src[i] < 128) ++i;
    return i;
}

/* Forms match java.text.Normalizer.Form ordinals: NFD, NFC, NFKD, NFKC. */
char *luna_unicode_normalize(const char *utf8, int form);
char *luna_idn_convert(const char *utf8, unsigned flags, bool to_ascii);
int32_t luna_uc_compose(int32_t first, int32_t second);
int luna_uc_type(int32_t cp);
/* Java Character directionality constants; -1 for undefined code points. */
int luna_uc_directionality(int32_t cp);
int32_t luna_uc_numeric_value(int32_t cp);
int32_t luna_uc_upper(int32_t cp);
int32_t luna_uc_lower(int32_t cp);
int32_t luna_uc_title(int32_t cp);
/* Full lowercase mapping for a BCP 47 locale. The caller frees the result. */
uint16_t *luna_uc_lower_utf16(const uint16_t *text, size_t length, const char *locale, size_t *size);
/* Canonical BCP 47 spelling of a language tag. The caller frees the result.
 * On invalid input, error is the byte index. SIZE_MAX indicates allocation failure. */
char *luna_uc_language_tag(const char *tag, size_t *error);
enum { LUNA_UC_ALPHABETIC, LUNA_UC_IDEOGRAPHIC, LUNA_UC_LOWERCASE, LUNA_UC_UPPERCASE, LUNA_UC_ALNUM };
bool luna_uc_property(int32_t cp, int property);
bool luna_uc_space(int32_t cp);
bool luna_uc_whitespace(int32_t cp);
bool luna_uc_spacechar(int32_t cp);
bool luna_uc_blank(int32_t cp);
bool luna_uc_digit(int32_t cp);
bool luna_uc_alpha(int32_t cp);
bool luna_uc_alnum(int32_t cp);
bool luna_uc_defined(int32_t cp);
bool luna_uc_uppercase(int32_t cp);
bool luna_uc_lowercase(int32_t cp);
bool luna_uc_control(int32_t cp);
bool luna_uc_graph(int32_t cp);
bool luna_uc_print(int32_t cp);
bool luna_uc_punct(int32_t cp);
bool luna_uc_xdigit(int32_t cp);
/* UTF-16 boundaries: 1=line opportunity, 2=grapheme, 4=mandatory line break. */
bool luna_uc_breaks_utf16(const uint16_t *text, size_t length, unsigned char *breaks);
/* Grapheme_Cluster_Break property value of a code point, as the names
 * UnicodeSet spells it ("Other", "CR", "LF", "Control", "Extend", "ZWJ",
 * "Regional_Indicator", "Prepend", "SpacingMark", "L", "V", "T", "LV", "LVT"). */
const char *luna_uc_grapheme_break(int32_t cp);
/* The code point range of a Unicode block, name matched without case, spaces,
 * '_' and '-'.  False when there is no such block. */
bool luna_uc_block(const char *name, int32_t *first, int32_t *last);
#ifdef __cplusplus
}
#endif
#endif
