/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/* Host file management; plain C, shared by the VM and native engine.
 * Owns process scratch files and the .sym. guest-link representation. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define LUNARIA_SYMLINK_NATIVE
#include "lunaria_os.h"
#include "lunaria_file.h"
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__)
#include <stdio_ext.h>
#endif

static pthread_mutex_t temp_lock = PTHREAD_MUTEX_INITIALIZER;
static char temp_root[4096];
static long temp_owner;
static int temp_registered;

static size_t append_path(char *out,size_t used,const char *path,size_t length)
{
  /* A nonempty parent already ends in a separator. */
  while (used && *path=='/') {
    ++path;
    --length;
  }
  if (!strstr(path,"//")) {
    memcpy(out+used,path,length);
    return used+length;
  }
  for (; *path; ++path)
    if (*path!='/' || !used || out[used-1]!='/') out[used++]=*path;
  return used;
}

char *luna_java_file_resolve(const char *parent,const char *child)
{
  if(!child) {
    errno=EINVAL;
    return NULL;
  }
  size_t pn=parent ? strlen(parent) : 0,cn=strlen(child);
  if(pn>SIZE_MAX-cn-2) {
    errno=ENOMEM;
    return NULL;
  }
  char *out=malloc(pn+cn+(parent ? 2 : 1));
  if(!out)return NULL;

  size_t used=0;
  if(parent) {
    used=append_path(out,0,parent,pn);
    /* An empty parent denotes the root. */
    if(!used || out[used-1]!='/')out[used++]='/';
  }
  used=append_path(out,used,child,cn);
  if(used>1 && out[used-1]=='/')--used;
  out[used]=0;
  return out;
}

char *luna_java_file_normalize(const char *path)
{
  return luna_java_file_resolve(NULL,path);
}

/* Never follow a link out of our private namespace. Only this process's
 * mkdtemp directory is visited, never a glob of other Lunaria executions. */
static void temp_remove(char *path, size_t capacity)
{
  luna_file_info info;
  if (luna_file_infoat(LUNA_AT_FDCWD, path, &info, LUNA_AT_NOFOLLOW)) return;
  if ((info.mode & 0170000) != 0040000) {
    (void)luna_file_unlink(path);
    return;
  }
  (void)luna_file_chmodat(LUNA_AT_FDCWD, path, 0700, 0);
  luna_directory *dir = luna_directory_open(path);
  if (!dir) return;
  const size_t base = strlen(path);
  luna_directory_entry *entry;
  while ((entry = luna_directory_read(dir))) {
    if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
    /* Reuse the private root buffer throughout the walk. */
    size_t name = strlen(entry->d_name);
    if (base > SIZE_MAX - name - 2) continue;
    size_t need = base + name + 2;
    char *child = path;
    if (need > capacity) {
      child = malloc(need);
      if (!child) continue;
      memcpy(child, path, base);
    }
    child[base] = '/';
    memcpy(child + base + 1, entry->d_name, name + 1);
    temp_remove(child, child == path ? capacity : need);
    if (child != path) free(child);
    path[base] = 0;
  }
  luna_directory_close(dir);
  (void)luna_file_unlinkat(LUNA_AT_FDCWD, path, LUNA_AT_REMOVEDIR);
}

static void temp_finish(void)
{
  /* fork children inherit atexit handlers but do not own the parent's files. */
  if (temp_owner != (long)getpid()) return;
  pthread_mutex_lock(&temp_lock);
  if (temp_root[0]) temp_remove(temp_root, sizeof temp_root);
  temp_root[0] = 0;
  pthread_mutex_unlock(&temp_lock);
}

int luna_temp_path(char *path, size_t capacity, const char *name)
{
  if (!name || !*name || strchr(name, '/') || strchr(name, '\\') ||
      !strcmp(name, ".") || !strcmp(name, "..")) {
    errno = EINVAL;
    return -1;
  }
  pthread_mutex_lock(&temp_lock);
  if (temp_owner != (long)getpid()) temp_root[0] = 0;
  if (!temp_root[0]) {
    char base[4096];
    if (luna_file_temp_directory(base, sizeof base) ||
        (size_t)snprintf(temp_root, sizeof temp_root, "%s/lunaria-XXXXXX", base) >= sizeof temp_root ||
        !luna_file_mkdtemp(temp_root)) {
      temp_root[0] = 0;
      pthread_mutex_unlock(&temp_lock);
      return -1;
    }
    temp_owner = (long)getpid();
    if (!temp_registered) {
      if (atexit(temp_finish)) {
        temp_remove(temp_root, sizeof temp_root);
        temp_root[0] = 0;
        pthread_mutex_unlock(&temp_lock);
        errno = ENOMEM;
        return -1;
      }
      temp_registered = 1;
    }
  }
  size_t root = strlen(temp_root), length = strlen(name);
  if (capacity <= root + 1 || length >= capacity - root - 1) {
    pthread_mutex_unlock(&temp_lock);
    errno = ENAMETOOLONG;
    return -1;
  }
  /* mkstemp and mkdtemp supply a basename within the output buffer. */
  memmove(path + root + 1, name, length + 1);
  memcpy(path, temp_root, root);
  path[root] = '/';
  pthread_mutex_unlock(&temp_lock);
  return 0;
}

static int temp_rebase(char *pattern, size_t capacity)
{
  const char *leaf = strrchr(pattern, '/');
  return luna_temp_path(pattern, capacity, leaf ? leaf + 1 : pattern);
}

int luna_temp_mkstemp(char *pattern, size_t capacity)
{
  return temp_rebase(pattern, capacity) ? -1 : luna_file_mkstemp(pattern);
}

char *luna_temp_mkdtemp(char *pattern, size_t capacity)
{
  return temp_rebase(pattern, capacity) ? NULL : luna_file_mkdtemp(pattern);
}

/* C filesystem bridge. The metadata is ordinary UTF-8 text on every host;
 * it is never substituted by copying the target's data. */
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#define SYM_PATH 8192
static const char marker[]="#!/symlink\n";
static luna_symlink_mapper path_mapper;
static luna_symlink_mapper reverse_mapper;
static pthread_mutex_t sym_lock;
static pthread_once_t sym_once=PTHREAD_ONCE_INIT;
static void sym_init(void)
{
  pthread_mutexattr_t attr;
  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr,PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(&sym_lock,&attr);
  pthread_mutexattr_destroy(&attr);
}
static unsigned sym_depth;
static uint64_t verdict_generation=1;
static int verdict_dirty;
static void sym_enter(void) {
  pthread_once(&sym_once,sym_init);
  pthread_mutex_lock(&sym_lock);
  ++sym_depth;
}
static void sym_leave(void)
{
  int e=errno;
  /* An operation that changes what links and directories exist says so when it
   * starts and again when it is done: a verdict recorded in between described
   * the state before the change. */
  if (--sym_depth==0 && verdict_dirty) {
    verdict_dirty=0;
    ++verdict_generation;
  }
  pthread_mutex_unlock(&sym_lock);
  errno=e;
}
void luna_symlink_set_mapper(luna_symlink_mapper mapper,luna_symlink_mapper reverse)
{
  sym_enter();
  path_mapper=mapper;
  reverse_mapper=reverse;
  sym_leave();
}
static void verdicts_changed(void);
static luna_file_inode_mapper inode_mapper;
static luna_file_mac_check mac_check;
static luna_file_dir_hide dir_hide;
static luna_file_dir_extra dir_extra;
static unsigned file_uid,file_gid;
void luna_file_set_dir_view(luna_file_dir_hide hide,luna_file_dir_extra extra)
{
  sym_enter();
  dir_hide=hide;
  dir_extra=extra;
  sym_leave();
}
void luna_file_set_mac(luna_file_mac_check check)
{
  sym_enter();
  verdicts_changed();
  mac_check=check;
  sym_leave();
}
/* Run as another principal for a while (a call into an in-process service that is a separate
 * process on a device): installs uid/gid and returns the ones they replace. */
void luna_file_swap_credentials(unsigned *uid,unsigned *gid)
{
  sym_enter();
  verdicts_changed();
  const unsigned old_uid=file_uid,old_gid=file_gid;
  file_uid=*uid;
  file_gid=*gid;
  *uid=old_uid;
  *gid=old_gid;
  sym_leave();
}
void luna_file_set_credentials(unsigned uid,unsigned gid,luna_file_inode_mapper mapper)
{
  sym_enter();
  verdicts_changed();
  file_uid=uid;
  file_gid=gid;
  inode_mapper=mapper;
  sym_leave();
}
/* Verdicts about directories and links that do not change from one call to the
 * next.  Resolving a guest path asked the host about every component of it
 * (stat for the permission, lstat and a ".sym." file for a possible link), several
 * system calls a component and dozens a path, and the same few directories are
 * asked about thousands of times a second.  An answer is kept for a short time
 * and thrown away at once by anything in this file that can change one (a link
 * created or removed, a rename, a mode change); a change made behind its back
 * is seen within the time limit.  Callers hold sym_lock. */
