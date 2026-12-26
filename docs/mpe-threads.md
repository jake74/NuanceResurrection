# A thread for each processor: experiment

Core option `nuance_mpe_threads` (or `NUANCE_MPE_THREADS=1`), off by default,
read when a game is loaded. Run on the Mac, a Xiaomi Pad Mini and a Poco phone,
mostly with Tempest 3000.

The core runs the four MPEs in turn on one thread. `speed-plan.md` put
threads aside as weeks of work and a large risk. The WebAssembly test on an
iPhone (`wasm-spike.md`, on the `wasm-spike` branch) made it worth a try: one
iPhone thread is not enough, four are.

## Why it can work

Compiled blocks touch only their own MPE and shared RAM. Counted in the busy
scene (game frames 2200 to 2700), per second:

| | |
|---|---|
| DMA between an MPE's own memory and shared RAM | about 850,000: no lock, only memory barriers |
| Remote DMA (MPE3 into the others) | 3,000 to 5,600 |
| Comm bus messages | about 450 |
| BIOS calls | about 125,000, all from MPE3 |

## How it works (`src/mpe_threads.*`)

- Each MPE's thread takes its turns (`FetchDecodeExecute`) with no lock.
- Whatever touches another MPE or the emulator's own state (BIOS, PE and
  system calls, remote DMA, comm bus, interrupts, the video field, audio)
  runs as an `MpeExclusive`: the other three stand still between turns.
- Compiling has a lock of its own.
- The old emulation thread keeps the time: speed limit, timers, video, audio.
- **MPE3 is held to the others**, eight turns for eight of theirs. This is
  needed: with `NUANCE_MPE3_PACE=0` the game hangs at frame 481.

## Results (M4 Pro, 2026-12-25)

Scripted play for 60 s with the speed limit off (`NUANCE_MPE_HZ=0`), three
runs each:

| | Game frame reached | Million packets/s |
|---|---|---|
| Unmodified core | 3062, 3063, 3066 | 221 to 234 |
| This core, threads off | 3003, 3006, 3066 | 218 to 243 |
| Threads on | 6687, 6790, 6807 | 567 to 571 |

About **2.2 times** as far, 2.5 times the packets. At the normal speed limit
every MPE reaches the console's 54 million a second, where one thread left
MPE1 and MPE2 at 44 to 54. CPU use over 60 s went from 46 s to 59 s.

- No hang in four runs of 280 s at once (20 threads on 14 cores), nor in any
  shorter run at the default pacing.
- Frames 400, 900, 1300 and 1900 look the same as with one thread; audio is
  delivered at the full rate.
- Loading the game again during play works (three runs).

## Results (Xiaomi Pad Mini, 2026-12-25)

**At the NUON's own speed the threads change nothing you can see**: the busy
level draws 24 to 26 frames a second either way, because one thread already
runs the processors at nearly their real speed. The gain comes with faster
processors (`nuance_mpe_speed`, 100%, 150% or 200%), which one thread cannot
keep up with. No display, 30 frames a second cap, scripted play:

| | Frames/s in the busy level | CPU use |
|---|---|---|
| One thread, 100% | 25 to 27 | 0.9 cores |
| Threads, 100% | 24 to 26 | 2.2 cores |
| One thread, 200% | 27 to 29 (opening: 23 to 25) | 1.0 core |
| Threads, 150% | 29 to 30 | 2.2 cores |
| Threads, 200% | 29 to 30 | 2.4 cores |

- Eight minutes with threads at 150%: 27 to 30 throughout, no stall.
- In the app, 75 s of the game's own demo, once each: 28.5 to 30 with threads
  at 150%; 17 to 29, mostly around 20, with one thread at 100%.
- No limit at all: 4578 game frames in 60 s against 2347 (one run each).

## Less CPU use (2026-12-25)

A profile showed most turns were spent waiting: MPE0 took 95% of its turns in
a nine-turn loop that waits for work, and MPE3 stopped the others on every
turn while a disc callback was only counting down. Now:

- An MPE that comes back to an address with every register unchanged is
  waiting (`WaitWatch`), and its thread sleeps. Halted MPEs sleep too.
- Whatever is done to a sleeping MPE wakes it, and MPE3 is held to it again
  from that moment. Remote DMA names its target, so only that one wakes.
- Cache calls and callbacks that are not due no longer stop the others.
- **Naps only while frames are in time** (`MpeNoteFrame`). Waking is slow on
  Android: with naps always on, a scene with many small pieces of work fell
  from 24 to 18-22 frames a second.

On the Pad, 170 s with that scene, 24 frames a second cap, one run each:

