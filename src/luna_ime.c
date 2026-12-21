/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * See luna_boot.h for what this is and why it exists.
 */

#define LUNA_UI_NO_PLATFORM
#include "luna-ui.h"

#include "luna_boot.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Android InputType bits this layer acts on.  Named rather than spelled out at
 * the use site: 0x80 is only "password" if you already know that. */
#define IME_TYPE_CLASS_MASK                  0x0000000f
#define IME_TYPE_CLASS_NUMBER                0x00000002
#define IME_TYPE_CLASS_PHONE                 0x00000003
#define IME_TYPE_MASK_VARIATION              0x00000ff0
#define IME_TYPE_TEXT_VARIATION_PASSWORD     0x00000080
#define IME_TYPE_TEXT_VARIATION_WEB_PASSWORD 0x000000e0
#define IME_TYPE_NUMBER_VARIATION_PASSWORD   0x00000010
#define IME_TYPE_CLASS_DATETIME              0x00000004
#define IME_TYPE_NUMBER_FLAG_SIGNED          0x00001000
#define IME_TYPE_NUMBER_FLAG_DECIMAL         0x00002000

#define IME_FIELD_ID "luna-ime-field"
#define IME_TEXT_MAX 512   /* luna-ui's own LunaElement::text is this size */

/* Shared between the dvm looper (show/hide/pump) and the presenting thread
 * (frame). Only visibility queries run outside g_lock. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
enum { IME_HIDDEN, IME_PANEL, IME_DIRECT };
static atomic_int g_mode;
static unsigned g_session;
static int  g_input_type;
static bool g_multiline;
static char g_text[IME_TEXT_MAX];   /* authoritative contents */
static int  g_events;               /* LUNA_IME_EV_*, drained by pump() */

/* Raw host events.  The host's event thread must not touch luna-ui: the
 * presenting thread is inside it. */
enum { IME_Q_CHAR = 1, IME_Q_KEY = 2 };
struct ime_queued {
  int kind;
  union { int key; uint32_t codepoint; };
  int scancode, action, mods;
};
static struct ime_queued g_queue[128];
static int g_queue_count;

/* Presenting thread only. */
static int g_field_idx = -1;

/* ------------------------------------------------------------------------ *
 * Geometry
 * ------------------------------------------------------------------------ */

/* The panel's height, and therefore the band.  These are one number on
 * purpose: what the guest is told about its window has to be what is actually
 * covering it, so the CSS below fixes the height rather than letting the
 * content decide it.  240px is about a phone IME's share of a 16:9 screen and
 * is comfortably over the 200px UE4's GameActivity uses as its "is a keyboard
 * up" threshold — below that an app would be right to conclude nothing came
 * up. */
#define IME_BAND_H 240

/* Direct entry: the field being edited is an Android view that is on screen, so the host
 * keyboard types straight into it, as a hardware keyboard does on a device: no panel is
 * drawn and no band is reserved.  The text reaches the EditText as it is typed (Enter is the
 * editor action, Shift+Enter a new line).  A field with nothing to see on screen -- a game
 * that draws its own text box and keeps a hidden EditText for the keyboard -- has no place
 * to type into, so the panel is the keyboard.  The caller decides per field. */
int luna_ime_band_height(int surface_h)
{
  if (atomic_load(&g_mode) != IME_PANEL) return 0;
  return (surface_h > 0 && surface_h < IME_BAND_H) ? surface_h : IME_BAND_H;
}

/* ------------------------------------------------------------------------ *
 * The panel
 * ------------------------------------------------------------------------ */

static bool ime_is_password(int input_type)
{
  int variation = input_type & IME_TYPE_MASK_VARIATION;
  int cls = input_type & IME_TYPE_CLASS_MASK;
  if (variation == IME_TYPE_TEXT_VARIATION_PASSWORD ||
      variation == IME_TYPE_TEXT_VARIATION_WEB_PASSWORD)
    return true;
  return cls == IME_TYPE_CLASS_NUMBER &&
         variation == IME_TYPE_NUMBER_VARIATION_PASSWORD;
}

static const char *ime_kind_label(int input_type, bool multiline)
{
  int cls = input_type & IME_TYPE_CLASS_MASK;
  if (ime_is_password(input_type)) return "password";
  if (cls == IME_TYPE_CLASS_NUMBER) return "number";
  if (cls == IME_TYPE_CLASS_PHONE)  return "phone";
  return multiline ? "text, multi-line" : "text";
}