#define VERDICT_SLOTS 512
#define VERDICT_TTL_NS 1000000000ull
struct verdict {
  uint64_t expires, generation;
  uint32_t hash, length;
  union {
    char path[72]; /* Keep the whole slot within 96 bytes. */
    char *long_path;
  };
};
struct verdict_key {
  const char *path;
  size_t length;
  uint32_t hash;
};
static struct verdict verdicts[3][VERDICT_SLOTS];
static void verdicts_changed(void) {
  ++verdict_generation;
  verdict_dirty=1;
}
static uint64_t verdict_now(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC,&t);
  return (uint64_t)t.tv_sec*1000000000ull+(uint64_t)t.tv_nsec;
}
/* Carry the lookup hash and length through a miss to insertion. */
static struct verdict_key verdict_key(const char *path, size_t length)
{
  /* Keys are local to this process. Compare the full bytes on every hit. */
  uint64_t h = length;
  size_t i = 0;
  for (; length - i >= 8; i += 8) {
    uint64_t word;
    memcpy(&word, path + i, sizeof word);
    h = (h ^ word) * UINT64_C(0x9e3779b97f4a7c15);
  }
  for (; i < length; ++i) h = (h ^ (unsigned char)path[i]) * 1099511628211ull;
  h ^= h >> 32;
  h *= UINT64_C(0x9e3779b97f4a7c15);
  return (struct verdict_key){path, length, (uint32_t)(h >> 32)};
}
static int verdict_known(int kind,struct verdict_key key)
{
  const struct verdict *v=&verdicts[kind][key.hash%VERDICT_SLOTS];
  return v->hash==key.hash && v->generation==verdict_generation &&
         v->length==key.length && verdict_now()<v->expires &&
         !memcmp(v->length<=sizeof v->path ? v->path : v->long_path,key.path,key.length);
}
static void verdict_remember(int kind,struct verdict_key key)
{
  if (key.length>=SYM_PATH) return;
  struct verdict *v=&verdicts[kind][key.hash%VERDICT_SLOTS];
  char *old=v->length<=sizeof v->path ? NULL : v->long_path;
  char *dest=v->path;
  if (key.length<=sizeof v->path) {
    free(old);
  } else {
    /* Allocation failure only skips caching. Preserve the caller's errno. */
    int saved=errno;
    dest=realloc(old,key.length);
    errno=saved;
    if (!dest) return;
    v->long_path=dest;
  }
  /* A directory key can be a prefix ending just before a slash. */
  memcpy(dest,key.path,key.length);
  v->length=(uint32_t)key.length;
  v->hash=key.hash;
  v->generation=verdict_generation;
  v->expires=verdict_now()+VERDICT_TTL_NS;
}
/* Ownership follows the inode, including paths containing parent components.
 * Search checks still run on the original components before normalization. */
static __attribute__((noinline)) int sym_real_inode(const char *path,luna_file_info *info)
{
  char actual[SYM_PATH];
  if (!luna_file_realpath(path,actual,sizeof actual)) return 0;
  return inode_mapper(actual,info);
}
static int sym_inode(const char *path,luna_file_info *info)
{
  if (!inode_mapper) return 0;
  for (const char *p=path; (p=strstr(p,"/.")); p+=2) {
    const char *end=p+2+(p[2]=='.');
    if (!*end || *end=='/') return sym_real_inode(path,info);
  }
  return inode_mapper(path,info);
}
/* Evaluate DAC using guest credentials even when the host process is root. */
static int sym_check_permission(const char *path,int mode,luna_file_info *info)
{
  if (!sym_inode(path,info)) return 0;
  unsigned bits=info->mode>>(file_uid==info->uid ? 6 : file_gid==info->gid ? 3 : 0);
  if (((unsigned)mode&bits)==(unsigned)mode && !(mac_check && mac_check(path,mode))) return 0;
  errno=EACCES;
  return -1;
}
/* The guest's filesystem lives in a directory of the host's.  The host directories above it are
 * plumbing, not part of the guest's tree, so a walk to something inside the guest root does not
 * ask the guest principal for search permission on them. */
static char namespace_root[SYM_PATH];
static size_t namespace_root_length;
void luna_file_set_namespace_root(const char *root)
{
  sym_enter();
  verdicts_changed();
  snprintf(namespace_root,sizeof namespace_root,"%s",root ? root : "");
  namespace_root_length=strlen(namespace_root);
  sym_leave();
}
/* Only paths inside the namespace may skip its host-side ancestors.  The
 * emulator's own temporary directory is plumbing in the same way: what lives
 * there (the files behind a synthetic /proc) is shown to the guest under
 * another name, so the host directories that hold it are not on any path the
 * guest walks.  temp_root is written once, before anything inside it exists,
 * so a path that starts with it was made after it was complete. */
static size_t sym_namespace_length(const char *path)
{
  size_t n=namespace_root_length;
  if (n && !strncmp(path,namespace_root,n) && (!path[n] || path[n]=='/')) return n;
  n=strlen(temp_root);
  return n && !strncmp(path,temp_root,n) && (!path[n] || path[n]=='/') ? n : 0;
}
static int sym_permission(const char *path,int mode,int directory)
{
  if (!inode_mapper) return 0;
  luna_file_info info;
  if (luna_file_infoat(LUNA_AT_FDCWD,path,&info,0)) return -1;
  if (directory && (info.mode&0170000)!=0040000) {
    errno=ENOTDIR;
    return -1;
  }
  return sym_check_permission(path,mode,&info);
}
/* Only a miss needs a NUL-terminated copy of a path component. */
static int sym_search_miss(struct verdict_key key)
{
  const char *path=key.path;
  char prefix[SYM_PATH];
  if (path[key.length]) {
    memcpy(prefix,path,key.length);
    prefix[key.length]=0;
    path=prefix;
  }
  if (sym_permission(path,1,1)) return -1;
  verdict_remember(0,key);
  return 0;
}
static int sym_search(struct verdict_key key)
{
  return verdict_known(0,key) ? 0 : sym_search_miss(key);
}
static int sym_parent_permission(const char *path,int mode)
{
  if (!inode_mapper) return 0;
  char parent[SYM_PATH];
  size_t n=strlen(path);
  if (n>=sizeof parent) {
    errno=ENAMETOOLONG;
    return -1;
  }
  memcpy(parent,path,n+1);
  while (n>1 && parent[n-1]=='/') parent[--n]=0;
  char *slash=strrchr(parent,'/');
  if (!slash) return sym_permission(".",mode,1);
  if (slash==parent) slash[1]=0;
  else *slash=0;
  return sym_permission(parent,mode,1);
}
static int sym_open_permission(const char *path,int flags,luna_file_info *resolved)
{
  if (!inode_mapper) return 0;
  luna_file_info info;
  if (!resolved && luna_file_infoat(LUNA_AT_FDCWD,path,&info,0)) {
    if (errno==ENOENT && (flags&O_CREAT)) return sym_parent_permission(path,3);
    return -1;
  }
  if ((flags&O_CREAT) && (flags&O_EXCL)) {
    errno=EEXIST;
    return -1;
  }
#ifdef O_PATH
  if (flags&O_PATH) return 0;
#endif
  int access=flags&O_ACCMODE;
  int required=(access==O_WRONLY ? 0 : 4) |
               (access==O_RDONLY && !(flags&O_TRUNC) ? 0 : 2);
  return sym_check_permission(path,required,resolved ? resolved : &info);
}
static int sym_owner_permission(const char *path)
{
  if (!inode_mapper) return 0;
  luna_file_info info;
  if (luna_file_infoat(LUNA_AT_FDCWD,path,&info,0)) return -1;
  if (!sym_inode(path,&info) || info.uid==file_uid) return 0;
  errno=EPERM;
  return -1;
}
static int sym_copy(char *out,size_t cap,const char *text)
{
  size_t n=strlen(text);
  if (n>=cap) {
    errno=ENAMETOOLONG;
    return -1;
  }
  if (out!=text) memmove(out,text,n+1);
  return 0;
}
static int sym_name(const char *path,char *out,size_t cap)
{
  const char *leaf=strrchr(path,'/');
  leaf=leaf ? leaf+1 : path;
  if (!*leaf || !strcmp(leaf,".") || !strcmp(leaf,"..")) {
    errno=EINVAL;
    return -1;
  }
  size_t parent=(size_t)(leaf-path),len=strlen(leaf);
  if (parent+5+len>=cap) {
    errno=ENAMETOOLONG;
    return -1;
  }
  memcpy(out,path,parent);
  memcpy(out+parent,".sym.",5);
  memcpy(out+parent+5,leaf,len+1);
  return 0;
}
/* 1 means valid metadata; 0 means an ordinary file or no file. Errors other
 * than absence propagate rather than making an inaccessible link disappear. */
