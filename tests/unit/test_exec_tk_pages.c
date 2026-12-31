// An upload whose bytes are mapped twice waits for the unfinished tickets that write its pages. exec keeps the pages of
// each ticket (xn_tk_pages.h) and must get the answer, and spend the budget, that translating them anew does. CPU only: a mock device.
// test_exec_tk_pages random ranges with many seeds
// test_exec_tk_pages --seeds FROM N N seeds from FROM on
// test_exec_tk_pages --neg DIR CC SRC plants faults in copies of exec.c and xn_tk_pages.h; each must be caught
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
  uint64_t o[5] = {0};
  int bad = 0;
  for (uint32_t k = 0; k < count && !bad; k++) {
    const uint32_t d = execTestTkPages(e, from + k, 3000, o);
    if (d) { printf("FAIL seed %llu: %u answers differ from the translation's\n", (unsigned long long)(from + k), d); bad = 1; }
  }
  printf("%u seeds: %llu questions, %llu answered from kept pages, %llu exact hits, %llu ran out of budget, %llu tickets translated\n", count, (unsigned long long)o[0],
         (unsigned long long)o[1], (unsigned long long)o[2], (unsigned long long)o[3], (unsigned long long)o[4]);
  // Proves nothing if the answer is nearly always the same.
  if (!bad && count >= 50 && (o[1] * 4 < o[0] || o[2] * 20 < o[0] || o[2] * 20 > o[0] * 19 || o[3] * 50 < o[0] || !o[4])) { printf("FAIL the ranges say too little\n"); bad = 1; }
  execDestroy(e);
  return bad;
}

// Each ticket hands the page table's version to the kept pages: only a new version, or none, counts as a change.
static int versions(void) {
  static const struct { uint64_t says; int change; } step[] = {{5, 1}, {5, 0}, {5, 0}, {6, 1}, {6, 0}, {0, 1}, {0, 1}, {6, 1}, {6, 0}, {9, 1}};
  static SimpleStream s[sizeof step / sizeof *step];
  Exec *e = make_exec(&D, EXEC_HW_QUEUES, 0);
  const ExecHandle pipe = make_compute_pipe(e);
  int bad = 0;
  alarm(60);
  execDrain(e);
  for (uint32_t k = 0; k < sizeof step / sizeof *step && !bad; k++) {
    atomic_store(&g_mock_table_gen, step[k].says);
    init_disp_stream(&s[k], pipe);
    const uint64_t was = execTestTkTable(e);
    const uint32_t tickets = (uint32_t)D.total_commits;
    assert(execSubmit(e, 0, &s[k].s));
    for (uint32_t w = 0; w < 20000 && (uint32_t)D.total_commits == tickets; w++) usleep(100);
    execDrain(e);
    const uint64_t changes = execTestTkTable(e) - was;
    if ((uint32_t)D.total_commits != tickets + 1u || changes != (uint64_t)step[k].change) {
      printf("FAIL ticket %u with version %llu: %llu changes, %d expected\n", k, (unsigned long long)step[k].says, (unsigned long long)changes, step[k].change);
      bad = 1;
    }
  }
  alarm(0);
  atomic_store(&g_mock_table_gen, 0);
  execDestroy(e);
  return bad;
}

