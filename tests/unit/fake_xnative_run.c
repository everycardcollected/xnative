// Stands in for xnative_run in test_launch. Reports what it was started with; never touches the GPU.
// FAKE_OUT=<file> receives pid, arguments, XNATIVE_* environment and whether FAKE_FD is still open
// FAKE_WAIT=1 waits for SIGTERM and then exits with 43; otherwise exits with 42
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char **environ;
static volatile sig_atomic_t g_term;
static void onTerm(int s) { (void)s; g_term = 1; }

int main(int argc, char **argv) {
  signal(SIGTERM, onTerm);
  const char *out = getenv("FAKE_OUT"), *fd = getenv("FAKE_FD");
  char tmp[4096];
  if (!out || snprintf(tmp, sizeof tmp, "%s.tmp", out) >= (int)sizeof tmp) return 3;
  FILE *f = fopen(tmp, "w");
  if (!f) return 3;
  fprintf(f, "pid %d\n", getpid());
  for (int i = 1; i < argc; i++) fprintf(f, "arg %s\n", argv[i]);
  for (char **e = environ; *e; e++)
    if (!strncmp(*e, "XNATIVE_", 8)) fprintf(f, "env %s\n", *e);
  fprintf(f, "fd %s\n", fd && fcntl(atoi(fd), F_GETFD) >= 0 ? "open" : "closed");
  fclose(f);
  rename(tmp, out);
  for (int i = 0; getenv("FAKE_WAIT") && !g_term && i < 1000; i++) usleep(10000);
  return g_term ? 43 : 42;
}
