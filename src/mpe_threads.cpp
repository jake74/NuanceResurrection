#include "mpe_threads.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "mpe.h"
#include "comm.h"
#include "NuonEnvironment.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unistd.h>
#if defined(__APPLE__)
#include <pthread.h>
#elif defined(__linux__)
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#endif

extern NuonEnvironment nuonEnv;
extern int64_t mpePacketsPerSecond; // libretro.cpp
bool mpeThreads = false;
void MediaSkipTicks(uint32 mpeIndex, uint64 ticks); // media.cpp

namespace {

struct alignas(128) Slot
{
  std::atomic<uint32> running{0};  // inside a turn, or about to be
  std::atomic<uint32> parked{1};   // between turns, because of a pause
  alignas(128) std::atomic<uint64> packets{0}; // written by the MPE's own thread
  std::atomic<uint64> turns{0};
  std::atomic<bool> napping{false}; // asleep in a waiting loop; whoever may end the wait clears it and calls
  std::atomic<bool> held{false};    // and it is because it is halted or waits for a field (see Held)
  std::mutex napLock;
  std::condition_variable napCall;
  alignas(128) uint64 exclusives = 0, sleeps = 0, spins = 0, naps = 0;
};
Slot slots[4];
alignas(128) std::atomic<bool> bStop{false};   // an exclusive wants the others still
alignas(128) std::atomic<bool> bPause{true};
alignas(128) std::atomic<uint64> allowed{0};
alignas(128) std::atomic<bool> exclusiveLock{false};
alignas(128) std::atomic<bool> bNaps{true}; // see MpeNoteFrame
bool bStarted = false;
uint32 changed = 0;         // MPEs that the exclusive under way does something to
uint64 mostAhead = ~0ull;   // allowance an MPE can have saved up
int mpe3Pace = 8;           // turns MPE3 may take for each as many of the others'; 0: no limit

unsigned idleLooks = 200;     // before a waiting MPE's thread sleeps
unsigned longestNap = 1000;   // us, of MPE0 to MPE2 in a waiting loop; 0: no naps
unsigned roundsAwake = 2;     // round a waiting loop before the first nap: the next piece of work is often close
unsigned longestNap3 = 50;    // the same of MPE3, which waits for the others' plain writes to memory
unsigned limitNap = 100;      // us an MPE's thread sleeps when it is out of allowance

// Reads and writes that need no ordering. Everywhere else C++ makes them plain
// loads and stores. WebAssembly has only the strictest kind of atomic access,
// which costs tens of ns once another thread reads the same line - and a turn
// has ten: most of an MPE's time went on them. A plain access is what is meant.
#ifdef __EMSCRIPTEN__
template<class T> inline T Peek(const std::atomic<T> &a) { return *reinterpret_cast<const volatile T *>(&a); }
template<class T, class V> inline void Poke(std::atomic<T> &a, const V v) { *reinterpret_cast<volatile T *>(&a) = (T)v; }
#else
template<class T> inline T Peek(const std::atomic<T> &a) { return a.load(std::memory_order_relaxed); }
template<class T, class V> inline void Poke(std::atomic<T> &a, const V v) { a.store((T)v, std::memory_order_relaxed); }
#endif

thread_local int tMpe = -1; // which MPE's thread this is
thread_local int tDepth = 0;

inline void Relax()
{
#if defined(__aarch64__)
  __asm__ volatile("isb" ::: "memory"); // longer than yield, which does nothing on many cores
#endif
}

struct Spinner // spin, then give the core away
{
  unsigned n = 0;
  void Wait() { if(++n < 2000) Relax(); else usleep(20); }
};

void Leave(const int i) { slots[i].running.store(0, std::memory_order_release); }

void Enter(const int i)
{
  for(;;)
  {
    slots[i].running.store(1, std::memory_order_seq_cst);
    if(!bStop.load(std::memory_order_seq_cst)) return;
    slots[i].running.store(0, std::memory_order_release);
    Spinner s;
    while(bStop.load(std::memory_order_acquire)) s.Wait();
  }
}

inline bool Going(const int i) { return *(const volatile uint32 *)&nuonEnv.mpe[i].mpectl & MPECTRL_MPEGO; }
inline bool HasAllowance(const int i) { return Peek(slots[i].packets) < Peek(allowed); }

// Is an MPE going round a loop that waits for something? It is when it comes
// back to an address with every register as it was: whatever ends the loop has
// to come from outside. Tempest 3000's MPE0 to MPE2 wait so for their next
// piece of work and its MPE3 for them to finish it, for most of the time. A
// wrong guess (a loop that counts in memory) only makes the MPE slower.
struct WaitWatch
{
  uint32 regs[sizeof(MPE::reg_union) / 4], pc = ~0u, sp, next, skip;
  unsigned turns = 0, same = 0;
  void Take(const MPE &mpe)
  {
    memcpy(regs, mpe.reg_union, sizeof(regs));
    pc = mpe.pcexec; sp = mpe.sp; next = mpe.pcfetchnext; skip = mpe.ecuSkipCounter;
    turns = 0;
  }
  bool Waiting(const MPE &mpe) // after each turn
  {
    if(mpe.pcexec != pc) { if(++turns >= 64) { Take(mpe); same = 0; } return false; }
    if(skip == mpe.ecuSkipCounter && (!skip || next == mpe.pcfetchnext) && sp == mpe.sp && !memcmp(regs, mpe.reg_union, sizeof(regs)))
    {
      turns = 0;
      return ++same >= roundsAwake; // (an interrupt pending now is masked, or the loop would have been left; a new one wakes)
    }
    Take(mpe); same = 0;
    return false;
  }
};

void Nap(Slot &me, const unsigned us) // once 'napping' is set
{
  {
    std::unique_lock<std::mutex> lock(me.napLock);
    me.napCall.wait_for(lock, std::chrono::microseconds(us), [&] { return !me.napping.load(std::memory_order_seq_cst); });
  }
  me.napping.store(false, std::memory_order_seq_cst);
}

// Halted, or MPE3 held until a video field: only an exclusive ends that.
bool Held(const int i) { return !(*(const volatile uint32 *)&nuonEnv.mpe[i].mpectl & MPECTRL_MPEGO) || (i == 3 && *(const volatile uint32 *)&nuonEnv.MPE3wait_fieldCounter); }

// A held MPE need not wake until it is let go, another only if something was
// done to it.
void WakeNappers(const uint32 changes, const bool bAll = false)
{
  for(int i = 0; i < 4; i++)
  {
    Slot &s = slots[i];
    if((bAll || (s.held ? !Held(i) : (changes >> i) & 1)) && s.napping.load(std::memory_order_seq_cst) && s.napping.exchange(false, std::memory_order_seq_cst))
    {
      { std::lock_guard<std::mutex> lock(s.napLock); }
      s.napCall.notify_one();
    }
  }
}

// May this MPE take a turn? Asked without being 'running', so only a hint for
// whatever another thread can change; FetchDecodeExecute looks again.
struct Pacer
{
  uint64 seen[3] = {}; int left = 0;
  bool MayRun(const int i)
  {
    if(!Going(i)) return false;
    if(i != 3) return HasAllowance(i);
    if(*(const volatile uint32 *)&nuonEnv.MPE3wait_fieldCounter) return false;
    // As in RunEmulation: MPE3 sits out while another is out of allowance,
    // and takes no more turns than each of the others that is running.
    for(int j = 0; j < 3; j++) if(!HasAllowance(j)) return false;
    if(!mpe3Pace || left > 0) return true;
    for(int j = 0; j < 3; j++) if(Going(j) && !slots[j].napping.load(std::memory_order_seq_cst) && Peek(slots[j].turns) < seen[j] + mpe3Pace) return false;
    for(int j = 0; j < 3; j++) seen[j] = Peek(slots[j].turns);
    left = mpe3Pace;
    return true;
  }
};

// Would the comm bus controller get anywhere? (A look, not a decision.)
bool CommCanMove()
{
  for(int i = 0; i < 4; i++)
  {
    const uint32 c = *(const volatile uint32 *)&nuonEnv.mpe[i].commctl;
    if(!(c & COMM_XMIT_BUFFER_FULL_BIT)) continue;
    const uint32 target = c & COMM_TARGET_ID_BITS;
    if(target >= 4 || !(c & COMM_XMIT_RETRY_BIT) || !(*(const volatile uint32 *)&nuonEnv.mpe[target].commctl & (COMM_DISABLED_BITS | COMM_RECV_BUFFER_FULL_BIT))) return true;
  }
  return false;
}

void ThreadMain(const int i)
{
  MpeThreadPriority();
  tMpe = i;
  Slot &me = slots[i];
  MPE &mpe = nuonEnv.mpe[i];
  Pacer pacer;
  WaitWatch watch;
  for(;;)
  {
    if(bPause.load(std::memory_order_acquire))
    {
      me.parked.store(1, std::memory_order_release);
      // Most pauses are over at once; a long one is a game that is paused or over.
      for(unsigned n = 0; bPause.load(std::memory_order_acquire); n++) usleep(n < 200 ? 100 : 5000);
      me.parked.store(0, std::memory_order_seq_cst);
      if(bPause.load(std::memory_order_seq_cst)) continue;
      pacer = Pacer();
    }
    // Out of allowance, the wait is for the clock: sleep. Halted, or MPE3
    // waiting for the others' turns, it may be over at once: look for a while first.
    unsigned looks = 0;
    while(!pacer.MayRun(i) && !Peek(bPause))
    {
      me.spins++;
      if(HasAllowance(i) && looks++ < idleLooks) Relax();
      else if(longestNap && Held(i) && (Going(i) || Peek(bNaps)))
      {
        me.naps++;
        me.held.store(true, std::memory_order_seq_cst);
        me.napping.store(true, std::memory_order_seq_cst);
        // (Looked at again now that whoever ends it will call.)
        if(Held(i) && !bPause.load(std::memory_order_seq_cst)) Nap(me, longestNap);
        else me.napping.store(false, std::memory_order_seq_cst);
      }
      else { me.sleeps++; usleep(HasAllowance(i) ? 20 : limitNap); }
    }
    if(Peek(bPause)) continue;

    Enter(i);
    while(pacer.MayRun(i))
    {
      mpe.FetchDecodeExecute();
      uint64 run = Peek(me.packets) + mpe.cycleCounter;
      const uint64 limit = Peek(allowed);
      if(limit != ~0ull && run + mostAhead < limit) run = limit - mostAhead;
      Poke(me.packets, run);
      Poke(me.turns, Peek(me.turns) + 1);
      if(i == 3) pacer.left--;
      const bool bWaiting = watch.Waiting(mpe);
      if(*(const volatile uint32 *)&nuonEnv.pendingCommRequests && CommCanMove())
      {
        MpeExclusive exclusive;
        if(nuonEnv.pendingCommRequests) DoCommBusController();
      }
      if(Peek(bPause)) break;
      if(bWaiting && longestNap && Peek(bNaps))
      {
        // An MPE that naps is not waited for (Pacer), but from the moment that
        // something is done to it, it is again: MPE3 must not gain on it then.
        // It is still 'running' when it says that it naps, so nothing is missed.
        const unsigned longest = i == 3 ? longestNap3 : longestNap;
        const unsigned nap = watch.same < roundsAwake + 6 ? (longest < 50 ? longest : 50) : longest;
        me.naps++;
        me.held.store(false, std::memory_order_seq_cst);
        me.napping.store(true, std::memory_order_seq_cst);
        Leave(i);
        const auto start = std::chrono::steady_clock::now();
        Nap(me, nap);
        // About as many turns as it would have taken.
        MediaSkipTicks(i, 2 * std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
        Enter(i);
        if(Peek(bPause)) break;
      }
      if(Peek(bStop)) { Leave(i); Enter(i); }
    }
    Leave(i);
  }
}

} // namespace

void MpeThreadPriority()
{
#if defined(__APPLE__)
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(__linux__)
  // Without the first, a sleep of 20 us takes 70 or more. Android lets an app
  // raise its own threads this far (-10 is what it gives video); elsewhere it
  // may be refused, which does no harm.
  prctl(PR_SET_TIMERSLACK, 1000UL, 0, 0, 0);
  setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10);
#endif
}

