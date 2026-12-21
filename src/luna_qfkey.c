/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "luna_qfkey.h"
#include "arm_exec.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <pthread.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <dirent.h>
#include <signal.h>
#endif

#define QK_MAGIC 0x4e574b51u /* "QKWN" */
#define QK_HDR_SIZE 128u
#define QK_PLANE_SIZE ((size_t)QK_MAX_W * QK_MAX_H * 4u)

/* Shared header (little endian); keep in sync with lunaria_bridge.rs. */
typedef struct qk_hdr {
  uint32_t magic, version;
  uint32_t width, height, stride;
  uint32_t bgra;                 /* 0 = RGBA, 1 = BGRA */
  _Atomic uint32_t front;        /* plane index holding the newest frame */
  uint32_t pad0;
  _Atomic uint64_t seq;          /* bumped after each published frame */
  _Atomic uint32_t subscribed;   /* qfkey sets/clears via control channel; mirrored here */
  uint32_t pad1[11];
} qk_hdr;

enum { M_HELLO = 1, M_RESIZE = 2,
       M_SUBSCRIBE = 10, M_UNSUBSCRIBE = 11, M_TOUCH = 12, M_KEY = 13,
       M_POINTER_BUTTON = 14,
       /* extended input, sent only because HELLO announces QK_CAP_EXT_INPUT */
       M_POINTER_MOVE = 15, M_WHEEL = 16
     };
enum { QK_CAP_EXT_INPUT = 1 };

static qk_hdr *g_hdr;
static uint8_t *g_planes;
static char g_shm_name[64];
static char g_title[96] = "lunaria";
static _Atomic int g_sub;
static _Atomic int g_started;
static _Atomic int g_connected;

bool luna_qfkey_wants_frame(void) {
  return atomic_load_explicit(&g_sub, memory_order_acquire) != 0;
}

static pthread_mutex_t frame_lock = PTHREAD_MUTEX_INITIALIZER;

#if defined(__linux__) && defined(MADV_REMOVE)
static size_t shm_page;
static size_t plane_used[2];

static void release_pages(uintptr_t start, uintptr_t end)
{
  size_t page = shm_page;
  if (!page) return;
  start = (start + page - 1) / page * page;
  end = end / page * page;
  if (start < end) (void)madvise((void *)start, end - start, MADV_REMOVE);
}
#endif

static void unsubscribe(void)
{
  if (!atomic_exchange(&g_sub, 0)) return;
  /* Drain any in-flight publisher before closing the control channel. */
  pthread_mutex_lock(&frame_lock);
  pthread_mutex_unlock(&frame_lock);
#if defined(__linux__) && defined(MADV_REMOVE)
  /* Only the connector can resubscribe. Keep the current image and
   * release whole pages before and after it, including any old, larger
   * frame in the same plane. The header shares the first page. */
  if (atomic_load(&g_hdr->seq)) {
    uintptr_t base = (uintptr_t)g_planes;
    unsigned current = atomic_load(&g_hdr->front) & 1u;
    uintptr_t front = base + current * QK_PLANE_SIZE;
    uintptr_t end = front + (size_t)g_hdr->stride * g_hdr->height;
    release_pages(base, front);
    release_pages(end, base + 2 * QK_PLANE_SIZE);
    plane_used[current ^ 1u] = 0;
    plane_used[current] = end - front;
  }
#endif
  luna_qfkey_wake();
  atomic_store(&g_hdr->subscribed, 0);
}

/* Both publishers write directly into the inactive shared-memory plane. */
static void read_top_down(uint8_t *dst, int w, int h, bool reverse_pack)
{
  glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, dst);
  if (reverse_pack) return;
  const size_t row = (size_t)w * 4;
  /* Fixed-size copies let the compiler swap unaligned blocks in registers. */
  for (int y = 0; y < h / 2; ++y) {
    uint8_t *top = dst + y * row, *bottom = dst + (h - 1 - y) * row;
    size_t x = 0;
    for (; x + 32 <= row; x += 32) {
      uint8_t tmp[32];
      memcpy(tmp, top + x, sizeof tmp);
      memcpy(top + x, bottom + x, sizeof tmp);
      memcpy(bottom + x, tmp, sizeof tmp);
    }
    for (; x < row; x += 4) {
      uint8_t pixel[4];
      memcpy(pixel, top + x, sizeof pixel);
      memcpy(top + x, bottom + x, sizeof pixel);
      memcpy(bottom + x, pixel, sizeof pixel);
    }
  }
}

