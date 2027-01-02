/* xn_order_loader.h: what the game does with a signed loader that is missing, wrong, whole, refused by macOS, or hangs. Never the real one.
 * argv[1]: a program with a broken signature (the rule in the Makefile makes it). */
#include "xn_order_loader.h"
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <time.h>
static int g_fail, g_ok;
#define CK(c, n) do { if (c) g_ok++; else { g_fail++; printf("FAIL %s\n", n); } } while (0)
static void put(const char *p, const char *text, int mode) { int f = open(p, O_CREAT | O_TRUNC | O_WRONLY, mode); if (f < 0 || write(f, text, strlen(text)) < 0) exit(2); close(f); }
static bool says(const char *why, const char *part) { if (why) printf("  %s\n", why); return why && strstr(why, part); }
int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--order-check")) return 0;
    char root[] = "/tmp/xn_order_XXXXXX", p[PATH_MAX], prog[PATH_MAX], ld[PATH_MAX], libs[PATH_MAX], cmd[PATH_MAX];
    if (argc != 2 || !mkdtemp(root)) return 2;
    snprintf(cmd, sizeof cmd, "mkdir -p %s/build/behind %s/" XN_ORDER_APP "/Contents/MacOS", root, root); if (system(cmd)) return 2;
    snprintf(prog, sizeof prog, "%s/build/xnative_run", root);
    CK(says(xnOrderLoader(root, prog, ld, libs), "ntdll.so is missing"), "no library");
    snprintf(p, sizeof p, "%s/build/behind/ntdll.so", root); put(p, "x", 0644);
    CK(says(xnOrderLoader(root, prog, ld, libs), "loader is missing"), "no loader");
    snprintf(p, sizeof p, "%s/" XN_ORDER_APP "/Contents/MacOS/wine", root); put(p, "another", 0755);
    CK(says(xnOrderLoader(root, prog, ld, libs), "another loader"), "a wrong loader"); CK(!strcmp(ld, p), "the loader's path");
    CK(!xnOrderProbe(argv[0], argv[0], 10), "a loader that grants");
    CK(says(xnOrderProbe("/usr/bin/false", argv[0], 10), "refuses"), "a loader that is refused the order");
    CK(says(xnOrderProbe("/nowhere/wine", argv[0], 10), "does not start"), "a loader that cannot start");
    CK(says(xnOrderProbe(argv[1], argv[0], 10), "macOS"), "a broken signature");
    snprintf(p, sizeof p, "%s/hangs", root); put(p, "#!/bin/sh\nexec /bin/sleep 30\n", 0755);
    const time_t t = time(NULL); CK(says(xnOrderProbe(p, argv[0], 1), "no answer"), "a loader that hangs"); CK(time(NULL) - t < 5, "the wait has an end");
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", root); (void)system(cmd);
    printf("order_loader: %d ok, %d fail\n", g_ok, g_fail); return g_fail != 0;
}
