// Experiment: each MPE on a thread of its own. NUANCE_MPE_THREADS=1.
// See docs/mpe-threads.md.
//
// An MPE's thread runs its compiled blocks, its interpreter and its DMA with
// no lock: they touch only that MPE and the shared RAM. Whatever touches
// another MPE or the emulator's own state (BIOS and PE calls, system calls,
// remote DMA, the comm bus, interrupts) is done as an MpeExclusive, while
// every other MPE stands still between two turns.
#ifndef MPE_THREADS_H
#define MPE_THREADS_H
#include "basetypes.h"

extern bool mpeThreads; // on; set before a game starts
void MpeThreadPriority(); // for the calling thread: short sleeps that are short, and a high priority

void MpeExclusiveBegin(uint32 changes); // 'changes': a bit for each MPE that may have something done to it
void MpeExclusiveEnd();
struct MpeExclusive // may be nested
{
  const bool bOn;
  explicit MpeExclusive(const bool bNeeded = true, const uint32 changes = 0xF) : bOn(mpeThreads && bNeeded) { if(bOn) MpeExclusiveBegin(changes); }
  ~MpeExclusive() { if(bOn) MpeExclusiveEnd(); }
  MpeExclusive(const MpeExclusive &) = delete;
};

// The MPEs that a transfer between these two addresses may change.
static inline uint32 MpeDmaChanges(const uint32 baseaddr, const uint32 intaddr)
{
  const auto at = [](const uint32 a) { return (a >> 28) == 2 ? 1u << ((a >> 23) & 0x1Fu) : 0u; };
  const uint32 changes = at(baseaddr) | at(intaddr);
  return changes ? changes : 0xF;
}

// The game has asked for the next field, in time for it or not.
void MpeNoteFrame(bool bLate);

// Shared RAM must be seen by the others in the order it was written, so that
// what a transfer brings is there before the flag that says so.
static inline void MpeMemoryBarrier() { if(mpeThreads) __atomic_thread_fence(__ATOMIC_SEQ_CST); }

// For the thread that keeps the time (RunEmulation).
void MpeThreadsRun();                       // lets the MPEs go, starting their threads if need be
void MpeThreadsPause();                     // returns once each stands still between two turns
void MpeThreadsAllow(const uint64 packets); // how many packets each may have run by now; ~0: no limit
void MpeThreadsNewGame();
uint64 MpeThreadsPackets(const int mpe);    // run since the game began
void MpeThreadsReport(char *text, const size_t size); // and starts the counts afresh
#endif