/* ---- platform layer ------------------------------------------------------
 * shm_create()   map the frame segment, filling g_hdr/g_planes/g_shm_name
 * io_connect()   open the control channel to qfkey (0 on success)
 * io_read_full() / io_write_all()  blocking, usable from different threads
 * io_close()     drop the channel
 * sleep_ms(), start_thread(), get_pid()
 */
#ifdef _WIN32

static HANDLE g_pipe = INVALID_HANDLE_VALUE;

static unsigned get_pid(void) {
  return (unsigned)GetCurrentProcessId();
}
static void sleep_ms(unsigned ms) {
  Sleep(ms);
}

static int shm_create(void)
{
  /* "Local\" = the current logon session, which is where qfkey's user
   * session and lunaria run together. */
  snprintf(g_shm_name, sizeof g_shm_name, "Local\\qfkey-lunaria-%u", get_pid());
  const size_t total = QK_HDR_SIZE + 2 * QK_PLANE_SIZE;
  HANDLE m = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                (DWORD)((uint64_t)total >> 32), (DWORD)(total & 0xffffffffu),
                                g_shm_name);
  if (!m) return -1;
  void *v = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, total);
  /* The view keeps the section alive; the name goes away with the process. */
  if (!v) {
    CloseHandle(m);
    return -1;
  }
  g_hdr = (qk_hdr *)v;
  g_planes = (uint8_t *)v + QK_HDR_SIZE;
  return 0;
}

static const char *pipe_name(char *buf, size_t n)
{
  const char *e = getenv("LUNARIA_QFKEY");
  if (e && !strncmp(e, "\\\\.\\pipe\\", 9)) {
    snprintf(buf, n, "%s", e);
    return buf;
  }
  return "\\\\.\\pipe\\qfkey-lunaria";
}

static int io_connect(void)
{
  char nb[128];
  const char *name = pipe_name(nb, sizeof nb);
  for (int i = 0; i < 2; ++i) {
    /* Overlapped, so a blocked read does not stall writes from other threads. */
    HANDLE h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, NULL);
    if (h != INVALID_HANDLE_VALUE) {
      g_pipe = h;
      return 0;
    }
    if (GetLastError() != ERROR_PIPE_BUSY) return -1;
    WaitNamedPipeA(name, 1000);
  }
  return -1;
}

static void io_close(void)
{
  HANDLE h = g_pipe;
  g_pipe = INVALID_HANDLE_VALUE;
  if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
}

/* One overlapped transfer to completion; returns bytes moved or -1. */
static int ov_io(int is_write, void *buf, DWORD n)
{
  HANDLE h = g_pipe;
  if (h == INVALID_HANDLE_VALUE) return -1;
  OVERLAPPED ov;
  memset(&ov, 0, sizeof ov);
  ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
  if (!ov.hEvent) return -1;
  DWORD got = 0;
  BOOL ok = is_write ? WriteFile(h, buf, n, NULL, &ov) : ReadFile(h, buf, n, NULL, &ov);
  if (!ok && GetLastError() != ERROR_IO_PENDING) {
    CloseHandle(ov.hEvent);
    return -1;
  }
  ok = GetOverlappedResult(h, &ov, &got, TRUE);
  CloseHandle(ov.hEvent);
  return ok ? (int)got : -1;
}

static int io_read_full(void *buf, size_t n)
{
  uint8_t *p = buf;
  while (n) {
    int r = ov_io(0, p, (DWORD)n);
    if (r <= 0) return -1;
    p += r;
    n -= (size_t)r;
  }
  return 0;
}

static DWORD WINAPI connector(LPVOID arg);
static int start_thread(void)
{
  HANDLE t = CreateThread(NULL, 0, connector, NULL, 0, NULL);
  if (!t) return -1;
  CloseHandle(t);
  return 0;
}

#else /* POSIX */

static int g_sock = -1;

static unsigned get_pid(void) {
  return (unsigned)getpid();
}
static void sleep_ms(unsigned ms) {
  usleep(ms * 1000u);
}

