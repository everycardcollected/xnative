// List explicit lane operations in the reachable console instructions.
// programRead follows branches and ignores any data after the code.
#include "compile/gpuc.h"

static const char *const names[] = {
  "v_readfirstlane_b32", "v_readlane_b32", "v_writelane_b32",
  "v_permlane16_b32", "v_permlanex16_b32",
  "ds_swizzle_b32", "ds_permute_b32", "ds_bpermute_b32",
  "v_mbcnt_lo_u32_b32", "v_mbcnt_hi_u32_b32", "DPP8", "DPP16"
};
enum { NAMES = sizeof names / sizeof *names };

static int scan(const char *path) {
  const char *name = strrchr(path, '/');
  name = name ? name + 1 : path;
  FILE *f = fopen(path, "rb");
  if (!f || fseek(f, 0, SEEK_END)) return 0;
  long n = ftell(f);
  if (n <= 0) return 0;
  rewind(f);
  void *data = malloc(n);
  if (!data || fread(data, 1, n, f) != (size_t)n || fclose(f)) return 0;
  gpuProgram program;
  char why[160];
  if (gpuOpen(data, n, &program, why) != GPU_OK || program.stage != GPU_COMPUTE) return 0;
  free(data);
  C *c = calloc(1, sizeof *c);
  if (!c) return 0;
  c->p = &program;
  if (setjmp(c->fail)) {
    fprintf(stderr, "%s failed to decode %s\n", name, c->why);
    return 0;
  }
  programRead(c);
  unsigned counts[NAMES] = {0};
  for (uint32_t k = 0; k < c->nop; k++) {
    const Inst *in = &c->op[k].i;
    for (unsigned j = 0; j < NAMES - 2; j++) {
      if (!strcmp(in->row->name, names[j])) counts[j]++;
    }
    if (in->form == FORM_DPP8) counts[NAMES - 2]++;
    if (in->form == FORM_DPP16) counts[NAMES - 1]++;
  }
  printf("%s\t", name);
  const char *sep = "";
  for (unsigned j = 0; j < NAMES; j++) if (counts[j]) {
    printf("%s%s=%u", sep, names[j], counts[j]);
    sep = ",";
  }
  putchar('\n');
  for (int b = 0; b < c->nblock; b++) free(c->block[b].prev);
  free(c->block);
  free(c->op);
  free(c);
  gpuClose(&program);
  return 1;
}

int main(int argc, char **argv) {
  for (int k = 1; k < argc; k++) if (!scan(argv[k])) return 1;
  return argc < 2;
}
