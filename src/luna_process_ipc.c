/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Resident VMs and separately spawned processes use the same IPC channels.
 * Never fork a live threaded VM.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "lunaria_os.h"
#include "arm_exec.h"
#if defined(__linux__) || defined(_WIN32)
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef _WIN32
#include <io.h>
#include <wchar.h>
#else
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <dirent.h>
#include <stddef.h>
#include <time.h>
#include <unistd.h>
extern char **environ;

#ifdef __linux__
static int snapshot_copy_range(int source, int snapshot,
                               const struct luna_process_memory_range *range)
{
  const uintptr_t start = (uintptr_t)range->address;
  const size_t size = range->size;
  int error = 0;
  unsigned char bytes[65536];
  static const unsigned char zero[sizeof bytes];
  for (size_t offset = 0; !error && offset < size;) {
    size_t length = size - offset;
    if (length > sizeof bytes) length = sizeof bytes;
    ssize_t received = pread64(source, bytes, length, (off64_t)(start + offset));
    if (received < 0 && errno == EINTR) continue;
    if (received <= 0) {
      error = received < 0 ? errno : EIO;
      break;
    }
    /* The guest reserves large anonymous heaps and thread stacks. Leave
     * all-zero chunks as holes instead of allocating duplicate shmem pages. */
    if (memcmp(bytes, zero, (size_t)received) == 0) {
      offset += (size_t)received;
      continue;
    }
    for (size_t written = 0; written < (size_t)received;) {
      ssize_t count = pwrite64(snapshot, bytes + written, (size_t)received - written,
                               (off64_t)(range->file_offset + offset + written));
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) {
        error = count < 0 ? errno : EIO;
        break;
      }
      written += (size_t)count;
    }
    offset += (size_t)received;
  }
  return error;
}

