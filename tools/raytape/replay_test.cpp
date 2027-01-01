// Run in a scratch directory. This test never links Metal.
#include "replay.h"
#include <cassert>
#include <fstream>
#include <thread>

using namespace job;
static void expectStop(Control &c, const char *why) {
  try { c.check(); assert(false); }
  catch (const Stopped &) { assert(!strcmp(c.pollStop(),why)); }
}

static void memoryTests() {
  static_assert(pieceTiles == 4096);
  for (size_t t : {0,1,4095,4096,4097,8191,8192,163839}) {
    auto p = locateTile(t);
    assert(p.offset < 4096 && p.piece*4096+p.offset == t);
  }

  Mapped m;
  using Run = Mapped::Run;
  m.batches([](const Run *,size_t) { assert(false); });
  m.add(11,3); m.add(9,3); m.add(14,4093); m.add(0,2); m.add(49151,1);
  int calls = 0;
  m.batches([&](const Run *r,size_t n) {
    assert(n == 2);
    if (!calls++) {
      assert(r[0].start == 0 && r[0].count == 2);
      assert(r[1].start == 9 && r[1].count == 4094);
    } else {
      assert(r[0].start == 4103 && r[0].count == 4);
      assert(r[1].start == 49151 && r[1].count == 1);
    }
  });
  assert(calls == 2);
  for (int stride : {1,2,17}) {
    Mapped window;
    for (size_t i=0; i<49152; i+=stride) window.add(i,1);
    size_t next = 0;
    window.batches([&](const Run *r,size_t n) {
      assert(n && n<=256);
      size_t total = 0;
      for (size_t i=0; i<n; ++i) {
        assert(r[i].start == next && r[i].count);
        if (stride>1) assert(r[i].count==1);
        next += stride*r[i].count;
        total += r[i].count;
      }
      assert(total<=4096 && (next>=49152 || total==4096 || n==256));
    });
    assert(next>=49152 && next-49152<(size_t)stride);
  }

  size_t sizes[] = {1,groupBytes+1,1,groupBytes-1,2};
  auto size = [&](size_t i) { return sizes[i]; };
  assert(groupStart(5,size)==4 && groupStart(4,size)==2);
  assert(groupStart(3,size)==2 && groupStart(2,size)==1);
  assert(groupStart(1,size)==0 && groupStart(0,size)==0);
  assert(groupStart(513,[](size_t){ return size_t(0); })==1);
}

