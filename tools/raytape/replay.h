// Shared by the two replays and their processor-only tests. Nothing here opens Metal.
#pragma once
#include <algorithm>
#include <atomic>
#include <bitset>
#include <cstdint>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <sys/sysctl.h>
#endif

namespace job {
using std::string;
namespace fs = std::filesystem;

constexpr size_t pageBytes = 65536, groupBytes = 256ull<<20, pieceTiles = groupBytes/pageBytes;
struct Tile { size_t piece, offset; };  // Both mapping offsets and lengths count tiles.
constexpr Tile locateTile(size_t tile) { return {tile/pieceTiles,tile%pieceTiles}; }

// A later touch can fill any gap left by an earlier load.
struct Mapped {
  static constexpr size_t maxOps = 256, maxTiles = 4096;
  std::bitset<(3ull<<30)/pageBytes> tiles;
  struct Run { size_t start, count; };
  void add(size_t start, size_t count) {
    for (size_t i=0; i<count; ++i) tiles.set(start+i);
  }
  template<class Send> void batches(Send send) const {
    Run runs[maxOps];
    size_t n = 0, used = 0;
    for (size_t i=0; i<tiles.size();) {
      if (!tiles[i]) { ++i; continue; }
      size_t start = i;
      while (i<tiles.size() && tiles[i] && i-start < maxTiles-used) ++i;
      runs[n++] = {start,i-start};
      used += i-start;
      if (n == maxOps || used == maxTiles) { send(runs,n); n = used = 0; }
    }
    if (n) send(runs,n);
  }
};

// Remove a group from the end. An oversized allocation gets a group of its own.
template<class Size> size_t groupStart(size_t end, Size bytes) {
  size_t start = end, left = groupBytes;
  while (start && end-start < 512) {
    size_t n = bytes(start-1);
    if (n > left) return start == end ? start-1 : start;
    --start;
    left -= n;
  }
  return start;
}

static double now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static double wall() {
  return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}
static std::atomic<int> caught;
static_assert(std::atomic<int>::is_always_lock_free);
static void request(int sig) { caught.store(sig,std::memory_order_relaxed); }
inline void signals() {
  signal(SIGPIPE,SIG_IGN);   // a reader that left must not cut the replay off
  struct sigaction action = {};
  sigemptyset(&action.sa_mask); action.sa_handler = request; action.sa_flags = SA_RESTART;
  for (int s : {SIGTERM,SIGINT,SIGHUP,SIGXCPU})
    if (sigaction(s,&action,nullptr)) throw std::runtime_error("cannot install stop handler");
}
struct Stopped {};
struct Control {
  double start = now(), deadline = start+1200;
  int parent = -1;
  string file;
  std::atomic<double> next{0}, loadUntil{0};
  std::atomic<const char *> reason{nullptr};