static int sym_text(const char *metadata,char *target,size_t cap)
{
  int fd=luna_file_open(metadata,O_RDONLY|LUNA_FILE_CLOEXEC|LUNA_FILE_NOFOLLOW,0);
  if (fd<0) return errno==ENOENT || errno==ENOTDIR || errno==ELOOP ? 0 : -1;
  /* Read the marker and short targets together. Remove the marker once
   * complete so a long target still has the entire buffer available. */
  size_t have=0,header=sizeof marker-1;
  while (have<cap) {
    /* A regular file with a .sym. name needs only a small probe. */
    size_t limit=header && cap>256 ? 256 : cap;
    ptrdiff_t n=luna_fd_read(fd,target+have,limit-have);
    if (n<0 && errno==EINTR) continue;
    if (n<0) {
      int e=errno;
      luna_fd_close(fd);
      errno=e;
      return -1;
    }
    if (!n) break;
    have+=(size_t)n;
    if (header && have>=header) {
      if (memcmp(target,marker,header)) break;
      have-=header;
      memmove(target,target+header,have);
      header=0;
    }
  }
  luna_fd_close(fd);
  if (header || !have || have>=cap || memchr(target,0,have)) return 0;
  target[have]=0;
  return 1;
}
/* 1 when the directory holding path has no link metadata in it at all, so a
 * name missing from it cannot be a link either and its ".sym.<name>" file need
 * not be looked for.  A game probing hundreds of names that do not exist (every
 * alternative location of a file it is about to load) otherwise costs a stat
 * and a failed open apiece on the slowest filesystem the data may live on.
 * Kept like the other verdicts: thrown away by anything here that creates or
 * removes a link, and by the time limit for a change made behind our back. */
static int sym_dir_has_no_links(const char *path)
{
  /* A mutation invalidates the verdict on exit. Probe the one metadata name
   * instead of scanning a directory again for each rename or unlink. */
  if (verdict_dirty) return 0;
  const char *slash=strrchr(path,'/');
  if (!slash || slash==path || (size_t)(slash-path)>=SYM_PATH) return 0;
  struct verdict_key key=verdict_key(path,(size_t)(slash-path));
  if (verdict_known(2,key)) return 1;
  char dirpath[SYM_PATH];
  memcpy(dirpath,path,key.length);
  dirpath[key.length]=0;
  luna_directory *dir=luna_directory_open(dirpath);
  if (!dir) return 0;
  int complete=1,found=0;
  unsigned seen=0;
  luna_directory_entry *entry;
  while ((entry=luna_directory_read(dir))) {
    if (++seen>16384u) {
      complete=0;
      break;
    }
    if (!strncmp(entry->d_name,".sym.",5) || !strncmp(entry->d_name,".sym-stage-",11)) {
      found=1;
      break;
    }
  }
  luna_directory_close(dir);
  if (!complete || found) return 0;
  verdict_remember(2,key);
  return 1;
}
static int sym_probe_key(struct verdict_key key,char *metadata,char *target)
{
  const char *path=key.path;
  luna_file_info info;
  /* Only a positive result supplies metadata and target. */
  if (verdict_known(1,key)) return 0;
  if (!luna_file_infoat(LUNA_AT_FDCWD,path,&info,LUNA_AT_NOFOLLOW)) {
    verdict_remember(1,key);
    return 0;
  }
  if (errno!=ENOENT && errno!=ENOTDIR) return -1;
  if (errno==ENOENT && sym_dir_has_no_links(path)) return 0;
  if (sym_name(path,metadata,SYM_PATH)) return 0;
  int link=sym_text(metadata,target,SYM_PATH);
  if (link==0) verdict_remember(1,key);
  return link;
}
static int sym_probe(const char *path,char *metadata,char *target)
{
  return sym_probe_key(verdict_key(path,strlen(path)),metadata,target);
}
static int sym_hidden(const char *path,const char *leaf,char *target)
{
  if (strncmp(leaf,".sym.",5) && strncmp(leaf,".sym-stage-",11)) return 0;
  int text=sym_text(path,target,SYM_PATH);
  if (text!=1) return text;
  if (!strncmp(leaf,".sym-stage-",11)) return 1;
  char logical[SYM_PATH];
  size_t parent=(size_t)(leaf-path);
  if (parent+strlen(leaf+5)>=sizeof logical) return 0;
  memcpy(logical,path,parent);
  strcpy(logical+parent,leaf+5);
  luna_file_info info;
  return luna_file_infoat(LUNA_AT_FDCWD,logical,&info,LUNA_AT_NOFOLLOW) && errno==ENOENT;
}

/* Replace the resolved component, keeping the original suffix (including
 * repeated separators). A reverse mapper may return a slice of work. */
static int sym_expand(char *work,size_t pos,const char *anchor,size_t parent,const char *target)
{
  size_t length=strlen(target),suffix=strlen(work+pos);
  if (parent>=SYM_PATH || length>=SYM_PATH-parent || suffix>=SYM_PATH-parent-length) {
    errno=ENAMETOOLONG;
    return -1;
  }
  if (parent && parent<=pos && anchor!=work) memmove(work,anchor,parent);
  memmove(work+parent+length,work+pos,suffix+1);
  if (parent>pos) memcpy(work,anchor,parent);
  memcpy(work+parent,target,length);
  return 0;
}

/* Expand directory links in the guest namespace before lexical '..' removal
 * or host mapping. Doing those in the opposite order changes link/../file. */
int luna_symlink_namespace(const char *path,char *out,size_t cap,luna_symlink_mapper raw)
{
  if (!path || path[0]!='/') {
    errno=EINVAL;
    return -1;
  }
  sym_enter();
  char work[SYM_PATH];
  int result=-1;
  unsigned hops=0;
  size_t used,pos;
  if (sym_copy(work,sizeof work,path)) goto done;
restart_namespace:
  /* Compact the parsed prefix in place. used never advances past pos. */
  used=pos=1;
  for (;;) {
    while (work[pos]=='/') ++pos;
    if (!work[pos]) break;
    size_t start=pos;
    while (work[pos] && work[pos]!='/') ++pos;
    size_t length=pos-start;
    char host[SYM_PATH];
    if ((length==1 && work[start]=='.') || (length==2 && work[start]=='.' && work[start+1]=='.')) {
      work[used]=0;
      const char *physical=raw(work,host,sizeof host);
      luna_file_info info;
      if (!physical || luna_file_infoat(LUNA_AT_FDCWD,physical,&info,0)) goto done;
      if ((info.mode&0170000)!=0040000) {
        errno=ENOTDIR;
        goto done;
      }
      if (sym_check_permission(physical,1,&info)) goto done;
      if (length==2 && used>1) {
        while (used>1 && work[used-1]!='/') --used;
        if (used>1) --used;
      }
      continue;
    }
    if (used+length+1>=sizeof work) {
      errno=ENAMETOOLONG;
      goto done;
    }
    if (used>1) work[used++]='/';
    size_t parent=used;
    if (used!=start) memmove(work+used,work+start,length);
    used+=length;
    if (!work[pos]) break; /* final link belongs to open/lstat/unlink */
    work[used]=0;
    const char *physical=raw(work,host,sizeof host);
    if (!physical) goto done;
    char metadata[SYM_PATH],target[SYM_PATH];
    int link=sym_probe(physical,metadata,target);
    /* Terminating an uncompacted prefix temporarily hid the separator. */
    work[pos]='/';
    if (link<0) goto done;
    if (link) {
      if (++hops>40) {
        errno=ELOOP;
        goto done;
      }
      if (sym_expand(work,pos,work,target[0]=='/' ? 0 : parent,target)) goto done;
      goto restart_namespace;
    }
  }
  if (work[pos-1]=='/' && used>1) work[used++]='/';
  work[used]=0;
  result=sym_copy(out,cap,work);
done:
  sym_leave();
  return result;
}
/* Keep per-link scratch buffers off the ordinary file lookup stack. */
static int sym_walk_links(char *work,int follow)
{
  size_t root=sym_namespace_length(work);
  unsigned hops=0;
restart:
  for (size_t start=0;;) {
    while (work[start]=='/') ++start;
    if (!work[start]) break;
    size_t i=start;
    while (work[i] && work[i]!='/') ++i;
    /* Terminate the component in place. Restore the suffix before expanding
     * a link, or before continuing to the next component. */
    char separator=work[i];
    work[i]=0;
    char scratch[SYM_PATH],target[SYM_PATH];
    if (work[start]=='.') {
      int hidden=sym_hidden(work,work+start,target);
      if (hidden<0) return -1;
      if (hidden) {
        errno=ENOENT;
        return -1;
      }
    }
    struct verdict_key key=verdict_key(work,i);
    int link=sym_probe_key(key,scratch,target);
    if (link<0) return -1;
    if (!link && separator && inode_mapper) {
      int above=i<root && (i==1 || namespace_root[i]=='/') && !memcmp(work,namespace_root,i);
      if (!above && sym_search(key)) return -1;
    }
    if (link && (follow || separator)) {
      if (++hops>40) {
        errno=ELOOP;
        return -1;
      }
      /* The probe's metadata path is no longer needed. Reuse its space
       * for mapped paths, keeping the unresolved suffix in work intact. */
      const char *anchor="",*dest=target;
      size_t parent=0;
      bool remap=false;
      if (target[0]=='/' || (target[0] && target[1]==':')) {
        if (path_mapper) dest=path_mapper(target,scratch,sizeof scratch);
        if (!dest) return -1;
      } else {
        anchor=reverse_mapper ? reverse_mapper(work,scratch,sizeof scratch) : work;
        if (!anchor) return -1;
        const char *slash=strrchr(anchor,'/');
        if (slash) parent=(size_t)(slash-anchor+1);
        remap=path_mapper && anchor!=work;
      }
      work[i]=separator;
      if (sym_expand(work,i,anchor,parent,dest)) return -1;
      if (remap) {
        dest=path_mapper(work,scratch,sizeof scratch);
        if (!dest || (dest!=work && sym_copy(work,SYM_PATH,dest))) return -1;
      }
      goto restart;
    }
    work[i]=separator;
    start=i;
  }
  return 0;
}
static bool sym_metadata_path(const char *path)
{
  const char *marker_path=strstr(path,".sym");
  return marker_path && (strstr(marker_path,".sym.") || strstr(marker_path,".sym-stage-"));
}

