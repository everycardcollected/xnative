// An upload that up_group_run took off its queue and handed back (its wait does not fit the open ticket) is encoded
// into the next ticket. Until then it is in no queue and in no ticket: running_arrival alone says that it is still to come. When the
// first upload of the call is refused, the open ticket is committed before the handed-back one starts, and that commit must not forget it.
// CPU only: the mock device of test_exec_async_compute.c.
// test_exec_carried exit 1 if exec calls the handed-back upload done before it is encoded
// test_exec_carried --neg DIR COMPILE plants a commit that forgets it in a copy of exec.c; that must be seen
#define main async_compute_main
#include "test_exec_async_compute.c"
#undef main
#include <sys/wait.h>

static struct { Exec *e; ExecHandle b; uint64_t at, running, executed; int ready; _Atomic int seen; } g_look;
static void on_jobs(const ExecConvert *j, uint32_t n) {   // exec's thread, before the jobs are encoded; e->lock is free
  for (uint32_t k = 0; k < n; k++) {
    if (j[k].texture != g_look.b || atomic_load(&g_look.seen)) continue;
    uint64_t epoch = 0;
    g_look.running = execRunningArrival(g_look.e);
    g_look.executed = execExecutedArrival(g_look.e);
    g_look.ready = execMapsEpochReady(g_look.e, g_look.at, &epoch);
    atomic_store(&g_look.seen, 1);
  }
}
// A (the CPU wrote it, scoped) and B (the GPU wrote it, waits for all queues) back to back, as in r10b_group_no_piggyback: B is handed back.
static int run(int refuse) {
  const char *const name = refuse ? "the first upload is refused" : "both uploads are good";
  EnvPin pin_rp = env_pin("XNATIVE_UP_ROWPUB", "1");
  UpEnv u; up_env(&u, 0);
  env_unpin(pin_rp);
  const ExecHandle a = up_tex(u.e), b = up_tex(u.e);
  execMarkRowPublished(u.e, a); execMarkRowPublished(u.e, b);
  const ExecConvert ja = {.texture = a, .va = R10_SRC, .bytes = 4096}, jb = {.texture = b, .va = R10_SRC + 0x100000ull, .bytes = 4096};
  if (refuse) { u.d->expect_fault = 1; atomic_store(&u.d->multi_fail_item, 1u); }
  const uint32_t at = up_nlog(&u);
  memset(&g_look, 0, sizeof g_look);
  execGate(u.e, 1);
  execConvertMaintUpload(u.e, &ja, 1);
  execConvertMaintUploadGpuEnded(u.e, &jb, 1);
  g_look.e = u.e; g_look.b = b; g_look.at = execArrivals(u.e);   // B's own: nothing is put after it
  g_mock_jobs_hook = on_jobs;
  execGate(u.e, 0);
  const int two = wait_log_count_timeout(u.d, at + 2u, 10000);
  const int refused = atomic_load(&u.d->fault_count) != 0;
  up_done(&u);                                                    // exec's thread is gone after it
  g_mock_jobs_hook = NULL;
  if (!two || !atomic_load(&g_look.seen) || refused != refuse) { printf("FAIL %s: the case did not come about (two tickets %d, B seen %d, refused %d)\n", name, two, atomic_load(&g_look.seen), refused); return 1; }
  int bad = 0;
  if (g_look.running != g_look.at) { printf("FAIL %s: B (arrival %llu) is being encoded, the running one is said to be %llu\n", name, (unsigned long long)g_look.at, (unsigned long long)g_look.running); bad = 1; }
  if (g_look.executed >= g_look.at) { printf("FAIL %s: everything up to %llu is said to be done, B is %llu\n", name, (unsigned long long)g_look.executed, (unsigned long long)g_look.at); bad = 1; }
  if (g_look.ready) { printf("FAIL %s: pages may go although B still has to read them\n", name); bad = 1; }
  return bad;
}
static int neg(const char *dir, const char *compile) {
  static const char from[] = "flush_batch(e, b, up_carry ? up_carry->arrival : up_other ? up_other->arrival : 0, conv_post_cap", to[] = "flush_batch(e, b, 0, conv_post_cap";
  char *src = slurp("src/exec/exec.c"), *at = src ? strstr(src, from) : NULL, file[512], cmd[8192];
  if (!at || strstr(at + 1, from)) { printf("NOT PLANTED: the text must be there once\n"); free(src); return 1; }
  snprintf(file, sizeof file, "%s/exec_carried_mut", dir);
  snprintf(cmd, sizeof cmd, "%s.c", file);
  FILE *f = fopen(cmd, "wb"); assert(f);
  fwrite(src, 1, (size_t)(at - src), f); fputs(to, f); fputs(at + strlen(from), f); fclose(f); free(src);
  snprintf(cmd, sizeof cmd, "%s %s.c -o %s >%s.log 2>&1", compile, file, file, file);
  if (system(cmd)) { printf("DID NOT BUILD, see %s.log\n", file); return 1; }
  snprintf(cmd, sizeof cmd, "%s >%s.log 2>&1", file, file);
  const int st = system(cmd);
  snprintf(cmd, sizeof cmd, "%s.log", file);
  char *said = slurp(cmd);
  const int caught = WIFEXITED(st) && WEXITSTATUS(st) == 1 && said && strstr(said, "FAIL the first upload is refused: B (arrival") && !strstr(said, "FAIL both uploads are good");
  free(said);
  printf("test_exec_carried --neg: %s\n", caught ? "the old commit was seen" : "FAILED, the old commit was MISSED");
  return !caught;
}
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc == 4 && !strcmp(argv[1], "--neg")) return neg(argv[2], argv[3]);
  const EnvPin p[] = {env_pin("XNATIVE_UPLOAD_BATCH", "1"), env_pin("XNATIVE_UP_HW2", "0"), env_pin("XNATIVE_UP_VIS_SCOPE", "0")};
  int bad = run(0);
  bad |= run(1);
  for (uint32_t k = 0; k < sizeof p / sizeof *p; k++) env_unpin(p[k]);
  printf("test_exec_carried: %s\n", bad ? "FAILED" : "ok");
  return bad;
}