// Being woken takes a while, on Android most of all, and in a scene whose work
// comes in many small pieces that adds up to a fifth of the frame rate. So the
// MPEs only nap while the game is in time for its fields. Once two frames in half
// a second are late they stay awake, for three seconds at first and for longer
// each time that they are late again soon after. With no frame rate limit the
// game always wants more speed, and they never nap.
void MpeNoteFrame(const bool bLate) // called in an exclusive
{
  using Clock = std::chrono::steady_clock;
  static Clock::time_point lastLate, awakeUntil;
  static int awakeFor = 3;
  const Clock::time_point now = Clock::now();
  if(bLate)
  {
    if(now - lastLate < std::chrono::milliseconds(500))
    {
      if(Peek(bNaps))
        awakeFor = now - awakeUntil < std::chrono::seconds(3) ? (awakeFor < 12 ? awakeFor * 2 : 12) : 3;
      awakeUntil = now + std::chrono::seconds(awakeFor);
      Poke(bNaps, false);
    }
    lastLate = now;
  }
  else if(!Peek(bNaps) && now >= awakeUntil)
    Poke(bNaps, true);
}

void MpeExclusiveBegin(const uint32 changes)
{
  if(tDepth++) { changed |= changes; return; }
  if(tMpe >= 0) { Leave(tMpe); slots[tMpe].exclusives++; }
  Spinner s;
  while(exclusiveLock.exchange(true, std::memory_order_acquire)) s.Wait();
  bStop.store(true, std::memory_order_seq_cst);
  changed = changes;
  for(int i = 0; i < 4; i++)
  {
    Spinner w;
    while(i != tMpe && slots[i].running.load(std::memory_order_seq_cst)) w.Wait();
  }
}