/* HTML-escapes into `out`; returns `out`. */
static char *ime_escape(const char *s, char *out, size_t cap)
{
  size_t o = 0;
  for (size_t i = 0; s && s[i] && o + 8 < cap; ++i) {
    const char *rep = NULL;
    switch (s[i]) {
    case '<':
      rep = "&lt;";
      break;
    case '>':
      rep = "&gt;";
      break;
    case '&':
      rep = "&amp;";
      break;
    case '"':
      rep = "&quot;";
      break;
    default:
      break;
    }
    if (rep) {
      size_t n = strlen(rep);
      memcpy(out + o, rep, n);
      o += n;
    }
    else out[o++] = s[i];
  }
  out[o] = '\0';
  return out;
}

/* Publishes changes to the input panel or its visibility. The text
 * itself lives in the <input> from then on, so typing does not reparse the
 * document — which would restart every animation on it and drop the focus the
 * field needs to keep. */
static void ime_publish(bool up, int input_type, bool multiline, bool direct,
                        const char *initial)
{
  if (!up) {
    luna_overlay_set_ime(NULL, NULL);
    return;
  }

  char value[IME_TEXT_MAX * 6 + 1];
  char html[IME_TEXT_MAX * 6 + 1024];
  ime_escape(initial, value, sizeof value);

  snprintf(html, sizeof html,
           "<div id=\"luna-ime\"><div class=\"luna-ime-inner\">"
           "<div class=\"luna-ime-head\">Lunaria input method — %s</div>"
           "<%s id=\"" IME_FIELD_ID "\" class=\"luna-ime-field\"%s value=\"%s\"></%s>"
           "<div class=\"luna-ime-row\">"
           "<span id=\"luna-ime-ok\" class=\"luna-ime-btn luna-ime-ok\">OK (Enter)</span>"
           "<span id=\"luna-ime-cancel\" class=\"luna-ime-btn\">Cancel (Esc)</span>"
           "<span class=\"luna-ime-hint\">type on the host keyboard — "
           "Ctrl+C / Ctrl+V share the desktop clipboard</span>"
           "</div></div></div>",
           ime_kind_label(input_type, multiline),
           multiline ? "textarea" : "input",
           ime_is_password(input_type) ? " type=\"password\"" : "",
           value,
           multiline ? "textarea" : "input");

  /* Anchored to the bottom of the surface, the same edge the band reported by
   * luna_ime_band_height() is measured from, and exactly that tall.
   *
   * The transparent body is not decoration: luna-ui gives every document a
   * full-surface backdrop element, and an opaque one there covers the frame
   * the guest has just drawn — the whole game, behind a keyboard that is only
   * supposed to take a third of the screen. */
  static const char css_direct[] =
    /* The field still exists, off-screen, because it is what edits the text. */
    "body{margin:0;background:transparent;}"
    "#luna-ime{position:absolute;left:-4000px;top:0;width:600px;height:80px;opacity:0;}"
    ".luna-ime-field{display:block;width:100%;height:52px;font-size:26px;}"
    ".luna-ime-head,.luna-ime-row{display:none;}";
  static const char css[] =
    "body{margin:0;background:transparent;}"
    /* Exactly the band, with nothing on the box itself that could change
       its height; the padding lives on the wrapper inside it. */
    "#luna-ime{position:absolute;left:0;right:0;bottom:0;height:240px;"
    "background:rgba(10,14,22,0.95);border-top:2px solid #3d6ea8;"
    "color:#e8eefc;}"
    ".luna-ime-inner{padding:16px 24px;}"
    ".luna-ime-head{font-size:14px;color:#7f96c0;padding-bottom:10px;}"
    ".luna-ime-field{display:block;width:100%;height:52px;"
    "background:#141c2c;border:1px solid #33456a;border-radius:8px;"
    "padding:8px 14px;font-size:26px;color:#ffffff;}"
    ".luna-ime-row{display:flex;align-items:center;padding-top:18px;}"
    ".luna-ime-btn{padding:9px 20px;margin-right:12px;border-radius:8px;"
    "background:#243350;color:#cfe0ff;font-size:16px;}"
    ".luna-ime-ok{background:#2d5c96;color:#ffffff;}"
    ".luna-ime-hint{color:#6b7fa6;font-size:14px;}";

  luna_overlay_set_ime(html, direct ? css_direct : css);
}

