// The processor's own x86 memory order (XNATIVE_X86_ORDER=auto or hw). macOS grants it (thread_set_x86_64_compat) only to a program signed with
// Apple's cross-architecture entitlement. Ours is not, so the runtime starts again as a library behind a program that is: the small loader of MetalSharp
// Wine 17.0. That file is not part of this project. tools/play/get-order-loader.py fetches it from its maker and puts it in data/x86-order.
#pragma once
#include <CommonCrypto/CommonDigest.h>
#include <libgen.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define XN_ORDER_APP "data/x86-order/MetalSharp-Wine.app"
#define XN_ORDER_SHA "d1bad2f865cec8f018ab08bb5b3b9c42fea51002bd88c403e2fd99c2d03646f6"   // Contents/MacOS/wine of MetalSharp-Wine-17.0-arm64.zip

static int xnOrderSameFile(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  CC_SHA256_CTX c;
  CC_SHA256_Init(&c);
  unsigned char buf[16384], d[CC_SHA256_DIGEST_LENGTH];
  for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) CC_SHA256_Update(&c, buf, (CC_LONG)n);
  const int bad = ferror(f);
  fclose(f);
  CC_SHA256_Final(d, &c);
  char hex[2 * sizeof d + 1];
  for (size_t i = 0; i < sizeof d; i++) snprintf(hex + 2 * i, 3, "%02x", d[i]);
  return !bad && strcmp(hex, XN_ORDER_SHA) == 0;
}

// NULL when loader and library are there and right, otherwise the reason in a few words. program: the real path of the running xnative_run.
static const char *xnOrderLoader(const char *root, const char *program, char loader[PATH_MAX], char libs[PATH_MAX]) {
  char p[PATH_MAX], dir[PATH_MAX];
  struct stat st;
  if ((size_t)snprintf(dir, sizeof dir, "%s", program) >= sizeof dir) return "the program's path is too long";
  if ((size_t)snprintf(libs, PATH_MAX, "%s/behind", dirname(dir)) >= PATH_MAX) return "the program's path is too long";
  if ((size_t)snprintf(p, sizeof p, "%s/ntdll.so", libs) >= sizeof p || stat(p, &st)) return "behind/ntdll.so is missing beside the program (make run builds it)";
  if ((size_t)snprintf(loader, PATH_MAX, "%s/" XN_ORDER_APP "/Contents/MacOS/wine", root) >= PATH_MAX) return "the folder's path is too long";
  if (stat(loader, &st)) return "the signed loader is missing (tools/play/get-order-loader.py says how to get it)";
  if (!xnOrderSameFile(loader)) return "data/x86-order holds another loader than the one of MetalSharp Wine 17.0 (tools/play/get-order-loader.py)";
  // With Wine's own libraries beside it the loader would start Wine instead of us.
  if ((size_t)snprintf(p, sizeof p, "%s/" XN_ORDER_APP "/Contents/lib", root) < sizeof p && !stat(p, &st))
    return "data/x86-order holds the whole app, only its loader belongs there (tools/play/get-order-loader.py)";
  return NULL;
}

// Asks the loader once, in a child, before the game depends on it: it starts our library, which asks for the order and ends with 0 when it is granted.
// So a loader macOS refuses or kills (a withdrawn certificate, a broken signature), or one that hangs, costs the game its speed and not its start.
// WINEDLLPATH and XN_PROGRAM are set by the caller. NULL or the reason.
static const char *xnOrderProbe(const char *loader, const char *program, unsigned seconds) {
  extern char **environ;
  char *const args[] = {(char *)(uintptr_t)program, (char *)(uintptr_t)"--order-check", NULL};
  pid_t child;
  if (posix_spawn(&child, loader, NULL, NULL, args, environ)) return "macOS does not start the signed loader";
  for (unsigned t = 0; t < seconds * 100; t++) {
    int st;
    const pid_t r = waitpid(child, &st, WNOHANG);
    if (r < 0 && errno != EINTR) return "the signed loader's answer got lost";
    if (r == child) {
      if (WIFSIGNALED(st)) return "macOS ends the signed loader, its signature may no longer be valid";
      return WEXITSTATUS(st) ? "macOS refuses it behind the signed loader" : NULL;
    }
    usleep(10000);
  }
  kill(child, SIGKILL);
  (void)waitpid(child, NULL, 0);
  return "the signed loader gives no answer";
}
