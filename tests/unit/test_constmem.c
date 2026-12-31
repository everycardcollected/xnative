// test_constmem.c: constmem.h without Metal. Without arguments: small texts made up here. FILE KIND,KIND,...: changes the text of a library (from metal-objdump) for heap entries of the kinds 0, 7 and 10 and writes FILE.const.
#include "../../src/gpuc/compile/constmem.h"
static int bad;
static void is(int ok, const char *what) { if (!ok) { printf("FAIL %s\n", what); bad++; } }
// A main that takes the pointer of heap entry 2 (byte 48 of the table) and uses it as `line` says; %5 is the pointer.
static char *text(const char *entry, const char *line) {
  char *t = malloc(4096);
  if (!t) exit(2);
  snprintf(t, 4096, "source_filename = \"x\"\n\ndefine void @main(i8 addrspace(2)* %%0, i32 %%1) {\n  %%3 = getelementptr %s\n  %%4 = bitcast i8 addrspace(2)* %%3 to i32 addrspace(1)* addrspace(2)*\n"
           "  %%5 = load i32 addrspace(1)*, i32 addrspace(1)* addrspace(2)* %%4, align 8, !tbaa !7\n%s\n  ret void\n}\n\ndeclare void @other()\n", entry, line);
  return t;
}
static const char kEntry[] = "i8, i8 addrspace(2)* %0, i64 48";
static const uint8_t kKinds[4] = {0, 0, 1, 0};
static unsigned change(char *t, char **out) { size_t n = 0; uint32_t p = 0, r = 0; char *o = constText(t, kKinds, 4, &n, &p, &r); is(!o == !p && (!o || n == strlen(o)), "the text's length"); if (out) *out = o; else free(o); free(t); return o ? r : 0u; }
int main(int argc, char **argv) {
  if (argc == 3) {
    FILE *f = fopen(argv[1], "rb"); if (!f) return 2;
    fseek(f, 0, SEEK_END); const size_t z = (size_t)ftell(f); rewind(f); char *t = malloc(z + 1u); if (!t || fread(t, 1, z, f) != z) return 2;
    fclose(f); t[z] = 0;
    uint8_t kinds[256] = {0}; uint32_t nk = 0; for (char *p = strtok(argv[2], ","); p && nk < 256u; p = strtok(NULL, ",")) { const int k = atoi(p); kinds[nk++] = k == 0 || k == 7 || k == 10; }
    const char *s = strstr(t, "source_filename"); size_t n = 0; uint32_t p = 0, r = 0; char *o = s ? constText(s, kinds, nk, &n, &p, &r) : NULL;
    printf("pointers %u reads %u\n", p, r);
    if (o) { char q[1200]; snprintf(q, sizeof q, "%s.const", argv[1]); if (!(f = fopen(q, "wb"))) return 2; fwrite(o, 1, n, f); fclose(f); }
    free(o); free(t); return 0;
  }
  char *o = NULL;
  static const char read[] = "  %6 = getelementptr i32, i32 addrspace(1)* %5, i64 3\n  %7 = load i32, i32 addrspace(1)* %6, align 4\n  %8 = load i32, i32 addrspace(1)* %5, align 4";
  is(change(text(kEntry, read), &o) == 2u && o, "two reads at fixed places");
  if (o) {
    is(strstr(o, "  %cm.0 = bitcast i32 addrspace(1)* addrspace(2)* %4 to i32 addrspace(2)* addrspace(2)*\n  %5 = load i32 addrspace(2)*, i32 addrspace(2)* addrspace(2)* %cm.0, align 8, !tbaa !7\n") != NULL, "the pointer");
    is(strstr(o, "  %7 = load i32, i32 addrspace(2)* %6, align 4\n  %8 = load i32, i32 addrspace(2)* %5, align 4\n  ret void\n}\n\ndeclare void @other()\n") != NULL, "its reads, and what follows");
  }
  free(o);
  is(!change(text("i8, i8 addrspace(2)* %0, i64 24", read), NULL), "an entry of another kind stays");
  is(!change(text("i8, i8 addrspace(2)* %0, i64 52", read), NULL), "a place inside an entry stays");
  is(!change(text("i8, i8 addrspace(2)* %0, i64 240", read), NULL), "an entry behind the last stays");
  static const char *const no[] = {"  store i32 1, i32 addrspace(1)* %5, align 4", "  %6 = getelementptr i32, i32 addrspace(1)* %5, i64 3\n  store i32 1, i32 addrspace(1)* %6, align 4",
    "  %6 = getelementptr i32, i32 addrspace(1)* %5, i32 %1\n  %7 = load i32, i32 addrspace(1)* %6, align 4", "  %6 = load volatile i32, i32 addrspace(1)* %5, align 4", "  %6 = load atomic i32, i32 addrspace(1)* %5 monotonic, align 4",
    "  %6 = call i32 @air.atomic.global.add.u.i32(i32 addrspace(1)* %5, i32 1)", "  %6 = select i1 true, i32 addrspace(1)* %5, i32 addrspace(1)* undef\n  %7 = load i32, i32 addrspace(1)* %6, align 4",
    "  %6 = ptrtoint i32 addrspace(1)* %5 to i64", "  %6 = icmp eq i32 addrspace(1)* %5, null", "  %6 = load i32, i32 addrspace(1)* %5, align 4\n  store i32 1, i32 addrspace(1)* %5, align 4"};
  for (unsigned i = 0; i < sizeof no / sizeof *no; i++) is(!change(text(kEntry, no[i]), NULL), no[i]);
  is(!change(strdup("nothing here"), NULL), "no function");
  char *t = text(kEntry, read); const size_t n = strlen(t);   // cut short anywhere: no crash (address sanitizer)
  for (size_t k = 0; k < n; k++) { char *s = strndup(t, k); uint32_t p = 0, r = 0; size_t m = 0; free(constText(s, kKinds, 4, &m, &p, &r)); free(s); }
  free(t);
  printf("test_constmem: %s\n", bad ? "FAIL" : "PASS");
  return bad != 0;
}