int luna_process_snapshot_memory(const struct luna_process_memory_range *ranges,
                                 size_t count)
{
  if (!ranges || !count) return -EINVAL;
  uint64_t end = 0;
  for (size_t i = 0; i < count; ++i) {
    const struct luna_process_memory_range *range = &ranges[i];
    const uintptr_t start = (uintptr_t)range->address;
    if (!start || !range->size || start > INT64_MAX ||
        range->size > (uint64_t)INT64_MAX - start ||
        range->file_offset > INT64_MAX ||
        range->size > (uint64_t)INT64_MAX - range->file_offset ||
        range->file_offset < end) return -EINVAL;
    end = range->file_offset + range->size;
  }

  /* Reading our own memory this way also covers guest VMAs whose native
   * protection is PROT_NONE. No host memory descriptor leaves the process. */
  int source = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
  if (source < 0) return -errno;
  int snapshot = memfd_create("lunaria-private-memory", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  int error = snapshot < 0 ? errno : 0;
  for (size_t i = 0; !error && i < count; ++i)
    error = snapshot_copy_range(source, snapshot, &ranges[i]);
  if (!error && ftruncate64(snapshot, (off64_t)end) < 0)
    error = errno;
  if (!error && fcntl(snapshot, F_ADD_SEALS,
                       F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0)
    error = errno;
  close(source);
  if (!error) return snapshot;
  if (snapshot >= 0) close(snapshot);
  return -error;
}

int luna_process_restore_memory(const struct luna_process_memory_mapping *maps,
                                size_t count, const int *fds, size_t fd_count)
{
  if (!maps || !count || (fd_count && !fds)) return -EINVAL;
  const long page_size = sysconf(_SC_PAGESIZE);
  if (page_size <= 0) return -ENOSYS;
  uint64_t end = 0;
  for (size_t i = 0; i < count; ++i) {
    const struct luna_process_memory_mapping *map = &maps[i];
    const bool anonymous = map->descriptor_index == LUNA_PROCESS_ANONYMOUS_MAPPING;
    if (!map->address || !map->size || map->address < end ||
        map->address > UINTPTR_MAX || map->size > UINTPTR_MAX - map->address ||
        map->file_offset > INT64_MAX ||
        ((map->address | map->size | map->file_offset) % (uint64_t)page_size) ||
        (map->protection & ~(LUNA_PROT_READ | LUNA_PROT_WRITE | LUNA_PROT_EXEC)) ||
        (anonymous ? map->file_offset || map->shared
                   : map->descriptor_index >= fd_count)) return -EINVAL;
    end = map->address + map->size;
  }

  size_t restored = 0;
  int error = 0;
  for (; restored < count; ++restored) {
    const struct luna_process_memory_mapping *map = &maps[restored];
    int protection = 0;
    if (map->protection & LUNA_PROT_READ) protection |= PROT_READ;
    if (map->protection & LUNA_PROT_WRITE) protection |= PROT_WRITE;
    if (map->protection & LUNA_PROT_EXEC) protection |= PROT_EXEC;
    const bool anonymous = map->descriptor_index == LUNA_PROCESS_ANONYMOUS_MAPPING;
    int flags = (map->shared ? MAP_SHARED : MAP_PRIVATE) | MAP_FIXED_NOREPLACE;
    if (anonymous) flags |= MAP_ANONYMOUS | MAP_NORESERVE;
    void *wanted = (void *)(uintptr_t)map->address;
    void *mapped = mmap64(wanted, (size_t)map->size, protection, flags,
                          anonymous ? -1 : fds[map->descriptor_index],
                          (off64_t)map->file_offset);
    if (mapped == wanted) continue;
    error = mapped == MAP_FAILED ? errno : EEXIST;
    if (mapped != MAP_FAILED) munmap(mapped, (size_t)map->size);
    break;
  }
  if (restored == count) return 0;
  while (restored) {
    const struct luna_process_memory_mapping *map = &maps[--restored];
    munmap((void *)(uintptr_t)map->address, (size_t)map->size);
  }
  return -error;
}
#endif /* __linux__ */

void luna_process_dispose_memory(struct luna_process_memory_image *image)
{
  for (size_t i = 0; i < image->fd_count; ++i)
    if (image->fds[i] >= 0) close(image->fds[i]);
  free(image->maps);
  memset(image, 0, sizeof *image);
}

int luna_process_capture_memory(const struct luna_guest_mapping *maps, size_t count,
                                uint64_t arena_begin, uint64_t arena_end,
                                struct luna_process_memory_image *image)
{
  if (!image) return -EINVAL;
  memset(image, 0, sizeof *image);
  const long page = sysconf(_SC_PAGESIZE);
  if (page != 4096) return -ENOSYS;
  if ((!maps && count) || !arena_begin || arena_begin >= arena_end ||
      ((arena_begin | arena_end) & 4095u) || arena_end > UINTPTR_MAX ||
      count >= LUNA_PROCESS_MESSAGE_MAX / (2 * sizeof *image->maps))
    return -EINVAL;
  image->maps = calloc(2 * count + 1, sizeof *image->maps);
  struct luna_process_memory_range *ranges = calloc(count ? count : 1, sizeof *ranges);
  if (!image->maps || !ranges) {
    free(ranges);
    luna_process_dispose_memory(image);
    return -ENOMEM;
  }
  unsigned handles[LUNA_PROCESS_FD_MAX] = {0};
  uint32_t snapshot_index = LUNA_PROCESS_ANONYMOUS_MAPPING;
  size_t range_count = 0;
  uint64_t cursor = arena_begin, last = 0, offset = 0;
  const uint32_t rw = LUNA_PROT_READ | LUNA_PROT_WRITE;
  int error = 0;
  for (size_t i = 0; i <= count; ++i) {
    const struct luna_guest_mapping *m = i < count ? &maps[i] : NULL;
    const uint64_t lo = m ? m->lo : arena_end;
    if (m && (!lo || lo < last || m->hi <= lo || m->hi > UINTPTR_MAX ||
              ((lo | m->hi) & 4095u) ||
              (lo < arena_end && m->hi > arena_begin &&
               (lo < arena_begin || m->hi > arena_end)))) {
      error = EINVAL;
      break;
    }
    if (lo > cursor && cursor < arena_end) {
      const uint64_t next = lo < arena_end ? lo : arena_end;
      image->maps[image->count++] = (struct luna_process_memory_mapping){
        cursor, next - cursor, 0, rw, LUNA_PROCESS_ANONYMOUS_MAPPING, false
      };
      cursor = next;
    }
    if (!m) break;
    last = m->hi;
    if (lo >= arena_begin && lo < arena_end) cursor = last;
    const uint64_t size = last - lo;
    uint32_t descriptor = 0;
    uint64_t file_offset = offset;
    if (m->shared) {
      if (!m->backing_handle) { error = ENOTSUP; break; }
      while (descriptor < image->fd_count && handles[descriptor] != m->backing_handle)
        ++descriptor;
      file_offset = m->backing_offset;
    } else if (snapshot_index != LUNA_PROCESS_ANONYMOUS_MAPPING) {
      descriptor = snapshot_index;
    } else {
      descriptor = (uint32_t)image->fd_count;
    }
    if (descriptor == image->fd_count) {
      if (descriptor == LUNA_PROCESS_FD_MAX) { error = EMFILE; break; }
      int fd = -1;
      if (m->shared) {
        fd = fcntl((int)(m->backing_handle - 1), F_DUPFD_CLOEXEC, 0);
        if (fd < 0) { error = errno; break; }
        handles[descriptor] = m->backing_handle;
      } else snapshot_index = descriptor;
      image->fds[image->fd_count++] = fd;
    }
    if (!m->shared) {
      if (size > (uint64_t)INT64_MAX - offset) { error = EOVERFLOW; break; }
      ranges[range_count++] = (struct luna_process_memory_range){
        (void *)(uintptr_t)(lo + m->host_bias), (size_t)size, offset
      };
      offset += size;
    }
    image->maps[image->count++] = (struct luna_process_memory_mapping){
      lo, size, file_offset, lo >= arena_begin && lo < arena_end ? rw : m->prot,
      descriptor, m->shared
    };
  }
  if (!error && range_count) {
    const int fd = luna_process_snapshot_memory(ranges, range_count);
    if (fd < 0) error = -fd;
    else image->fds[snapshot_index] = fd;
  }
  free(ranges);
  if (!error) return 0;
  luna_process_dispose_memory(image);
  return -error;
}

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;
static char state_directory[4096], state_path[4096];
static int state_fd = -1;
static pid_t state_owner;
static bool state_cleanup_registered;
static struct luna_process_info state_current;
static void state_close(void)
{
  if (state_fd >= 0) {
    if (state_owner==getpid()) unlink(state_path);
    close(state_fd);
    state_fd=-1;
  }
}
static void state_cleanup(void)
{
  pthread_mutex_lock(&state_lock);
  state_close();
  pthread_mutex_unlock(&state_lock);
}
int luna_process_state_open(const char *directory)
{
  if (!directory || !*directory || strlen(directory)>=sizeof state_directory) return -EINVAL;
  pthread_mutex_lock(&state_lock);
  state_close();
  snprintf(state_directory,sizeof state_directory,"%s",directory);
  for (char *p=state_directory+1; *p; ++p) if (*p=='/') {
      *p=0;
      int rc=mkdir(state_directory,0700);
      *p='/';
      if (rc && errno!=EEXIST) {
        int error=errno;
        state_directory[0]=0;
        pthread_mutex_unlock(&state_lock);
        return -error;
      }
    }
  int rc=mkdir(state_directory,0700);
  if (rc && errno!=EEXIST) {
    int error=errno;
    state_directory[0]=0;
    pthread_mutex_unlock(&state_lock);
    return -error;
  }
  if (!state_cleanup_registered) {
    atexit(state_cleanup);
    state_cleanup_registered=true;
  }
  memset(&state_current,0,sizeof state_current);
  pthread_mutex_unlock(&state_lock);
  return 0;
}
int luna_process_state_publish(const struct luna_process_info *info)
{
  if (!info || !info->pid || !memchr(info->name,0,sizeof info->name) ||
      !memchr(info->package,0,sizeof info->package)) return -EINVAL;
  pthread_mutex_lock(&state_lock);
  if (!state_directory[0]) {
    pthread_mutex_unlock(&state_lock);
    return -ENOTCONN;
  }
  if (state_fd>=0 && state_owner!=getpid()) state_close();
  if (state_fd>=0 && !memcmp(&state_current,info,sizeof *info)) {
    pthread_mutex_unlock(&state_lock);
    return 0;
  }
  bool created=state_fd<0;
  if (created) {
    /* Publish the directory entry only after the file is locked and filled.
     * Otherwise a concurrent reader could remove the not-yet-locked file. */
    if (snprintf(state_path,sizeof state_path,"%s/.process-XXXXXX",state_directory)>=(int)sizeof state_path) {
      pthread_mutex_unlock(&state_lock);
      return -ENAMETOOLONG;
    }
    state_fd=mkstemp(state_path);
    state_owner=getpid();
    if (state_fd>=0 && (fcntl(state_fd,F_SETFD,FD_CLOEXEC)<0 || flock(state_fd,LOCK_EX|LOCK_NB)<0)) {
      int error=errno;
      state_close();
      pthread_mutex_unlock(&state_lock);
      return -error;
    }
  }
  int rc=state_fd<0 ? -errno : 0;
  if (!rc && pwrite(state_fd,info,sizeof *info,0)!=(ssize_t)sizeof *info) rc=-EIO;
  if (!rc && created) {
    char published[sizeof state_path];
    size_t prefix=strlen(state_directory)+1;
    memcpy(published,state_path,prefix);
    strcpy(published+prefix,state_path+prefix+1);
    if (renameat2(AT_FDCWD,state_path,AT_FDCWD,published,RENAME_NOREPLACE) &&
        ((errno!=ENOSYS && errno!=EINVAL) || link(state_path,published) || unlink(state_path))) rc=-errno;
    else strcpy(state_path,published);
  }
  if (rc && created) state_close();
  if (!rc) state_current=*info;
  pthread_mutex_unlock(&state_lock);
  return rc;
}
int luna_process_state_list(struct luna_process_info **out,size_t *count)
{
  if (!out || !count) return -EINVAL;
  *out=NULL;
  *count=0;
  pthread_mutex_lock(&state_lock);
  DIR *directory=*state_directory ? opendir(state_directory) : NULL;
  if (!directory) {
    pthread_mutex_unlock(&state_lock);
    return -ENOTCONN;
  }
  struct dirent *entry;
  int result=0;
  size_t capacity=0;
  while ((entry=readdir(directory))) {
    if (strncmp(entry->d_name,"process-",8)) continue;
    int fd=openat(dirfd(directory),entry->d_name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if (fd<0) continue;
    struct stat st;
    struct luna_process_info info;
    if (!fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_size==(off_t)sizeof info) {
      if (!flock(fd,LOCK_EX|LOCK_NB)) {
        /* Kernel locks disappear even after a crash. A PID alone cannot
         * establish liveness because the host may have reused it. */
        unlinkat(dirfd(directory),entry->d_name,0);
      } else if ((errno==EWOULDBLOCK || errno==EAGAIN) &&
                 pread(fd,&info,sizeof info,0)==(ssize_t)sizeof info && info.pid &&
                 memchr(info.name,0,sizeof info.name) && memchr(info.package,0,sizeof info.package)) {
        if (*count==capacity) {
          size_t next=capacity ? capacity*2 : 16;
          struct luna_process_info *items=realloc(*out,next*sizeof info);
          if (!items) {
            result=-ENOMEM;
            close(fd);
            break;
          }
          *out=items;
          capacity=next;
        }
        (*out)[(*count)++]=info;
      }
    }
    close(fd);
  }
  closedir(directory);
  pthread_mutex_unlock(&state_lock);
  if (result) {
    free(*out);
    *out=NULL;
    *count=0;
  }
  return result;
}
#endif

#define QUEUE_MAX (8u * LUNA_PROCESS_MESSAGE_MAX)
#define PID_STRIDE 4096u
#define PID_LIMIT 4194304u
#define NAME_MAX_BYTES 511u
struct packet {
  struct packet *next;
  size_t size,offset,nfds;
  int *fds;
#ifdef _WIN32
  unsigned char *wire;
  uint32_t sequence;
#endif
  unsigned char bytes[];
};
struct luna_process_channel {
  pthread_mutex_t lock;
  int error;
  struct packet *head,*tail;
  size_t queued;
  struct packet *ready_head,*ready_tail;
#ifdef _WIN32
  HANDLE pipe, peer;
  DWORD peer_pid;
  struct packet *sent_head,*sent_tail;
  uint32_t sequence, received_sequence, ack;
#else
  int fd;
  unsigned char header[8];
  size_t header_size;
  struct packet *incoming;
  int incoming_fds[LUNA_PROCESS_FD_MAX];
  size_t incoming_nfds;
#endif
};
struct child {
  struct child *next;
  char *name;
#ifdef _WIN32
  DWORD host_pid;
  HANDLE handle;
#else
  pid_t host_pid;
  bool zygoted;   /* a child of the zygote, not of this process: its exit comes over the zygote socket */
#endif
  uint32_t guest_pid;
  struct luna_process_channel *channel;
  bool dead,drained;
  int status;
};
struct exit_notice {
  struct exit_notice *next;
  char *name;
  uint32_t pid,host_pid;
  int status;
};
struct luna_process_pool {
  pthread_mutex_t lock;
  char *executable,*mode,*host_apk,*profile;
  uint32_t parent_pid,next_pid,guest_uid;
  struct child *children;
  struct exit_notice *exits,*exits_tail;
  struct reply_batch *ready_head,*ready_tail;
  int error;
#ifdef _WIN32
  HANDLE job;
#endif
};
static void put32(unsigned char *p,uint32_t v)
{
  for(unsigned i=0; i<4; ++i)p[i]=(unsigned char)(v>>(i*8));
}
static uint32_t get32(const unsigned char *p)
{
  return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
}
struct fd_scope {
  const int *fds;
  size_t count;
};
static _Thread_local struct fd_scope current_fds;
static _Thread_local uint32_t current_message_host;
uint32_t luna_process_message_host_pid(void) { return current_message_host; }
const int *luna_process_message_fds(size_t *count)
{
  if(count)*count=current_fds.count;
  return current_fds.fds;
}
static void fds_free(int *fds,size_t count)
{
  for(size_t i=0; i<count; ++i)luna_fd_close(fds[i]);
  free(fds);
}
static int fds_copy(const int *fds,size_t count,int **out)
{
  *out=NULL;
  if(count>LUNA_PROCESS_FD_MAX || (count && !fds))return -EINVAL;
  if(!count)return 0;
  int *copy=malloc(count*sizeof *copy);
  if(!copy)return -ENOMEM;
  for(size_t i=0; i<count; ++i) {
    copy[i]=luna_fd_dup(fds[i],0,1);
    if(copy[i]<0) {
      int error=errno;
      fds_free(copy,i);
      return -error;
    }
  }
  *out=copy;
  return 0;
}
static void packet_free(struct packet *p)
{
  if(p) {
    fds_free(p->fds,p->nfds);
#ifdef _WIN32
    free(p->wire);
#endif
    free(p);
  }
}
static void packets_free(struct packet *p)
{
  while(p) {
    struct packet *next=p->next;
    packet_free(p);
    p=next;
  }
}
static void enqueue_packet(struct luna_process_channel *c,struct packet *p)
{
  if(c->tail)c->tail->next=p;
  else c->head=p;
  c->tail=p;
  c->queued+=p->size;
}
#ifdef _WIN32
/* SPDX-License-Identifier: MPL-2.0 */
/* Private Windows transport for the existing Android service/Binder broker. */

#define WIN_IPC_HEADER 16u
#define WIN_IPC_PIPE_ENV L"LUNARIA_PRIVATE_CONTROL_PIPE"
#define WIN_IPC_FILE 1u
#define WIN_IPC_SOCKET 2u

struct win_ipc_attachment {
  uint32_t kind, nonblock;
  union {
    uintptr_t file;
    WSAPROTOCOL_INFOW socket;
  } value;
};
#define WIN_IPC_MAX (WIN_IPC_HEADER + LUNA_PROCESS_MESSAGE_MAX + \
                     LUNA_PROCESS_FD_MAX * sizeof(struct win_ipc_attachment))

static struct luna_process_channel *inherited_channel;

static int win_ipc_error(DWORD error)
{
  switch (error) {
  case ERROR_BROKEN_PIPE: case ERROR_NO_DATA: case ERROR_PIPE_NOT_CONNECTED: return EPIPE;
  case ERROR_ACCESS_DENIED: return EACCES;
  case ERROR_INVALID_HANDLE: return EBADF;
  case ERROR_NOT_ENOUGH_MEMORY: case ERROR_OUTOFMEMORY: return ENOMEM;
  case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: return ENOENT;
  default: return EIO;
  }
}

static struct luna_process_channel *win_channel_open(HANDLE pipe, HANDLE peer, DWORD pid)
{
  DWORD mode=PIPE_READMODE_MESSAGE|PIPE_NOWAIT;
  struct luna_process_channel *channel=NULL;
  int error=0;
  if(!SetNamedPipeHandleState(pipe,&mode,NULL,NULL))error=win_ipc_error(GetLastError());
  if(!error && !(channel=calloc(1,sizeof *channel)))error=ENOMEM;
  if(!error)error=pthread_mutex_init(&channel->lock,NULL);
  if(error) {
    CloseHandle(pipe);
    CloseHandle(peer);
    free(channel);
    errno=error;
    return NULL;
  }
  channel->pipe=pipe;
  channel->peer=peer;
  channel->peer_pid=pid;
  return channel;
}

int luna_process_win_prepare_child(void)
{
  wchar_t text[2*sizeof(uintptr_t)+1];
  DWORD length=GetEnvironmentVariableW(WIN_IPC_PIPE_ENV,text,(DWORD)(sizeof text/sizeof *text));
  SetEnvironmentVariableW(WIN_IPC_PIPE_ENV,NULL);
  /* Clear the CRT's inherited environment copy as well, before loading guest code. */
  _wputenv_s(WIN_IPC_PIPE_ENV,L"");
  if(!length || length>=sizeof text/sizeof *text || inherited_channel)return -EINVAL;
  wchar_t *end;
  unsigned long long value=wcstoull(text,&end,16);
  if(!value || *end || value>UINTPTR_MAX)return -EINVAL;
  HANDLE pipe=(HANDLE)(uintptr_t)value;
  ULONG owner=0;
  if(!SetHandleInformation(pipe,HANDLE_FLAG_INHERIT,0) ||
      !GetNamedPipeServerProcessId(pipe,&owner) || !owner || owner==GetCurrentProcessId())
    return -win_ipc_error(GetLastError());
  HANDLE peer=OpenProcess(PROCESS_DUP_HANDLE,FALSE,owner);
  if(!peer) {
    int error=win_ipc_error(GetLastError());
    CloseHandle(pipe);
    return -error;
  }
  inherited_channel=win_channel_open(pipe,peer,owner);
  return inherited_channel ? 0 : -errno;
}

struct luna_process_channel *luna_process_channel_open(int fd)
{
  if(fd!=3 || !inherited_channel) {
    errno=EBADF;
    return NULL;
  }
  struct luna_process_channel *channel=inherited_channel;
  inherited_channel=NULL;
  return channel;
}

static int export_fd(struct luna_process_channel *c,int fd,struct win_ipc_attachment *attachment)
{
  memset(attachment,0,sizeof *attachment);
  int nonblock=luna_fd_get_nonblock(fd);
  if(nonblock<0)return -errno;
  attachment->nonblock=nonblock!=0;
  intptr_t socket=luna_socket_native(fd);
  if(socket!=-1) {
    attachment->kind=WIN_IPC_SOCKET;
    if(WSADuplicateSocketW((SOCKET)socket,c->peer_pid,&attachment->value.socket))
      return -EIO;
  } else {
    intptr_t native=_get_osfhandle(fd);
    if(native==-1)return -EBADF;
    DWORD type=GetFileType((HANDLE)native);
    if(type!=FILE_TYPE_DISK && type!=FILE_TYPE_PIPE)return -ENOTSUP;
    /* The receiving broker imports this from the authenticated peer. The
     * queued fd remains open in this process until the receiver acknowledges it. */
    attachment->kind=WIN_IPC_FILE;
    attachment->value.file=(uintptr_t)native;
  }
  return 0;
}

static int import_fd(struct luna_process_channel *c,struct win_ipc_attachment *attachment)
{
  if(attachment->nonblock>1)return -EPROTO;
  if(attachment->kind==WIN_IPC_SOCKET) {
    int fd=luna_win_ipc_import_socket(&attachment->value.socket,attachment->nonblock);
    return fd<0 ? -errno : fd;
  }
  if(attachment->kind!=WIN_IPC_FILE || !attachment->value.file)return -EPROTO;
  HANDLE file=NULL;
  if(!DuplicateHandle(c->peer,(HANDLE)attachment->value.file,GetCurrentProcess(),&file,
                      0,FALSE,DUPLICATE_SAME_ACCESS))return -win_ipc_error(GetLastError());
  DWORD type=GetFileType(file);
  if(type!=FILE_TYPE_PIPE && type!=FILE_TYPE_DISK) {
    CloseHandle(file);
    return -EPROTO;
  }
  int fd=_open_osfhandle((intptr_t)file,_O_BINARY|_O_NOINHERIT|_O_RDWR);
  if(fd<0) {
    int error=errno;
    CloseHandle(file);
    return -error;
  }
  if(attachment->nonblock && luna_fd_nonblock(fd,1)) {
    int error=errno;
    luna_fd_close(fd);
    return -error;
  }
  return fd;
}

static void win_channel_fail(struct luna_process_channel *c,int rc)
{
  if(c->error)return;
  c->error=-rc;
  CloseHandle(c->pipe);
  c->pipe=INVALID_HANDLE_VALUE;
  packets_free(c->head);
  packets_free(c->sent_head);
  c->head=c->tail=c->sent_head=c->sent_tail=NULL;
  c->queued=0;
}

static int win_write_packet(HANDLE pipe,const void *data,size_t size)
{
  DWORD written=0;
  if(!WriteFile(pipe,data,(DWORD)size,&written,NULL))
    return -win_ipc_error(GetLastError());
  /* A nonblocking message-mode pipe writes either the complete frame or zero. */
  if(!written)return 0;
  return written==size ? 1 : -EPROTO;
}

static int win_flush(struct luna_process_channel *c)
{
  if(c->ack) {
    unsigned char frame[WIN_IPC_HEADER]={'L','S','A','2'};
    put32(frame+12,c->ack);
    int rc=win_write_packet(c->pipe,frame,sizeof frame);
    if(rc<=0)return rc;
    c->ack=0;
  }
  while(c->head) {
    struct packet *p=c->head;
    int rc=win_write_packet(c->pipe,p->wire,p->size);
    if(rc<=0)return rc;
    c->head=p->next;
    if(!c->head)c->tail=NULL;
    if(!p->nfds) {
      c->queued-=p->size;
      packet_free(p);
      continue;
    }
    free(p->wire);
    p->wire=NULL;
    p->next=NULL;
    if(c->sent_tail)c->sent_tail->next=p;
    else c->sent_head=p;
    c->sent_tail=p;
  }
  return 0;
}

static int channel_send(struct luna_process_channel *c,const void *prefix,size_t prefix_size,
                        const void *data,size_t size,const int *fds,size_t nfds)
{
  size_t payload=prefix_size+size;
  size_t wire_size=WIN_IPC_HEADER+nfds*sizeof(struct win_ipc_attachment)+payload;
  pthread_mutex_lock(&c->lock);
  int rc=c->error ? -c->error : 0;
  if(!rc && c->queued+wire_size>QUEUE_MAX)rc=-ENOBUFS;
  if(!rc && nfds && c->sequence==UINT32_MAX)rc=-EOVERFLOW;
  struct packet *p=rc ? NULL : calloc(1,sizeof *p);
  if(!rc && (!p || !(p->wire=malloc(wire_size))))rc=-ENOMEM;
  if(!rc)rc=fds_copy(fds,nfds,&p->fds);
  if(!rc) {
    p->nfds=nfds;
    p->size=wire_size;
    p->sequence=nfds ? c->sequence+1 : 0;
    memcpy(p->wire,"LSP2",4);
    put32(p->wire+4,(uint32_t)payload);
    put32(p->wire+8,(uint32_t)nfds);
    put32(p->wire+12,p->sequence);
    for(size_t i=0; i<nfds && !rc; ++i) {
      struct win_ipc_attachment attachment;
      rc=export_fd(c,p->fds[i],&attachment);
      if(!rc)memcpy(p->wire+WIN_IPC_HEADER+i*sizeof attachment,&attachment,sizeof attachment);
    }
  }
  if(!rc) {
    if(nfds)c->sequence=p->sequence;
    unsigned char *dst=p->wire+wire_size-payload;
    if(prefix_size)memcpy(dst,prefix,prefix_size);
    if(size)memcpy(dst+prefix_size,data,size);
    enqueue_packet(c,p);
    rc=win_flush(c);
    if(rc)win_channel_fail(c,rc);
  } else {
    packet_free(p);
  }
  pthread_mutex_unlock(&c->lock);
  return rc;
}

static int win_read_packet(struct luna_process_channel *c)
{
  DWORD available=0,length=0;
  if(!PeekNamedPipe(c->pipe,NULL,0,NULL,&available,&length))
    return -win_ipc_error(GetLastError());
  if(!available)return 0;
  if(length<WIN_IPC_HEADER || length>WIN_IPC_MAX)return -EPROTO;
  unsigned char *frame=malloc(length);
  if(!frame)return -ENOMEM;
  DWORD got=0;
  if(!ReadFile(c->pipe,frame,length,&got,NULL) || got!=length) {
    free(frame);
    return -EPROTO;
  }
  uint32_t size=get32(frame+4),nfds=get32(frame+8),sequence=get32(frame+12);
  int rc=-EPROTO;
  if(!memcmp(frame,"LSA2",4) && length==WIN_IPC_HEADER && !size && !nfds &&
      c->sent_head && sequence>=c->sent_head->sequence && sequence<=c->sent_tail->sequence) {
    while(c->sent_head && c->sent_head->sequence<=sequence) {
      struct packet *p=c->sent_head;
      c->sent_head=p->next;
      c->queued-=p->size;
      packet_free(p);
    }
    if(!c->sent_head)c->sent_tail=NULL;
    rc=1;
  } else if(!memcmp(frame,"LSP2",4) && size<=LUNA_PROCESS_MESSAGE_MAX &&
      nfds<=LUNA_PROCESS_FD_MAX && length==WIN_IPC_HEADER+nfds*sizeof(struct win_ipc_attachment)+size &&
      (nfds ? sequence && sequence==c->received_sequence+1 : !sequence)) {
    struct packet *p=calloc(1,sizeof *p+size);
    rc=-ENOMEM;
    if(p && (!nfds || (p->fds=malloc(nfds*sizeof *p->fds)))) {
      rc=1;
      for(size_t i=0; i<nfds; ++i) {
        struct win_ipc_attachment attachment;
        memcpy(&attachment,frame+WIN_IPC_HEADER+i*sizeof attachment,sizeof attachment);
        int fd=import_fd(c,&attachment);
        if(fd<0) {
          rc=fd;
          break;
        }
        p->fds[p->nfds++]=fd;
      }
    }
    if(rc>0) {
      if(nfds)c->received_sequence=c->ack=sequence;
      p->size=size;
      if(size)memcpy(p->bytes,frame+length-size,size);
      if(c->ready_tail)c->ready_tail->next=p;
      else c->ready_head=p;
      c->ready_tail=p;
    } else {
      packet_free(p);
    }
  }
  free(frame);
  return rc;
}

static int receive_locked(struct luna_process_channel *c)
{
  int count=0;
  int rc=c->error ? -c->error : win_flush(c);
  for(unsigned n=0; !rc && n<32; ++n) {
    struct packet *tail=c->ready_tail;
    int incoming=win_read_packet(c);
    if(c->ready_tail!=tail)++count; /* Acknowledgements carry no message. */
    if(incoming<=0) {
      rc=incoming;
      break;
    }
  }
  if(!rc)rc=win_flush(c);
  if(rc)win_channel_fail(c,rc);
  return rc ? rc : count;
}

void luna_process_channel_close(struct luna_process_channel *c)
{
  if(!c)return;
  if(c->pipe!=INVALID_HANDLE_VALUE)CloseHandle(c->pipe);
  CloseHandle(c->peer);
  packets_free(c->head);
  packets_free(c->sent_head);
  packets_free(c->ready_head);
  pthread_mutex_destroy(&c->lock);
  free(c);
}

static int win_pool_job_init(struct luna_process_pool *pool)
{
  pool->job=CreateJobObjectW(NULL,NULL);
  if(!pool->job)return -win_ipc_error(GetLastError());
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits={0};
  limits.BasicLimitInformation.LimitFlags=JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  return SetInformationJobObject(pool->job,JobObjectExtendedLimitInformation,&limits,sizeof limits)
    ? 0 : -win_ipc_error(GetLastError());
}

static int win_pipe_pair(HANDLE ends[2])
{
  unsigned char random[16];
  wchar_t hex[33],name[96];
  if(luna_os_random(random,sizeof random))return -EIO;
  for(unsigned i=0; i<sizeof random; ++i) {
    hex[2*i]=L"0123456789abcdef"[random[i]>>4];
    hex[2*i+1]=L"0123456789abcdef"[random[i]&15];
  }
  hex[32]=0;
  swprintf(name,sizeof name/sizeof *name,L"\\\\.\\pipe\\lunaria-guest-%lu-%ls",
           (unsigned long)GetCurrentProcessId(),hex);
  HANDLE server=CreateNamedPipeW(name,PIPE_ACCESS_DUPLEX|FILE_FLAG_FIRST_PIPE_INSTANCE,
    PIPE_TYPE_MESSAGE|PIPE_READMODE_MESSAGE|PIPE_WAIT|PIPE_REJECT_REMOTE_CLIENTS,
    1,(DWORD)WIN_IPC_MAX,(DWORD)WIN_IPC_MAX,0,NULL);
  if(server==INVALID_HANDLE_VALUE)return -win_ipc_error(GetLastError());
  SECURITY_ATTRIBUTES inherit={sizeof inherit,NULL,TRUE};
  HANDLE client=CreateFileW(name,GENERIC_READ|GENERIC_WRITE,0,&inherit,OPEN_EXISTING,0,NULL);
  int rc=0;
  if(client==INVALID_HANDLE_VALUE)rc=-win_ipc_error(GetLastError());
  else if(!ConnectNamedPipe(server,NULL) && GetLastError()!=ERROR_PIPE_CONNECTED)
    rc=-win_ipc_error(GetLastError());
  ULONG pid=0;
  if(!rc && (!GetNamedPipeClientProcessId(server,&pid) || pid!=GetCurrentProcessId()))rc=-EACCES;
  if(rc) {
    if(client!=INVALID_HANDLE_VALUE)CloseHandle(client);
    CloseHandle(server);
    return rc;
  }
  ends[0]=server;
  ends[1]=client;
  return 0;
}

static wchar_t *win_ipc_widen(const char *text)
{
  int size=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,text,-1,NULL,0);
  if(!size)return NULL;
  wchar_t *wide=malloc((size_t)size*sizeof *wide);
  if(wide && !MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,text,-1,wide,size)) {
    free(wide);
    wide=NULL;
  }
  return wide;
}