  void options(int &argc, char **argv) {
    if (const char *p = getenv("XN_JOB_STOP")) file = p;
    int keep = std::min(3,argc);
    for (int i=keep; i<argc; ++i) {
      if (!strcmp(argv[i],"-limit")) {
        if (++i == argc) throw std::runtime_error("-limit needs minutes");
        char *end; double n = strtod(argv[i],&end);
        if (*end || !(n>0) || !std::isfinite(n*60)) throw std::runtime_error("invalid -limit minutes");
        deadline = start+n*60;
      } else if (!strcmp(argv[i],"--parent-fd")) {
        if (++i == argc) throw std::runtime_error("missing parent pipe");
        char *end; long fd = strtol(argv[i],&end,10);
        if (*end || fd<0 || fd>INT_MAX || fcntl((int)fd,F_GETFD)<0) throw std::runtime_error("invalid parent pipe");
        parent = (int)fd;
      } else argv[keep++] = argv[i];
    }
    argc = keep; argv[keep] = nullptr;
  }
  const char *stop(const char *why) {
    const char *empty = nullptr;
    reason.compare_exchange_strong(empty,why);
    return reason.load();
  }
  const char *pollStop(double t = now()) {
    if (auto r = reason.load()) return r;
    switch (caught.load(std::memory_order_relaxed)) {
      case SIGTERM: return stop("SIGTERM");
      case SIGINT: return stop("SIGINT");
      case SIGHUP: return stop("SIGHUP");
      case SIGXCPU: return stop("SIGXCPU");
    }
    if (t >= deadline) return stop("time limit");
    // Loading was three times slower than usual before both hangs of the display, so a slow load gives up.
    if (double until = loadUntil.load(); until > 0 && t >= until) return stop("loading took too long (XN_REPLAY_LOAD_SECONDS)");
    if (parent >= 0) {
      pollfd p{parent,POLLIN,0};
      if (poll(&p,1,0)>0) return stop("parent stopped");
    }
    // One stat per tenth of a second across all compilation and loading threads.
    double due = next.load();
    if (!file.empty() && t>=due && next.compare_exchange_strong(due,t+.1)) {
      struct stat st;
      if (!stat(file.c_str(),&st)) return stop("XN_JOB_STOP");
      if (errno != ENOENT && errno != EINTR) return stop("cannot check XN_JOB_STOP");
    }
    return reason.load();
  }
  void check() { if (pollStop()) throw Stopped{}; }
};
inline Control control;
inline void check() { control.check(); }
inline double seconds(const char *name, double fallback, bool allowNegative = false) {
  const char *s = getenv(name); if (!s || !*s) return fallback;
  char *end; double n = strtod(s,&end);
  if (end==s || *end || (!allowNegative && n<0) || !std::isfinite(n)) throw std::runtime_error(string("invalid ")+name);
  return n;
}
inline fs::path lockPath(const char *program, const char *tape) {
  if (const char *p = getenv("XN_REPLAY_LOCK"); p && *p) return p;
#ifdef __APPLE__
  char exe[PATH_MAX]; uint32_t size = sizeof exe;
  if (!_NSGetExecutablePath(exe,&size)) program = exe;
#endif
  for (auto start : {program,tape}) {
    auto p = fs::weakly_canonical(fs::absolute(start));
    for (; p != p.root_path(); p = p.parent_path()) {
      // The queue's own folder. Work trees lie below it, so replays built in any of them meet at one lock.
      if (fs::is_directory(p/"runs/lock")) return p/"runs/lock/replay";
    }
  }
  throw std::runtime_error("cannot find repository for runs/lock/replay, set XN_REPLAY_LOCK");
}

// When this machine started. 0: not known.
inline double booted() {
  if (const char *p = getenv("XN_REPLAY_BOOT")) return atof(p);   // for the test
#ifdef __APPLE__
  timeval t; size_t n = sizeof t;
  if (!sysctlbyname("kern.boottime",&t,&n,nullptr,0)) return t.tv_sec;
#endif
  return 0;
}

// The queue starts no replay without this word in it: the replay gives its memory back in steps (raytape.mm, releaseReplay).
__attribute__((used)) static const char gentleEnd[] = "XN_REPLAY_GENTLE_END_1";

// Kernel memory of the graphics driver in GB, -1: not known. It stood at 7.4 GB before the hang of 31 December 2026, at 0.2 GB after the restart.
inline double kernelGB() {
  if (const char *test = getenv("XN_REPLAY_KERNEL_NOW")) {
    char *end; double n = strtod(test,&end);
    return end!=test && !*end && std::isfinite(n) && n>=0 ? n : -1;
  }
  double kb = -1; char line[512];
  if (FILE *p = popen("/usr/bin/zprint 2>/dev/null","r")) {
    while (fgets(line,sizeof line,p)) if (strstr(line,"IOGPUFamily.API")) {
      const char *last = nullptr;
      for (const char *c=line; *c; ++c) if ((*c==' ' || *c=='\t') && c[1]>='0' && c[1]<='9') last = c+1;
      if (last) kb = strtod(last,nullptr);
    }
    if (pclose(p)) return -1;
  }
  return kb<0 || !std::isfinite(kb) ? -1 : kb/1048576;
}

// Only a process that actually opens Metal owns the lock. A cut supervisor
// waits outside it. Workers, verification and ordinary replays all use it.
struct Lock {
  int fd = -1;
  bool owner = false, warned = false;
  double lastRecord = -1, lastCall = -1;
  Lock() = default;
  Lock(const Lock &) = delete;
  ~Lock() { if (fd>=0) close(fd); }
  bool record(const char *mark) {
    char line[128];
    int n = snprintf(line,sizeof line,"%d %.6f %s\n",getpid(),wall(),mark);
    // Never leave an empty file between the running and clean records.
    if (n<0 || (size_t)n>=sizeof line || pwrite(fd,line,n,0)!=n || ftruncate(fd,n)) return false;
#ifdef F_FULLFSYNC
    if (fcntl(fd,F_FULLFSYNC)<0 && fsync(fd)) return false;
#endif
    return true;
  }
  void step(const char *mark) {
    if (owner && !record(mark) && !warned) {
      fprintf(stderr,"cannot write replay lock at %s\n",mark);
      warned = true;
    }
  }
  // Limit disk flushes in tight loops. Always mark the call after a slow one.
  void loop(const char *mark, size_t index) {
    double t = now();
    if (t-lastRecord >= .25 || t-lastCall > .1) {
      char name[64]; snprintf(name,sizeof name,"%s-%zu",mark,index);
      step(name); lastRecord = t = now();
    }
    lastCall = t;
  }
  void acquire(const fs::path &path) {
    check();
    if (path.has_parent_path()) fs::create_directories(path.parent_path());
    fd = open(path.c_str(),O_RDWR|O_CREAT|O_CLOEXEC|O_NOFOLLOW,0644);
    if (fd<0) throw std::runtime_error("cannot open "+path.string()+": "+strerror(errno));
    double until = now()+seconds("XN_REPLAY_WAIT_SECONDS",600);
    bool told = false;
    auto pause = [&](bool busy) {
      if (!told) { fprintf(stderr,"waiting for the previous replay to finish and cool down\n"); told = true; }
      check();
      if (busy && now()>=until) throw std::runtime_error("timed out waiting for replay lock");
      usleep(20000);
      check();
    };
    while (flock(fd,LOCK_EX|LOCK_NB)) {
      if (errno != EWOULDBLOCK && errno != EINTR) throw std::runtime_error("cannot lock "+path.string());
      pause(true);
    }
    char buf[128] = {}, mark[32] = {};
    ssize_t len = pread(fd,buf,sizeof buf-1,0);
    if (len<0) throw std::runtime_error("cannot read replay lock");
    int pid = 0; double stamp = 0;
    int fields = sscanf(buf,"%d %lf %31s",&pid,&stamp,mark);
    if (fields==3 && strcmp(mark,"clean") && strcmp(mark,"timeout") && stamp>0 && stamp<booted() && !getenv("XN_REPLAY_AFTER_HANG"))
      throw std::runtime_error(string("the machine was restarted while a replay was at \"")+mark+
                               "\". Find out why before the next one, then set XN_REPLAY_AFTER_HANG=1");
    if (len || told) {
      // File descriptors can close before the old process has actually gone.
      while (pid>0 && pid!=getpid() && (!kill(pid,0) || errno!=ESRCH)) pause(true);
      bool clean = fields==3 && !strcmp(mark,"clean");
      double delay = clean ? seconds("XN_REPLAY_CLEAN_SECONDS",5) : seconds("XN_REPLAY_DIRTY_SECONDS",30);
      if (clean && !told && std::isfinite(stamp) && stamp>0)
        delay -= std::max(0.,wall()-stamp);
      double ready = now()+delay;
      while (now()<ready) pause(false);
    }
    check();
    // This also covers replays started by hand.
    const double gb = kernelGB(), most = seconds("XN_REPLAY_KERNEL_GB",1.5,true);
    fprintf(stderr,"graphics driver's kernel memory: %.2f GB\n",gb);
    if (most>=0 && gb<0) throw std::runtime_error("unknown graphics driver kernel memory (XN_REPLAY_KERNEL_GB)");
    if (most>=0 && gb>most) throw std::runtime_error("the graphics driver holds too much kernel memory for a replay (XN_REPLAY_KERNEL_GB)");
    if (!record("running")) throw std::runtime_error("cannot write replay lock");
    owner = true;
  }
  void finish(bool timeout = false) {
    if (!owner) return;
    // A completed timeout still needs the longer pause before another replay.
    if (!record(timeout ? "timeout clean" : "clean")) fprintf(stderr,"cannot mark replay lock clean\n");
    close(fd); fd = -1; owner = false;
  }
};

// The supervisor never owns Metal or the flock while waiting for a worker.
// Closing the only writer requests a stop even if the supervisor goes away.
inline int child(std::vector<string> args, char **env, const string &lock) {
  check();
  int ends[2];
  if (pipe(ends)) throw std::runtime_error("cannot create cut stop pipe");
  struct Pipe {
    int read, write;
    void stop() { if (write>=0) { close(write); write = -1; } }
    ~Pipe() { stop(); if (read>=0) close(read); }
  } pipeEnds{ends[0],ends[1]};
  if (fcntl(ends[1],F_SETFD,FD_CLOEXEC)<0) throw std::runtime_error("cannot protect cut stop pipe");
  char minutes[48];
  snprintf(minutes,sizeof minutes,"%.17g",(control.deadline-now())/60);
  args.insert(args.end(),{"--parent-fd",std::to_string(ends[0]),"-limit",minutes});
  std::vector<char *> av, vars;
  for (auto &s : args) av.push_back(s.data());
  av.push_back(nullptr);
  string override = "XN_REPLAY_LOCK="+lock;
  for (; *env; ++env) if (strncmp(*env,"XN_REPLAY_LOCK=",15)) vars.push_back(*env);
  vars.push_back(override.data()); vars.push_back(nullptr);
  check();
  pid_t pid;
  int error = posix_spawnp(&pid,av[0],nullptr,nullptr,av.data(),vars.data());
  if (error) throw std::runtime_error(string("cannot start cut worker: ")+strerror(error));
  close(pipeEnds.read); pipeEnds.read = -1;
  int status;
  for (;;) {
    if (control.pollStop()) pipeEnds.stop();
    pid_t r = waitpid(pid,&status,WNOHANG);
    if (r==pid) break;
    if (r<0 && errno!=EINTR) throw std::runtime_error("cannot wait for cut worker");
    usleep(20000);
  }
  check();
  if (!WIFEXITED(status)) throw std::runtime_error("cut worker died of signal "+std::to_string(WTERMSIG(status)));
  return WEXITSTATUS(status);
}
struct Retries {
  int timeouts = 0, errors = 0;
  bool again(int status) {
    if (status == 75) return ++timeouts <= 3;
    if (status == 76) return ++errors <= 1;
    return false;
  }
};
} // namespace job