static int shm_create(void)
{
  snprintf(g_shm_name, sizeof g_shm_name, "/qfkey-lunaria-%u", get_pid());
  int fd = shm_open(g_shm_name, O_CREAT | O_RDWR, 0600);
  if (fd < 0) return -1;
  const size_t total = QK_HDR_SIZE + 2 * QK_PLANE_SIZE;
  if (ftruncate(fd, (off_t)total) != 0) {
    close(fd);
    shm_unlink(g_shm_name);
    return -1;
  }
  void *m = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (m == MAP_FAILED) {
    shm_unlink(g_shm_name);
    return -1;
  }
  g_hdr = (qk_hdr *)m;
  g_planes = (uint8_t *)m + QK_HDR_SIZE;
#if defined(__linux__) && defined(MADV_REMOVE)
  long page = sysconf(_SC_PAGESIZE);
  if (page > 0) shm_page = (size_t)page;
#endif
  return 0;
}

static void shm_cleanup(void) {
  if (g_shm_name[0]) shm_unlink(g_shm_name);
}

/* A lunaria that was killed (SIGKILL, timeout) cannot unlink its segment;
 * remove those whose owner no longer exists.  Linux only: that is the one
 * place POSIX shm is a listable directory. */
static void shm_reap_stale(void)
{
#ifdef __linux__
  DIR *d = opendir("/dev/shm");
  if (!d) return;
  struct dirent *e;
  while ((e = readdir(d)) != NULL) {
    unsigned pid;
    if (sscanf(e->d_name, "qfkey-lunaria-%u", &pid) != 1 || pid == get_pid()) continue;
    if (kill((pid_t)pid, 0) != 0 && errno == ESRCH) {
      char n[300];
      snprintf(n, sizeof n, "/%s", e->d_name);
      shm_unlink(n);
    }
  }
  closedir(d);
#endif
}

static const char *sock_path(char *buf, size_t n)
{
  const char *e = getenv("LUNARIA_QFKEY");
  if (e && e[0] == '/') return e;
  (void)buf;
  (void)n;
  return "/tmp/qfkey-lunaria.sock";
}

static int io_connect(void)
{
  char pb[128];
  const char *path = sock_path(pb, sizeof pb);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  struct sockaddr_un sa;
  memset(&sa, 0, sizeof sa);
  sa.sun_family = AF_UNIX;
  strncpy(sa.sun_path, path, sizeof sa.sun_path - 1);
  if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
    if (fd >= 0) close(fd);
    return -1;
  }
  g_sock = fd;
  return 0;
}

static void io_close(void)
{
  int fd = g_sock;
  g_sock = -1;
  if (fd >= 0) close(fd);
}

static int io_read_full(void *buf, size_t n)
{
  uint8_t *p = buf;
  while (n) {
    ssize_t r = read(g_sock, p, n);
    if (r <= 0) {
      if (r < 0 && errno == EINTR) continue;
      return -1;
    }
    p += r;
    n -= (size_t)r;
  }
  return 0;
}

static void *connector(void *arg);
static int start_thread(void)
{
  pthread_t t;
  if (pthread_create(&t, NULL, connector, NULL) != 0) return -1;
  pthread_detach(t);
  return 0;
}

#endif

/* ---- protocol (platform independent) ------------------------------------ */

/* HELLO precedes subscription. The only later writer is RESIZE under
 * frame_lock, and unsubscribe drains it before closing or reconnecting. */
static int io_write_all(const void *buf, size_t n)
{
  const uint8_t *p = buf;
  while (n) {
#ifdef _WIN32
    int r = ov_io(1, (void *)p, (DWORD)n);
#else
    ssize_t r = write(g_sock, p, n);
    if (r < 0 && errno == EINTR) continue;
#endif
    if (r <= 0) return -1;
    p += r;
    n -= (size_t)r;
  }
  return 0;
}

static int send_msg(uint8_t type, const void *payload, uint16_t len)
{
  uint8_t msg[3 + 256];
  if (len > 256) return -1;
  msg[0] = type;
  msg[1] = (uint8_t)(len & 0xff);
  msg[2] = (uint8_t)(len >> 8);
  if (len) memcpy(msg + 3, payload, len);
  return io_write_all(msg, 3u + len); /* one write: header and body stay together */
}