static bool win_env_key(const wchar_t *entry,const wchar_t *key)
{
  size_t length=wcslen(key);
  return !_wcsnicmp(entry,key,length) && entry[length]==L'=';
}
static int win_env_order(const void *a,const void *b)
{
  return _wcsicmp(*(const wchar_t *const *)a,*(const wchar_t *const *)b);
}

static wchar_t *win_child_environment(const char *name,uint32_t pid,uint32_t parent,HANDLE control)
{
  wchar_t *process=win_ipc_widen(name);
  if(!process)return NULL;
  wchar_t pname[NAME_MAX_BYTES+32],tid[64],ppid[64],handle[64];
  int named=swprintf(pname,sizeof pname/sizeof *pname,L"ANDROID_PROCESS_NAME=%ls",process);
  free(process);
  if(named<0)return NULL;
  swprintf(tid,sizeof tid/sizeof *tid,L"LUNARIA_GUEST_TID_BASE=%u",pid);
  swprintf(ppid,sizeof ppid/sizeof *ppid,L"LUNARIA_GUEST_PPID=%u",parent);
  swprintf(handle,sizeof handle/sizeof *handle,WIN_IPC_PIPE_ENV L"=%llx",
           (unsigned long long)(uintptr_t)control);
  wchar_t *env=GetEnvironmentStringsW();
  if(!env)return NULL;
  size_t count=0;
  for(wchar_t *entry=env; *entry; entry+=wcslen(entry)+1)++count;
  const wchar_t **entries=malloc((count+4)*sizeof *entries);
  wchar_t *block=NULL;
  if(entries) {
    count=0;
    for(wchar_t *entry=env; *entry; entry+=wcslen(entry)+1) {
      if(win_env_key(entry,L"ANDROID_PROCESS_NAME") || win_env_key(entry,L"LUNARIA_GUEST_TID_BASE") ||
          win_env_key(entry,L"LUNARIA_GUEST_PPID") || win_env_key(entry,WIN_IPC_PIPE_ENV))continue;
      entries[count++]=entry;
    }
    entries[count++]=pname;
    entries[count++]=tid;
    entries[count++]=ppid;
    entries[count++]=handle;
    qsort(entries,count,sizeof *entries,win_env_order);
    size_t length=1;
    for(size_t i=0; i<count; ++i)length+=wcslen(entries[i])+1;
    block=malloc(length*sizeof *block);
    if(block) {
      wchar_t *at=block;
      for(size_t i=0; i<count; ++i) {
        size_t n=wcslen(entries[i])+1;
        memcpy(at,entries[i],n*sizeof *at);
        at+=n;
      }
      *at=0;
    }
    free(entries);
  }
  FreeEnvironmentStringsW(env);
  return block;
}

