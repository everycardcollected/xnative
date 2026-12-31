// xn_gamesave.h: the game's saves on disk, as xnative_xgr.inc reads and writes them. A container is a folder, every save in it a
// folder v<number> with one file per blob (0, 1, ...) and "manifest", which names them. The highest number whose manifest reads and
// whose blobs are all there is the save; anything else is ignored. Nothing here changes or deletes a version that was there before.
#ifndef XN_GAMESAVE_H
#define XN_GAMESAVE_H
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define XGR_GS_MAX        64
#define XGR_GS_MAX_BLOBS  64

// The values of the GDK's error code list (learn.microsoft.com, "Error codes"). It has none for a write that fails for another reason than space;
// that is E_FAIL, "unspecified error".
#define XGR_E_FAIL            0x80004005u
#define XGR_E_GS_NO_SPACE     0x80830003u   // E_GS_OUT_OF_LOCAL_STORAGE
#define XGR_E_GS_TOO_BIG      0x80830005u   // E_GS_UPDATE_TOO_BIG

// Called before every step that touches the disk; the unit test makes it fail or end the process there.
#ifndef XN_GS_STEP
#define XN_GS_STEP(what) 0   // 0: go on, else an errno
#endif
// The same before every step that looks for a save.
#ifndef XN_GS_LOOK
#define XN_GS_LOOK(what, path) 0
#endif
// The wait before a look is tried again, and the one line that says how the tries ended.
#ifndef XN_GS_WAIT
#define XN_GS_WAIT(ms) usleep((useconds_t)(ms) * 1000u)
#endif
#ifndef XN_GS_TOLD
#define XN_GS_TOLD(what, path, tries, err, helped) ((void)(what), (void)(path))
#endif

typedef struct {
  char     cname[128];
  char     display[128];
  uint32_t nblobs;
  char     bnames[XGR_GS_MAX_BLOBS][128];
  uint32_t bsizes[XGR_GS_MAX_BLOBS];
  uint64_t total_size;
  int64_t  mtime;
} XgrGsManifest;

typedef struct {
  char     name[128];
  uint8_t *data;
  size_t   size;
  int      is_delete;
} XgrGsChange;

typedef struct {
  int in_use;
  uint64_t handle;
  char dir[640];
  char name[128];
  char display[128];
  uint32_t nchanges;
  uint32_t bad;      // a write the game handed over could not be taken: the whole update must fail, not lose one blob
  XgrGsChange changes[XGR_GS_MAX_BLOBS];
} XgrGsUpdate;

// "There is nothing" and "could not look" are different answers: the first is 0, the second -1 with errno. Taken for the first, a
// folder that cannot be read for a moment (too many open files, the disk away) is a player without saves.
static int xgr_gs_unread(int err) {
  if (err == ENOENT || err == ENOTDIR) return 0;
  errno = err;
  return -1;
}

// A look that failed for a reason that can pass is tried again up to 5 times, after 10, 20, 40, 80 and 160 ms, before the game gets
// the error. That is up to 0.3 s: never with a lock held.
typedef struct { uint32_t tries; int err; } XgrGsTry;

static int xgr_gs_can_pass(int err) {
  return err == EMFILE || err == ENFILE || err == ENOMEM || err == EIO || err == EAGAIN || err == EINTR || err == ETIMEDOUT || err == ESTALE;
}

// After every look, err 0 when it worked. 1: it has waited, look again. 0: that was the last look; errno is err.
static int xgr_gs_again(XgrGsTry *t, int err, const char *what, const char *path) {
  if (xgr_gs_can_pass(err) && t->tries < 5) {
    XN_GS_WAIT(10u << t->tries);
    t->tries++;
    t->err = err;
    return 1;
  }
  if (t->tries) XN_GS_TOLD(what, path, t->tries, err ? err : t->err, !err);
  errno = err;
  return 0;
}