typedef struct { const char *what, *file, *from, *to; } Mut;
static const Mut mut[] = {
  {"a change of the page table is not seen", "xn_tk_pages.h", "x->ticket != ticket || x->gen != gen", "x->ticket != ticket"},
  {"the table's new version is not passed on", "xn_tk_pages.h", "said == UINT64_MAX || said != t->said", "said == UINT64_MAX"},
  {"a ticket does not hand the version on", "exec.c", "  xnTkpTable(&e->tk_table, table_gen);\n", "  (void)table_gen;\n"},
  {"the version is not asked for", "exec.c", "    .out_table_gen = &table_gen,\n", ""},
  {"the table changes and its version stays", "exec.c", "version += !silent;", "version += 0;"},
  {"a table that does not say its version counts as unchanged", "xn_tk_pages.h", "said == UINT64_MAX || said != t->said", "said != UINT64_MAX && said != t->said"},
  {"another ticket's pages are taken", "xn_tk_pages.h", "x->ticket != ticket || x->gen != gen", "!x->ticket || x->gen != gen"},
  {"a page remembers only its last range", "xn_tk_pages.h", "t->lbl |= lbl; t->rw |= rw;", "t->lbl = lbl; t->rw = rw;"},
  {"only the upload's first page is looked up", "xn_tk_pages.h", "k < n; k++) {\n    const XnTkPage", "k < (n ? 1u : 0u); k++) {\n    const XnTkPage"},
  {"a range's last page is left out", "xn_tk_pages.h", "(end - 1u) / page_bytes - *first + 1u", "(end - 1u) / page_bytes - *first + (end - va < page_bytes)"},
  {"the last ticket's labels stay in the table", "xn_tk_pages.h", "  memset(x->at, 0, (size_t)cap * sizeof *x->at);\n", "  for (uint32_t k = 0; k < cap; k++) x->at[k].page = 0;\n"},
  {"a page of the ticket is forgotten", "xn_tk_pages.h", "  t->lbl |= lbl;", "  if (x->n == 3) return;\n  t->lbl |= lbl;"},
  {"kept pages spend no budget", "exec.c", "  *budget -= (uint32_t)n;\n  return meets", "  return meets"},
  {"a range just over the budget passes", "exec.c", "if (n > *budget) return UP_PHYS_BUDGET;", "if (n > *budget + 1u) return UP_PHYS_BUDGET;"},
  {"ranges that did not fit count as disjoint", "exec.c", "in_rw = x ? x->in_rw : 0;", "in_rw = x ? ~0ull : 0;"},
  {"labels are not kept but count as known", "exec.c", "r < nlb ? 1ull << k : 0, r < nlb ? 0 : 1ull << k", "0, r < nlb ? 0 : 1ull << k"},
  {"the last range is not translated", "exec.c", "    if (!(in[r >= nlb] >> k & 1u)) continue;", "    if (!(in[r >= nlb] >> k & 1u) || (nrw && r + 1 == nlb + nrw)) continue;"},
  {"an unmapped page counts as a page", "exec.c", "if (at != MEM_NONE) xnTkpAdd(x, at,", "xnTkpAdd(x, at == MEM_NONE ? 0 : at,"},
};
static int neg(const char *dir, const char *cc, const char *src) {   // each fault in a folder of its own: exec.c takes the header beside it
  int bad = 0;
  char *exec = slurp("src/exec/exec.c"), *index = slurp("src/exec/xn_tk_pages.h"); assert(exec && index);
  for (uint32_t i = 0; i < sizeof mut / sizeof *mut; i++) {
    const int in_exec = !strcmp(mut[i].file, "exec.c");
    const char *text = in_exec ? exec : index, *p = strstr(text, mut[i].from);
    char d[512], path[600], cmd[8192];
    if (!p || strstr(p + 1, mut[i].from)) { printf("NOT PLANTED %u %s: the text must be there once\n", i, mut[i].what); bad = 1; continue; }
    snprintf(d, sizeof d, "%s/exec_tk_pages_mut%u", dir, i); mkdir(d, 0777);
    snprintf(path, sizeof path, "%s/exec.c", d);
    if (in_exec) spit(path, text, (size_t)(p - text), mut[i].to, p + strlen(mut[i].from)); else spit(path, exec, strlen(exec), "", "");
    snprintf(path, sizeof path, "%s/xn_tk_pages.h", d);
    if (!in_exec) spit(path, text, (size_t)(p - text), mut[i].to, p + strlen(mut[i].from)); else spit(path, index, strlen(index), "", "");
    snprintf(cmd, sizeof cmd, "%s %s/exec.c %s -o %s/t >%s/log 2>&1", cc, d, src, d, d);
    if (system(cmd)) { printf("DID NOT BUILD %u %s, see %s/log\n", i, mut[i].what, d); bad = 1; continue; }
    snprintf(cmd, sizeof cmd, "%s/t --seeds 1 60 >%s/log 2>&1", d, d);
    const int st = system(cmd);
    snprintf(path, sizeof path, "%s/log", d);
    char *said = slurp(path), *fail = said ? strstr(said, "FAIL ") : NULL;
    const int caught = WIFEXITED(st) && WEXITSTATUS(st) == 1 && fail;
    if (fail) fail[strcspn(fail, "\n")] = 0;
    printf("%s %u %s: %s\n", caught ? "caught" : "MISSED", i, mut[i].what, fail ? fail + 5 : "");
    bad |= !caught; free(said);
  }
  free(exec); free(index);
  printf("test_exec_tk_pages --neg: %s\n", bad ? "FAILED" : "every planted fault was caught");
  return bad;
}
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc == 5 && !strcmp(argv[1], "--neg")) return neg(argv[2], argv[3], argv[4]);
  if (argc == 4 && !strcmp(argv[1], "--seeds")) {   // a planted fault may make it hang
    if (versions()) return 1;
    alarm(60);
    return seeds(strtoull(argv[2], NULL, 0), (uint32_t)atoi(argv[3]));
  }
  const int bad = versions() || seeds(1, 400);
  printf("test_exec_tk_pages: %s\n", bad ? "FAILED" : "ok");
  return bad;
}