| | CPU seconds | Cycles (relative) | Mean clock |
|---|---|---|---|
| Threads at 150%, before | 388 | 100 | 1.8 GHz |
| Threads at 150%, now | 298 | 61 | 1.4 GHz |
| One thread, 100% | 169 | 70 | 2.9 GHz |

CPU seconds mislead here: many cores at a low clock use less power than one at
the top. Power itself was not measured. On the Mac CPU time halved (68 s to
34-36 s a minute).

Long runs: Pad 8 min at 24 (23.1 to 24.0) and 5 min at 30 (27.8 to 30.0); Mac
four runs of 7 min and three of 5 min at once. No hang. Restart during play
and 12 s in the background work.

Switches: `NUANCE_MPE_NAP` (1000 us; 0 is off), `NUANCE_MPE3_NAP` (50),
`NUANCE_MPE_LIMIT_NAP` (100), `NUANCE_MPE_ROUNDS` (2).

## Merlin Racing's freeze (2026-12-25)

Merlin Racing froze in a race in roughly one run of five (105 s each). It looked
like the naps, as 14 runs without them were fine, but that was luck: the
fault is older than the threads.

MPE3, which runs the game, had crashed. The game's matrix functions
(0x8005DB70 to 0x8005E0xx) keep the caller's r12-r27 just below r31, the C
stack pointer, without moving it. That is safe on the console, whose BIOS
gives interrupt code a C stack of its own (`vmlabs_bios2.dis`, 8078c034). Here
two things used the game's r31, and wrote over those registers when they came
at that moment:

- the callback of a disc read (`TickMediaCallbacks`, `src/media.cpp`);
- the user's interrupt handlers, called by `bios.cof`. The handlers are now
  patched when the file is loaded (`PatchInterruptStacks`, `src/bios.cpp`).

Both now have stacks of their own in reserved BIOS memory (`src/Bios.h`). With
a test build that held the callback or interrupt back until the game was in
one of those functions, the old code froze in 4 of 4 runs (callback) and 6 of 7
that were hit (interrupt), the new in none of 10. Without that: none of 15 runs. Tempest
3000 drew the same number of frames before and after; Ballistic, Iron Soldier 3
and Space Invaders XL run as before.

Still open: with a frame rate limit Merlin Racing does not get past its first
screens, with or without threads. It asks for the field counter many times a
frame while it waits, and the limit in `VidSync` holds each call as if it were
a frame.

## A mid-range phone (Poco, Snapdragon SM6435, 2026-12-25)

One thread cannot run the processors at the NUON's speed there; the threads
can. No display, 210 s of scripted play, frames a second by 5 s windows:

| | Cap | Mean | Range |
|---|---|---|---|
| One thread, 100% | 30 | 16.0 | 9 to 24 |
| Threads, 100% | 30 | 25.5 | 19 to 30 |
| Threads, 150% | 30 | 29.5 | 24 to 30 |
| Threads, 50% | none | 16.1 | 8 to 28 |
| One thread, 50% | none | 15.5 | 8 to 25 |
| Threads, 60% | none | 18.4 | 10 to 30 |

The phone stayed at 30 C or below, on the charger. Played by hand in the app
with threads at 150% and a limit of 20: good.

## Slower than the console's clock (`nuance_mpe_speed` below 100%)

Two videos of real consoles show Tempest 3000 at 13 to 21 frames/s in play,
where the emulator at 100% with no limit does about 40 on the Mac: some of the
console's waiting is not modelled. Speeds of 50 to 60% come near that pace,
slowdowns included. Below 100% the frame rate limit is not used, because the
processors set the pace and a limit would cut the quick scenes the console
does draw (about 28 in the white tunnel).

50% is closest on average, but its busy scenes go lower (8 to 11) than a
console's (12.5); 60% holds 11 to 12 there. The Android app's "Console pace"
is 60%. For Tempest 3000 only: Merlin Racing becomes far too slow. Not yet
judged by hand; from memory of a console, threads at 100% with a limit of 24
felt closest. To be settled against a real NUON.

## Not done or not known

- Tempest 3000 has had nearly all the testing. Merlin Racing, Ballistic, Iron
  Soldier 3 and Space Invaders XL have had short runs only. Other games may
  depend on the order of turns.
- Order between threads differs from run to run, so a rare hang may not have
  shown. MPE3's sensitivity is the place to look.
- `NUANCE_PERF`'s time split and block counts are off with threads on.
- iPhone: not tried. Longer play by hand, heat and battery on the Pad: not
  measured. On a single-core Android emulator the threads starve the drawing.
- Whether faster processors upset anything in the game.
- Switches: `NUANCE_MPE3_PACE` (8), `NUANCE_MPE_LOOKS` (200, looks before a
  waiting thread sleeps).