// 1: a whole save. 0: none, or a broken one, which is passed over. -1: could not look.
static int xgr_gs_read_version(const char *vdir, XgrGsManifest *out) {
  char mpath[768];
  snprintf(mpath, sizeof mpath, "%s/manifest", vdir);
  struct stat mst;
  int e = XN_GS_LOOK("stat manifest", mpath);
  if (e || stat(mpath, &mst) != 0) return xgr_gs_unread(e ? e : errno);
  if (mst.st_size < 8 || mst.st_size > 65536) return 0;
  e = XN_GS_LOOK("open manifest", mpath);
  FILE *f = e ? NULL : fopen(mpath, "rb");
  if (!f) return xgr_gs_unread(e ? e : errno);
  uint8_t *buf = malloc((size_t)mst.st_size);
  if (!buf) { fclose(f); return xgr_gs_unread(ENOMEM); }
  errno = 0;
  size_t nread = fread(buf, 1, (size_t)mst.st_size, f);
  e = XN_GS_LOOK("read manifest", mpath);
  if (!e && ferror(f)) e = errno ? errno : EIO;
  fclose(f);
  if (e) { free(buf); return xgr_gs_unread(e); }
  if (nread != (size_t)mst.st_size) { free(buf); return 0; }

  memset(out, 0, sizeof *out);
  out->mtime = (int64_t)mst.st_mtime;
  size_t off = 0;
  int idx = 0;
  while (off + 4 <= nread) {
    uint32_t slen = 0;
    memcpy(&slen, buf + off, 4);
    off += 4;
    if (slen > nread - off) { free(buf); return 0; }
    char tmp[128];
    size_t cp = slen < sizeof(tmp) - 1 ? slen : sizeof(tmp) - 1;
    memcpy(tmp, buf + off, cp);
    tmp[cp] = '\0';
    off += slen;
    if (idx == 0) snprintf(out->cname, sizeof out->cname, "%s", tmp);
    else if (idx == 1) snprintf(out->display, sizeof out->display, "%s", tmp);
    else if (out->nblobs < XGR_GS_MAX_BLOBS) {
      snprintf(out->bnames[out->nblobs], sizeof out->bnames[0], "%s", tmp);
      out->nblobs++;
    }
    idx++;
  }
  free(buf);
  if (idx < 2 || off != nread || !out->cname[0]) return 0;
  for (uint32_t i = 0; i < out->nblobs; i++) {
    char bpath[768];
    snprintf(bpath, sizeof bpath, "%s/%u", vdir, i);
    struct stat bst;
    e = XN_GS_LOOK("stat blob", bpath);
    if (e || stat(bpath, &bst) != 0) return xgr_gs_unread(e ? e : errno);
    out->bsizes[i] = (uint32_t)bst.st_size;
    out->total_size += (uint64_t)bst.st_size;
  }
  return 1;
}

// 0 when the folder that holds the containers is there, else the errno: everything is gone with its disk.
static int xgr_gs_root_gone(const char *cont_dir) {
  char up[768];
  snprintf(up, sizeof up, "%s", cont_dir);
  char *slash = strrchr(up, '/');
  if (!slash || slash == up) return 0;
  *slash = '\0';
  struct stat st;
  return stat(up, &st) != 0 ? errno : 0;
}