static void send_hello(void)
{
  uint8_t b[256];
  size_t o = 0;
  uint32_t pid = get_pid(), w = g_hdr->width, h = g_hdr->height;
  memcpy(b + o, &pid, 4);
  o += 4;
  memcpy(b + o, &w, 4);
  o += 4;
  memcpy(b + o, &h, 4);
  o += 4;
  size_t nl = strlen(g_shm_name), tl = strlen(g_title);
  b[o++] = (uint8_t)nl;
  memcpy(b + o, g_shm_name, nl);
  o += nl;
  b[o++] = (uint8_t)tl;
  memcpy(b + o, g_title, tl);
  o += tl;
  b[o++] = QK_CAP_EXT_INPUT; /* optional trailing capability byte */
  send_msg(M_HELLO, b, (uint16_t)o);
}

/* Input arrives on the connector thread, but host/guest input queues are only
 * touched from the pump thread.  A single-producer / single-consumer ring hands
 * events across; luna_qfkey_pump_input() drains it.  Full ring = drop. */
#define QK_RING 128
typedef struct qk_in {
  uint8_t kind; /* 1 touch, 2 key, 3 pointer button, 4 wheel, 5 hover */
  uint8_t a;    /* touch: action; key: HID usage; pointer: button */
  uint8_t down; /* key or pointer button */
  float x, y;   /* surface coordinates */
} qk_in;
static qk_in g_ring[QK_RING];
static _Atomic unsigned g_head, g_tail;
static luna_qfkey_touch_fn g_host_touch;
static luna_qfkey_key_fn g_host_key;
static luna_qfkey_scroll_fn g_host_scroll;

void luna_qfkey_set_host_scroll(luna_qfkey_scroll_fn scroll)
{
  g_host_scroll = scroll;
}

void luna_qfkey_set_host_handlers(luna_qfkey_touch_fn touch, luna_qfkey_key_fn key)
{
  g_host_touch = touch;
  g_host_key = key;
}

static pthread_mutex_t ui_wait_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ui_wait_cond = PTHREAD_COND_INITIALIZER;
static atomic_bool ui_wake_pending;
static atomic_uint ui_waiters;
static _Atomic(void (*)(void)) ui_wake_callback;

void luna_qfkey_set_wake(void (*wake)(void)) {
  pthread_mutex_lock(&ui_wait_lock);
  ui_wake_callback = wake;
  pthread_mutex_unlock(&ui_wait_lock);
}
void luna_qfkey_wake(void) {
  /* Publish before checking for sleepers. The waiter registers before
   * rechecking pending, so a racing wake cannot miss both checks. */
  bool pending = atomic_exchange(&ui_wake_pending, true);
  /* Only the first wake needs to signal. GLFW consumes events separately. */
  bool signal = !pending && atomic_load(&ui_waiters);
  if (!signal && !atomic_load(&ui_wake_callback)) return;
  pthread_mutex_lock(&ui_wait_lock);
  if (signal && atomic_load(&ui_waiters)) pthread_cond_signal(&ui_wait_cond);
  /* Unregistering the callback must drain any active GLFW call. */
  void (*wake)(void) = atomic_load(&ui_wake_callback);
  if (wake) wake();
  pthread_mutex_unlock(&ui_wait_lock);
}
void luna_qfkey_wait(unsigned timeout_ms) {
  if (atomic_exchange(&ui_wake_pending, false) || !timeout_ms) return;
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_sec += timeout_ms / 1000;
  until.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
  if (until.tv_nsec >= 1000000000L) { ++until.tv_sec; until.tv_nsec -= 1000000000L; }
  pthread_mutex_lock(&ui_wait_lock);
  ++ui_waiters;
  while (!atomic_exchange(&ui_wake_pending, false)) {
    if (pthread_cond_timedwait(&ui_wait_cond, &ui_wait_lock, &until)) break;
  }
  --ui_waiters;
  pthread_mutex_unlock(&ui_wait_lock);
}

static void ring_push(qk_in e)
{
  unsigned h = atomic_load_explicit(&g_head, memory_order_relaxed);
  if (h - atomic_load_explicit(&g_tail, memory_order_acquire) >= QK_RING) return;
  g_ring[h % QK_RING] = e;
  atomic_store_explicit(&g_head, h + 1, memory_order_release);
  luna_qfkey_wake();
}

