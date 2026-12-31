#include "xnative_gpustat.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <pthread.h>
#include <time.h>

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_busy, g_ok;   // a question is out; the last one was answered
static uint64_t g_asked, g_done;
static XnGpuStat g_last;

static int64_t number(CFDictionaryRef d, CFStringRef key) {
  CFTypeRef v = CFDictionaryGetValue(d, key);
  int64_t n = -1;
  if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue(v, kCFNumberSInt64Type, &n);
  return n;
}
static int ask_driver(XnGpuStat *s) {
  io_service_t e = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
  if (!e) return 0;
  CFTypeRef p = IORegistryEntryCreateCFProperty(e, CFSTR("PerformanceStatistics"), kCFAllocatorDefault, 0);
  IOObjectRelease(e);
  const int ok = p && CFGetTypeID(p) == CFDictionaryGetTypeID();
  if (ok) *s = (XnGpuStat){number(p, CFSTR("Device Utilization %")), number(p, CFSTR("Renderer Utilization %")),
                           number(p, CFSTR("In use system memory")), number(p, CFSTR("Alloc system memory")), number(p, CFSTR("recoveryCount"))};
  if (p) CFRelease(p);
  return ok;
}
static void *run(void *ask) {
  XnGpuStat s = {-1, -1, -1, -1, -1};
  const int ok = ((int (*)(XnGpuStat *))ask)(&s);
  pthread_mutex_lock(&g_mu);
  g_last = s;
  g_ok = ok;
  g_busy = 0;
  g_done = g_asked;
  pthread_cond_broadcast(&g_cv);
  pthread_mutex_unlock(&g_mu);
  return NULL;
}
int xnGpuStatReadWith(int (*ask)(XnGpuStat *), XnGpuStat *out, uint32_t limit_ms) {
  pthread_mutex_lock(&g_mu);
  if (!g_busy) {   // a question that is already out serves every waiter
    pthread_t t;
    if (pthread_create(&t, NULL, run, (void *)ask)) { pthread_mutex_unlock(&g_mu); return 0; }
    pthread_detach(t);
    g_busy = 1;
    g_asked++;
  }
  const uint64_t mine = g_asked, end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + limit_ms * 1000000ull;
  for (uint64_t now; g_done < mine && (now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) < end;) {
    const struct timespec left = {(time_t)((end - now) / 1000000000ull), (long)((end - now) % 1000000000ull)};
    pthread_cond_timedwait_relative_np(&g_cv, &g_mu, &left);
  }
  const int ok = g_done >= mine && g_ok;
  if (ok) *out = g_last;
  pthread_mutex_unlock(&g_mu);
  return ok;
}
int xnGpuStatRead(XnGpuStat *out, uint32_t limit_ms) { return xnGpuStatReadWith(ask_driver, out, limit_ms); }