// The newest whole save. 1: found. 0: the container has none. -1 with errno: could not look, or the newest one there is could not be
// read; an older one is not handed out in its place.
static int xgr_gs_find_latest(const char *cont_dir, char *out_vdir, size_t vcap, int *out_ver, XgrGsManifest *out_m) {
  int e = XN_GS_LOOK("open container", cont_dir);
  DIR *d = e ? NULL : opendir(cont_dir);
  if (!d) {
    if (!e) e = errno;
    if (e == ENOENT) {   // a container that was never saved, or everything is gone with its disk?
      const int gone = xgr_gs_root_gone(cont_dir);
      if (gone) { errno = gone; return -1; }
    }
    return xgr_gs_unread(e);
  }
  int best_ver = -1, unread_ver = -1, unread_err = 0, passed_ver = -1;
  char best_vdir[768] = {0};
  XgrGsManifest *best_m = calloc(1, sizeof *best_m);
  XgrGsManifest *cur_m  = calloc(1, sizeof *cur_m);
  if (!best_m || !cur_m) { free(best_m); free(cur_m); closedir(d); return xgr_gs_unread(ENOMEM); }
  for (;;) {
    errno = 0;
    const struct dirent *ent = readdir(d);
    if (!ent) { e = errno; break; }
    if (ent->d_name[0] != 'v') continue;
    char *ep = NULL;
    long v = strtol(ent->d_name + 1, &ep, 10);
    if (!ep || *ep != '\0' || v < 1 || v > 1000000 || (int)v <= best_ver) continue;
    char vdir[768];
    snprintf(vdir, sizeof vdir, "%s/%s", cont_dir, ent->d_name);
    const int is = xgr_gs_read_version(vdir, cur_m);
    if (is < 0 && (int)v > unread_ver) { unread_ver = (int)v; unread_err = errno; }
    if (!is && (int)v > passed_ver) passed_ver = (int)v;
    if (is > 0) {
      best_ver = (int)v;
      snprintf(best_vdir, sizeof best_vdir, "%s", vdir);
      *best_m = *cur_m;
    }
  }
  closedir(d);
  if (!e && unread_ver > best_ver) e = unread_err;
  if (!e && passed_ver > best_ver) e = xgr_gs_root_gone(cont_dir);   // a disk that goes away during the look makes every version look unfinished
  if (!e && best_ver >= 0) {
    if (out_vdir && vcap) snprintf(out_vdir, vcap, "%s", best_vdir);
    if (out_ver) *out_ver = best_ver;
    if (out_m) *out_m = *best_m;
  }
  free(best_m);
  free(cur_m);
  if (e) { errno = e; return -1; }
  return best_ver >= 0;
}

// The newest saves of the containers under root whose name is `name` (exact) or begins with it. 0, or the errno of what could not be
// read: the list then lacks something that may be there. With exact, a container that was found is the answer whatever else failed.
static int xgr_gs_list(const char *root, const char *name, int exact, XgrGsManifest *found, uint32_t cap, uint32_t *n) {
  *n = 0;
  int bad = XN_GS_LOOK("open saves", root);
  DIR *d = bad ? NULL : opendir(root);
  if (!d) return bad ? bad : errno;   // ENOENT too: the folder is made before the game can ask
  while (*n < cap) {
    errno = 0;
    const struct dirent *ent = readdir(d);
    if (!ent) { if (errno) bad = errno; break; }
    if (ent->d_name[0] == '.') continue;
    char cdir[640];
    snprintf(cdir, sizeof cdir, "%s/%s", root, ent->d_name);
    const int is = xgr_gs_find_latest(cdir, NULL, 0, NULL, &found[*n]);
    if (is < 0 && !bad) bad = errno;
    if (is <= 0) continue;
    if (exact ? strcmp(found[*n].cname, name) != 0 : strncmp(found[*n].cname, name, strlen(name)) != 0) continue;
    ++*n;
  }
  closedir(d);
  return exact && *n ? 0 : bad;
}

// The folder that holds the container's saves. 1: found, 0: it has none yet, -1 with errno: could not look.
static int xgr_gs_find_container_dir(const char *root, const char *cname, char *out_dir, size_t cap) {
  int bad = XN_GS_LOOK("open saves", root);
  DIR *d = bad ? NULL : opendir(root);
  if (!d) { if (!bad) bad = errno; errno = bad; return -1; }
  XgrGsManifest m;
  for (;;) {
    errno = 0;
    const struct dirent *ent = readdir(d);
    if (!ent) { if (errno) bad = errno; break; }
    if (ent->d_name[0] == '.') continue;
    char cdir[640];
    snprintf(cdir, sizeof cdir, "%s/%s", root, ent->d_name);
    const int is = xgr_gs_find_latest(cdir, NULL, 0, NULL, &m);
    if (is < 0 && !bad) bad = errno;
    if (is > 0 && strcmp(m.cname, cname) == 0) {
      snprintf(out_dir, cap, "%s", cdir);
      closedir(d);
      return 1;
    }
  }
  closedir(d);
  if (bad) { errno = bad; return -1; }
  return 0;
}