static int sym_fd_path(int fd,char *out,size_t cap)
{
#ifdef _WIN32
  wchar_t wide[SYM_PATH];
  intptr_t h=_get_osfhandle(fd);
  if (h==-1) {
    errno=EBADF;
    return -1;
  }
  DWORD n=GetFinalPathNameByHandleW((HANDLE)h,wide,SYM_PATH,FILE_NAME_NORMALIZED);
  if (!n || n>=SYM_PATH) {
    errno=EBADF;
    return -1;
  }
  const wchar_t *p=wide;
  if (!wcsncmp(p,L"\\\\?\\UNC\\",8)) {
    p+=6;
    wide[6]=L'\\';
  }
  else if (!wcsncmp(p,L"\\\\?\\",4)) p+=4;
  if (!WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,p,-1,out,(int)cap,NULL,NULL)) {
    errno=ENAMETOOLONG;
    return -1;
  }
  for (char *s=out; *s; ++s) if (*s=='\\') *s='/';
  return 0;
#elif defined(__APPLE__)
  char name[PATH_MAX];
  if (fcntl(fd,F_GETPATH,name)) return -1;
  return sym_copy(out,cap,name);
#else
  char name[64];
  snprintf(name,sizeof name,"/proc/self/fd/%d",fd);
  ptrdiff_t n=luna_file_readlink(name,out,cap-1);
  if (n<0) return -1;
  if ((size_t)n>=cap-1) {
    errno=ENAMETOOLONG;
    return -1;
  }
  out[n]=0;
  return 0;
#endif
}
/* A nonempty relative lookup also checks the descriptor is a directory.
 * Retain its result for the caller, but still map the full guest path. */
static int sym_at(int fd,const char *path,char *out,luna_file_info *child,int flags)
{
  if (!path) {
    errno=EFAULT;
    return -1;
  }
  if (fd==LUNA_AT_FDCWD || path[0]=='/' || (path[0] && path[1]==':'))
    return path==out ? 0 : sym_copy(out,SYM_PATH,path);
  int found=0;
#ifdef __linux__
  found=child && *path && !luna_file_infoat(fd,path,child,flags);
#else
  (void)child;
  (void)flags;
#endif
  if (!found) {
    luna_file_info info;
    if (luna_file_fd_info(fd,&info)) return -1;
    if ((info.mode&0170000)!=0040000) {
      errno=ENOTDIR;
      return -1;
    }
  }
  if (sym_fd_path(fd,out,SYM_PATH)) return -1;
  size_t base=strlen(out),length=strlen(path);
  if (base>=SYM_PATH-1 || length>=SYM_PATH-base-1) {
    errno=ENAMETOOLONG;
    return -1;
  }
  out[base]='/';
  memcpy(out+base+1,path,length+1);
  return found;
}

/* A host entry takes precedence over .sym. Only missing or reserved
 * names require a mutable buffer for component-by-component resolution. */
static int sym_existing(const char *actual,luna_file_info *info,int lookup,int found)
{
  if (!*actual) {
    errno=ENOENT;
    return -1;
  }
  if (sym_metadata_path(actual) ||
      (!found && luna_file_infoat(LUNA_AT_FDCWD,actual,info,lookup)))
    return 0;

  if (inode_mapper) {
    size_t root=sym_namespace_length(actual);
    const char *slash=actual+(root ? root : 1);
    while ((slash=strchr(slash,'/'))) {
      if (slash[-1]!='/' && sym_search(verdict_key(actual,(size_t)(slash-actual)))) return -1;
      ++slash;
    }
  }
  return 1;
}

/* Windows junctions can look like directories. */
static bool sym_needs_follow(const luna_file_info *info)
{
#ifdef _WIN32
  (void)info;
  return true;
#else
  return S_ISLNK(info->mode);
#endif
}

/* Return 1 if the lookup supplies the requested stat, 0 if only the path
 * is ready, and -1 on error. The caller owns a full SYM_PATH work buffer. */
static int sym_resolve_at(int fd,const char *path,char *actual,int follow,
                          luna_file_info *info,int flags)
{
  luna_file_info existing;
  int lookup=LUNA_AT_NOFOLLOW | (flags & LUNA_AT_NO_AUTOMOUNT);
  int found=sym_at(fd,path,actual,&existing,lookup);
  if (found<0) return -1;
  int present=sym_existing(actual,&existing,lookup,found);
  if (present<0) return -1;
  if (!present) return sym_walk_links(actual,follow);
  if (!info || (follow && sym_needs_follow(&existing))) return 0;
  *info=existing;
  return 1;
}

static int sym_resolve(const char *path,char *actual,int follow)
{
  return sym_resolve_at(LUNA_AT_FDCWD,path,actual,follow,NULL,0);
}

static __attribute__((noinline)) int sym_resolve_links(const char *path,char *out,size_t cap,int follow)
{
  char actual[SYM_PATH];
  if (sym_copy(actual,sizeof actual,path) || sym_walk_links(actual,follow)) return -1;
  return sym_copy(out,cap,actual);
}
int luna_symlink_resolve(const char *path,char *out,size_t cap,int follow)
{
  if (!path || strlen(path)>=SYM_PATH) {
    errno=path ? ENAMETOOLONG : EFAULT;
    return -1;
  }
  sym_enter();
  luna_file_info info;
  int r=sym_existing(path,&info,LUNA_AT_NOFOLLOW,0);
  if (r>0) r=sym_copy(out,cap,path);
  else if (!r) r=sym_resolve_links(path,out,cap,follow);
  sym_leave();
  return r;
}

/* Keep metadata and target buffers off the normal follow path. */
static __attribute__((noinline)) int sym_is_link(const char *path,luna_file_info *info)
{
  char metadata[SYM_PATH],target[SYM_PATH];
  int link=sym_probe(path,metadata,target);
  if (link==1 && info) {
    if (luna_file_infoat(LUNA_AT_FDCWD,metadata,info,LUNA_AT_NOFOLLOW)) return -1;
    info->mode=0120000|0777;
    info->size=(int64_t)strlen(target);
  }
  return link;
}
static int sym_publish(const char *from,const char *to)
{
#ifdef _WIN32
  wchar_t a[SYM_PATH],b[SYM_PATH];
  if (!MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,from,-1,a,SYM_PATH) ||
      !MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,to,-1,b,SYM_PATH)) {
    errno=EINVAL;
    return -1;
  }
  if (MoveFileExW(a,b,0)) return 0;
  DWORD e=GetLastError();
  errno=e==ERROR_ALREADY_EXISTS || e==ERROR_FILE_EXISTS ? EEXIST :
        e==ERROR_ACCESS_DENIED ? EACCES : e==ERROR_PATH_NOT_FOUND ? ENOENT : EIO;
  return -1;
#elif defined(__linux__) && defined(SYS_renameat2)
  if (!syscall(SYS_renameat2,AT_FDCWD,from,AT_FDCWD,to,1)) return 0;
  if (errno!=ENOSYS && errno!=EINVAL) return -1;
  if (luna_file_link(from,to)) return -1;
  return luna_file_unlink(from);
#elif defined(__APPLE__)
  if (!renamex_np(from,to,RENAME_EXCL)) return 0;
  if (errno!=ENOTSUP && errno!=EINVAL) return -1;
  /* The volume cannot rename exclusively (exFAT, FAT: no hard links either).  Every creation in this layer
   * runs under sym_enter(), so checking that the name is free and then renaming is exclusive within the
   * process, which is the only writer of a guest's metadata. */
  struct stat taken;
  if (!lstat(to,&taken)) {
    errno=EEXIST;
    return -1;
  }
  if (errno!=ENOENT) return -1;
  return rename(from,to);