void MpeExclusiveEnd()
{
  if(--tDepth) return;
  WakeNappers(changed);
  bStop.store(false, std::memory_order_seq_cst);
  exclusiveLock.store(false, std::memory_order_release);
  if(tMpe >= 0) Enter(tMpe);
}

void MpeThreadsRun()
{
  if(!bStarted)
  {
    bStarted = true;
    if(const char * const v = getenv("NUANCE_MPE3_PACE")) mpe3Pace = atoi(v);
    if(const char * const v = getenv("NUANCE_MPE_LOOKS")) idleLooks = (unsigned)atoi(v);
    if(const char * const v = getenv("NUANCE_MPE_NAP")) longestNap = (unsigned)atoi(v);
    if(const char * const v = getenv("NUANCE_MPE_ROUNDS")) roundsAwake = (unsigned)atoi(v);
    if(const char * const v = getenv("NUANCE_MPE3_NAP")) longestNap3 = (unsigned)atoi(v);
    if(const char * const v = getenv("NUANCE_MPE_LIMIT_NAP")) limitNap = (unsigned)atoi(v);
    for(int i = 0; i < 4; i++) std::thread(ThreadMain, i).detach();
  }
  bPause.store(false, std::memory_order_seq_cst);
}

void MpeThreadsPause()
{
  bPause.store(true, std::memory_order_seq_cst);
  if(!bStarted) return;
  WakeNappers(0xF, true);
  for(int i = 0; i < 4; i++)
    while(!slots[i].parked.load(std::memory_order_seq_cst)) usleep(5);
}