static HANDLE win_inherit_standard(DWORD id)
{
  HANDLE original=GetStdHandle(id),copy=NULL;
  if(original && original!=INVALID_HANDLE_VALUE &&
      DuplicateHandle(GetCurrentProcess(),original,GetCurrentProcess(),&copy,0,TRUE,
                      DUPLICATE_SAME_ACCESS))return copy;
  SECURITY_ATTRIBUTES inherit={sizeof inherit,NULL,TRUE};
  return CreateFileW(L"NUL",id==STD_INPUT_HANDLE ? GENERIC_READ : GENERIC_WRITE,
                     FILE_SHARE_READ|FILE_SHARE_WRITE,&inherit,OPEN_EXISTING,0,NULL);
}

static int spawn_child(struct luna_process_pool *pool,const char *name,struct child **out)
{
  if(pool->next_pid>PID_LIMIT-PID_STRIDE)return -EAGAIN;
  if(strcmp(pool->mode,"--service-process-arm64") && strcmp(pool->mode,"--service-process-arm32"))
    return -EINVAL;
  struct child *child=calloc(1,sizeof *child);
  if(!child)return -ENOMEM;
  child->name=strdup(name);
  HANDLE ends[2]={INVALID_HANDLE_VALUE,INVALID_HANDLE_VALUE};
  int rc=child->name ? win_pipe_pair(ends) : -ENOMEM;
  if(rc)goto fail;

  wchar_t *exe=win_ipc_widen(pool->executable);
  wchar_t *mode=win_ipc_widen(pool->mode);
  wchar_t *env=win_child_environment(name,pool->next_pid,pool->parent_pid,ends[1]);
  size_t length=exe && mode ? wcslen(exe)+wcslen(mode)+8 : 0;
  wchar_t *command=length ? malloc(length*sizeof *command) : NULL;
  if(!env || !command)rc=-ENOMEM;
  if(!rc && swprintf(command,length,L"\"%ls\" %ls 3",exe,mode)<0)rc=-EINVAL;

  HANDLE inherited[]={ends[1],INVALID_HANDLE_VALUE,INVALID_HANDLE_VALUE,INVALID_HANDLE_VALUE};
  DWORD standard[]={STD_INPUT_HANDLE,STD_OUTPUT_HANDLE,STD_ERROR_HANDLE};
  for(unsigned i=0; i<3 && !rc; ++i) {
    inherited[i+1]=win_inherit_standard(standard[i]);
    if(inherited[i+1]==INVALID_HANDLE_VALUE)rc=-win_ipc_error(GetLastError());
  }
  STARTUPINFOEXW startup={0};
  startup.StartupInfo.cb=sizeof startup;
  startup.StartupInfo.dwFlags=STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput=inherited[1];
  startup.StartupInfo.hStdOutput=inherited[2];
  startup.StartupInfo.hStdError=inherited[3];
  SIZE_T bytes=0;
  InitializeProcThreadAttributeList(NULL,1,0,&bytes);
  LPPROC_THREAD_ATTRIBUTE_LIST attributes=bytes ? malloc(bytes) : NULL;
  bool ready=false;
  if(!rc && !attributes)rc=-ENOMEM;
  if(!rc && !(ready=InitializeProcThreadAttributeList(attributes,1,0,&bytes)!=0))
    rc=-win_ipc_error(GetLastError());
  if(!rc && !UpdateProcThreadAttribute(attributes,0,PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                      inherited,sizeof inherited,NULL,NULL))
    rc=-win_ipc_error(GetLastError());
  startup.lpAttributeList=attributes;
  PROCESS_INFORMATION process={0};
  if(!rc && !CreateProcessW(exe,command,NULL,NULL,TRUE,
      CREATE_SUSPENDED|CREATE_NO_WINDOW|EXTENDED_STARTUPINFO_PRESENT|CREATE_UNICODE_ENVIRONMENT,
      env,NULL,&startup.StartupInfo,&process))rc=-win_ipc_error(GetLastError());
  if(ready)DeleteProcThreadAttributeList(attributes);
  free(attributes);
  for(unsigned i=1; i<=3; ++i)if(inherited[i]!=INVALID_HANDLE_VALUE)CloseHandle(inherited[i]);
  free(exe);
  free(mode);
  free(command);
  free(env);
  CloseHandle(ends[1]);
  ends[1]=INVALID_HANDLE_VALUE;

  if(!rc && !AssignProcessToJobObject(pool->job,process.hProcess))
    rc=-win_ipc_error(GetLastError());
  if(!rc) {
    HANDLE peer=NULL;
    if(!DuplicateHandle(GetCurrentProcess(),process.hProcess,GetCurrentProcess(),&peer,
                       PROCESS_DUP_HANDLE,FALSE,0))rc=-win_ipc_error(GetLastError());
    else {
      child->channel=win_channel_open(ends[0],peer,process.dwProcessId);
      ends[0]=INVALID_HANDLE_VALUE;
      if(!child->channel)rc=-errno;
    }
  }
  if(!rc && ResumeThread(process.hThread)==(DWORD)-1)rc=-win_ipc_error(GetLastError());
  if(process.hThread)CloseHandle(process.hThread);
  if(rc) {
    if(process.hProcess) {
      TerminateProcess(process.hProcess,1);
      WaitForSingleObject(process.hProcess,2000);
      CloseHandle(process.hProcess);
    }
    goto fail;
  }
  child->handle=process.hProcess;
  child->host_pid=process.dwProcessId;
  child->guest_pid=pool->next_pid;
  pool->next_pid+=PID_STRIDE;
  child->next=pool->children;
  pool->children=child;
  *out=child;
  return 0;
fail:
  if(ends[0]!=INVALID_HANDLE_VALUE)CloseHandle(ends[0]);
  if(ends[1]!=INVALID_HANDLE_VALUE)CloseHandle(ends[1]);
  luna_process_channel_close(child->channel);
  free(child->name);
  free(child);
  return rc;
}

/* The Windows component pool keeps its own child lifecycle records. The
 * Linux system-wide Android process registry is separate from this transport. */
int luna_process_state_open(const char *directory) { (void)directory; return -ENOSYS; }
int luna_process_state_publish(const struct luna_process_info *info) { (void)info; return -ENOSYS; }
int luna_process_state_list(struct luna_process_info **out,size_t *count)
{
  if(out)*out=NULL;
  if(count)*count=0;
  return -ENOSYS;
}
#else
struct luna_process_channel *luna_process_channel_open(int fd)
{
  if(fd<0) {
    errno=EBADF;
    return NULL;
  }
  int flags=fcntl(fd,F_GETFL),cloexec=fcntl(fd,F_GETFD);
  if(flags<0 || cloexec<0 || fcntl(fd,F_SETFL,flags|O_NONBLOCK)<0 ||
      fcntl(fd,F_SETFD,cloexec|FD_CLOEXEC)<0) {
    int e=errno;
    close(fd);
    errno=e;
    return NULL;
  }
  struct luna_process_channel *c=calloc(1,sizeof *c);
  if(!c) {
    close(fd);
    return NULL;
  }
  int e=pthread_mutex_init(&c->lock,NULL);
  if(e) {
    close(fd);
    free(c);
    errno=e;
    return NULL;
  }
  c->fd=fd;
  return c;
}
/* The channel lock serializes both direct writes and queued retries.
 * Zero means the socket would block, negative values are errors. */
static ssize_t send_parts(int fd,struct iovec *parts,size_t count,const int *fds,size_t nfds)
{
  struct msghdr msg={.msg_iov=parts,.msg_iovlen=count};
  union {
    struct cmsghdr align;
    unsigned char bytes[CMSG_SPACE(LUNA_PROCESS_FD_MAX*sizeof(int))];
  } control;
  if(nfds) {
    msg.msg_control=control.bytes;
    msg.msg_controllen=CMSG_SPACE(nfds*sizeof(int));
    memset(control.bytes,0,msg.msg_controllen);
    struct cmsghdr *h=CMSG_FIRSTHDR(&msg);
    h->cmsg_level=SOL_SOCKET;
    h->cmsg_type=SCM_RIGHTS;
    h->cmsg_len=CMSG_LEN(nfds*sizeof(int));
    memcpy(CMSG_DATA(h),fds,nfds*sizeof(int));
  }
  ssize_t n;
  do n=sendmsg(fd,&msg,MSG_NOSIGNAL); while(n<0 && errno==EINTR);
  if(n<0 && (errno==EAGAIN || errno==EWOULDBLOCK))return 0;
  return n>0 ? n : n<0 ? -errno : -EPIPE;
}
static int flush(struct luna_process_channel *c)
{
  while(c->head) {
    struct packet *p=c->head;
    struct iovec vec={p->bytes+p->offset,p->size-p->offset};
    ssize_t n=send_parts(c->fd,&vec,1,p->fds,p->nfds);
    if(n<=0)return (int)n;
    /* Rights accompany the first byte only, including a partial send. */
    fds_free(p->fds,p->nfds);
    p->fds=NULL;
    p->nfds=0;
    p->offset+=(size_t)n;
    c->queued-=(size_t)n;
    if(p->offset==p->size) {
      c->head=p->next;
      if(!c->head)c->tail=NULL;
      free(p);
    }
  }
  return 0;
}

