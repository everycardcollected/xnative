// Prints the shader tm_direct with what it needs of the converter's source, for tests/texmem/test_direct.cpp.
#include <stdio.h>
#include <string.h>
#include "tex.h"
#include "xn_tm_direct.h"
int main(void) {
  const char *s = texKernelSource(), *end = strstr(s, "template <typename T>\nkernel void convert(");
  if (!end) return 1;
  for (const char *l = s; l < end;) {                    // without #include and using: the C++ test has its own
    const char *n = strchr(l, '\n') + 1;
    if (strncmp(l, "#include", 8) && strncmp(l, "using ", 6)) fwrite(l, 1, (size_t)(n - l), stdout);
    l = n;
  }
  fputs(xnTmDirectSource(), stdout);
  return 0;
}