void MpeThreadsAllow(const uint64 packets) { Poke(allowed, packets); }

void MpeThreadsNewGame()
{
  MpeThreadsPause();
  mostAhead = mpePacketsPerSecond ? (uint64)mpePacketsPerSecond / 250 : ~0ull;
  for(int i = 0; i < 4; i++) { slots[i].packets = 0; slots[i].turns = 0; }
  allowed = 0;
}

uint64 MpeThreadsPackets(const int mpe) { return Peek(slots[mpe].packets); }

void MpeThreadsReport(char * const text, const size_t size)
{
  snprintf(text, size, "exclusives MPE0 %llu MPE1 %llu MPE2 %llu MPE3 %llu; idle looks %llu %llu %llu %llu; sleeps %llu %llu %llu %llu; naps %llu %llu %llu %llu; %s",
    slots[0].exclusives, slots[1].exclusives, slots[2].exclusives, slots[3].exclusives,
    slots[0].spins, slots[1].spins, slots[2].spins, slots[3].spins, slots[0].sleeps, slots[1].sleeps, slots[2].sleeps, slots[3].sleeps, slots[0].naps, slots[1].naps, slots[2].naps, slots[3].naps, bNaps.load() ? "napping" : "awake");
  for(Slot &s : slots) s.exclusives = s.sleeps = s.spins = s.naps = 0;
}