/* The caller holds the channel lock. Never overtake a pending frame. */
static int send_frame(struct luna_process_channel *c,struct iovec *parts,size_t count,
                      size_t total,const int *fds,size_t nfds)
{
  if(c->error)return -c->error;
  if(total>QUEUE_MAX-c->queued)return -ENOBUFS;
  int rc=flush(c);
  if(rc) {
    c->error=-rc;
    return rc;
  }
  ssize_t n=c->head ? 0 : send_parts(c->fd,parts,count,fds,nfds);
  if(n<0) {
    /* An invalid caller descriptor does not break the channel. */
    if(n!=-EBADF)c->error=(int)-n;
    return (int)n;
  }
  size_t sent=(size_t)n;
  if(sent==total)return 0;

  /* Only the unsent suffix must outlive the caller's buffers. */
  struct packet *p=malloc(sizeof *p+total-sent);
  if(!p) {
    if(sent) {
      /* A partial frame cannot be followed by another header. */
      c->error=ENOMEM;
      shutdown(c->fd,SHUT_WR);
    }
    return -ENOMEM;
  }
  *p=(struct packet){.size=total-sent};
  if(!sent && nfds) {
    rc=fds_copy(fds,nfds,&p->fds);
    if(rc) { free(p); return rc; }
    p->nfds=nfds;
  }
  unsigned char *dst=p->bytes;
  for(size_t i=0; i<count; ++i) {
    size_t len=parts[i].iov_len;
    if(sent>=len) { sent-=len; continue; }
    memcpy(dst,(unsigned char *)parts[i].iov_base+sent,len-sent);
    dst+=len-sent;
    sent=0;
  }
  enqueue_packet(c,p);
  return 0;
}

static int channel_send(struct luna_process_channel *c,const void *prefix,size_t prefix_size,
                        const void *data,size_t size,const int *fds,size_t nfds)
{
  unsigned char header[8]={'L','S','P','1'};
  put32(header+4,(uint32_t)(prefix_size+size));
  struct iovec parts[3]={{header,sizeof header}};
  size_t count=1, total=sizeof header+prefix_size+size;
  if(prefix_size)parts[count++]=(struct iovec){(void *)prefix,prefix_size};
  if(size)parts[count++]=(struct iovec){(void *)data,size};

  pthread_mutex_lock(&c->lock);
  int rc=send_frame(c,parts,count,total,fds,nfds);
  pthread_mutex_unlock(&c->lock);
  return rc;
}
static int receive_locked(struct luna_process_channel *c)
{
  int count=0;
  int rc=c->error ? -c->error : flush(c);
  while(!rc && count<32) {
    unsigned char *to;
    size_t left;
    if(c->header_size<8) {
      to=c->header+c->header_size;
      left=8-c->header_size;
    }
    else {
      if(!c->incoming) {
        uint32_t size=get32(c->header+4);
        if(memcmp(c->header,"LSP1",4) || size>LUNA_PROCESS_MESSAGE_MAX) {
          rc=-EPROTO;
          break;
        }
        c->incoming=malloc(sizeof *c->incoming+size);
        if(!c->incoming) {
          rc=-ENOMEM;
          break;
        }
        *c->incoming=(struct packet){.size=size};
        if(c->incoming_nfds) {
          c->incoming->fds=malloc(c->incoming_nfds*sizeof(int));
          if(!c->incoming->fds) {
            rc=-ENOMEM;
            break;
          }
          memcpy(c->incoming->fds,c->incoming_fds,c->incoming_nfds*sizeof(int));
          c->incoming->nfds=c->incoming_nfds;
          c->incoming_nfds=0;
        }
      }
      to=c->incoming->bytes+c->incoming->offset;
      left=c->incoming->size-c->incoming->offset;
      if(!left) {
        if(c->ready_tail)c->ready_tail->next=c->incoming;
        else c->ready_head=c->incoming;
        c->ready_tail=c->incoming;
        c->incoming=NULL;
        c->header_size=0;
        ++count;
        continue;
      }
    }
    struct iovec vec= {to,left};
    struct msghdr msg= {0};
    msg.msg_iov=&vec;
    msg.msg_iovlen=1;
    union {
      struct cmsghdr align;
      unsigned char bytes[CMSG_SPACE(LUNA_PROCESS_FD_MAX*sizeof(int))];
    } control;
    msg.msg_control=control.bytes;
    msg.msg_controllen=sizeof control.bytes;
    ssize_t n=recvmsg(c->fd,&msg,MSG_CMSG_CLOEXEC);
    if(n<0 && errno==EINTR)continue;
    if(n<0 && (errno==EAGAIN || errno==EWOULDBLOCK))break;
    if(n<=0) {
      rc=n<0 ? -errno : (c->header_size || c->incoming ? -EPROTO : -EPIPE);
      break;
    }
    bool bad=(msg.msg_flags&MSG_CTRUNC)!=0;
    for(struct cmsghdr *h=CMSG_FIRSTHDR(&msg); h; h=CMSG_NXTHDR(&msg,h)) {
      if(h->cmsg_level!=SOL_SOCKET || h->cmsg_type!=SCM_RIGHTS)continue;
      if(h->cmsg_len<CMSG_LEN(0)) {
        bad=true;
        continue;
      }
      size_t bytes=h->cmsg_len-CMSG_LEN(0),count=bytes/sizeof(int);
      if(bytes%sizeof(int))bad=true;
      for(size_t i=0; i<count; ++i) {
        int fd;
        memcpy(&fd,(unsigned char *)CMSG_DATA(h)+i*sizeof fd,sizeof fd);
        if(c->header_size || c->incoming || c->incoming_nfds>=LUNA_PROCESS_FD_MAX) {
          close(fd);
          bad=true;
        }
        else c->incoming_fds[c->incoming_nfds++]=fd;
      }
    }
    if(bad) {
      rc=-EPROTO;
      break;
    }
    if(c->header_size<8)c->header_size+=(size_t)n;
    else c->incoming->offset+=(size_t)n;
  }
  if(rc)c->error=-rc;
  return rc ? rc : count;
}
void luna_process_channel_close(struct luna_process_channel *c)
{
  if(!c)return;
  close(c->fd);
  packets_free(c->head);
  packets_free(c->ready_head);
  packet_free(c->incoming);
  for(size_t i=0; i<c->incoming_nfds; ++i)close(c->incoming_fds[i]);
  pthread_mutex_destroy(&c->lock);
  free(c);
}
static bool env_key(const char *entry,const char *name)
{
  size_t n=strlen(name);
  return !strncmp(entry,name,n) && entry[n]=='=';
}
/* The fallback envp points into the same packed strings sent to the zygote. */
struct spawn_request {
  char *data;
  size_t size;
  char *env[];
};
static struct spawn_request *spawn_request(char *const *args,const char *name,uint32_t pid,
                                           uint32_t parent,uint32_t uid,bool host)
{
  size_t argc=0,n=0,bytes=0;
  while(args[argc]) {
    if(__builtin_add_overflow(bytes,strlen(args[argc++])+1,&bytes))return NULL;
  }
  while(environ[n]) {
    if(__builtin_add_overflow(bytes,strlen(environ[n++])+1,&bytes))return NULL;
  }
  /* Header, process name and three decimal uint32_t assignments. */
  size_t total=sizeof(struct spawn_request)+12+sizeof "ANDROID_PROCESS_NAME="+3*64;
  if(__builtin_add_overflow(total,strlen(name),&total) ||
     __builtin_add_overflow(total,bytes,&total) ||
     (n+5)>(SIZE_MAX-total)/sizeof(char *))return NULL;
  struct spawn_request *r=malloc(total+(n+5)*sizeof(char *));
  if(!r)return NULL;
  r->data=(char *)(r->env+n+5);
  char *at=r->data+12;
  for(size_t i=0; i<argc; ++i)at=stpcpy(at,args[i])+1;
  size_t count=0;
  for(size_t i=0; i<n; ++i) {
    const char *entry=environ[i];
    if(!entry)break;
    if(host && (env_key(entry,"LUNARIA_LAUNCH_ACTIVITY") || env_key(entry,"LUNARIA_TOUCH_TEST") ||
                env_key(entry,"LUNARIA_TOUCH_FIFO") || env_key(entry,"LUNARIA_PLAY")))continue;
    if(env_key(entry,"ANDROID_PROCESS_NAME") || env_key(entry,"LUNARIA_GUEST_TID_BASE") ||
        env_key(entry,"LUNARIA_GUEST_PPID") || env_key(entry,"LUNARIA_GUEST_UID"))continue;
    r->env[count++]=at;
    size_t len=strlen(entry)+1;
    if(len>bytes-(size_t)(at-(r->data+12))) {
      free(r);
      return NULL;
    }
    memcpy(at,entry,len);
    at+=len;
  }
  r->env[count++]=at;
  at=stpcpy(stpcpy(at,"ANDROID_PROCESS_NAME="),name)+1;
  r->env[count++]=at;
  at+=snprintf(at,64,"LUNARIA_GUEST_TID_BASE=%u",pid)+1;
  r->env[count++]=at;
  at+=snprintf(at,64,"LUNARIA_GUEST_PPID=%u",parent)+1;
  if(uid) {
    r->env[count++]=at;
    at+=snprintf(at,64,"LUNARIA_GUEST_UID=%u",uid)+1;
  }
  r->env[count]=NULL;
  r->size=(size_t)(at-r->data);
  uint32_t header[3]={(uint32_t)(r->size-4),(uint32_t)argc,(uint32_t)count};
  memcpy(r->data,header,sizeof header);
  return r;
}

/* ── zygote client ───────────────────────────────────────────────────────────────────────────────────────
 * One zygote per process (see zygote_serve in loader.c) holds an arm64 guest built up to the point where the
 * package matters, and forks a component host from it in a few milliseconds instead of building it again.
 * It is optional: any failure here falls back to posix_spawn of the executable. */
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0   /* macOS: SIGPIPE is ignored instead; it has no AF_UNIX SOCK_SEQPACKET either, so the zygote stays off there */
#endif
struct zygote_reply { char type; int32_t a, b; };
static struct {
  pthread_mutex_t lock;
  pid_t pid;
  int sock;
  bool failed;
  struct { pid_t pid; int status; } exits[256];
  unsigned exit_count;
} g_zy = {PTHREAD_MUTEX_INITIALIZER, 0, -1, false, {{0,0}}, 0};

