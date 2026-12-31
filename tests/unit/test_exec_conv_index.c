// An upload waits for the unfinished conversions it meets. exec finds them through an index (xn_conv_index.h) and must get
// the answer that a walk over all of them gives. CPU only: the mock device of test_exec_async_compute.c.
// test_exec_conv_index random lists with many seeds
// test_exec_conv_index --seeds FROM N N seeds from FROM on
// test_exec_conv_index --neg DIR CC SRC plants faults in copies of exec.c and xn_conv_index.h; each must be caught
#define main async_compute_main
#include "test_exec_async_compute.c"
#undef main
#include "../src/exec/exec_dev.h"
#include <sys/stat.h>
#include <sys/wait.h>

static MockDev D;
static int seeds(uint64_t from, uint32_t count) {
  Exec *e = make_exec(&D, EXEC_HW_QUEUES, 1);
  execDrain(e);
  ExecHandle t[160];
  for (uint32_t k = 0; k < 160; k++) t[k] = up_tex(e);
  for (uint32_t k = 0; k < 160; k += 4) { ExecObject *o = execObject(t[k + 1]); o->view = 1; o->parent = t[k]; }   // views: their storage is the texture before
  uint64_t o[5] = {0};
  int bad = 0;
  for (uint32_t k = 0; k < count && !bad; k++) {
    const uint32_t d = execTestConvIndex(e, from + k, 2000, t, 8u + (uint32_t)((from + k) % 4u) * 48u, o);
    if (d) { printf("FAIL seed %llu: %u answers differ from the walk's\n", (unsigned long long)(from + k), d); bad = 1; }
  }
  for (uint32_t k = 0; k < 160 && !bad; k++) if (atomic_load(&execObject(t[k])->pending_uploads)) { printf("FAIL uploads left at a texture\n"); bad = 1; }
  printf("%u seeds: %llu questions, %llu answered by the index, %llu had to wait, %llu met a writer of their bytes, %llu packings\n", count, (unsigned long long)o[0],
         (unsigned long long)o[1], (unsigned long long)o[2], (unsigned long long)o[3], (unsigned long long)o[4]);
  // Proves nothing if the answer is nearly always the same.
  if (!bad && count >= 100 && (o[1] * 10 < o[0] * 9 || o[2] * 20 < o[1] || o[2] * 20 > o[1] * 19 || !o[3] || !o[4])) { printf("FAIL the lists say too little\n"); bad = 1; }
  for (uint32_t k = 0; k < 160; k += 4) { ExecObject *v = execObject(t[k + 1]); v->view = 0; v->parent = 0; }
  execDestroy(e);
  return bad;
}