int main(int argc, char **argv, char **env) {
  signals();
  if (argc>1) {
    control.options(argc,argv);
    assert(argc==3 && control.parent>=0);
    assert(lockPath(argv[0],argv[1]) == argv[1]);
    while (!control.pollStop()) usleep(1000);
    assert(!strcmp(control.pollStop(),"parent stopped"));
    usleep(30000);
    std::ofstream(argv[2]) << "drained";
    return 3;
  }
  memoryTests();
  char dir[] = ".replay-test-XXXXXX";
  assert(mkdtemp(dir));
  string lock = string(dir)+"/lock", stopFile = string(dir)+"/stop";
  for (int s : {SIGTERM,SIGINT,SIGHUP,SIGXCPU}) {
    Control c;
    assert(!raise(s)); assert(caught==s);
    expectStop(c,s==SIGINT ? "SIGINT" : s==SIGTERM ? "SIGTERM" : s==SIGHUP ? "SIGHUP" : "SIGXCPU");
    caught = 0;
  }
  {
    Control c;
    setenv("XN_JOB_STOP",stopFile.c_str(),1);
    int n = 1; char *v[] = {argv[0],nullptr}; c.options(n,v);
    assert(!c.pollStop(c.start)); std::ofstream(stopFile) << "stop";
    assert(!c.pollStop(c.start+.099)); // The file check is shared and rate limited.
    assert(c.pollStop(c.start+.101)); expectStop(c,"XN_JOB_STOP");
    unlink(stopFile.c_str()); unsetenv("XN_JOB_STOP");
  }
  {
    Control c; assert(c.deadline==c.start+1200);
    int n = 6; char flag[]="-limit", value[]="0.0002";
    char *v[] = {argv[0],argv[0],argv[0],flag,value,argv[0],nullptr};
    c.options(n,v); assert(n==4 && v[3]==argv[0] && !v[4]);
    usleep(20000); expectStop(c,"time limit");
  }

  setenv("XN_REPLAY_KERNEL_NOW","0.2",1);
  unsetenv("XN_REPLAY_KERNEL_GB");
  setenv("XN_REPLAY_CLEAN_SECONDS",".05",1);
  setenv("XN_REPLAY_DIRTY_SECONDS",".10",1);
  setenv("XN_REPLAY_WAIT_SECONDS","1",1);
  setenv("XN_REPLAY_LOCK",lock.c_str(),1);
  assert(lockPath(argv[0],"tape")==lock);
  // While holding the flock, test the bounded wait in another process.
  {
    Lock a; a.acquire(lock);
    a.loop("window",1);
    auto mark = [&] { int pid; double stamp; string s; std::ifstream(lock)>>pid>>stamp>>s; return s; };
    assert(mark()=="window-1");
    a.lastCall = now()-.11;
    a.loop("batch",2);
    assert(mark()=="batch-2");
    a.lastRecord = now()-.26;
    a.loop("pool",3);
    assert(mark()=="pool-3");
    pid_t waiter = fork(); assert(waiter>=0);
    if (!waiter) {
      setenv("XN_REPLAY_WAIT_SECONDS",".04",1);
      try { Lock b; b.acquire(lock); return 1; }
      catch (const std::runtime_error &e) { return !strstr(e.what(),"timed out"); }
    }
    int status; assert(waitpid(waiter,&status,0)==waiter && status==0);
    a.finish();
  }
  // The owner keeps running after writing clean and closing the descriptor.
  int p[2]; assert(!pipe(p));
  pid_t owner = fork(); assert(owner>=0);
  if (!owner) {
    close(p[0]);
    // Use a new file. The first test's owner remains alive for this test.
    Lock l; l.acquire(lock+"2"); l.finish();
    assert(write(p[1],"x",1)==1); usleep(80000);
    return 0;
  }
  close(p[1]); char byte; assert(read(p[0],&byte,1)==1); close(p[0]);
  std::thread reaper([&]{ int status; assert(waitpid(owner,&status,0)==owner && status==0); });
  double t = now();
  { Lock l; l.acquire(lock+"2"); assert(now()-t>=.115); l.finish(true); }
  reaper.join();
  t = now();
  { Lock l; l.acquire(lock+"2"); assert(now()-t>=.095); } // No clean marker.
  t = now();
  { Lock l; l.acquire(lock+"2"); assert(now()-t>=.095); t=now(); l.finish(); }
  { Lock l; l.acquire(lock+"2"); assert(now()-t>=.045); l.finish(); }
  // A hang: the lock names a step and the machine has started since. No replay begins until someone says so.
  { Lock l; l.acquire(lock+"2"); l.step("heap"); }
  setenv("XN_REPLAY_BOOT","99999999999",1);
  try { Lock l; l.acquire(lock+"2"); assert(false); } catch (const std::runtime_error &e) { assert(strstr(e.what(),"heap")); }
  setenv("XN_REPLAY_AFTER_HANG","1",1);
  { Lock l; l.acquire(lock+"2"); l.finish(); }
  unsetenv("XN_REPLAY_AFTER_HANG");
  { Lock l; l.acquire(lock+"2"); l.finish(); }   // a clean end before the restart is no hang
  unsetenv("XN_REPLAY_BOOT");
  setenv("XN_REPLAY_KERNEL_NOW","7.4",1);
  try { Lock l; l.acquire(lock+"2"); assert(false); } catch (const std::runtime_error &e) { assert(strstr(e.what(),"kernel memory")); }
  for (const char *value : {"-1","bad","nan"}) {
    setenv("XN_REPLAY_KERNEL_NOW",value,1);
    try { Lock l; l.acquire(lock+"2"); assert(false); } catch (const std::runtime_error &e) { assert(strstr(e.what(),"unknown")); }
  }
  setenv("XN_REPLAY_KERNEL_GB","-1",1);
  { Lock l; l.acquire(lock+"2"); l.finish(); }
  setenv("XN_REPLAY_KERNEL_NOW","7.4",1);
  { Lock l; l.acquire(lock+"2"); l.finish(); }
  unsetenv("XN_REPLAY_KERNEL_GB");
  unsetenv("XN_REPLAY_KERNEL_NOW");
  { Control c; c.loadUntil = now()-1; assert(c.pollStop() && strstr(c.pollStop(),"loading")); }

  Retries retry;
  assert(!retry.again(3) && !retry.again(4));
  assert(retry.again(76) && !retry.again(76));
  assert(retry.again(75) && retry.again(75) && retry.again(75) && !retry.again(75));
  std::thread cancel([]{ usleep(70000); raise(SIGTERM); });
  try { child({argv[0],lock,stopFile},env,lock); assert(false); }
  catch (const Stopped &) {}
  cancel.join();
  string result; assert(std::ifstream(stopFile)>>result && result=="drained");
  unlink(stopFile.c_str()); unlink(lock.c_str()); unlink((lock+"2").c_str());
  assert(!rmdir(dir));
  puts("stop, timeout, lock, cooldown, restart and parent tests passed");
}