static void zy_note_exit(pid_t pid,int status)
{
  if(g_zy.exit_count==sizeof g_zy.exits/sizeof g_zy.exits[0]) {
    memmove(g_zy.exits,g_zy.exits+1,sizeof g_zy.exits-sizeof g_zy.exits[0]);
    --g_zy.exit_count;
  }
  g_zy.exits[g_zy.exit_count].pid=pid;
  g_zy.exits[g_zy.exit_count++].status=status;
}
/* Read one reply, waiting up to timeout_ms.  Returns 1 on a message, 0 on timeout, -1 on EOF/error. */
static int zy_read(struct zygote_reply *r,int timeout_ms)
{
  struct pollfd pfd={g_zy.sock,POLLIN,0};
  int n;
  do n=poll(&pfd,1,timeout_ms); while(n<0 && errno==EINTR);
  if(n<=0)return n;
  /* A byte stream (macOS has no AF_UNIX SOCK_SEQPACKET): replies are fixed-size and sent whole. */
  size_t have=0;
  while(have<sizeof *r) {
    ssize_t got=recv(g_zy.sock,(char *)r+have,sizeof *r-have,0);
    if(got<0 && errno==EINTR)continue;
    if(got<=0)return -1;
    have+=(size_t)got;
  }
  return 1;
}
static void zy_drain(void)
{
  struct zygote_reply r;
  int n;
  while(g_zy.sock>=0 && (n=zy_read(&r,0))>0)
    if(r.type=='X')zy_note_exit((pid_t)r.a,r.b);
}
static void zy_disable(void)
{
  if(g_zy.sock>=0)close(g_zy.sock);
  g_zy.sock=-1;
  g_zy.failed=true;
}
static bool zy_env_skipped(const char *e)
{
  /* The zygote must not learn about any package: that is what its children are told. */
  return !strncmp(e,"ANDROID_",8) || !strncmp(e,"LUNARIA_GUEST_",14);
}
/* Start the zygote on first use.  Caller holds g_zy.lock. */
static bool zy_ensure(const char *exe)
{
  if(g_zy.sock>=0)return true;
  if(g_zy.failed || getenv("LUNARIA_NO_ZYGOTE"))return false;
  int sv[2];
  if(socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,sv)<0) {
    g_zy.failed=true;
    return false;
  }
  posix_spawn_file_actions_t actions;
  bool ok=posix_spawn_file_actions_init(&actions)==0;
  size_t n=0;
  while(environ[n])++n;
  char **env=calloc(n+1,sizeof *env);
  char sock_fd[]="3";
  char *args[]={(char *)exe,"--zygote-arm64",sock_fd,NULL};
  if(ok && env) {
    size_t at=0;
    for(size_t i=0; i<n; ++i)if(!zy_env_skipped(environ[i]))env[at++]=environ[i];
    int source=fcntl(sv[1],F_DUPFD_CLOEXEC,4);
    ok=source>=0 && !posix_spawn_file_actions_adddup2(&actions,source,3);
    if(ok)ok=!posix_spawn(&g_zy.pid,exe,&actions,NULL,args,env);
    if(source>=0)close(source);
  } else ok=false;
  free(env);
  posix_spawn_file_actions_destroy(&actions);
  close(sv[1]);
  if(!ok) {
    close(sv[0]);
    g_zy.failed=true;
    return false;
  }
  g_zy.sock=sv[0];
  struct zygote_reply r;
  int got;
  do got=zy_read(&r,60000); while(got>0 && r.type!='R');
  if(got<=0) {
    kill(g_zy.pid,SIGKILL);
    waitpid(g_zy.pid,NULL,0);
    zy_disable();
    return false;
  }
  return true;
}
/* The descriptor becomes the child's control fd 3. */
static int zy_spawn(const char *exe,const struct spawn_request *request,int control,pid_t *pid)
{
  pthread_mutex_lock(&g_zy.lock);
  int rc=ENOTSUP;
  if(request->size-4 >= (1u<<18) || !zy_ensure(exe))goto out;
  char *buffer=request->data;
  size_t size=request->size;
  char control_buffer[CMSG_SPACE(sizeof(int))];
  memset(control_buffer,0,sizeof control_buffer);
  struct iovec iov={buffer,size};
  struct msghdr msg={0};
  msg.msg_iov=&iov;
  msg.msg_iovlen=1;
  msg.msg_control=control_buffer;
  msg.msg_controllen=sizeof control_buffer;
  struct cmsghdr *c=CMSG_FIRSTHDR(&msg);
  c->cmsg_level=SOL_SOCKET;
  c->cmsg_type=SCM_RIGHTS;
  c->cmsg_len=CMSG_LEN(sizeof control);
  memcpy(CMSG_DATA(c),&control,sizeof control);
  /* The descriptor travels with the first byte; the rest of a long request follows as plain data. */
  ssize_t sent;
  size_t done=0;
  do sent=sendmsg(g_zy.sock,&msg,MSG_NOSIGNAL); while(sent<0 && errno==EINTR);
  while(sent>0 && (done+=(size_t)sent)<size) {
    do sent=send(g_zy.sock,buffer+done,size-done,MSG_NOSIGNAL); while(sent<0 && errno==EINTR);
  }
  if(sent<=0) {
    zy_disable();
    goto out;
  }
  struct zygote_reply r;
  int got;
  do {
    got=zy_read(&r,10000);
    if(got>0 && r.type=='X')zy_note_exit((pid_t)r.a,r.b);
  } while(got>0 && r.type!='P');
  if(got<=0) {
    zy_disable();
    goto out;
  }
  if(r.a<0) {
    rc=-r.a;
    goto out;
  }
  *pid=(pid_t)r.a;
  rc=0;
out:
  pthread_mutex_unlock(&g_zy.lock);
  return rc;
}
/* The exit status of a zygote child once reported; false while it runs. */
static bool zy_exit(pid_t pid,int *status)
{
  pthread_mutex_lock(&g_zy.lock);
  zy_drain();
  bool found=false;
  for(unsigned i=0; i<g_zy.exit_count; ++i) {
    if(g_zy.exits[i].pid!=pid)continue;
    *status=g_zy.exits[i].status;
    memmove(g_zy.exits+i,g_zy.exits+i+1,(g_zy.exit_count-i-1)*sizeof g_zy.exits[0]);
    --g_zy.exit_count;
    found=true;
    break;
  }
  /* A zygote that is gone reports nothing more; its children are then judged by whether they still exist. */
  if(!found && g_zy.sock<0 && kill(pid,0)<0 && errno==ESRCH) {
    *status=0;
    found=true;
  }
  pthread_mutex_unlock(&g_zy.lock);
  return found;
}

static int spawn_child(struct luna_process_pool *pool,const char *name,struct child **out)
{
  if(pool->next_pid>PID_LIMIT-PID_STRIDE)return -EAGAIN;
  struct child *child=calloc(1,sizeof *child);
  if(!child)return -ENOMEM;
  child->name=strdup(name);
  if(!child->name) {
    free(child);
    return -ENOMEM;
  }
  int fds[2];
  if(socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,fds)<0) {
    int e=errno;
    free(child->name);
    free(child);
    return -e;
  }
  /* dup2's source must survive replacement of the protocol's fixed fd 3. */
  int source=fcntl(fds[1],F_DUPFD_CLOEXEC,4);
  if(source<0) {
    int e=errno;
    close(fds[0]);
    close(fds[1]);
    free(child->name);
    free(child);
    return -e;
  }
  posix_spawn_file_actions_t actions;
  int rc=posix_spawn_file_actions_init(&actions);
  bool initialized=rc==0;
  if(!rc)rc=posix_spawn_file_actions_adddup2(&actions,source,3);
#if defined(__GLIBC__)
#if __GLIBC_PREREQ(2,34)
#define LUNA_HAVE_SPAWN_CLOSEFROM 1
#endif
#endif
#ifdef LUNA_HAVE_SPAWN_CLOSEFROM
  if(!rc)rc=posix_spawn_file_actions_addclosefrom_np(&actions,4);
#else
  /* This path must not leak the live VM's files/sockets into another VM. */
  if(!rc)rc=ENOTSUP;
#endif
  const char *owner=getenv("ANDROID_PACKAGE_NAME"),*profile="default";
  /* A peer system package owns its own app data, rather than another game's
   * account profile. This package's own secondary processes still share it. */
  size_t owner_length=owner ? strlen(owner) : 0;
  if(owner_length && !strncmp(name,owner,owner_length) && (!name[owner_length] || name[owner_length]==':')) {
    const char *current=getenv("LUNARIA_PROFILE");
    if(current && *current)profile=current;
  } else if(!strcmp(name,"com.google.android.gms") || !strcmp(name,"com.android.vending") || !strcmp(name,"com.google.android.gsf"))
    profile=luna_google_profile_current();
  if(pool->profile)profile=pool->profile;
  char *module_args[]= {pool->executable,pool->mode,"3",NULL};
  char *host_args[]= {pool->executable,"--service-host","--profile",(char *)profile,pool->host_apk,NULL};
  char **args=pool->host_apk ? host_args : module_args;
  struct spawn_request *request=rc ? NULL : spawn_request(args,name,pool->next_pid,pool->parent_pid,
                                                         pool->guest_uid,pool->host_apk!=NULL);
  if(!request && !rc)rc=ENOMEM;
  /* A host's architecture is only known once its APK is read, so every host may start from the zygote (an
   * arm32 one re-executes itself); a module process names its architecture. */
  if(!rc && (pool->host_apk || strstr(pool->mode,"arm64"))) {
    pid_t forked=0;
    if(zy_spawn(pool->executable,request,source,&forked)==0) {
      child->host_pid=forked;
      child->zygoted=true;
    }
  }
  if(!rc && !child->zygoted)rc=posix_spawn(&child->host_pid,pool->executable,&actions,NULL,args,request->env);
  if(initialized)posix_spawn_file_actions_destroy(&actions);
  free(request);
  close(source);
  close(fds[1]);
  if(rc) {
    close(fds[0]);
    free(child->name);
    free(child);
    return -rc;
  }
  child->guest_pid=pool->next_pid;
  pool->next_pid+=PID_STRIDE;
  child->channel=luna_process_channel_open(fds[0]);
  if(!child->channel) {
    int e=errno;
    kill(child->host_pid,SIGKILL);
    if(!child->zygoted)while(waitpid(child->host_pid,NULL,0)<0 && errno==EINTR) {}
    free(child->name);
    free(child);
    return -e;
  }
  child->next=pool->children;
  pool->children=child;
  *out=child;
  return 0;
}
#endif

int luna_process_channel_send_prefixed(struct luna_process_channel *c,const void *prefix,size_t prefix_size,
                                       const void *data,size_t size,const int *fds,size_t nfds)
{
  if(!c || (!prefix && prefix_size) || (!data && size) || (nfds && !fds) || nfds>LUNA_PROCESS_FD_MAX)return -EINVAL;
  if(prefix_size>LUNA_PROCESS_MESSAGE_MAX || size>LUNA_PROCESS_MESSAGE_MAX-prefix_size)return -EMSGSIZE;
  return channel_send(c,prefix,prefix_size,data,size,fds,nfds);
}
int luna_process_channel_send_fds(struct luna_process_channel *c,const void *data,size_t size,const int *fds,size_t nfds)
{
  return luna_process_channel_send_prefixed(c,NULL,0,data,size,fds,nfds);
}
int luna_process_channel_send(struct luna_process_channel *c,const void *data,size_t size)
{
  return luna_process_channel_send_fds(c,data,size,NULL,0);
}

int luna_process_channel_tick(struct luna_process_channel *c,luna_process_message_fn callback,void *user)
{
  if(!c)return -EINVAL;
  pthread_mutex_lock(&c->lock);
  int rc=receive_locked(c);
  /* Leave later packets visible to a nested Binder pump. */
  int delivered=0;
  while(c->ready_head && delivered<32) {
    struct packet *p=c->ready_head;
    c->ready_head=p->next;
    if(!c->ready_head)c->ready_tail=NULL;
    pthread_mutex_unlock(&c->lock);
    struct fd_scope saved=current_fds;
    current_fds=(struct fd_scope){p->fds,p->nfds};
    if(callback)callback(user,p->bytes,p->size);
    current_fds=saved;
    packet_free(p);
    ++delivered;
    pthread_mutex_lock(&c->lock);
  }
  pthread_mutex_unlock(&c->lock);
#ifdef _WIN32
  if(rc>=0)return delivered;
#endif
  return rc;
}