#else
  if (luna_file_link(from,to)) return -1;
  return luna_file_unlink(from);
#endif
}
int luna_symlink_create(const char *target,const char *path)
{
  if (!target || !path) {
    errno=EFAULT;
    return -1;
  }
  if (!*target) {
    errno=ENOENT;
    return -1;
  }
  if (strlen(target)>=SYM_PATH) {
    errno=ENAMETOOLONG;
    return -1;
  }
  sym_enter();
  verdicts_changed();
  char actual[SYM_PATH],metadata[SYM_PATH],stage[SYM_PATH];
  int r=-1;
  if (sym_resolve(path,actual,0) || sym_name(actual,metadata,sizeof metadata)) goto done;
  if (sym_parent_permission(actual,3)) goto done;
  luna_file_info info;
  if (!luna_file_infoat(LUNA_AT_FDCWD,actual,&info,LUNA_AT_NOFOLLOW) ||
      !luna_file_infoat(LUNA_AT_FDCWD,metadata,&info,LUNA_AT_NOFOLLOW)) {
    errno=EEXIST;
    goto done;
  }
  if (errno!=ENOENT) goto done;
  const char *leaf=strrchr(metadata,'/');
  size_t parent=leaf ? (size_t)(leaf-metadata+1) : 0;
  int length=snprintf(stage,sizeof stage,"%.*s.sym-stage-XXXXXX",(int)parent,metadata);
  if (length<0 || (size_t)length>=sizeof stage) {
    errno=ENAMETOOLONG;
    goto done;
  }
  int fd=luna_file_mkstemp(stage);
  if (fd<0) goto done;
  const char *parts[]= {marker,target};
  size_t lengths[]= {sizeof marker-1,strlen(target)};
  int good=1;
  for (int i=0; i<2 && good; ++i) {
    size_t sent=0;
    while (sent<lengths[i]) {
      ptrdiff_t n=luna_fd_write(fd,parts[i]+sent,lengths[i]-sent);
      if (n<0 && errno==EINTR) continue;
      if (n<=0) {
        if (!n) errno=EIO;
        good=0;
        break;
      }
      sent+=(size_t)n;
    }
  }
  int error=errno;
  if (luna_fd_close(fd) && good) {
    good=0;
    error=errno;
  }
  if (good) {
    r=sym_publish(stage,metadata);
    error=errno;
  }
  (void)luna_file_unlink(stage);
  errno=error;
done:
  sym_leave();
  return r;
}

ptrdiff_t luna_symlink_readlink(const char *path,char *out,size_t cap)
{
  if (!cap) {
    errno=EINVAL;
    return -1;
  }
  sym_enter();
  char actual[SYM_PATH],metadata[SYM_PATH],target[SYM_PATH];
  ptrdiff_t r=-1;
  if (!sym_resolve(path,actual,0)) {
    int link=sym_probe(actual,metadata,target);
    if (link==1) {
      size_t n=strlen(target);
      if (n>cap) n=cap;
      memcpy(out,target,n);
      r=(ptrdiff_t)n;
    }
    else if (!link) r=luna_file_readlink(actual,out,cap);
  }
  sym_leave();
  return r;
}
static int sym_prepare_open(int fd,const char *path,char *actual,int flags,int exclusive)
{
  int nofollow=exclusive || (flags&LUNA_FILE_NOFOLLOW);
  luna_file_info info;
  int resolved=sym_resolve_at(fd,path,actual,!nofollow,&info,0);
  if (resolved<0) return -1;
  if (nofollow && !resolved) {
    int link=sym_is_link(actual,NULL);
    if (link<0) return -1;
    if (link) {
      errno=exclusive ? EEXIST : ELOOP;
      return -1;
    }
  }
  return sym_open_permission(actual,flags,resolved && !sym_needs_follow(&info) ? &info : NULL);
}
int luna_symlink_openat(int fd,const char *path,int flags,unsigned mode)
{
  sym_enter();
  char actual[SYM_PATH];
  int exclusive=(flags&O_CREAT) && (flags&O_EXCL);
  int r=sym_prepare_open(fd,path,actual,flags,exclusive) ? -1 : luna_file_open(actual,flags,mode);
  sym_leave();
  return r;
}
int luna_symlink_open(const char *p,int flags,unsigned mode)
{
  return luna_symlink_openat(LUNA_AT_FDCWD,p,flags,mode);
}
FILE *luna_symlink_fopen(const char *path,const char *mode)
{
  sym_enter();
  char actual[SYM_PATH];
  int flags=mode && *mode=='r' ? O_RDONLY : O_WRONLY|O_CREAT;
  if (mode && strchr(mode,'+')) flags=(flags&~O_ACCMODE)|O_RDWR;
  if (mode && *mode=='w') flags|=O_TRUNC;
  if (mode && strchr(mode,'x')) flags|=O_EXCL;
  FILE *r=NULL;
  if (!sym_prepare_open(LUNA_AT_FDCWD,path,actual,flags,flags&O_EXCL)) r=luna_file_fopen(actual,mode);
  sym_leave();
  return r;
}
int luna_symlink_fd_info(int fd,luna_file_info *info)
{
  sym_enter();
  int r=luna_file_fd_info(fd,info);
  if (!r && inode_mapper) {
    char path[SYM_PATH];
    int saved=errno;
    if (!sym_fd_path(fd,path,sizeof path)) sym_inode(path,info);
    errno=saved;
  }
  sym_leave();
  return r;
}
int luna_symlink_fd_chmod(int fd,unsigned mode)
{
  sym_enter();
  verdicts_changed();
  luna_file_info info;
  int r=luna_symlink_fd_info(fd,&info);
  if (!r) {
    char path[SYM_PATH];
    if (inode_mapper && !sym_fd_path(fd,path,sizeof path) && sym_inode(path,&info) && info.uid!=file_uid) {
      errno=EPERM;
      r=-1;
    } else r=luna_file_fd_chmod(fd,mode);
  }
  sym_leave();
  return r;
}
/* The guest's /dev/urandom and /dev/random are served by the file backend as
 * synthetic character devices on Windows (the host has no /dev tree).  The
 * symlink resolver walks the host namespace and fails with ENOENT before the
 * backend's path hook runs, so answer these exact guest names directly.  On
 * POSIX the backend stats/accesses the real device node; bypassing the
 * resolver is equivalent for a non-symlink character device. */
static int sym_is_synthetic_random(const char *path)
{
  return path && (strcmp(path, "/dev/urandom") == 0 ||
                  strcmp(path, "/dev/random") == 0);
}

int luna_symlink_infoat(int fd,const char *path,luna_file_info *info,int flags)
{
  if (flags&~(LUNA_AT_NOFOLLOW|LUNA_AT_NO_AUTOMOUNT|LUNA_AT_EMPTY_PATH)) {
    errno=EINVAL;
    return -1;
  }
  if (sym_is_synthetic_random(path))
    return luna_file_infoat(fd,path,info,flags);
  if (path && !*path && (flags&LUNA_AT_EMPTY_PATH) && fd!=LUNA_AT_FDCWD) return luna_symlink_fd_info(fd,info);
  sym_enter();
  char actual[SYM_PATH];
  int resolved=sym_resolve_at(fd,path,actual,!(flags&LUNA_AT_NOFOLLOW),info,flags);
  if (!resolved && (flags&LUNA_AT_NOFOLLOW)) resolved=sym_is_link(actual,info);
  int r=resolved>0 ? 0 : resolved;
  if (!resolved) r=luna_file_infoat(LUNA_AT_FDCWD,actual,info,flags);
  if (!r && inode_mapper) sym_inode(actual,info);
  sym_leave();
  return r;
}
int luna_symlink_unlinkat(int fd,const char *path,int flags)
{
  if (flags&~LUNA_AT_REMOVEDIR) {
    errno=EINVAL;
    return -1;
  }
  sym_enter();
  verdicts_changed();
  char actual[SYM_PATH],metadata[SYM_PATH],target[SYM_PATH];
  int r=-1;
  if (!sym_resolve_at(fd,path,actual,0,NULL,0)) {
    int link=sym_probe(actual,metadata,target);
    if (sym_parent_permission(actual,3)) link=-1;
    if (link==1) {
      if (flags&LUNA_AT_REMOVEDIR) errno=ENOTDIR;
      else r=luna_file_unlink(metadata);
    } else if (!link) r=luna_file_unlinkat(LUNA_AT_FDCWD,actual,flags);
  }
  sym_leave();
  return r;
}
int luna_symlink_unlink(const char *p) {
  return luna_symlink_unlinkat(LUNA_AT_FDCWD,p,0);
}
int luna_symlink_accessat(int fd,const char *path,int mode,int flags)
{
  if ((mode&~7) || (flags&~(LUNA_AT_NOFOLLOW|LUNA_AT_EACCESS))) {
    errno=EINVAL;
    return -1;
  }
  if (sym_is_synthetic_random(path))
    return luna_file_accessat(fd,path,mode,flags);
  sym_enter();
  char actual[SYM_PATH];
  int r=-1;
  int follow=!(flags&LUNA_AT_NOFOLLOW);
  luna_file_info info;
  int resolved=sym_resolve_at(fd,path,actual,follow,&info,0);
  if (resolved>=0) {
    int link=follow || resolved ? 0 : sym_is_link(actual,NULL);
    if (link==1) r=0;
    else if (!link) {
      int denied=resolved && !sym_needs_follow(&info) ? sym_check_permission(actual,mode,&info) : sym_permission(actual,mode,0);
      if (!denied) r=luna_file_accessat(LUNA_AT_FDCWD,actual,mode,flags);
    }
  }
  sym_leave();
  return r;
}
int luna_symlink_access(const char *p,int mode) {
  return luna_symlink_accessat(LUNA_AT_FDCWD,p,mode,0);
}