// The same looks with the tries.
static int xgr_gs_find_latest_wait(const char *cont_dir, char *out_vdir, size_t vcap, XgrGsManifest *out_m) {
  XgrGsTry t = {0};
  int is;
  do is = xgr_gs_find_latest(cont_dir, out_vdir, vcap, NULL, out_m);
  while (xgr_gs_again(&t, is < 0 ? errno : 0, "newest save", cont_dir));
  return is;
}

static int xgr_gs_list_wait(const char *root, const char *name, int exact, XgrGsManifest *found, uint32_t cap, uint32_t *n) {
  XgrGsTry t = {0};
  int bad;
  do bad = xgr_gs_list(root, name, exact, found, cap, n);
  while (xgr_gs_again(&t, bad, "list of saves", root));
  return bad;
}

static int xgr_gs_find_container_dir_wait(const char *root, const char *cname, char *out_dir, size_t cap) {
  XgrGsTry t = {0};
  int is;
  do is = xgr_gs_find_container_dir(root, cname, out_dir, cap);
  while (xgr_gs_again(&t, is < 0 ? errno : 0, "container", root));
  return is;
}

// A blob's bytes for the game. 0, an errno, or -1 when the file is shorter than it was when the save was found.
static int xgr_gs_load_wait(const char *path, uint8_t *to, size_t size) {
  XgrGsTry t = {0};
  int e;
  do {
    e = XN_GS_LOOK("load blob", path);
    FILE *f = e ? NULL : fopen(path, "rb");
    if (!f) {
      if (!e) e = errno;
    } else {
      errno = 0;
      if (fread(to, 1, size, f) != size) e = !ferror(f) ? -1 : errno ? errno : EIO;
      fclose(f);
    }
  } while (xgr_gs_again(&t, e, "blob", path));
  return e;
}

typedef struct {
  int         version;   // of the new save, 0 when there is none
  uint64_t    bytes;     // of its blobs
  int         err;       // errno of the step that failed
  const char *step;      // its name, NULL when all went well
} XgrGsResult;

static int xgr_gs_step(XgrGsResult *r, const char *step, int err) {   // the first failure is the one that is told
  if (!r->step) { r->step = step; r->err = err; }
  return 0;
}

// Everything written so far reaches the disk before anything written later. Where a volume has no barrier, a plain fsync.
static int xgr_gs_flush(int fd) { return fcntl(fd, F_BARRIERFSYNC) == 0 || fsync(fd) == 0; }

static int xgr_gs_write_file(const char *path, const void *data, size_t size, XgrGsResult *r) {
  int e = XN_GS_STEP("open"), ok = 1;
  int fd = e ? -1 : open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (fd < 0) return xgr_gs_step(r, "open", e ? e : errno);
  for (size_t at = 0; ok && at < size;) {
    e = XN_GS_STEP("write");
    const ssize_t n = e ? -1 : write(fd, (const uint8_t *)data + at, size - at);
    if (n > 0) at += (size_t)n;
    else if (e || n == 0 || errno != EINTR) ok = xgr_gs_step(r, "write", e ? e : n == 0 ? EIO : errno);
  }
  if (ok && ((e = XN_GS_STEP("flush")) || !xgr_gs_flush(fd))) ok = xgr_gs_step(r, "flush", e ? e : errno);
  e = XN_GS_STEP("close");
  if (close(fd) != 0 || e) ok = xgr_gs_step(r, "close", e ? e : errno);
  return ok;
}

static int xgr_gs_flush_dir(const char *path, XgrGsResult *r) {
  int e = XN_GS_STEP("flush folder");
  const int fd = e ? -1 : open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) return xgr_gs_step(r, "flush folder", e ? e : errno);
  const int ok = xgr_gs_flush(fd) || xgr_gs_step(r, "flush folder", errno);
  close(fd);
  return ok;
}