struct luna_process_pool *luna_process_pool_open(const char *exe,const char *mode,uint32_t parent,uint32_t first)
{
  if(!exe || !*exe || !mode || !*mode || !parent || parent>PID_LIMIT-PID_STRIDE || first<parent+PID_STRIDE || first>PID_LIMIT-PID_STRIDE) {
    errno=EINVAL;
    return NULL;
  }
  struct luna_process_pool *pool=calloc(1,sizeof *pool);
  if(!pool)return NULL;
  pool->executable=strdup(exe);
  pool->mode=strdup(mode);
  pool->parent_pid=parent;
  pool->next_pid=first;
  /* Processes of the same app share its uid (android:process only changes the
   * process name); Binder security policies such as gRPC's internalOnly()
   * compare the caller's uid with Process.myUid(). */
  pool->guest_uid=(uint32_t)arm_exec_guest_uid();
  int rc=pthread_mutex_init(&pool->lock,NULL);
  if(!pool->executable || !pool->mode || rc) {
    if(!rc)pthread_mutex_destroy(&pool->lock);
    free(pool->executable);
    free(pool->mode);
    free(pool);
    errno=rc ? rc : ENOMEM;
    return NULL;
  }
#ifdef _WIN32
  int job_error=win_pool_job_init(pool);
  if(job_error) {
    luna_process_pool_close(pool);
    errno=-job_error;
    return NULL;
  }
#endif
  return pool;
}
struct luna_process_pool *luna_process_pool_open_host(const char *exe,const char *apk,uint32_t uid,uint32_t parent,uint32_t first)
{
#ifdef _WIN32
  /* This backend hosts secondary components inside the same APK/profile. */
  (void)exe; (void)apk; (void)uid; (void)parent; (void)first;
  errno=ENOTSUP;
  return NULL;
#else
  if(!apk || !*apk) {
    errno=EINVAL;
    return NULL;
  }
  struct luna_process_pool *pool=luna_process_pool_open(exe,"--service-host",parent,first);
  if(!pool)return NULL;
  pool->guest_uid=uid;
  pool->host_apk=strdup(apk);
  if(!pool->host_apk) {
    int e=errno;
    luna_process_pool_close(pool);
    errno=e;
    return NULL;
  }
  return pool;
#endif
}
int luna_process_pool_set_profile(struct luna_process_pool *pool,const char *profile)
{
  if(!pool || !profile || !*profile)return -EINVAL;
  char *copy=strdup(profile);
  if(!copy)return -ENOMEM;
  pthread_mutex_lock(&pool->lock);
  free(pool->profile);
  pool->profile=copy;
  pthread_mutex_unlock(&pool->lock);
  return 0;
}
static void child_poll(struct child *child)
{
  if(child->dead)return;
#ifdef _WIN32
  if(WaitForSingleObject(child->handle,0)==WAIT_OBJECT_0) {
    DWORD code;
    child->dead=true;
    child->status=GetExitCodeProcess(child->handle,&code) ? (int)code : -EIO;
  }
#else
  if(child->zygoted) {
    int zstatus=0;
    if(zy_exit(child->host_pid,&zstatus)) {
      child->dead=true;
      child->status=zstatus;
    }
    return;
  }
  int status=0;
  pid_t result;
  do {
    result=waitpid(child->host_pid,&status,WNOHANG);
  }
  while(result<0 && errno==EINTR);
  if(result==child->host_pid || (result<0 && errno==ECHILD)) {
    child->dead=true;
    child->status=result>0 ? status : -ECHILD;
  }
#endif
}
static void reap(struct luna_process_pool *pool)
{
  struct child **link=&pool->children;
  while(*link) {
    struct child *child=*link;
    child_poll(child);
    /* An exited VM can still have final replies in its socket. Keep its
     * old incarnation until those replies and EOF have been consumed. */
    if(child->dead && child->drained) {
      struct exit_notice *notice=malloc(sizeof *notice);
      if(notice) {
        notice->next=NULL;
        notice->name=child->name;
        child->name=NULL;
        notice->pid=child->guest_pid;
        notice->host_pid=(uint32_t)child->host_pid;
        notice->status=child->status;
        if(pool->exits_tail)pool->exits_tail->next=notice;
        else pool->exits=notice;
        pool->exits_tail=notice;
      } else pool->error=ENOMEM;
      *link=child->next;
      luna_process_channel_close(child->channel);
#ifdef _WIN32
      CloseHandle(child->handle);
#endif
      free(child->name);
      free(child);
      continue;
    }
    link=&child->next;
  }
}
static int pool_send(struct luna_process_pool *pool,const char *name,const void *data,size_t size,
                     uint32_t *pid,const int *fds,size_t nfds,bool spawn)
{
  if(!pool || !name || !*name || strlen(name)>NAME_MAX_BYTES || (!data && size))return -EINVAL;
  if(size>LUNA_PROCESS_MESSAGE_MAX)return -EMSGSIZE;
  pthread_mutex_lock(&pool->lock);
  struct child *child=pool->children;
  while(child) {
    child_poll(child);
    if(!child->dead && !strcmp(child->name,name))break;
    child=child->next;
  }
  int rc=child ? 0 : spawn ? spawn_child(pool,name,&child) : -ESRCH;
  if(!rc) {
    rc=luna_process_channel_send_fds(child->channel,data,size,fds,nfds);
    if(!rc && pid)*pid=child->guest_pid;
  }
  pthread_mutex_unlock(&pool->lock);
  return rc;
}
int luna_process_pool_send_existing(struct luna_process_pool *pool,const char *name,
                                   const void *data,size_t size)
{
  return pool_send(pool,name,data,size,NULL,NULL,0,false);
}
int luna_process_pool_send_fds(struct luna_process_pool *pool,const char *name,const void *data,
                              size_t size,uint32_t *pid,const int *fds,size_t nfds)
{
  return pool_send(pool,name,data,size,pid,fds,nfds,true);
}
int luna_process_pool_send(struct luna_process_pool *pool,const char *name,const void *data,size_t size,uint32_t *pid)
{
  return luna_process_pool_send_fds(pool,name,data,size,pid,NULL,0);
}
int luna_process_pool_send_to_host_fds(struct luna_process_pool *pool,uint32_t host_pid,const void *data,size_t size,const int *fds,size_t nfds)
{
  if(!pool || (!data && size))return -EINVAL;
  if(size>LUNA_PROCESS_MESSAGE_MAX)return -EMSGSIZE;
  pthread_mutex_lock(&pool->lock);
  int rc=-ESRCH;
  for(struct child *child=pool->children; child; child=child->next) {
    if((uint32_t)child->host_pid!=host_pid)continue;
    child_poll(child);
    if(!child->dead)rc=luna_process_channel_send_fds(child->channel,data,size,fds,nfds);
    break;
  }
  pthread_mutex_unlock(&pool->lock);
  return rc;
}
int luna_process_pool_send_to_host(struct luna_process_pool *pool,uint32_t host_pid,const void *data,size_t size)
{
  return luna_process_pool_send_to_host_fds(pool,host_pid,data,size,NULL,0);
}
int luna_process_pool_running(struct luna_process_pool *pool,const char *name)
{
  if(!pool || !name)return 0;
  pthread_mutex_lock(&pool->lock);
  int running=0;
  for(struct child *child=pool->children; child && !running; child=child->next) {
    child_poll(child);
    running=!child->dead && !strcmp(child->name,name);
  }
  pthread_mutex_unlock(&pool->lock);
  return running;
}
uint32_t luna_process_pool_host_pid(struct luna_process_pool *pool,const char *name)
{
  if(!pool || !name)return 0;
  pthread_mutex_lock(&pool->lock);
  uint32_t pid=0;
  for(struct child *child=pool->children; child && !pid; child=child->next) {
    if(!strcmp(child->name,name))pid=(uint32_t)child->host_pid;
  }
  pthread_mutex_unlock(&pool->lock);
  return pid;
}
int luna_process_pool_publish_fds(struct luna_process_pool *pool,uint32_t exclude,const void *data,size_t size,const int *fds,size_t nfds)
{
  if(!pool || (!data && size))return -EINVAL;
  if(size>LUNA_PROCESS_MESSAGE_MAX)return -EMSGSIZE;
  pthread_mutex_lock(&pool->lock);
  int error=0;
  for(struct child *c=pool->children; c; c=c->next) {
    child_poll(c);
    if(c->dead || (uint32_t)c->host_pid==exclude)continue;
    int rc=luna_process_channel_send_fds(c->channel,data,size,fds,nfds);
    /* A receiver can die after child_poll. Its loss is not a failed
     * broadcast to the remaining processes. */
    if(rc<0 && rc!=-EPIPE && rc!=-ECONNRESET && !error)error=rc;
  }
  pthread_mutex_unlock(&pool->lock);
  return error;
}
int luna_process_pool_publish(struct luna_process_pool *pool,uint32_t exclude,const void *data,size_t size)
{
  return luna_process_pool_publish_fds(pool,exclude,data,size,NULL,0);
}
/* One identity per receive batch. The child may be reaped before delivery. */
struct reply_batch {
  struct reply_batch *next;
  struct packet *head;
  uint32_t pid,host_pid;
  unsigned active;
  char name[];
};

/* Pool channels are private. Transfer their complete FIFO under the pool lock. */
static int collect_replies(struct luna_process_pool *pool,struct child *child)
{
  struct luna_process_channel *c=child->channel;
  int rc=receive_locked(c);
  if(!c->ready_head)return rc;
  size_t len=strlen(child->name)+1;
  struct reply_batch *batch=malloc(sizeof *batch+len);
  if(!batch) {
    packets_free(c->ready_head);
    pool->error=ENOMEM;
  } else {
    *batch=(struct reply_batch){.head=c->ready_head,.pid=child->guest_pid,
                               .host_pid=(uint32_t)child->host_pid};
    memcpy(batch->name,child->name,len);
    if(pool->ready_tail)pool->ready_tail->next=batch;
    else pool->ready_head=batch;
    pool->ready_tail=batch;
  }
  c->ready_head=c->ready_tail=NULL;
  return rc;
}

int luna_process_pool_tick(struct luna_process_pool *pool,luna_process_reply_fn callback,void *user)
{
  if(!pool)return -EINVAL;
  int count=0,error=0;
  pthread_mutex_lock(&pool->lock);
  for(struct child *child=pool->children; child; child=child->next) {
    int n=collect_replies(pool,child);
    if(n>0)count+=n;
    if(n<0 && !child->drained) {
      child->drained=true;
      if(!error)error=-n;
    }
  }
  /* Lost replies take precedence over EOF reported by the same receive. */
  if(pool->error)error=pool->error;
  reap(pool);
  if(pool->error && !error)error=pool->error;
  pool->error=0;
  while(pool->ready_head) {
    struct reply_batch *batch=pool->ready_head;
    struct packet *p=batch->head;
    batch->head=p->next;
    if(!batch->head) {
      pool->ready_head=batch->next;
      if(!pool->ready_head)pool->ready_tail=NULL;
    }
    /* A nested or concurrent callback can consume the rest of this batch. */
    ++batch->active;
    pthread_mutex_unlock(&pool->lock);
    struct fd_scope saved=current_fds;
    current_fds=(struct fd_scope){p->fds,p->nfds};
    uint32_t saved_host=current_message_host;
    current_message_host=batch->host_pid;
    if(callback)callback(user,batch->name,batch->pid,p->bytes,p->size);
    current_message_host=saved_host;
    current_fds=saved;
    packet_free(p);
    pthread_mutex_lock(&pool->lock);
    if(!--batch->active && !batch->head)free(batch);
  }
  pthread_mutex_unlock(&pool->lock);
  return error ? -error : count;
}
/* Sleeps until a message may be waiting on one of the channels, or the timeout
 * (milliseconds) ends: the wait a pump needs instead of polling on a timer.
 * A pool contributes the channel of every child; a NULL pool or channel is
 * skipped.  Nothing is read here: the caller ticks afterwards.  A short
 * outgoing queue is flushed by the tick, so a writable fd is not waited for. */