/* ------------------------------------------------------------------------ *
 * dvm main-looper side
 * ------------------------------------------------------------------------ */

void luna_ime_show(const char *initial, int input_type, bool multiline, bool direct)
{
  pthread_mutex_lock(&g_lock);
  g_input_type = input_type;
  g_multiline = multiline;
  snprintf(g_text, sizeof g_text, "%s", initial ? initial : "");
  g_events = 0;
  ++g_session;
  g_queue_count = 0;
  char text[IME_TEXT_MAX];
  strcpy(text, g_text);
  atomic_store(&g_mode, direct ? IME_DIRECT : IME_PANEL);
  pthread_mutex_unlock(&g_lock);

  fprintf(stderr, "[ime] up: inputType=0x%x%s%s\n",
          input_type, multiline ? ", multi-line" : "", direct ? ", direct" : "");
  ime_publish(true, input_type, multiline, direct, text);
}

void luna_ime_set_direct(bool direct)
{
  pthread_mutex_lock(&g_lock);
  int mode = direct ? IME_DIRECT : IME_PANEL;
  if (!g_mode || g_mode == mode) {
    pthread_mutex_unlock(&g_lock);
    return;
  }
  atomic_store(&g_mode, mode);
  const int input_type = g_input_type;
  const bool multiline = g_multiline;
  char text[IME_TEXT_MAX];
  strcpy(text, g_text);
  pthread_mutex_unlock(&g_lock);
  ime_publish(true, input_type, multiline, direct, text);
}

void luna_ime_hide(void)
{
  pthread_mutex_lock(&g_lock);
  bool was = g_mode != IME_HIDDEN;
  atomic_store(&g_mode, IME_HIDDEN);
  pthread_mutex_unlock(&g_lock);
  if (!was) return;
  fprintf(stderr, "[ime] down\n");
  ime_publish(false, 0, false, false, NULL);
}

bool luna_ime_active(void)
{
  return atomic_load(&g_mode) != IME_HIDDEN;
}

int luna_ime_pump(char *text_out, size_t cap)
{
  pthread_mutex_lock(&g_lock);
  int events = g_events;
  g_events = 0;
  if (text_out && cap) snprintf(text_out, cap, "%s", g_text);
  pthread_mutex_unlock(&g_lock);
  return events;
}

/* ------------------------------------------------------------------------ *
 * Host event thread
 * ------------------------------------------------------------------------ */

static void ime_enqueue(const struct ime_queued *ev)
{
  if (!luna_ime_active()) return;
  pthread_mutex_lock(&g_lock);
  bool queued = g_mode && g_queue_count < (int)(sizeof g_queue / sizeof g_queue[0]);
  if (queued) g_queue[g_queue_count++] = *ev;
  pthread_mutex_unlock(&g_lock);
  if (!queued) return;
  /* Drawn by the compositor as soon as it arrives, not on the game's next
   * frame. */
  luna_overlay_wake();
}

void luna_ime_key(int key, int scancode, int action, int mods)
{
  struct ime_queued ev = { .kind = IME_Q_KEY, .key = key, .scancode = scancode,
                           .action = action, .mods = mods };
  ime_enqueue(&ev);
}

void luna_ime_char(uint32_t codepoint)
{
  struct ime_queued ev = { .kind = IME_Q_CHAR, .codepoint = codepoint };
  ime_enqueue(&ev);
}

/* ------------------------------------------------------------------------ *
 * Presenting thread
 * ------------------------------------------------------------------------ */

bool luna_ime_click(const char *id)
{
  if (!id || strncmp(id, "luna-ime", 8)) return false;
  int ev = 0;
  if (!strcmp(id, "luna-ime-ok"))
    ev = LUNA_IME_EV_ACCEPT;
  else if (!strcmp(id, "luna-ime-cancel"))
    ev = LUNA_IME_EV_CANCEL;
  if (ev) {
    pthread_mutex_lock(&g_lock);
    if (g_mode) g_events |= ev;
    pthread_mutex_unlock(&g_lock);
  }
  return true;
}

/* The key listener Android gives a field of this input type: a number field
 * (DigitsKeyListener) takes digits, plus the sign and decimal point its flags
 * allow; a phone field (DialerKeyListener) the dialler's characters; a
 * date/time field (DateTimeKeyListener) digits and separators.  Text takes
 * whatever is typed. */