// The highest v<number> in the container, readable or not: a new save never goes into a folder that exists. -1: cannot be read.
static int xgr_gs_highest(const char *cont_dir) {
  const int e = XN_GS_LOOK("list versions", cont_dir);
  if (e) { errno = e; return -1; }
  DIR *d = opendir(cont_dir);
  if (!d) return errno == ENOENT ? 0 : -1;
  long top = 0;
  for (;;) {
    errno = 0;
    const struct dirent *ent = readdir(d);
    if (!ent) break;
    char *ep = NULL;
    const long v = ent->d_name[0] == 'v' ? strtol(ent->d_name + 1, &ep, 10) : 0;
    if (ep && *ep == '\0' && v > top && v <= 1000000) top = v;
  }
  const int bad = errno;
  closedir(d);
  if (bad) { errno = bad; return -1; }
  return (int)top;
}

static uint8_t *xgr_gs_read_blob(const char *path, size_t size, XgrGsResult *r) {
  uint8_t *data = malloc(size ? size : 1);
  if (!data) { xgr_gs_step(r, "memory", ENOMEM); return NULL; }
  const int e = XN_GS_STEP("read old");
  errno = 0;
  FILE *f = e ? NULL : fopen(path, "rb");
  if (!f || fread(data, 1, size, f) != size) {
    xgr_gs_step(r, "read old", e ? e : errno ? errno : EIO);
    free(data);
    data = NULL;
  }
  if (f) fclose(f);
  return data;
}