static int hid_to_android(int hid)
{
  switch (hid) { /* USB HID keyboard usage -> Android keycode */
  case 0x29:
    return 4;   /* Esc -> BACK */
  case 0x28:
    return 66;  /* Enter */
  case 0x2a:
    return 67;  /* Backspace -> DEL */
  default:
    return 0;
  }
}

void luna_qfkey_pump_input(void)
{
  unsigned t = atomic_load_explicit(&g_tail, memory_order_relaxed);
  if (t == atomic_load_explicit(&g_head, memory_order_acquire)) return;
  const bool debug = getenv("LUNARIA_QFKEY_DEBUG") != NULL;
  do {
    qk_in e = g_ring[t % QK_RING];
    ++t;
    atomic_store_explicit(&g_tail, t, memory_order_release);
    if (debug)
      fprintf(stderr, "[qfkey] input kind=%d a=%d down=%d x=%.1f y=%.1f\n",
              e.kind, e.a, e.down, e.x, e.y);
    if (e.kind == 1) {
      if (g_host_touch) g_host_touch(e.a, e.x, e.y);
      else arm_exec_touch_push(e.a, e.x, e.y);
    } else if (e.kind == 2) {
      if (g_host_key) g_host_key(e.a, e.down);
      else if (e.down) {
        int code = hid_to_android(e.a);
        if (code) arm_exec_android_key(code);
      }
    } else if (e.kind == 3 && !g_host_touch) {
      arm_exec_pointer_button(e.a, e.down, e.x, e.y);
    } else if (e.kind == 4) {
      /* wheel: only the launcher scrolls; a = axis (0 vertical), x = lines */
      if (g_host_touch && g_host_scroll) g_host_scroll(e.a ? e.x : 0, e.a ? 0 : e.x);
    } else if (e.kind == 5) {
      /* hover (no button held): the launcher's pointer follows it */
      if (g_host_touch) g_host_touch(2, e.x, e.y);
    }
  } while (t != atomic_load_explicit(&g_head, memory_order_acquire));
}

static void on_touch(const uint8_t *p, uint16_t len)
{
  if (len < 9) return;
  qk_in e = { 1, p[0], 0, 0, 0 }; /* action: 0 down, 1 up, 2 move */
  memcpy(&e.x, p + 1, 4);
  memcpy(&e.y, p + 5, 4);
  if (e.a <= 2) ring_push(e);
}

static void on_key(const uint8_t *p, uint16_t len)
{
  if (len < 2) return;
  qk_in e = { 2, p[0], p[1] ? 1 : 0, 0, 0 }; /* a = HID usage */
  ring_push(e);
}

static void on_wheel(const uint8_t *p, uint16_t len)
{
  if (len < 5 || p[0] > 1) return;
  int32_t delta;
  memcpy(&delta, p + 1, 4);
  if (delta < -1000 || delta > 1000 || !delta) return;
  qk_in e = { 4, p[0], 0, (float)delta, 0 };
  ring_push(e);
}

static void on_pointer_move(const uint8_t *p, uint16_t len)
{
  if (len < 8) return;
  qk_in e = { 5, 0, 0, 0, 0 };
  memcpy(&e.x, p, 4);
  memcpy(&e.y, p + 4, 4);
  if (isfinite(e.x) && isfinite(e.y)) ring_push(e);
}

static void on_pointer_button(const uint8_t *p, uint16_t len)
{
  if (len != 10 || p[0] > 2 || p[1] > 1) return;
  qk_in e = { 3, p[0], p[1], 0, 0 };
  memcpy(&e.x, p + 2, 4);
  memcpy(&e.y, p + 6, 4);
  if (isfinite(e.x) && isfinite(e.y)) ring_push(e);
}

