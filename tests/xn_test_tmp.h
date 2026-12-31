// Keeps the tests' temporary files inside the repository: XN_TEST_TMP is the checkout's build/tmp (Makefile, XN_TEST_TMP_FLAGS). Included ahead of
// the test's own source. TMPDIR is set before main, and tmpfile() is answered from there too.
#pragma once
#define _DARWIN_C_SOURCE 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
__attribute__((constructor(101))) static void xnTestTmpInit(void) {
  mkdir(XN_TEST_TMP, 0700);
  const char *t = getenv("TMPDIR");
  if (!t || strncmp(t, XN_TEST_TMP, sizeof XN_TEST_TMP - 1u)) setenv("TMPDIR", XN_TEST_TMP, 1);
}
__attribute__((unused)) static FILE *xnTestTmpfile(void) {
  char p[] = XN_TEST_TMP "/xn_tmpfile_XXXXXX";
  int fd = mkstemp(p);
  if (fd < 0) return NULL;
  unlink(p);
  return fdopen(fd, "w+");
}
#define tmpfile xnTestTmpfile