// Writes the container's next version: the blobs of the newest one with the update's changes. Its files are complete and on
// the disk before "manifest" gets its name, by a rename; until then no reader takes the folder for a save. A step that fails
// takes the new files away again. The versions before are only read.
static uint32_t xgr_gs_commit_update(const XgrGsUpdate *u, XgrGsResult *r) {
  char cur_vdir[768] = {0}, vdir[768], path[800], mpath[800];
  char names[XGR_GS_MAX_BLOBS][128];
  uint8_t *data[XGR_GS_MAX_BLOBS] = {0}, *man = NULL;
  size_t size[XGR_GS_MAX_BLOBS] = {0}, mlen = 0;
  uint32_t n = 0, written = 0;
  int ok = 1, e, full = 0, made_cont = 0, made_v = 0, named = 0;
  memset(r, 0, sizeof *r);
  XgrGsManifest *cur = calloc(1, sizeof *cur);
  if (!cur) ok = xgr_gs_step(r, "memory", ENOMEM);
  if (ok && u->bad) ok = xgr_gs_step(r, "an earlier write of this update", (int)u->bad);
  int top = -1;
  if (ok) {
    XgrGsTry t = {0};
    do top = xgr_gs_highest(u->dir);
    while (xgr_gs_again(&t, top < 0 ? errno : 0, "versions", u->dir));
  }
  if (ok && top < 0) ok = xgr_gs_step(r, "list", errno);
  if (ok && top >= 1000000) ok = xgr_gs_step(r, "number", EOVERFLOW);
  const int found = ok ? xgr_gs_find_latest_wait(u->dir, cur_vdir, sizeof cur_vdir, cur) : 0;
  if (found < 0) ok = xgr_gs_step(r, "read newest", errno);   // the new save would lack the blobs this update does not name
  const int has_cur = found > 0;

  for (uint32_t i = 0; ok && has_cur && i < cur->nblobs; i++) {
    snprintf(path, sizeof path, "%s/%u", cur_vdir, i);
    data[n] = xgr_gs_read_blob(path, cur->bsizes[i], r);
    if (!data[n]) { ok = 0; break; }
    snprintf(names[n], sizeof names[0], "%s", cur->bnames[i]);
    size[n++] = cur->bsizes[i];
  }
  for (uint32_t c = 0; ok && c < u->nchanges; c++) {
    const XgrGsChange *ch = &u->changes[c];
    uint32_t j = 0;
    while (j < n && strcmp(names[j], ch->name) != 0) j++;
    if (ch->is_delete) {
      if (j == n) continue;
      free(data[j]);
      for (n--; j < n; j++) { memcpy(names[j], names[j + 1], sizeof names[0]); data[j] = data[j + 1]; size[j] = size[j + 1]; }
      data[n] = NULL;
      continue;
    }
    if (j == XGR_GS_MAX_BLOBS) { full = 1; ok = xgr_gs_step(r, "more blobs than a container holds", EFBIG); break; }
    uint8_t *copy = malloc(ch->size ? ch->size : 1);
    if (!copy) { ok = xgr_gs_step(r, "memory", ENOMEM); break; }
    if (ch->size) memcpy(copy, ch->data, ch->size);
    free(data[j]);
    data[j] = copy;
    size[j] = ch->size;
    if (j == n) snprintf(names[n++], sizeof names[0], "%s", ch->name);
  }

  if (ok) {
    if ((e = XN_GS_STEP("make folder"))) ok = xgr_gs_step(r, "make folder", e);
    else if (mkdir(u->dir, 0755) == 0) made_cont = 1;
    else if (errno != EEXIST) ok = xgr_gs_step(r, "make folder", errno);
  }
  snprintf(vdir, sizeof vdir, "%s/v%d", u->dir, top + 1);
  if (ok) {
    if ((e = XN_GS_STEP("make folder")) || mkdir(vdir, 0755) != 0) ok = xgr_gs_step(r, "make folder", e ? e : errno);
    else made_v = 1;
  }
  for (; ok && written < n; written++) {
    snprintf(path, sizeof path, "%s/%u", vdir, written);
    ok = xgr_gs_write_file(path, data[written], size[written], r);
    r->bytes += size[written];
  }

  // name, display name, then every blob's name, each with its length in front
  const char *disp = u->display[0] ? u->display : has_cur ? cur->display : u->name;
  if (ok && !(man = malloc((size_t)(n + 2) * 132))) ok = xgr_gs_step(r, "memory", ENOMEM);
  for (uint32_t i = 0; ok && i < n + 2; i++) {
    const char *t = i == 0 ? u->name : i == 1 ? disp : names[i - 2];
    const uint32_t len = (uint32_t)strlen(t);
    memcpy(man + mlen, &len, 4);
    memcpy(man + mlen + 4, t, len);
    mlen += 4 + len;
  }
  snprintf(mpath, sizeof mpath, "%s/manifest", vdir);
  snprintf(path, sizeof path, "%s/manifest.new", vdir);
  ok = ok && xgr_gs_write_file(path, man, mlen, r) && xgr_gs_flush_dir(vdir, r);
  if (ok) {
    if ((e = XN_GS_STEP("rename")) || rename(path, mpath) != 0) ok = xgr_gs_step(r, "rename", e ? e : errno);
    else named = 1;
  }
  ok = ok && xgr_gs_flush_dir(vdir, r) && xgr_gs_flush_dir(u->dir, r);
  if (ok) r->version = top + 1;
  if (!ok && made_v) {   // the manifest first: without it the folder is no save
    if (named) unlink(mpath);
    unlink(path);
    for (uint32_t i = 0; i <= written && i < n; i++) { snprintf(path, sizeof path, "%s/%u", vdir, i); unlink(path); }
    rmdir(vdir);
  }
  if (!ok && made_cont) rmdir(u->dir);
  for (uint32_t i = 0; i < n; i++) free(data[i]);
  free(man);
  free(cur);
  if (ok) return 0;
  return r->err == ENOSPC || r->err == EDQUOT ? XGR_E_GS_NO_SPACE : full || u->bad == EFBIG ? XGR_E_GS_TOO_BIG : XGR_E_FAIL;
}

// Saves are written one after the other in the order they were handed over, by a thread that is there only while there are any.
typedef struct XgrGsJob {
  XgrGsUpdate u;                      // a copy with its own data: the game may close its update meanwhile
  XgrGsResult r;
  uint32_t hr;
  int waited_for;                     // a caller waits for it and frees it; otherwise it is freed after told()
  int done;
  double ms;                          // of the commit
  void (*told)(struct XgrGsJob *);    // on the writing thread, no lock held
  void *ctx;
  uint64_t arg;
  struct XgrGsJob *next;
} XgrGsJob;

static struct {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  XgrGsJob *first, *last;
  uint32_t open;       // handed over, files not complete yet
  int running;         // a thread is at it
  pthread_t writer;    // which one, while running
} g_gs_q = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};