int luna_symlink_mkdirat(int dirfd,const char *path,unsigned mode)
{
  if (path && !*path) {
    errno=ENOENT;
    return -1;
  }
  sym_enter();
  char actual[SYM_PATH];
  int r=-1;
  if (sym_at(dirfd,path,actual,NULL,0)) goto done;
  verdicts_changed();
  size_t n=strlen(actual);
  while (n>1 && actual[n-1]=='/' && !(n==3 && actual[1]==':')) actual[--n]=0;
  luna_file_info existing;
  int resolved=sym_resolve_at(LUNA_AT_FDCWD,actual,actual,0,&existing,0);
  if (resolved<0) goto done;
  int link=resolved ? 0 : sym_is_link(actual,NULL);
  if (resolved || link==1 || !luna_file_infoat(LUNA_AT_FDCWD,actual,&existing,LUNA_AT_NOFOLLOW))
    errno=EEXIST;
  else if (!link && !sym_parent_permission(actual,3)) r=luna_file_mkdir(actual,mode);
done:
  sym_leave();
  return r;
}
int luna_symlink_mkdir(const char *path,unsigned mode)
{
  return luna_symlink_mkdirat(LUNA_AT_FDCWD,path,mode);
}
int luna_symlink_chmodat(int fd,const char *path,unsigned mode,int flags)
{
  sym_enter();
  verdicts_changed();
  char actual[SYM_PATH];
  int r=-1;
  if (!sym_resolve_at(fd,path,actual,!(flags&LUNA_AT_NOFOLLOW),NULL,0)) {
    int link=flags&LUNA_AT_NOFOLLOW ? sym_is_link(actual,NULL) : 0;
    if (link==1) errno=EOPNOTSUPP;
    else if (!link && !sym_owner_permission(actual)) r=luna_file_chmodat(LUNA_AT_FDCWD,actual,mode,flags);
  }
  sym_leave();
  return r;
}
int luna_symlink_timesat(int fd,const char *path,const luna_file_time times[2],int flags)
{
  if (path && !*path) return luna_file_timesat(fd,path,times,flags);
  sym_enter();
  char actual[SYM_PATH],metadata[SYM_PATH],target[SYM_PATH];
  int r=-1;
  if (!sym_resolve_at(fd,path,actual,!(flags&LUNA_AT_NOFOLLOW),NULL,0)) {
    int link=flags&LUNA_AT_NOFOLLOW ? sym_probe(actual,metadata,target) : 0;
    if (link>=0 && !sym_owner_permission(link ? metadata : actual)) r=luna_file_timesat(LUNA_AT_FDCWD,link ? metadata : actual,times,flags);
  }
  sym_leave();
  return r;
}
int luna_symlink_set_modified(const char *path,int64_t ms)
{
  sym_enter();
  char actual[SYM_PATH];
  int r=-1;
  if (!sym_resolve(path,actual,1) && !sym_owner_permission(actual)) r=luna_file_set_modified(actual,ms);
  sym_leave();
  return r;
}
int luna_symlink_link(const char *from,const char *to)
{
  sym_enter();
  verdicts_changed();
  char a[SYM_PATH],b[SYM_PATH],ma[SYM_PATH],mb[SYM_PATH],target[SYM_PATH];
  int r=-1;
  if (!sym_resolve(from,a,0) && !sym_resolve(to,b,0) && !sym_parent_permission(b,3)) {
    int sa=sym_probe(a,ma,target),sb=sym_probe(b,mb,target);
    if (sb==1) errno=EEXIST;
    else if (sa>=0 && !sb) {
      if (sa) {
        luna_file_info info;
        if (!luna_file_infoat(LUNA_AT_FDCWD,b,&info,LUNA_AT_NOFOLLOW)) errno=EEXIST;
        else if (!sym_name(b,mb,sizeof mb)) r=luna_file_link(ma,mb);
      } else r=luna_file_link(a,b);
    }
  }
  sym_leave();
  return r;
}
static int sym_stat(const char *path,struct stat *info,int follow)
{
  sym_enter();
  char actual[SYM_PATH],metadata[SYM_PATH],target[SYM_PATH];
  int r=-1;
  if (!sym_resolve(path,actual,follow)) {
    int link=!follow ? sym_probe(actual,metadata,target) : 0;
    if (link==1) {
      r=stat(metadata,info);
      if (!r) {
        info->st_mode=0120000|0777;
        info->st_size=(off_t)strlen(target);
      }
    } else if (!link) {
#ifdef _WIN32
      r=stat(actual,info);
#else
      r=follow ? stat(actual,info) : lstat(actual,info);
#endif
    }
  }
  if (!r && inode_mapper) {
    luna_file_info projected= {0};
    projected.uid=info->st_uid;
    projected.gid=info->st_gid;
    projected.mode=info->st_mode;
    projected.size=(int64_t)info->st_size;
    if (sym_inode(actual,&projected)) {
      info->st_uid=projected.uid;
      info->st_gid=projected.gid;
      info->st_mode=projected.mode;
      /* procfs files report no size: the mapper says so by zeroing it. */
      info->st_size=(off_t)projected.size;
    }
  }
  sym_leave();
  return r;
}
int luna_file_stat_follow(const char *p,struct stat *info) {
  return sym_stat(p,info,1);
}
char *luna_symlink_realpath(const char *path,char *out,size_t cap)
{
  sym_enter();
  char actual[SYM_PATH];
  char *r=NULL;
  if (!sym_resolve(path,actual,1)) r=luna_file_realpath(actual,out,cap);
  sym_leave();
  return r;
}
char *luna_file_canonical_namespace(const char *path,char *out,size_t capacity,
                                    luna_symlink_mapper mapper,luna_symlink_mapper reverse)
{
  if(!path || path[0]!='/' || !out || !capacity || !mapper) {
    errno=EINVAL;
    return NULL;
  }
  char work[SYM_PATH],mapped[SYM_PATH],resolved[SYM_PATH];
  strcpy(work,"/");
  size_t used=1;
  for(size_t at=1; path[at];) {
    while(path[at]=='/')++at;
    if(!path[at])break;
    size_t start=at;
    while(path[at] && path[at]!='/')++at;
    size_t n=at-start;
    if(n==1 && path[start]=='.')continue;
    if(n==2 && path[start]=='.' && path[start+1]=='.') {
      while(used>1 && work[used-1]!='/')--used;
      if(used>1)--used;
      work[used]=0;
      continue;
    }
    if(used+n+2>sizeof work) {
      errno=ENAMETOOLONG;
      return NULL;
    }
    if(used>1)work[used++]='/';
    memcpy(work+used,path+start,n);
    used+=n;
    work[used]=0;
    const char *physical=mapper(work,mapped,sizeof mapped);
    if(!physical) {
      if(errno==ENOENT || errno==ENOTDIR)continue;
      return NULL;
    }
    if(luna_symlink_realpath(physical,resolved,sizeof resolved)) {
      const char *logical=reverse ? reverse(resolved,mapped,sizeof mapped) : resolved;
      if(!logical)return NULL;
      /* Unprojected host mount details are not Android path components. */
      if(logical!=resolved) {
        used=strlen(logical);
        if(used>=sizeof work) {
          errno=ENAMETOOLONG;
          return NULL;
        }
        memcpy(work,logical,used+1);
      }
    } else if(errno!=ENOENT && errno!=ENOTDIR)return NULL;
  }
  if(used>=capacity) {
    errno=ENAMETOOLONG;
    return NULL;
  }
  memcpy(out,work,used+1);
  return out;
}
int luna_symlink_renameat(int fromfd,const char *from,int tofd,const char *to)
{
  sym_enter();
  char a[SYM_PATH],b[SYM_PATH],ma[SYM_PATH],mb[SYM_PATH],target[SYM_PATH];
  int r=-1;
  /* Validate both dirfds before resolving either path. */
  if (sym_at(fromfd,from,a,NULL,0) || sym_at(tofd,to,b,NULL,0)) goto done;
  verdicts_changed();
  if (sym_resolve(a,a,0) || sym_resolve(b,b,0)) goto done;
  if (sym_parent_permission(a,3) || sym_parent_permission(b,3)) goto done;
  int sa=sym_probe(a,ma,target),sb=sym_probe(b,mb,target);
  if (sa<0 || sb<0) goto done;
  luna_file_info ai,bi;
  int have_b=!luna_file_infoat(LUNA_AT_FDCWD,sb ? mb : b,&bi,LUNA_AT_NOFOLLOW);
  if (luna_file_infoat(LUNA_AT_FDCWD,sa ? ma : a,&ai,LUNA_AT_NOFOLLOW)) goto done;
  if (have_b && ai.device==bi.device && ai.inode==bi.inode) {
    r=0;
    goto done;
  }
  if (have_b && ((ai.mode&0170000)==0040000) != ((bi.mode&0170000)==0040000)) {
    errno=(ai.mode&0170000)==0040000 ? ENOTDIR : EISDIR;
    goto done;
  }
  if (sa==sb) {
    r=luna_file_rename(sa ? ma : a,sb ? mb : b);
    goto done;
  }
  if (!sa) {
    r=luna_file_rename(a,b);
    if (!r) r=luna_file_unlink(mb);
    goto done;
  }
  if (sym_name(b,mb,sizeof mb)) goto done;
  if (!luna_file_infoat(LUNA_AT_FDCWD,mb,&bi,LUNA_AT_NOFOLLOW)) {
    errno=EEXIST;
    goto done;
  }
  r=sym_publish(ma,mb);
  if (!r && have_b && luna_file_unlink(b)) {
    int e=errno;
    (void)luna_file_rename(mb,ma);
    errno=e;
    r=-1;
  }
done:
  sym_leave();
  return r;
}