static bool ime_char_allowed(int input_type, uint32_t cp)
{
  if (cp < 0x20 || cp == 0x7f) return true;
  const int cls = input_type & IME_TYPE_CLASS_MASK;
  if (cls == IME_TYPE_CLASS_NUMBER) {
    if (cp >= '0' && cp <= '9') return true;
    if ((input_type & IME_TYPE_NUMBER_FLAG_SIGNED) && (cp == '-' || cp == '+')) return true;
    return (input_type & IME_TYPE_NUMBER_FLAG_DECIMAL) && cp == '.';
  }
  if (cls == IME_TYPE_CLASS_PHONE)
    return (cp >= '0' && cp <= '9') || (cp < 0x80 && strchr("#*+()-/.,; N", (int)cp));
  if (cls == IME_TYPE_CLASS_DATETIME)
    return (cp >= '0' && cp <= '9') || (cp < 0x80 && strchr("/-:. APMapm", (int)cp));
  return true;
}

void luna_ime_frame(bool document_reparsed)
{
  if (!luna_ime_active()) {
    g_field_idx = -1;
    return;
  }
  bool restore = document_reparsed || g_field_idx < 0;
  if (restore) g_field_idx = luna_get_element_by_id(IME_FIELD_ID);
  if (g_field_idx < 0) return;

  /* Snapshot the field and its input together. Never call luna-ui under g_lock. */
  struct ime_queued batch[sizeof g_queue / sizeof g_queue[0]];
  char text[IME_TEXT_MAX];
  pthread_mutex_lock(&g_lock);
  int mode = g_mode;
  if (mode == IME_HIDDEN) {
    pthread_mutex_unlock(&g_lock);
    g_field_idx = -1;
    return;
  }
  const unsigned session = g_session;
  const bool ml = g_multiline, direct = mode == IME_DIRECT;
  const int input_type = g_input_type;
  strcpy(text, g_text);
  int n = g_queue_count;
  if (n) {
    memcpy(batch, g_queue, (size_t)n * sizeof batch[0]);
    g_queue_count = 0;
  }
  pthread_mutex_unlock(&g_lock);

  static unsigned field_session;
  if (restore || field_session != session) {
    luna_set_value(g_field_idx, text);
    field_session = session;
  }
  /* The panel is the only thing that can hold focus while it is up; a click
   * elsewhere in the overlay would otherwise leave the field unable to type
   * with nothing on screen saying so. */
  if (luna_focused_element() != g_field_idx) luna_focus_element(g_field_idx);

  bool cancelled = false, accepted = false;
  for (int i = 0; i < n; ++i) {
    if (batch[i].kind == IME_Q_CHAR) {
      if (ime_char_allowed(input_type, batch[i].codepoint)) luna_char(batch[i].codepoint);
      continue;
    }
    /* Escape is the input method's own dismissal, not the editor's: a device
     * has the Back key for it and luna-ui has no meaning for it at all. */
    if (batch[i].key == LUNA_KEY_ESCAPE) {
      if (batch[i].action == LUNA_PRESS) cancelled = true;
      continue;
    }
    /* Enter on a single-line field is the editor action.  Handled here and
     * not through the field's click handler, which luna-ui also fires when
     * the field is clicked — and clicking a text box to put the caret in it
     * must not submit it. */
    if ((batch[i].key == LUNA_KEY_ENTER || batch[i].key == LUNA_KEY_KP_ENTER) &&
        (!ml || (direct && !(batch[i].mods & 1 /* GLFW_MOD_SHIFT */)))) {
      if (batch[i].action == LUNA_PRESS) accepted = true;
      continue;
    }
    luna_key(batch[i].key, batch[i].scancode, batch[i].action, batch[i].mods);
  }

  const char *now = luna_get_value(g_field_idx);
  bool changed = now && strcmp(now, text) != 0;

  if (changed || cancelled || accepted) {
    pthread_mutex_lock(&g_lock);
    /* A new field may have opened while luna-ui handled the old keys. */
    if (session != g_session || !g_mode) {
      pthread_mutex_unlock(&g_lock);
      return;
    }
    if (changed) {
      snprintf(g_text, sizeof g_text, "%s", now);
      g_events |= LUNA_IME_EV_TEXT;
    }
    if (accepted)  g_events |= LUNA_IME_EV_ACCEPT;
    if (cancelled) g_events |= LUNA_IME_EV_CANCEL;
    pthread_mutex_unlock(&g_lock);
  }
}