static void xgr_gs_job_free(XgrGsJob *j) {
  if (!j) return;
  for (uint32_t i = 0; i < j->u.nchanges; i++) free(j->u.changes[i].data);
  free(j);
}

static XgrGsJob *xgr_gs_job_new(const XgrGsUpdate *u) {
  XgrGsJob *j = calloc(1, sizeof *j);
  if (!j) return NULL;
  j->u = *u;
  j->u.nchanges = 0;
  for (uint32_t i = 0; i < u->nchanges; i++) {
    XgrGsChange *c = &j->u.changes[i];
    c->data = NULL;
    if (u->changes[i].data && u->changes[i].size) {
      if (!(c->data = malloc(u->changes[i].size))) { xgr_gs_job_free(j); return NULL; }
      memcpy(c->data, u->changes[i].data, u->changes[i].size);
    }
    j->u.nchanges = i + 1;
  }
  return j;
}

// Puts the job at the end of the line. 1: nobody is at it, the caller has to have xgr_gs_queue_run called.
static int xgr_gs_queue_put(XgrGsJob *j) {
  pthread_mutex_lock(&g_gs_q.mu);
  if (g_gs_q.last) g_gs_q.last->next = j; else g_gs_q.first = j;
  g_gs_q.last = j;
  g_gs_q.open++;
  const int start = !g_gs_q.running;
  g_gs_q.running = 1;
  pthread_mutex_unlock(&g_gs_q.mu);
  return start;
}

// Writes the line in its order, with the lock held at the start and the end: until it is empty, or until this job is done.
static void xgr_gs_queue_write(const XgrGsJob *until) {
  for (XgrGsJob *j; (!until || !until->done) && (j = g_gs_q.first);) {
    if (!(g_gs_q.first = j->next)) g_gs_q.last = NULL;
    pthread_mutex_unlock(&g_gs_q.mu);
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    j->hr = xgr_gs_commit_update(&j->u, &j->r);
    j->ms = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6;
    pthread_mutex_lock(&g_gs_q.mu);
    g_gs_q.open--;
    pthread_cond_broadcast(&g_gs_q.cv);
    pthread_mutex_unlock(&g_gs_q.mu);
    const int waited_for = j->waited_for;
    if (j->told) j->told(j);
    pthread_mutex_lock(&g_gs_q.mu);
    j->done = 1;                         // the waiting caller may free it from here on
    pthread_cond_broadcast(&g_gs_q.cv);
    if (!waited_for) xgr_gs_job_free(j);
  }
}

static void xgr_gs_queue_run(void) {   // until the line is empty
  pthread_mutex_lock(&g_gs_q.mu);
  g_gs_q.writer = pthread_self();
  xgr_gs_queue_write(NULL);
  g_gs_q.running = 0;
  pthread_mutex_unlock(&g_gs_q.mu);
}

// For a job with waited_for; frees it. The writing thread itself can come here, when told() calls the game and the game saves
// again: it writes what is in the line up to this job, instead of waiting for itself. In order, or an older save would be the newest.
static uint32_t xgr_gs_queue_wait(XgrGsJob *j) {
  pthread_mutex_lock(&g_gs_q.mu);
  if (g_gs_q.running && pthread_equal(g_gs_q.writer, pthread_self())) xgr_gs_queue_write(j);
  while (!j->done) pthread_cond_wait(&g_gs_q.cv, &g_gs_q.mu);
  pthread_mutex_unlock(&g_gs_q.mu);
  const uint32_t hr = j->hr;
  xgr_gs_job_free(j);
  return hr;
}

// Before the program ends: 1 when every save handed over is complete, 0 when that takes longer than ms.
static int xgr_gs_queue_finish(uint32_t ms) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_sec += ms / 1000u;
  ts.tv_nsec += (long)(ms % 1000u) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
  pthread_mutex_lock(&g_gs_q.mu);
  while (g_gs_q.open && pthread_cond_timedwait(&g_gs_q.cv, &g_gs_q.mu, &ts) != ETIMEDOUT) {}
  const int all = !g_gs_q.open;
  pthread_mutex_unlock(&g_gs_q.mu);
  return all;
}
#endif