int luna_symlink_rename(const char *from,const char *to)
{
  return luna_symlink_renameat(LUNA_AT_FDCWD,from,LUNA_AT_FDCWD,to);
}

struct sym_directory {
  luna_directory *native;
  size_t path_len;
  luna_directory_entry entry;
  unsigned extras;
  struct sym_directory *next;
  char path[];
};
static struct sym_directory *directories;
static luna_directory *sym_register_dir(luna_directory *dir,const char *path)
{
  if (!dir) return NULL;
  size_t length=strlen(path);
  struct sym_directory *record=malloc(sizeof *record+length+1);
  if (!record) {
    luna_directory_close(dir);
    errno=ENOMEM;
    return NULL;
  }
  record->native=dir;
  record->extras=0;
  record->path_len=length;
  memcpy(record->path,path,length+1);
  record->next=directories;
  directories=record;
  return dir;
}
luna_directory *luna_symlink_directory_open(const char *path)
{
  sym_enter();
  char actual[SYM_PATH];
  luna_directory *r=NULL;
  if (!sym_resolve(path,actual,1) && !sym_permission(actual,4,1)) r=sym_register_dir(luna_directory_open(actual),actual);
  sym_leave();
  return r;
}
luna_directory *luna_symlink_directory_open_fd(int fd)
{
  sym_enter();
  char path[SYM_PATH];
  luna_directory *r=NULL;
  if (!sym_fd_path(fd,path,sizeof path) && !sym_permission(path,4,1)) r=sym_register_dir(luna_directory_open_fd(fd),path);
  sym_leave();
  return r;
}
luna_directory_entry *luna_symlink_directory_read(luna_directory *dir)
{
  sym_enter();
  struct sym_directory *record=directories;
  while (record && record->native!=dir) record=record->next;
  luna_directory_entry *entry;
  while ((entry=luna_directory_read(dir)) && record) {
    if (dir_hide && dir_hide(record->path,entry->d_name)) continue;
    const char *name=entry->d_name;
    if (strncmp(name,".sym",4)) break;
    bool staging=!strncmp(name,".sym-stage-",11);
    if (!staging && name[4]!='.') break;
    char full[SYM_PATH],target[SYM_PATH];
    size_t base=record->path_len, length=strlen(name);
    if (base+length+2>sizeof full) break;
    memcpy(full,record->path,base);
    full[base++]='/';
    memcpy(full+base,name,length+1);
    if (sym_text(full,target,sizeof target)!=1) break;
    if (staging) continue;
    /* Reuse the directory prefix for the real-file collision check. */
    size_t bytes=length-5+1;
    if (bytes>sizeof record->entry.d_name) break;
    memcpy(full+base,name+5,bytes);
    luna_file_info info;
    if (!luna_file_infoat(LUNA_AT_FDCWD,full,&info,LUNA_AT_NOFOLLOW)) break;
    /* Native readdir records may be shorter than sizeof(struct dirent). */
    memcpy(&record->entry,entry,offsetof(luna_directory_entry,d_name));
    memcpy(record->entry.d_name,name+5,bytes);
#ifdef _DIRENT_HAVE_D_NAMLEN
    record->entry.d_namlen=bytes-1;
#endif
    record->entry.d_type=LUNA_DT_LNK;
    entry=&record->entry;
    break;
  }
  if (!entry && record && dir_extra) {
    unsigned char type=LUNA_DT_REG;
    const char *name=dir_extra(record->path,record->extras,&type);
    if (name) {
      ++record->extras;
      memset(&record->entry,0,sizeof record->entry);
      record->entry.d_ino=1000000u+record->extras;
      record->entry.d_type=type;
      snprintf(record->entry.d_name,sizeof record->entry.d_name,"%s",name);
      entry=&record->entry;
    }
  }
  sym_leave();
  return entry;
}
int luna_symlink_directory_close(luna_directory *dir)
{
  sym_enter();
  struct sym_directory **at=&directories;
  while (*at && (*at)->native!=dir) at=&(*at)->next;
  if (*at) {
    struct sym_directory *old=*at;
    *at=old->next;
    free(old);
  }
  int r=luna_directory_close(dir);
  sym_leave();
  return r;
}

/* Android 12 init data directories. Keep creation and guest ownership in one
 * table: the host process owns backing files, the Android system owns these
 * mount points. /data/user/0 is a namespace binding to /data/data. */
static const struct {
  const char *name;
  unsigned mode,uid,gid;
} android_fs_dirs[]= {
  {"data",0771,1000,1000},{"data/data",0771,1000,1000},
  {"data/user",0711,1000,1000},{"data/user_de",0711,1000,1000},
  {"data/user_de/0",0771,1000,1000},{"data/app",0771,1000,1000},
  {"data/local",0751,0,0},{"data/local/tmp",0771,2000,2000},
  {"data/misc",01771,1000,9998},{"data/system",0775,1000,1000},
  /* Created by init: the Widevine HAL's .rc does `mkdir /data/vendor/mediadrm 0770 media mediadrm`, and the
   * plugin, which runs in the app process here, keeps its keybox and provisioning state below it. */
  {"data/vendor",0771,0,0},{"data/vendor/mediadrm",0770,1013,1031},
  /* The read-only platform: root's, with /system/bin in the shell group. */
  {"system",0755,0,0},{"system/bin",0755,0,2000},{"system/usr",0755,0,0},
  {"system/app",0755,0,0},{"system/priv-app",0755,0,0},{"system/framework",0755,0,0},
  {"system/etc",0755,0,0},{"product",0755,0,0},{"product/app",0755,0,0},
  {"product/priv-app",0755,0,0},{"system_ext",0755,0,0},
  /* Mounted by init on every device (mountinfo lists both), /vendor in the shell group. */
  {"vendor",0755,0,2000},{"storage",0755,2000,9997},{"storage/emulated",0755,0,9997},
};
/* Files the platform image carries (see android_system_bin() in apk.c): same owner as bin. */
static const struct {
  const char *name;
  unsigned mode,uid,gid;
} android_fs_files[]= {
  {"system/bin/app_process64",0755,0,2000},{"system/bin/app_process32",0755,0,2000},
};
/* The read-only platform partitions: root's on every device, whatever the host user that
 * unpacked them is.  Directories are 0755; files 0644, and 0755 under a bin directory. */
/* Each partition is its own mount with its own device number, the ones the process's
 * mountinfo lists: /system (with system_ext and product) is 0:21, /vendor 0:22, and the
 * APEX tree 0:29.  Linux packs minor numbers above bit 8 of st_dev.  The mount point itself
 * is on the mounted device, as are its children. */
static void luna_android_platform_device(const char *path,luna_file_info *info)
{
  luna_android_mount_device(path,info);
  /* The partition image builder stamps every file with one fixed time (2009-01-01 UTC);
   * the host's times say when this tree was unpacked here. */
  if (info->device==21 || info->device==22)
    info->accessed=info->modified=info->changed=(luna_file_time){1230768000,0};
}
/* The device a path's filesystem has on the modeled device, from the same mount table the
 * process's mountinfo prints: / (with /system, /product) 0:21, /vendor 0:22, /data 0:23,
 * /storage/emulated 0:24, /proc 0:5, /apex 0:29.  Everything under one mount shares one
 * st_dev; the host's own device numbers (its tmpfs, its disk) belong to no such mount. */
