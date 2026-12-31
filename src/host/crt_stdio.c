// UCRT stdio. A title FILE is a 64-byte token with three zero words that _get_stream_buffer_pointers hands out: an always-empty buffer, so the C++
// library's inlined fast paths fall through to the calls here. Formatting walks a Win64 va_list (8-byte slots in title memory).
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xlocale.h>
#include "host_int.h"
#define A(i) hostArg(c, i)
HostFile *hostFileOf(HostCall *c, uint64_t va) {
  HostFile *f = NULL; pthread_mutex_lock(&c->rt->mu);
  for (int i = 0; i < HOST_FILES; i++) if (c->rt->file[i].used && c->rt->file[i].va == va) { f = &c->rt->file[i]; break; }
  pthread_mutex_unlock(&c->rt->mu);
  if (!f || !va) { invalidParam(c, 22); return NULL; }
  return f;
}
uint64_t hostFileAdd(HostCall *c, FILE *h, int text, int owned) {
  char z[64] = {0}; uint64_t va = gdup(c, z, 64); int i = 0; pthread_mutex_lock(&c->rt->mu);
  while (i < HOST_FILES && c->rt->file[i].used) i++;
  if (i < HOST_FILES && va) { HostFile *f = &c->rt->file[i]; f->va = va; f->f = h; f->used = 1; f->text = text; f->owned = owned; f->cr = -1; } else va = 0;
  pthread_mutex_unlock(&c->rt->mu); if (!va) setErrno(c, 24); return va;
}
int hostFputc(HostFile *f, int ch) { if (f->text && ch == '\n' && putc('\r', f->f) == EOF) return EOF; return putc((uint8_t)ch, f->f); }
int hostFgetc(HostFile *f) { int ch = getc(f->f); if (f->text && ch == '\r') { int n = getc(f->f); if (n == '\n') return n; if (n != EOF) ungetc(n, f->f); } return ch; }
uint64_t hostFopen(HostCall *c, char *p, const char *mode) { // takes p
  char m[8]; int k = 0, text = c->rt->fmode != 0x8000; bool bad = !p;
  if (*mode != 'r' && *mode != 'w' && *mode != 'a') { free(p); invalidParam(c, 22); return 0; }
  m[k++] = *mode;
  for (const char *s = mode + 1; *s; s++) switch (*s) {
    case '+': case 'x': if (k < 4 && !memchr(m, *s, (size_t)k)) m[k++] = *s; break;
    case 'b': text = 0; break; case 't': text = 1; break; case 'c': case 'n': case 'S': case 'R': case 'N': case ' ': break;
    default: free(p); hostTrap(c, "open mode \"%s\"", mode); return 0;
  }
  m[k] = 0; FILE *h = bad ? NULL : fopen(p, m); int e = bad ? ENOENT : errno;
  if (h) { struct stat st; if (!fstat(fileno(h), &st) && S_ISDIR(st.st_mode)) { fclose(h); h = NULL; e = EACCES; } }
  free(p);
  if (!h) { setErrno(c, msErrno(e)); return 0; }
  fcntl(fileno(h), F_SETFD, FD_CLOEXEC); uint64_t v = hostFileAdd(c, h, text, 1); if (!v) fclose(h); return v;
}
static void ascii(HostCall *c, int slot, uint64_t va, char *o, size_t cap) { uint64_t n; const uint16_t *w = gwstr(c, slot, va, cap - 1, &n); for (uint64_t i = 0; i < n; i++) o[i] = w[i] < 128 ? (char)w[i] : '?'; o[n] = 0; }
static void f_open(HostCall *c) { char m[64]; if (!A(0) || !A(1)) { invalidParam(c, 22); ret(c, 0); return; } snprintf(m, sizeof m, "%s", gstr(c, 0, A(1), 60, NULL)); char *p = hostPathA(c, A(0)); if (ok(c)) ret(c, hostFopen(c, p, m)); }
static void f_wopen(HostCall *c) { char m[64]; if (!A(0) || !A(1)) { invalidParam(c, 22); ret(c, 0); return; } ascii(c, 0, A(1), m, sizeof m); char *p = hostPathW(c, A(0)); if (ok(c)) ret(c, hostFopen(c, p, m)); }
#define F(i, bad) HostFile *f = hostFileOf(c, A(i)); if (!f) { ret(c, bad); return; }
#define EOF64 0xffffffffull
static void f_close(HostCall *c) { F(0, EOF64) uint64_t va = f->va; FILE *h = f->f; pthread_mutex_lock(&c->rt->mu); f->used = 0; pthread_mutex_unlock(&c->rt->mu); int e = f->owned ? fclose(h) : fflush(h); hostFree(c->rt, va); ret32(c, e ? 0xffffffffu : 0); }
static void f_error(HostCall *c) { F(0, 0) ret32(c, ferror(f->f) ? 0x20 : 0); }
static void f_flush(HostCall *c) { if (!A(0)) { fflush(NULL); ret32(c, 0); return; } F(0, EOF64) ret32(c, fflush(f->f) ? 0xffffffffu : 0); }
static void f_getc(HostCall *c) { F(0, EOF64) pthread_mutex_lock(&f->mu); ret32(c, (uint32_t)hostFgetc(f)); pthread_mutex_unlock(&f->mu); }
static void f_putc(HostCall *c) { F(1, EOF64) pthread_mutex_lock(&f->mu); ret32(c, (uint32_t)hostFputc(f, argI(c, 0))); pthread_mutex_unlock(&f->mu); }
static void f_ungetc(HostCall *c) { F(1, EOF64) int ch = argI(c, 0); ret32(c, (uint32_t)(ch == EOF ? EOF : ungetc((uint8_t)ch, f->f))); }
static void f_read(HostCall *c) { // (buffer, size, count, file)
  uint64_t n = 0, at = 0, va = A(0), z = A(1); if (!z || !A(2)) { ret(c, 0); return; } F(3, 0) if (!va || __builtin_mul_overflow(z, A(2), &n)) { invalidParam(c, 22); ret(c, 0); return; }
  char b[16384]; pthread_mutex_lock(&f->mu);
  while (at < n && ok(c)) { size_t k = n - at < sizeof b ? n - at : sizeof b, g = 0; if (!f->text) g = fread(b, 1, k, f->f); else for (int ch; g < k && (ch = hostFgetc(f)) != EOF;) b[g++] = (char)ch; if (!gwrite(c, va + at, b, g)) break; at += g; if (g < k) break; }
  pthread_mutex_unlock(&f->mu); ret(c, at / z);
}
static void f_write(HostCall *c) {
  uint64_t n = 0, at = 0, va = A(0), z = A(1); if (!z || !A(2)) { ret(c, 0); return; } F(3, 0) if (!va || __builtin_mul_overflow(z, A(2), &n)) { invalidParam(c, 22); ret(c, 0); return; }
  char b[16384]; pthread_mutex_lock(&f->mu);
  while (at < n && ok(c)) { size_t k = n - at < sizeof b ? n - at : sizeof b, g = 0; if (!gread(c, va + at, b, k)) break; if (!f->text) g = fwrite(b, 1, k, f->f); else while (g < k && hostFputc(f, b[g]) != EOF) g++; at += g; if (g < k) { setErrno(c, msErrno(errno)); break; } }
  pthread_mutex_unlock(&f->mu); ret(c, at / z);
}
static void seek(HostCall *c, int64_t off) { F(0, EOF64) int w = argI(c, 2); if (w < 0 || w > 2) { invalidParam(c, 22); ret32(c, 0xffffffffu); return; } int e = fseeko(f->f, off, w); if (e) setErrno(c, msErrno(errno)); ret32(c, e ? 0xffffffffu : 0); }
static void f_seek(HostCall *c) { seek(c, argI(c, 1)); } static void f_seek64(HostCall *c) { seek(c, (int64_t)A(1)); }
static void f_tell64(HostCall *c) { F(0, ~0ull) off_t o = ftello(f->f); if (o < 0) setErrno(c, msErrno(errno)); ret(c, (uint64_t)o); }
static void f_tell(HostCall *c) { F(0, EOF64) off_t o = ftello(f->f); if (o < 0 || o > 0x7fffffff) { setErrno(c, o < 0 ? msErrno(errno) : 22); o = -1; } ret32(c, (uint32_t)o); }
static void f_rewind(HostCall *c) { F(0, 0) rewind(f->f); }
static void f_getpos(HostCall *c) { F(0, EOF64) off_t o = ftello(f->f); if (o < 0) { setErrno(c, msErrno(errno)); ret32(c, 0xffffffffu); return; } p64(c, A(1), (uint64_t)o); ret32(c, 0); }
static void f_setpos(HostCall *c) { F(0, EOF64) int e = fseeko(f->f, (off_t)g64(c, A(1)), SEEK_SET); if (e) setErrno(c, msErrno(errno)); ret32(c, e ? 0xffffffffu : 0); }
static void f_setvbuf(HostCall *c) { F(0, EOF64) int m = argI(c, 2); if ((m != 0 && m != 4 && m != 0x40) || (m != 4 && (A(3) < 2 || A(3) > 0x7fffffff))) { invalidParam(c, 22); ret32(c, 0xffffffffu); return; } ret32(c, setvbuf(f->f, NULL, m == 4 ? _IONBF : _IOFBF, m == 4 ? 0 : A(3) < 1 << 20 ? A(3) : 1 << 20) ? 0xffffffffu : 0); } // _IOFBF 0, _IONBF 4, _IOLBF 0x40 (which is full buffering there)
static void f_ptrs(HostCall *c) { F(0, 22) if (A(1)) p64(c, A(1), f->va); if (A(2)) p64(c, A(2), f->va + 8); if (A(3)) p64(c, A(3), f->va + 16); ret32(c, 0); }
static void f_iob(HostCall *c) {
  uint32_t i = argU(c, 0); if (i > 2) { hostTrap(c, "stream %u", i); return; } HostRt *rt = c->rt; pthread_mutex_lock(&rt->mu);
  if (!rt->fds_init) { char z[192] = {0}; uint64_t v = gdup(c, z, 192); FILE *h[3] = {stdin, stdout, stderr}; for (int k = 0; k < 3; k++) { HostFile *f = &rt->file[k]; f->va = v + 64 * (uint64_t)k; f->f = h[k]; f->used = 1; f->text = 0; f->owned = 0; f->cr = -1; } rt->fds_init = v; }
  pthread_mutex_unlock(&rt->mu); ret(c, rt->fds_init + 64ull * i);
}
static void f_commode(HostCall *c) { HostRt *rt = c->rt; pthread_mutex_lock(&rt->mu); if (!rt->commode_va) rt->commode_va = gdup(c, "\0\0\0", 4); pthread_mutex_unlock(&rt->mu); ret(c, rt->commode_va); }
static void f_fmode(HostCall *c) { int m = argI(c, 0); if (m != 0x4000 && m != 0x8000) { invalidParam(c, 22); ret32(c, 22); return; } c->rt->fmode = (uint32_t)m; ret32(c, 0); }
// descriptors: slots of rt->fd
static void openFd(HostCall *c, char *p) {
  uint32_t m = argU(c, 1), pm = m & 0x100 ? argU(c, 2) : 0600; if (!p) { if (ok(c)) { setErrno(c, 2); ret32(c, 0xffffffffu); } return; }
  if (m & ~0xc70bu & ~0x00b0u) { free(p); hostTrap(c, "open flags 0x%x", m); return; }
  int fl = (int)(m & 3) | (m & 8 ? O_APPEND : 0) | (m & 0x100 ? O_CREAT : 0) | (m & 0x200 ? O_TRUNC : 0) | (m & 0x400 ? O_EXCL : 0) | O_CLOEXEC; int h = open(p, fl, pm & 0x80 ? 0666 : 0444), e = errno; free(p);
  if (h < 0) { setErrno(c, msErrno(e)); ret32(c, 0xffffffffu); return; }
  int i = 3; pthread_mutex_lock(&c->rt->mu); while (i < HOST_FDS && c->rt->fd[i] >= 0) i++; if (i < HOST_FDS) { c->rt->fd[i] = h; c->rt->fd_text[i] = !(m & 0x8000) && (m & 0x4000 || c->rt->fmode != 0x8000); } pthread_mutex_unlock(&c->rt->mu);
  if (i == HOST_FDS) { close(h); setErrno(c, 24); ret32(c, 0xffffffffu); return; }
  ret32(c, (uint32_t)i);
}
static void d_open(HostCall *c) { openFd(c, hostPathA(c, A(0))); } static void d_wopen(HostCall *c) { openFd(c, hostPathW(c, A(0))); }
static int fdOf(HostCall *c) { int i = argI(c, 0), h = i >= 0 && i < HOST_FDS ? c->rt->fd[i] : -1; if (h < 0) { invalidParam(c, 9); ret32(c, 0xffffffffu); } return h; }
static void d_close(HostCall *c) { int h = fdOf(c); if (h < 0) return; c->rt->fd[argI(c, 0)] = -1; ret32(c, h > 2 && close(h) ? 0xffffffffu : 0); }
static void d_seek(HostCall *c) { int h = fdOf(c), w = argI(c, 2); if (h < 0) return; if (w < 0 || w > 2) { invalidParam(c, 22); ret(c, ~0ull); return; } off_t o = lseek(h, (off_t)A(1), w); if (o < 0) setErrno(c, msErrno(errno)); ret(c, (uint64_t)o); }
static void d_read(HostCall *c) {
  int h = fdOf(c); if (h < 0) return; uint32_t n = argU(c, 2); if (n > 0x7fffffff) { invalidParam(c, 22); ret32(c, 0xffffffffu); return; } bool text = c->rt->fd_text[argI(c, 0)]; char *b = malloc(n + 1); ssize_t g = read(h, b, n);
  if (g < 0) { free(b); setErrno(c, msErrno(errno)); ret32(c, 0xffffffffu); return; }
  if (text) { ssize_t k = 0; for (ssize_t i = 0; i < g; i++) { if (b[i] == '\r') { char nx = 0; if (i + 1 < g ? b[i + 1] == '\n' : (read(h, &nx, 1) == 1 && (nx == '\n' || (lseek(h, -1, SEEK_CUR), 0)))) { b[k++] = '\n'; i++; continue; } } b[k++] = b[i]; } g = k; }
  gwrite(c, A(1), b, (uint64_t)g); free(b); ret32(c, (uint32_t)g);
}
static void d_write(HostCall *c) {
  int h = fdOf(c); if (h < 0) return; uint32_t n = argU(c, 2); if (n > 0x7fffffff) { invalidParam(c, 22); ret32(c, 0xffffffffu); return; } char *b = malloc(n + 1), *o = NULL; if (!gread(c, A(1), b, n)) { free(b); return; } size_t m = n, at = 0; const char *w = b;
  if (c->rt->fd_text[argI(c, 0)]) { o = malloc(2ull * n + 1); m = 0; for (uint32_t i = 0; i < n; i++) { if (b[i] == '\n') o[m++] = '\r'; o[m++] = b[i]; } w = o; }
  bool bad = false; while (at < m) { ssize_t k = write(h, w + at, m - at); if (k < 0 && errno == EINTR) continue; if (k < 0) { bad = true; break; } at += (size_t)k; }
  if (bad) setErrno(c, msErrno(errno));
  free(b); free(o); ret32(c, bad ? 0xffffffffu : n);
}
// printf
static void put(HostOut *o, uint16_t ch) { size_t w = o->wide ? 2 : 1; if ((o->n + 1) * w > o->cap) { o->cap = o->cap ? o->cap * 2 : 512; o->p = realloc(o->p, o->cap); } if (o->wide) memcpy(o->p + o->n * 2, &ch, 2); else o->p[o->n] = (char)ch; o->n++; }
static void pad(HostOut *o, int64_t n, char ch) { while (n-- > 0) put(o, (uint16_t)ch); }
static int64_t num(const uint16_t *f, size_t n, size_t *i) { int64_t v = 0; while (*i < n && f[*i] >= '0' && f[*i] <= '9') { if (v < 1000000) v = v * 10 + f[*i] - '0'; ++*i; } return v; }
enum { L_NONE, L_HH, L_H, L_L, L_64, L_PTR, L_W, L_BIGL, L_32 };
static int size_(const uint16_t *f, size_t n, size_t *i) {
#define AT(k) (*i + (k) < n ? f[*i + (k)] : 0)
  switch (AT(0)) {
    case 'h': ++*i; if (AT(0) == 'h') { ++*i; return L_HH; } return L_H;
    case 'l': ++*i; if (AT(0) == 'l') { ++*i; return L_64; } return L_L;
    case 'L': ++*i; return L_BIGL; case 'w': ++*i; return L_W;
    case 'j': ++*i; return L_64; case 'z': case 't': ++*i; return L_PTR;
    case 'I': ++*i; if (AT(0) == '6' && AT(1) == '4') { *i += 2; return L_64; } if (AT(0) == '3' && AT(1) == '2') { *i += 2; return L_32; } return L_PTR;
  }
  return L_NONE;
}
bool hostFormat(HostCall *c, HostOut *o, const uint16_t *f, size_t n, bool wide, uint64_t va) {
#define NEXT() (va += 8, g64(c, va - 8))
  for (size_t i = 0; i < n && ok(c);) {
    if (f[i] != '%') { put(o, f[i++]); continue; }
    if (++i < n && f[i] == '%') { put(o, '%'); i++; continue; }
    bool left = false, plus = false, space = false, alt = false, zero = false; int64_t w = 0, prec = -1;
    for (; i < n; i++) { if (f[i] == '-') left = true; else if (f[i] == '+') plus = true; else if (f[i] == ' ') space = true; else if (f[i] == '#') alt = true; else if (f[i] == '0') zero = true; else break; }
    if (i < n && f[i] == '*') { w = (int32_t)NEXT(); i++; if (w < 0) left = true, w = -w; } else w = num(f, n, &i);
    if (i < n && f[i] == '.') { i++; if (i < n && f[i] == '*') { prec = (int32_t)NEXT(); i++; if (prec < 0) prec = -1; } else prec = num(f, n, &i); }
    int sz = size_(f, n, &i); if (i >= n) { invalidParam(c, 22); return false; }
    uint16_t k = f[i++];
    char b[1200]; size_t len = 0;
    switch (k) {
      case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'p': {
        uint64_t v = NEXT(); bool neg = false; if (k == 'p') sz = L_PTR, prec = 16;
        const bool s = k == 'd' || k == 'i';
        if (sz == L_HH) v = s ? (uint64_t)(int8_t)v : (uint8_t)v; else if (sz == L_H) v = s ? (uint64_t)(int16_t)v : (uint16_t)v; else if (sz != L_64 && sz != L_PTR) v = s ? (uint64_t)(int32_t)v : (uint32_t)v;
        if (s && (int64_t)v < 0) neg = true, v = 0 - v;
        const uint64_t was = v; unsigned base = k == 'x' || k == 'X' || k == 'p' ? 16 : k == 'o' ? 8 : 10; const char *dg = k == 'x' ? "0123456789abcdef" : "0123456789ABCDEF"; char t[80]; size_t m = 0;
        while (v) t[m++] = dg[v % base], v /= base;
        if (!was && prec != 0) t[m++] = '0';
        if (alt && k == 'o' && (!m || t[m - 1] != '0') && prec <= (int64_t)m) t[m++] = '0';
        char sg[3]; size_t ns = 0; if (neg) sg[ns++] = '-'; else if (s && plus) sg[ns++] = '+'; else if (s && space) sg[ns++] = ' '; else if (alt && was && base == 16 && k != 'p') sg[ns++] = '0', sg[ns++] = (char)k;
        int64_t zeros = prec > (int64_t)m ? prec - (int64_t)m : 0, total = (int64_t)(m + ns) + zeros; if (zero && !left && prec < 0 && w > total) zeros += w - total, total = w;
        if (!left) pad(o, w - total, ' ');
        for (size_t j = 0; j < ns; j++) put(o, (uint16_t)sg[j]);
        pad(o, zeros, '0'); while (m) put(o, (uint16_t)t[--m]);
        if (left) pad(o, w - total, ' ');
        continue;
      }
      case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A': {
        uint64_t bits = NEXT(); double v; memcpy(&v, &bits, 8); char spec[16]; int q = 0; char sg = signbit(v) ? '-' : plus ? '+' : space ? ' ' : 0; double av = fabs(v);
        if (prec > 800) { hostTrap(c, "floating-point precision %lld", (long long)prec); return false; }
        spec[q++] = '%'; if (alt) spec[q++] = '#'; spec[q++] = '.'; spec[q++] = '*'; spec[q++] = (char)k; spec[q] = 0;
        if (isinf(av) || isnan(av)) { const bool up = k < 'a'; snprintf(b, sizeof b, "%s", isnan(av) ? (signbit(v) && !(bits << 13) ? (up ? "NAN(IND)" : "nan(ind)") : (up ? "NAN" : "nan")) : up ? "INF" : "inf"); zero = false; }
        else if ((k | 32) == 'a') { if (prec < 0) prec = 13; snprintf_l(b, sizeof b, LC_C_LOCALE, spec, (int)prec, av); }
        else snprintf_l(b, sizeof b, LC_C_LOCALE, spec, prec < 0 ? 6 : (int)prec, av);
        len = strlen(b); int64_t total = (int64_t)len + (sg != 0); size_t px = zero && (k | 32) == 'a' ? 2 : 0;
        if (!left && !zero) pad(o, w - total, ' ');
        if (sg) put(o, (uint16_t)sg);
        for (size_t j = 0; j < px; j++) put(o, (uint16_t)b[j]);
        if (!left && zero) pad(o, w - total, '0');
        for (size_t j = px; j < len; j++) put(o, (uint16_t)b[j]);
        if (left) pad(o, w - total, ' ');
        continue;
      }
      case 'c': case 'C': case 's': case 'S': case 'Z': {
        if (k == 'Z') { hostTrap(c, "%%Z"); return false; }
        uint64_t v = NEXT(), m = 0; bool aw = (k == 'C' || k == 'S') ? !wide : wide; if (sz == L_H || sz == L_HH) aw = false; else if (sz == L_L || sz == L_W) aw = true;
        const uint16_t *ws = NULL; const char *s = NULL; uint16_t one16 = (uint16_t)v; char one8 = (char)v;
        if (k == 'c' || k == 'C') { m = 1; ws = &one16; s = &one8; }
        else if (!v) { s = "(null)"; m = 6; aw = false; if (prec >= 0 && prec < 6) m = (uint64_t)prec; }
        else if (aw) ws = gwstr(c, 2, v, prec < 0 ? ~0ull : (uint64_t)prec, &m); else s = gstr(c, 2, v, prec < 0 ? ~0ull : (uint64_t)prec, &m);
        if (!ok(c)) return false;
        if (aw && !wide) { for (uint64_t j = 0; j < m; j++) if (ws[j] > 255) { setErrno(c, 42); o->failed = true; return false; } } // the "C" locale has no such byte
        if (!left) pad(o, w - (int64_t)m, zero ? '0' : ' ');
        for (uint64_t j = 0; j < m; j++) put(o, aw ? ws[j] : (uint8_t)s[j]);
        if (left) pad(o, w - (int64_t)m, ' ');
        continue;
      }
      default: invalidParam(c, 22); return false; // %n is disabled, as by default there
    }
  }
  return ok(c);
}
static bool fmt(HostCall *c, HostOut *o, uint64_t f, bool wide, uint64_t va) { // the title's format, as UTF-16 or one byte a unit
  uint64_t n; uint16_t *t; *o = (HostOut){.wide = wide}; if (!f) { invalidParam(c, 22); return false; }
  if (wide) { const uint16_t *w = gwstr(c, 0, f, ~0ull, &n); t = malloc(n * 2 + 2); memcpy(t, w, n * 2); } else { const char *s = gstr(c, 0, f, ~0ull, &n); t = malloc(n * 2 + 2); for (uint64_t i = 0; i < n; i++) t[i] = (uint8_t)s[i]; }
  bool g = ok(c) && hostFormat(c, o, t, n, wide, va); free(t); return g;
}
// kinds: 0 vsprintf (options, buffer, count, format, locale, args), 1 the _s form, 2 vsnprintf_s (options, buffer, count, max, format, locale, args)
static void sprint(HostCall *c, bool wide, int kind) {
  const uint64_t opt = A(0), buf = A(1), cap = A(2), w = wide ? 2 : 1, max = kind == 2 ? A(3) : 0, f = A(kind == 2 ? 4 : 3), va = A(kind == 2 ? 6 : 5); HostOut o; if (!ok(c)) return;
  ret32(c, 0xffffffffu);
  if (kind == 2 && !buf && !cap && !max) { ret32(c, 0); return; }
  if (kind ? !buf || !cap : cap && !buf) { invalidParam(c, 22); return; }
  if (!fmt(c, &o, f, wide, va)) { if (kind && ok(c)) gfill(c, buf, 0, w); free(o.p); return; }
  if (!kind) {
    if (!buf) ret32(c, (uint32_t)o.n);
    else if (o.n < cap) { gwrite(c, buf, o.p, o.n * w); gfill(c, buf + o.n * w, 0, w); ret32(c, (uint32_t)o.n); }
    else if (opt & 2) { if (cap) { gwrite(c, buf, o.p, (cap - 1) * w); gfill(c, buf + (cap - 1) * w, 0, w); } ret32(c, (uint32_t)o.n); } // C99 snprintf
    else if (opt & 1) { gwrite(c, buf, o.p, cap * w); ret32(c, o.n == cap ? (uint32_t)o.n : 0xffffffffu); } // _vsnprintf: no terminator
    else { if (cap) { gwrite(c, buf, o.p, (cap - 1) * w); gfill(c, buf + (cap - 1) * w, 0, w); } }
  } else {
    uint64_t lim = kind == 2 && max != ~0ull && max < o.n ? max : o.n;
    if (lim < cap) { gwrite(c, buf, o.p, lim * w); gfill(c, buf + lim * w, 0, w); ret32(c, lim < o.n ? 0xffffffffu : (uint32_t)o.n); }
    else if (kind == 2 && max == ~0ull) { gwrite(c, buf, o.p, (cap - 1) * w); gfill(c, buf + (cap - 1) * w, 0, w); }
    else { gfill(c, buf, 0, w); free(o.p); invalidParam(c, 34); if (ok(c)) ret32(c, 0xffffffffu); return; }
  }
  free(o.p);
}
static void p_vsprintf(HostCall *c) { sprint(c, false, 0); } static void p_vswprintf(HostCall *c) { sprint(c, true, 0); } static void p_vsprintf_s(HostCall *c) { sprint(c, false, 1); } static void p_vswprintf_s(HostCall *c) { sprint(c, true, 1); } static void p_vsnprintf_s(HostCall *c) { sprint(c, false, 2); } static void p_vsnwprintf_s(HostCall *c) { sprint(c, true, 2); }
static void fprint(HostCall *c, bool wide) { // (options, file, format, locale, args)
  HostOut o; F(1, EOF64) uint64_t va = A(4); if (!ok(c)) return; ret32(c, 0xffffffffu); if (!fmt(c, &o, A(2), wide, va)) { free(o.p); return; }
  pthread_mutex_lock(&f->mu); bool bad = false;
  for (size_t i = 0; i < o.n && !bad; i++) { uint16_t u; if (wide) memcpy(&u, o.p + i * 2, 2); else u = (uint8_t)o.p[i]; bad = u > 255 || hostFputc(f, u) == EOF; } // the "C" locale: a unit above 255 fails, as there
  pthread_mutex_unlock(&f->mu); if (!bad) ret32(c, (uint32_t)o.n); else setErrno(c, 42); free(o.p);
}
static void p_vfprintf(HostCall *c) { fprint(c, false); } static void p_vfwprintf(HostCall *c) { fprint(c, true); }
// scanf: (options, buffer, count, format, locale, args); options bit 0: the _s form, whose %c %s %[ take a size in units after the pointer
static void scan(HostCall *c, bool wide) {
  uint64_t n, m, va = A(5), cap = A(2); if (!ok(c)) return; if (!A(1) || !A(3)) { invalidParam(c, 22); ret32(c, 0xffffffffu); return; }
  const bool sec = A(0) & 1; const void *ip = wide ? (const void *)gwstr(c, 0, A(1), cap, &n) : (const void *)gstr(c, 0, A(1), cap, &n), *fp = wide ? (const void *)gwstr(c, 1, A(3), ~0ull, &m) : (const void *)gstr(c, 1, A(3), ~0ull, &m);
  if (!ok(c)) return;
  uint16_t *in = malloc(n * 2 + 2), *f = malloc(m * 2 + 2); for (uint64_t i = 0; i < n; i++) in[i] = wide ? ((const uint16_t *)ip)[i] : ((const uint8_t *)ip)[i]; for (uint64_t i = 0; i < m; i++) f[i] = wide ? ((const uint16_t *)fp)[i] : ((const uint8_t *)fp)[i];
  size_t at = 0, i = 0; int got = 0; bool eof = false;
#define SP(x) ((x) == ' ' || ((x) >= 9 && (x) <= 13))
#define DGT(x) ((x) >= '0' && (x) <= '9' ? (x) - '0' : (x) < 128 && ((x) | 32) >= 'a' && ((x) | 32) <= 'z' ? ((x) | 32) - 'a' + 10 : 99)
  while (i < m && ok(c)) {
    if (SP(f[i])) { while (i < m && SP(f[i])) i++; while (at < n && SP(in[at])) at++; continue; }
    if (f[i] != '%' || (i + 1 < m && f[i + 1] == '%')) { if (f[i] == '%') { i++; while (at < n && SP(in[at])) at++; } if (at >= n) { eof = true; break; } if (in[at] != f[i]) break; at++; i++; continue; }
    i++; bool skip = i < m && f[i] == '*'; if (skip) i++; size_t i0 = i; int64_t w = num(f, m, &i); if (i == i0) w = -1; int sz = size_(f, m, &i); if (i >= m) break; uint16_t k = f[i++];
    uint64_t dst = 0; if (!skip) { dst = NEXT(); if (!ok(c)) break; }
    if (k == 'n') { if (!skip) p32(c, dst, (uint32_t)at); continue; }
    if (k != 'c' && k != 'C' && k != '[') while (at < n && SP(in[at])) at++;
    if (at >= n && k != '[') { eof = true; break; }
    if (k == '[' && at >= n) { eof = true; break; }
    size_t end = w < 0 || (uint64_t)w > n - at ? n : at + (size_t)w, p = at;
    if (strchr("diuxXop", k) && k) {
      bool neg = false; uint64_t v = 0; int base = k == 'd' || k == 'u' ? 10 : k == 'o' ? 8 : k == 'i' ? 0 : 16; bool any = false; if (p < end && (in[p] == '-' || in[p] == '+')) neg = in[p++] == '-';
      if ((!base || base == 16) && p + 1 < end && in[p] == '0' && (in[p + 1] | 32) == 'x') { p += 2; base = 16; } else if (!base) base = p < end && in[p] == '0' ? 8 : 10;
      for (int d; p < end && (d = DGT(in[p])) < base; p++) any = true, v = v * (uint64_t)base + (uint64_t)d;
      if (!any) break;
      at = p; if (neg) v = 0 - v; if (skip) continue;
      if (k == 'p' || sz == L_64 || sz == L_PTR) p64(c, dst, v); else if (sz == L_H) p16(c, dst, (uint16_t)v); else if (sz == L_HH) p8(c, dst, (uint8_t)v); else p32(c, dst, (uint32_t)v);
      got++; continue;
    }
    if (strchr("eEfFgGaA", k) && k) {
      char b[400]; size_t q = 0; for (; p < end && q < 399 && in[p] < 128 && (isalnum((int)in[p]) || strchr("+-.", in[p])); p++) b[q++] = (char)in[p]; b[q] = 0; char *e; double v = strtod_l(b, &e, LC_C_LOCALE); if (e == b) break; at += (size_t)(e - b); if (skip) continue;
      if (sz == L_L || sz == L_BIGL) gwrite(c, dst, &v, 8); else { float g = (float)v; gwrite(c, dst, &g, 4); } got++; continue;
    }
    if (k == 'c' || k == 's' || k == '[' || k == 'C' || k == 'S') {
      uint8_t set[8192] = {0}; bool inv = false, aw = sz == L_L || sz == L_W ? true : sz == L_H ? false : (k == 'C' || k == 'S') ? !wide : wide;
      if (k == '[') { if (i < m && f[i] == '^') inv = true, i++; bool first = true; for (; i < m && (first || f[i] != ']'); i++, first = false) { uint32_t lo = f[i], hi = lo; if (i + 2 < m && f[i + 1] == '-' && f[i + 2] != ']') { hi = f[i + 2]; i += 2; } if (lo > hi) { uint32_t t = lo; lo = hi; hi = t; } for (uint32_t x = lo; x <= hi; x++) set[x >> 3] |= (uint8_t)(1 << (x & 7)); } i++; }
      if (k == 'c' || k == 'C') { end = at + (w < 0 ? 1 : (size_t)w); if (end > n) { eof = true; break; } p = end; } else if (k == '[') while (p < end && (set[in[p] >> 3] >> (in[p] & 7) & 1) != inv) p++; else while (p < end && !SP(in[p])) p++;
      if (p == at) break;
      const bool ch = k == 'c' || k == 'C'; uint64_t len = p - at, u = aw ? 2 : 1;
      if (!skip) {
        if (sec) { uint64_t lim = (uint32_t)NEXT(); if (len + !ch > lim) { if (lim) gfill(c, dst, 0, u); setErrno(c, 12); break; } }
        for (uint64_t j = 0; j < len && ok(c); j++) { if (aw) p16(c, dst + 2 * j, in[at + j]); else if (in[at + j] < 256) p8(c, dst + j, (uint8_t)in[at + j]); else { hostTrap(c, "wide text into a narrow buffer"); } }
        if (!ch) gfill(c, dst + len * u, 0, u);
        got++;
      }
      at = p; continue;
    }
    hostTrap(c, "scanf conversion '%c'", k < 128 ? (char)k : '?'); break;
  }
  free(in); free(f); ret32(c, !got && eof ? 0xffffffffu : (uint32_t)got);
}
static void p_vsscanf(HostCall *c) { scan(c, false); } static void p_vswscanf(HostCall *c) { scan(c, true); }
void hostCrtInit(HostRt *rt) { for (int i = 0; i < HOST_FDS; i++) rt->fd[i] = i < 3 ? i : -1; pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE); for (int i = 0; i < HOST_FILES; i++) pthread_mutex_init(&rt->file[i].mu, &a); rt->file[0].used = rt->file[1].used = rt->file[2].used = 1; rt->fmode = 0x4000; }
void hostCrtDone(HostRt *rt) { for (int i = 3; i < HOST_FDS; i++) if (rt->fd[i] >= 0) close(rt->fd[i]); for (int i = 3; i < HOST_FILES; i++) if (rt->file[i].used && rt->file[i].owned) fclose(rt->file[i].f); free(rt->atexit); free(rt->quick); }
#define U(n, f) D("ucrt", n, f)
const HostDef host_stdio_defs[] = {
  U("fopen", f_open), U("_wfopen", f_wopen), U("fclose", f_close), U("ferror", f_error), U("fflush", f_flush), U("fgetc", f_getc), U("fputc", f_putc), U("ungetc", f_ungetc), U("fread", f_read), U("fwrite", f_write), U("fseek", f_seek), U("_fseeki64", f_seek64), U("ftell", f_tell), U("_ftelli64", f_tell64), U("rewind", f_rewind), U("fgetpos", f_getpos), U("fsetpos", f_setpos), U("setvbuf", f_setvbuf),
  U("_get_stream_buffer_pointers", f_ptrs), U("__acrt_iob_func", f_iob), U("__p__commode", f_commode), U("_set_fmode", f_fmode), U("_open", d_open), U("_wopen", d_wopen), U("_close", d_close), U("_lseeki64", d_seek), U("_read", d_read), U("_write", d_write),
  U("__stdio_common_vsprintf", p_vsprintf), U("__stdio_common_vswprintf", p_vswprintf), U("__stdio_common_vsprintf_s", p_vsprintf_s), U("__stdio_common_vswprintf_s", p_vswprintf_s), U("__stdio_common_vsnprintf_s", p_vsnprintf_s), U("__stdio_common_vsnwprintf_s", p_vsnwprintf_s), U("__stdio_common_vfprintf", p_vfprintf), U("__stdio_common_vfwprintf", p_vfwprintf), U("__stdio_common_vsscanf", p_vsscanf), U("__stdio_common_vswscanf", p_vswscanf), {0}};