static void session(void)
{
  send_hello();
  atomic_store(&g_connected, 1);
  fprintf(stderr, "[qfkey] connected as %s\n", g_shm_name);
  for (;;) {
    uint8_t head[3], pay[64];
    if (io_read_full(head, 3) != 0) break;
    uint16_t len = (uint16_t)(head[1] | (head[2] << 8));
    if (len > sizeof pay) {  /* drain unknown/oversized */
      uint8_t tmp[256];
      uint16_t left = len;
      int bad = 0;
      while (left && !bad) {
        uint16_t c = left > sizeof tmp ? (uint16_t)sizeof tmp : left;
        bad = io_read_full(tmp, c);
        left = (uint16_t)(left - c);
      }
      if (bad) break;
      continue;
    }
    if (len && io_read_full(pay, len) != 0) break;
    switch (head[0]) {
    case M_SUBSCRIBE:
      atomic_store(&g_sub, 1);
      luna_qfkey_wake();
      atomic_store(&g_hdr->subscribed, 1);
      break;
    case M_UNSUBSCRIBE:
      unsubscribe();
      break;
    case M_TOUCH:
      on_touch(pay, len);
      break;
    case M_KEY:
      on_key(pay, len);
      break;
    case M_POINTER_BUTTON:
      on_pointer_button(pay, len);
      break;
    case M_WHEEL:
      on_wheel(pay, len);
      break;
    case M_POINTER_MOVE:
      on_pointer_move(pay, len);
      break;
    default:
      break;
    }
  }
  atomic_store(&g_connected, 0);
  unsubscribe();
  io_close();
  fprintf(stderr, "[qfkey] disconnected, retrying\n");
}

#ifdef _WIN32
static DWORD WINAPI connector(LPVOID arg)
#else
static void *connector(void *arg)
#endif
{
  (void)arg;
  for (;;) {
    if (io_connect() != 0) {
      sleep_ms(2000);
      continue;
    }
    session();
  }
  return 0;
}

void luna_qfkey_start(const char *title, int width, int height)
{
  if (atomic_load_explicit(&g_started, memory_order_relaxed)) return;
  const char *e = getenv("LUNARIA_QFKEY");
  if (e && (!strcmp(e, "off") || !strcmp(e, "0"))) return;
  int expected = 0;
  if (!atomic_compare_exchange_strong(&g_started, &expected, 1)) return;
  {
    const char *inst = getenv("LUNARIA_INSTANCE");
    if (inst && *inst && (!title || !title[0] || !strcmp(title, "lunaria")))
      snprintf(g_title, sizeof g_title, "lunaria-%s", inst);
    else if (title && title[0])
      snprintf(g_title, sizeof g_title, "%s", title);
  }
#ifndef _WIN32
  shm_reap_stale();
#endif
  if (shm_create() != 0) {
    fprintf(stderr, "[qfkey] shared memory unavailable\n");
    return;
  }
  memset(g_hdr, 0, sizeof *g_hdr);
  g_hdr->magic = QK_MAGIC;
  g_hdr->version = 1;
  g_hdr->width = width > 0 ? (uint32_t)width : 1280;
  g_hdr->height = height > 0 ? (uint32_t)height : 720;
  g_hdr->stride = g_hdr->width * 4u;
#ifndef _WIN32
  atexit(shm_cleanup);
#endif
  if (start_thread() != 0) fprintf(stderr, "[qfkey] cannot start connector thread\n");
}

/* Serialize only access to the shared plane and control channel. */
static void publish_frame(const void *pixels, int w, int h, int stride, bool bgra, bool reverse_pack)
{
  if (!luna_qfkey_wants_frame()) return;
  pthread_mutex_lock(&frame_lock);
  if (!luna_qfkey_wants_frame()) goto done;
  uint32_t back = atomic_load_explicit(&g_hdr->front, memory_order_relaxed) ^ 1u;
  uint8_t *dst = g_planes + (size_t)back * QK_PLANE_SIZE;
  const size_t row = (size_t)w * 4u;
#if defined(__linux__) && defined(MADV_REMOVE)
  /* Trim only the inactive plane. Ignore small resizes to avoid repeatedly
   * faulting pages back in during a window drag. */
  size_t bytes = row * (size_t)h;
  if (bytes <= plane_used[back] / 2) {
    release_pages((uintptr_t)dst + bytes, (uintptr_t)dst + plane_used[back]);
    plane_used[back] = bytes;
  } else if (bytes > plane_used[back]) {
    plane_used[back] = bytes;
  }
#endif
  if (!pixels) {
    read_top_down(dst, w, h, reverse_pack);
  } else if (stride == (int)row) {
    memcpy(dst, pixels, row * (size_t)h);
  } else {
    for (int y = 0; y < h; ++y)
      memcpy(dst + (size_t)y * row, (const uint8_t *)pixels + (ptrdiff_t)y * stride, row);
  }
  if (!luna_qfkey_wants_frame()) goto done;
  bool resized = g_hdr->width != (uint32_t)w || g_hdr->height != (uint32_t)h;
  if (resized) {
    g_hdr->width = (uint32_t)w;
    g_hdr->height = (uint32_t)h;
    g_hdr->stride = (uint32_t)row;
  }
  g_hdr->bgra = bgra;
  atomic_store_explicit(&g_hdr->front, back, memory_order_release);
  /* frame_lock serializes writers. Readers only need the release store. */
  uint64_t seq = atomic_load_explicit(&g_hdr->seq, memory_order_relaxed);
  atomic_store_explicit(&g_hdr->seq, seq + 1, memory_order_release);
  if (resized && atomic_load(&g_connected)) {
    uint32_t d[2] = { (uint32_t)w, (uint32_t)h };
    send_msg(M_RESIZE, d, sizeof d);
  }
done:
  pthread_mutex_unlock(&frame_lock);
}