void luna_android_mount_device(const char *path,luna_file_info *info)
{
  static const struct { const char *root; unsigned minor; } mounts[]={
    {"/system",21},{"/system_ext",21},{"/product",21},{"/vendor",22},{"/apex",29},
    {"/data",23},{"/storage",24},{"/sdcard",24},{"/mnt/user",24},{"/proc",5},{NULL,0}
  };
  for (unsigned i=0; mounts[i].root; ++i) {
    size_t n=strlen(mounts[i].root);
    if (strncmp(path,mounts[i].root,n) || (path[n] && path[n]!='/')) continue;
    const unsigned minor=mounts[i].minor;
    info->device=(uint64_t)(minor&0xffu)|((uint64_t)(minor&~0xffu)<<12);
    return;
  }
}
static int luna_android_platform_inode(const char *path,luna_file_info *info)
{
  static const char *const roots[]={"/system","/system_ext","/product","/vendor","/apex",NULL};
  for (const char *const *r=roots; *r; ++r) {
    size_t n=strlen(*r);
    if (strncmp(path,*r,n) || (path[n] && path[n]!='/')) continue;
    const unsigned type=info->mode&~07777u;
    const int link=(type&0170000u)==0120000u;
    const int directory=(type&0170000u)==0040000u;
    const int bin=strstr(path,"/bin/")!=NULL;
    info->uid=0;
    info->gid=bin ? 2000u : 0u;
    /* Android's image builder gives symlinks 0755 (`lrwxr-xr-x`), not the 0777 of a Linux one. */
    info->mode=type|(link||directory||bin ? 0755u : 0644u);
    luna_android_platform_device(path,info);
    return 1;
  }
  return 0;
}
int luna_android_fs_inode(const char *path,luna_file_info *info)
{
  if (!path || *path!='/' || !info) return 0;
  for (unsigned i=0; i<sizeof android_fs_dirs/sizeof android_fs_dirs[0]; ++i) {
    if (strcmp(path+1,android_fs_dirs[i].name)) continue;
    info->uid=android_fs_dirs[i].uid;
    info->gid=android_fs_dirs[i].gid;
    info->mode=(info->mode&~07777u)|android_fs_dirs[i].mode;
    luna_android_platform_device(path,info);
    return 1;
  }
  for (unsigned i=0; i<sizeof android_fs_files/sizeof android_fs_files[0]; ++i) {
    if (strcmp(path+1,android_fs_files[i].name)) continue;
    info->uid=android_fs_files[i].uid;
    info->gid=android_fs_files[i].gid;
    info->mode=(info->mode&~07777u)|android_fs_files[i].mode;
    luna_android_platform_device(path,info);
    return 1;
  }
  /* What the Widevine HAL service creates below its init-made directory belongs to the service. */
  if (!strncmp(path,"/data/vendor/mediadrm/",22)) {
    info->uid=1013;
    info->gid=1031;
    luna_android_platform_device(path,info);
    return 1;
  }
  return luna_android_platform_inode(path,info);
}
/* Do not follow a replacement link or overwrite existing user data. The
 * configured root may itself be a host mount; children belong to this layout. */
static int luna_android_fs_directory(const char *path, unsigned mode)
{
  if (!luna_file_mkdir(path, mode)) return 0;
  if (errno != EEXIST) return -1;
  luna_file_info info;
  if (luna_file_infoat(LUNA_AT_FDCWD,path,&info,LUNA_AT_NOFOLLOW)) return -1;
  if ((info.mode & 0170000u) != 0040000u) {
    errno=ENOTDIR;
    return -1;
  }
  return 0;
}
int luna_android_fs_prepare(const char *root)
{
  if (!root || !*root) {
    errno=EINVAL;
    return -1;
  }
  for (unsigned i=0; i<sizeof android_fs_dirs/sizeof android_fs_dirs[0]; ++i) {
    char path[4096];
    int n=snprintf(path,sizeof path,"%s/%s",root,android_fs_dirs[i].name);
    if (n<0 || (size_t)n>=sizeof path) {
      errno=ENAMETOOLONG;
      return -1;
    }
    if (luna_android_fs_directory(path,android_fs_dirs[i].mode)) return -1;
  }
  /* The root of an Android device carries /etc -> /system/etc; libraries such as
   * Unity's font engine open /etc/fonts.xml through it. */
  char link[4096];
  luna_file_info info;
  int n=snprintf(link,sizeof link,"%s/etc",root);
  if (n<0 || (size_t)n>=sizeof link) {
    errno=ENAMETOOLONG;
    return -1;
  }
  if (luna_symlink_infoat(LUNA_AT_FDCWD,link,&info,LUNA_AT_NOFOLLOW) &&
      luna_symlink_create("/system/etc",link) && errno!=EEXIST) return -1;
  /* /data/user/0 is a bind alias of /data/data. The path mapper implements
   * that binding, including the parent directory and not only app children. */
  return 0;
}

/* Callback-backed host streams. */
struct cookie_file { void *cookie; struct luna_cookie_io io; };
static ptrdiff_t cookie_read(void *p,void *buffer,size_t size)
{
  struct cookie_file *f=p;
  ptrdiff_t n=f->io.read(f->cookie,buffer,size);
  if(n>=0 && (size_t)n>size) { errno=EIO; return -1; }
  return n;
}
static ptrdiff_t cookie_write(void *p,const void *buffer,size_t size)
{
  struct cookie_file *f=p;
  size_t done=0;
  while(done<size) {
    ptrdiff_t n=f->io.write(f->cookie,(const unsigned char *)buffer+done,size-done);
    if(n<=0) return done ? (ptrdiff_t)done : n;
    if((size_t)n>size-done) { errno=EIO; return done ? (ptrdiff_t)done : -1; }
    done+=(size_t)n;
  }
  return (ptrdiff_t)done;
}
static int cookie_close(void *p)
{
  struct cookie_file *f=p;
  int result=f->io.close ? f->io.close(f->cookie) : 0;
  int error=errno;
  free(f); errno=error;
  return result;
}
#if defined(__linux__)
static ssize_t host_read(void *p,char *buffer,size_t size) { return cookie_read(p,buffer,size); }
static ssize_t host_write(void *p,const char *buffer,size_t size) { return cookie_write(p,buffer,size); }
static int host_seek(void *p,off64_t *offset,int whence)
{
  struct cookie_file *f=p;
  int64_t value=(int64_t)*offset;
  int result=f->io.seek(f->cookie,&value,whence);
  if(!result) *offset=(off64_t)value;
  return result;
}
#elif defined(__APPLE__)
static int host_read(void *p,char *buffer,int size) { return (int)cookie_read(p,buffer,(size_t)size); }
static int host_write(void *p,const char *buffer,int size) { return (int)cookie_write(p,buffer,(size_t)size); }
static fpos_t host_seek(void *p,fpos_t offset,int whence)
{
  struct cookie_file *f=p;
  int64_t value=(int64_t)offset;
  return f->io.seek(f->cookie,&value,whence) ? (fpos_t)-1 : (fpos_t)value;
}
#endif
FILE *luna_cookie_file_open(void *cookie,const struct luna_cookie_io *io)
{
  if(!io || (!io->read && !io->write)) { errno=EINVAL; return NULL; }
#if defined(__linux__) || defined(__APPLE__)
  struct cookie_file *f=malloc(sizeof *f);
  if(!f) return NULL;
  f->cookie=cookie; f->io=*io;
  FILE *stream;
#if defined(__linux__)
  cookie_io_functions_t functions={0};
  functions.read=io->read ? host_read : NULL;
  functions.write=io->write ? host_write : NULL;
  functions.seek=io->seek ? host_seek : NULL;
  functions.close=cookie_close;
  stream=fopencookie(f,io->read ? (io->write ? "w+" : "r") : "w",functions);
#else
  stream=funopen(f,io->read ? host_read : NULL,io->write ? host_write : NULL,
                  io->seek ? host_seek : NULL,cookie_close);
#endif
  if(!stream) { int error=errno; free(f); errno=error; }
  return stream;
#else
  (void)cookie;
  errno=ENOSYS; return NULL;
#endif
}
int luna_stdio_flush_output(FILE *stream)
{
#if defined(__linux__)
  flockfile(stream);
  int result=__fpending(stream) ? fflush(stream) : 0;
  int error=errno;
  funlockfile(stream); errno=error;
  return result;
#elif defined(__APPLE__)
  flockfile(stream);
  int result=(stream->_flags & __SWR) ? fflush(stream) : 0;
  int error=errno;
  funlockfile(stream); errno=error;
  return result;
#else
  return fflush(stream);
#endif
}

int luna_file_allocate(int fd,int mode,int64_t offset,int64_t length)
{
#if defined(__linux__)
  return fallocate64(fd,mode,(off64_t)offset,(off64_t)length);
#else
  (void)fd; (void)mode; (void)offset; (void)length;
  errno=ENOSYS;
  return -1;
#endif
}