typedef struct { const char *what, *file, *from, *to; } Mut;
static const Mut mut[] = {
  {"a view's texture is not listed under its storage", "xn_conv_index.h", "if (texture && root && root != texture)", "if (0 && texture && root && root != texture)"},
  {"textures are not looked up", "xn_conv_index.h", "const uint64_t key = xnCxTexKey_(textures[s]);", "const uint64_t key = xnCxTexKey_(textures[s] + 1000000u);"},
  {"only the first cell of a range is listed", "xn_conv_index.h", "for (uint64_t c = va >> xnCxShift_(l); c <= (hi - 1u) >> xnCxShift_(l); c++)", "for (uint64_t c = va >> xnCxShift_(l), k = 0; k < 1; k++)"},
  {"only the finest cells are looked into", "xn_conv_index.h", "    if (!x->at_level[l]) continue;", "    if (!x->at_level[l] || l) continue;"},
  {"the last cell of a question is left out", "xn_conv_index.h", "c <= last; c++)", "c < last; c++)"},
  {"a longer range keeps its old end", "xn_conv_index.h", "if (hi > t->hi) t->hi = hi;", ""},
  {"a second range of an item in a cell is dropped", "xn_conv_index.h", "    if (lo <= t->hi && t->lo <= hi) {", "    if (lo > t->hi || t->lo > hi) return;\n    {"},
  {"packing loses the newest item", "xn_conv_index.h", "    if (x->item[i].gone) continue;\n    uint32_t *h", "    if (x->item[i].gone || (w && i + 1 == x->nitem)) continue;\n    uint32_t *h"},
  {"packing forgets the cell sizes", "xn_conv_index.h", "x->at_level[x->node[w].key >> 56]++;", "{}"},
  {"an item met in one question is not found in the next", "xn_conv_index.h", "  if (!++x->ask) {", "  if (!x->ask && !++x->ask) {"},
  {"a ticket reaches only the first item of a batch", "exec.c", "for (uint32_t k = 0; k < nconvs; k++) if (convs[k].it->conv_tag) xnCxStamp", "for (uint32_t k = 0; k < 1; k++) if (convs[k].it->conv_tag) xnCxStamp"},
  {"dropped conversions stay in the index", "exec.c", "  if (dropped) xnCxDrop(&e->conv_idx, tag);\n", ""},
  {"the last wait is left out", "exec.c", "for (uint32_t k = 0; k < n && !c->src_gpu; k++) {\n    const uint64_t t = x->item", "for (uint32_t k = 0; k + 1 < n && !c->src_gpu; k++) {\n    const uint64_t t = x->item"},
  {"conversions not yet committed are left out", "exec.c", "if (t != UINT64_MAX) up_convs_wait(e, q, c, t); else if (!q->open) c->p_conv = 1; else c->open_dep = 1;", "if (t != UINT64_MAX) up_convs_wait(e, q, c, t);"},
  {"writebacks are left out", "exec.c", "for (uint32_t k = 0; k < x->ntitle && !c->src_gpu; k++)", "for (uint32_t k = 0; k < 0 && !c->src_gpu; k++)"},
};
static int neg(const char *dir, const char *cc, const char *src) {   // each fault in a folder of its own: exec.c takes the header beside it
  int bad = 0;
  char *exec = slurp("src/exec/exec.c"), *index = slurp("src/exec/xn_conv_index.h"); assert(exec && index);
  for (uint32_t i = 0; i < sizeof mut / sizeof *mut; i++) {
    const int in_exec = !strcmp(mut[i].file, "exec.c");
    const char *text = in_exec ? exec : index, *p = strstr(text, mut[i].from);
    char d[512], path[600], cmd[8192];
    if (!p || strstr(p + 1, mut[i].from)) { printf("NOT PLANTED %u %s: the text must be there once\n", i, mut[i].what); bad = 1; continue; }
    snprintf(d, sizeof d, "%s/exec_conv_index_mut%u", dir, i); mkdir(d, 0777);
    snprintf(path, sizeof path, "%s/exec.c", d);
    if (in_exec) spit(path, text, (size_t)(p - text), mut[i].to, p + strlen(mut[i].from)); else spit(path, exec, strlen(exec), "", "");
    snprintf(path, sizeof path, "%s/xn_conv_index.h", d);
    if (!in_exec) spit(path, text, (size_t)(p - text), mut[i].to, p + strlen(mut[i].from)); else spit(path, index, strlen(index), "", "");
    snprintf(cmd, sizeof cmd, "%s %s/exec.c %s -o %s/t >%s/log 2>&1", cc, d, src, d, d);
    if (system(cmd)) { printf("DID NOT BUILD %u %s, see %s/log\n", i, mut[i].what, d); bad = 1; continue; }
    snprintf(cmd, sizeof cmd, "%s/t --seeds 1 100 >%s/log 2>&1", d, d);
    const int st = system(cmd);
    snprintf(path, sizeof path, "%s/log", d);
    char *said = slurp(path), *fail = said ? strstr(said, "FAIL ") : NULL;
    const int caught = WIFEXITED(st) && WEXITSTATUS(st) == 1 && fail && strstr(fail, "differ from the walk's");
    if (fail) fail[strcspn(fail, "\n")] = 0;
    printf("%s %u %s: %s\n", caught ? "caught" : "MISSED", i, mut[i].what, fail ? fail + 5 : "");
    bad |= !caught; free(said);
  }
  free(exec); free(index);
  printf("test_exec_conv_index --neg: %s\n", bad ? "FAILED" : "every planted fault was caught");
  return bad;
}
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc == 5 && !strcmp(argv[1], "--neg")) return neg(argv[2], argv[3], argv[4]);
  if (argc == 4 && !strcmp(argv[1], "--seeds")) return seeds(strtoull(argv[2], NULL, 0), (uint32_t)atoi(argv[3]));
  const int bad = seeds(1, 400);
  printf("test_exec_conv_index: %s\n", bad ? "FAILED" : "ok");
  return bad;
}