int luna_process_wait(struct luna_process_pool *const *pools,size_t npools,
                      struct luna_process_channel *const *channels,size_t nchannels,int timeout_ms)
{
#ifdef _WIN32
  /* The pipes are not waitable handles here: keep the pump responsive. */
  (void)pools;(void)npools;(void)channels;(void)nchannels;
  Sleep((DWORD)(timeout_ms > 1 ? 1 : timeout_ms > 0 ? timeout_ms : 0));
  return 0;
#else
  struct pollfd fds[64];
  nfds_t n=0;
  for(size_t i=0; i<nchannels && n<64; ++i)
    if(channels[i] && channels[i]->fd>=0)fds[n++]=(struct pollfd) {.fd=channels[i]->fd,.events=POLLIN};
  for(size_t i=0; i<npools; ++i) {
    if(!pools[i])continue;
    pthread_mutex_lock(&pools[i]->lock);
    for(struct child *c=pools[i]->children; c && n<64; c=c->next)
      if(c->channel && c->channel->fd>=0)fds[n++]=(struct pollfd) {.fd=c->channel->fd,.events=POLLIN};
    pthread_mutex_unlock(&pools[i]->lock);
  }
  if(!n) {
    if(timeout_ms>0)usleep((useconds_t)(timeout_ms>1 ? 1000u : (unsigned)timeout_ms*1000u));
    return 0;
  }
  int rc=poll(fds,n,timeout_ms);
  return rc<0 ? 0 : rc;
#endif
}
int luna_process_pool_next_exit_host(struct luna_process_pool *pool,char *name,size_t capacity,uint32_t *pid,uint32_t *host,int *status)
{
  if(!pool || !name || !capacity)return -EINVAL;
  pthread_mutex_lock(&pool->lock);
  struct exit_notice *n=pool->exits;
  int rc=0;
  if(n) {
    if(strlen(n->name)>=capacity)rc=-ENOSPC;
    else {
      memcpy(name,n->name,strlen(n->name)+1);
      if(pid)*pid=n->pid;
      if(host)*host=n->host_pid;
      if(status)*status=n->status;
      pool->exits=n->next;
      if(!pool->exits)pool->exits_tail=NULL;
      free(n->name);
      free(n);
      rc=1;
    }
  }
  pthread_mutex_unlock(&pool->lock);
  return rc;
}
int luna_process_pool_next_exit(struct luna_process_pool *pool,char *name,size_t capacity,uint32_t *pid,int *status)
{
  return luna_process_pool_next_exit_host(pool,name,capacity,pid,NULL,status);
}
void luna_process_pool_close(struct luna_process_pool *pool)
{
  if(!pool)return;
  while(pool->ready_head) {
    struct reply_batch *p=pool->ready_head;
    pool->ready_head=p->next;
    packets_free(p->head);
    free(p);
  }
  for(struct child *c=pool->children; c; c=c->next) {
    luna_process_channel_close(c->channel);
    c->channel=NULL;
    c->drained=true;
  }
  for(unsigned i=0; i<20 && pool->children; ++i) {
    reap(pool);
    if(pool->children)usleep(10000);
  }
#ifdef _WIN32
  if(pool->job)CloseHandle(pool->job);
#else
  for(struct child *c=pool->children; c; c=c->next)kill(c->host_pid,SIGTERM);
  for(unsigned i=0; i<20 && pool->children; ++i) {
    reap(pool);
    if(pool->children)usleep(10000);
  }
#endif
  while(pool->children) {
    struct child *c=pool->children;
    pool->children=c->next;
#ifdef _WIN32
    WaitForSingleObject(c->handle,2000);
    CloseHandle(c->handle);
#else
    kill(c->host_pid,SIGKILL);
    if(c->zygoted) {
      int zstatus;
      for(unsigned i=0; i<100 && !zy_exit(c->host_pid,&zstatus); ++i)usleep(10000);
    } else while(waitpid(c->host_pid,NULL,0)<0 && errno==EINTR) {}
#endif
    free(c->name);
    free(c);
  }
  while(pool->exits) {
    struct exit_notice *n=pool->exits;
    pool->exits=n->next;
    free(n->name);
    free(n);
  }
  pthread_mutex_destroy(&pool->lock);
  free(pool->profile);
  free(pool->host_apk);
  free(pool->mode);
  free(pool->executable);
  free(pool);
}

#else
/* No fork-only or shared-address-space substitute on unsupported hosts. */
#include <errno.h>
#include <string.h>
#ifdef _WIN32
#include <io.h>
#define ipc_close _close
#else
#include <unistd.h>
#define ipc_close close
#endif
int luna_process_snapshot_memory(const struct luna_process_memory_range *ranges,
                                 size_t count)
{
  (void)ranges;
  (void)count;
  return -ENOSYS;
}
int luna_process_restore_memory(const struct luna_process_memory_mapping *maps,
                                size_t count, const int *fds, size_t fd_count)
{
  (void)maps;
  (void)count;
  (void)fds;
  (void)fd_count;
  return -ENOSYS;
}
int luna_process_capture_memory(const struct luna_guest_mapping *maps, size_t count,
                                uint64_t arena_begin, uint64_t arena_end,
                                struct luna_process_memory_image *image)
{
  (void)maps;
  (void)count;
  (void)arena_begin;
  (void)arena_end;
  if (image) memset(image, 0, sizeof *image);
  return -ENOSYS;
}
void luna_process_dispose_memory(struct luna_process_memory_image *image)
{
  (void)image;
}
struct luna_process_channel *luna_process_channel_open(int fd)
{
  if(fd>=0)ipc_close(fd);
  errno=ENOSYS;
  return NULL;
}
int luna_process_channel_send(struct luna_process_channel *c,const void *p,size_t n)
{
  (void)c;
  (void)p;
  (void)n;
  return -ENOSYS;
}
int luna_process_channel_send_fds(struct luna_process_channel *c,const void *p,size_t n,const int *f,size_t nf)
{
  (void)c;
  (void)p;
  (void)n;
  (void)f;
  (void)nf;
  return -ENOSYS;
}
int luna_process_channel_send_prefixed(struct luna_process_channel *c,const void *prefix,size_t prefix_size,
                                       const void *data,size_t size,const int *fds,size_t nfds)
{
  (void)prefix;
  (void)prefix_size;
  return luna_process_channel_send_fds(c,data,size,fds,nfds);
}
uint32_t luna_process_message_host_pid(void) { return 0; }
const int *luna_process_message_fds(size_t *count)
{
  if(count)*count=0;
  return NULL;
}
int luna_process_channel_tick(struct luna_process_channel *c,luna_process_message_fn f,void *u)
{
  (void)c;
  (void)f;
  (void)u;
  return -ENOSYS;
}
int luna_process_wait(struct luna_process_pool *const *p,size_t np,struct luna_process_channel *const *c,size_t nc,int timeout_ms)
{
  (void)p;(void)np;(void)c;(void)nc;(void)timeout_ms;
  return 0;
}
void luna_process_channel_close(struct luna_process_channel *c) {
  (void)c;
}
struct luna_process_pool *luna_process_pool_open_host(const char *e,const char *a,uint32_t u,uint32_t p,uint32_t f)
{
  (void)e;
  (void)a;
  (void)u;
  (void)p;
  (void)f;
  errno=ENOSYS;
  return NULL;
}
int luna_process_pool_set_profile(struct luna_process_pool *p,const char *n)
{
  (void)p;
  (void)n;
  return -ENOSYS;
}
struct luna_process_pool *luna_process_pool_open(const char *e,const char *m,uint32_t p,uint32_t f)
{
  (void)e;
  (void)m;
  (void)p;
  (void)f;
  errno=ENOSYS;
  return NULL;
}
int luna_process_pool_running(struct luna_process_pool *p,const char *n)
{
  (void)p;
  (void)n;
  return 0;
}
uint32_t luna_process_pool_host_pid(struct luna_process_pool *p,const char *n)
{
  (void)p; (void)n;
  return 0;
}
int luna_process_pool_send_to_host(struct luna_process_pool *p,uint32_t h,const void *d,size_t s)
{
  (void)p;
  (void)h;
  (void)d;
  (void)s;
  return -ENOSYS;
}
int luna_process_pool_send_to_host_fds(struct luna_process_pool *p,uint32_t h,const void *d,size_t s,const int *f,size_t n)
{
  (void)p;
  (void)h;
  (void)d;
  (void)s;
  (void)f;
  (void)n;
  return -ENOSYS;
}
int luna_process_pool_publish(struct luna_process_pool *p,uint32_t h,const void *d,size_t s)
{
  (void)p;
  (void)h;
  (void)d;
  (void)s;
  return -ENOSYS;
}
int luna_process_pool_publish_fds(struct luna_process_pool *p,uint32_t h,const void *d,size_t s,const int *f,size_t n)
{
  (void)p;
  (void)h;
  (void)d;
  (void)s;
  (void)f;
  (void)n;
  return -ENOSYS;
}
int luna_process_pool_send(struct luna_process_pool *p,const char *n,const void *d,size_t s,uint32_t *g)
{
  (void)p;
  (void)n;
  (void)d;
  (void)s;
  (void)g;
  return -ENOSYS;
}
int luna_process_pool_send_existing(struct luna_process_pool *p,const char *n,const void *d,size_t s)
{
  (void)p; (void)n; (void)d; (void)s;
  return -ENOSYS;
}
int luna_process_pool_send_fds(struct luna_process_pool *p,const char *n,const void *d,size_t s,uint32_t *g,const int *f,size_t nf)
{
  (void)p;
  (void)n;
  (void)d;
  (void)s;
  (void)g;
  (void)f;
  (void)nf;
  return -ENOSYS;
}
int luna_process_pool_tick(struct luna_process_pool *p,luna_process_reply_fn f,void *u)
{
  (void)p;
  (void)f;
  (void)u;
  return -ENOSYS;
}
int luna_process_pool_next_exit(struct luna_process_pool *p,char *n,size_t c,uint32_t *g,int *s)
{
  (void)p;
  (void)n;
  (void)c;
  (void)g;
  (void)s;
  return -ENOSYS;
}
int luna_process_pool_next_exit_host(struct luna_process_pool *p,char *n,size_t c,uint32_t *g,uint32_t *h,int *s)
{
  (void)h;
  return luna_process_pool_next_exit(p,n,c,g,s);
}
void luna_process_pool_close(struct luna_process_pool *p) {
  (void)p;
}
int luna_process_state_open(const char *directory) {
  (void)directory;
  return -ENOSYS;
}
int luna_process_state_publish(const struct luna_process_info *info) {
  (void)info;
  return -ENOSYS;
}
int luna_process_state_list(struct luna_process_info **out,size_t *count)
{
  if(out)*out=NULL;
  if(count)*count=0;
  return -ENOSYS;
}
#endif

#ifdef _WIN32
int luna_process_snapshot_memory(const struct luna_process_memory_range *ranges,
                                 size_t count)
{
  (void)ranges;
  (void)count;
  return -ENOSYS;
}
int luna_process_restore_memory(const struct luna_process_memory_mapping *maps,
                                size_t count, const int *fds, size_t fd_count)
{
  (void)maps;
  (void)count;
  (void)fds;
  (void)fd_count;
  return -ENOSYS;
}
#endif