void luna_qfkey_publish(const void *pixels, int w, int h, int stride, bool bgra)
{
  if (!pixels || !luna_qfkey_frame_fits(w, h)) return;
  /* A single row never advances the source pointer. Avoid abs(INT_MIN). */
  if (h > 1 && stride > -4 * w && stride < 4 * w) return;
  publish_frame(pixels, w, h, stride, bgra, false);
}

void luna_qfkey_capture_gl(int w, int h)
{
  luna_qfkey_start("lunaria", w, h);
  if (!luna_qfkey_wants_frame() || !luna_qfkey_frame_fits(w, h)) return;

  /* Pack state belongs to this context. Other publishers need not wait
   * while the driver saves and restores it. */
  int major = 0;
  const char *version = (const char *)glGetString(GL_VERSION);
  if (version) (void)sscanf(version, "OpenGL ES %d", &major);
  const GLenum pack[] = {GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS};
  GLint saved[4], framebuffer = 0, pack_buffer = 0, read_buffer = GL_BACK;
  const int n = major >= 3 ? 4 : 1;
  for (int i = 0; i < n; ++i) {
    glGetIntegerv(pack[i], &saved[i]);
    /* RGBA8 rows are already aligned for pack alignments 1, 2 and 4. */
    if (!i && (saved[i] <= 4 || !(w & 1))) saved[i] = 0;
    if (saved[i]) glPixelStorei(pack[i], i ? 0 : 4);
  }
  GLenum target = major >= 3 ? GL_READ_FRAMEBUFFER : GL_FRAMEBUFFER;
  if (major >= 2) {
    glGetIntegerv(major >= 3 ? GL_READ_FRAMEBUFFER_BINDING : GL_FRAMEBUFFER_BINDING, &framebuffer);
    if (framebuffer) glBindFramebuffer(target, 0);
  }
  if (major >= 3) {
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_buffer);
    glGetIntegerv(GL_READ_BUFFER, &read_buffer);
    if (pack_buffer) glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    if (read_buffer != GL_BACK) glReadBuffer(GL_BACK);
  }
  const char *extensions = (const char *)glGetString(GL_EXTENSIONS);
  bool reverse_pack = extensions && strstr(extensions, "GL_ANGLE_pack_reverse_row_order");
  GLint reverse = GL_FALSE;
  if (reverse_pack) {
    glGetIntegerv(GL_PACK_REVERSE_ROW_ORDER_ANGLE, &reverse);
    if (!reverse) glPixelStorei(GL_PACK_REVERSE_ROW_ORDER_ANGLE, GL_TRUE);
  }

  publish_frame(NULL, w, h, 0, false, reverse_pack);

  if (reverse_pack && !reverse) glPixelStorei(GL_PACK_REVERSE_ROW_ORDER_ANGLE, GL_FALSE);
  if (read_buffer != GL_BACK) glReadBuffer((GLenum)read_buffer);
  if (pack_buffer) glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)pack_buffer);
  if (framebuffer) glBindFramebuffer(target, (GLuint)framebuffer);
  for (int i = 0; i < n; ++i)
    if (saved[i]) glPixelStorei(pack[i], saved[i]);
}
