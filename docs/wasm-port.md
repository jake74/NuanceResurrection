# The core as WebAssembly, in a web view: stage 1 (Mac)

The whole core built as WebAssembly, with its JIT making WebAssembly instead
of machine code and one thread per MPE, running in a WKWebView in a small Mac
app. Stage 1 of an iPhone port: iOS lets an app make machine code only inside
a web view. Tried with Tempest 3000 only, on a Mac (M4 Pro), 2026-12-25.
It has run on an iPhone 15 Pro: see "Stage 2".

Short answer: it works on the Mac. In the web view the game holds its frame
rate cap with picture and sound, within half a percent of the native core's
frame count, using not quite twice the native core's processor time. Two
things nearly hid that and are worth knowing before stage 2 (see "What had to
be found"): atomic accesses, and the clock call. "Not known, not done" lists
what was not tested.

## How it is built

- `CMakeLists.txt`: under Emscripten (`NUANCE_WASM`) the libretro core is
  linked with a small host into `nuance_wasm.js` + `nuance_wasm.wasm`. The
  build defines `USE_A64_JIT` and `USE_WASM_JIT`.
- `src/nativecodecache_wasm.cpp` stands where `nativecodecache_a64.cpp` does in
  an Arm64 build. It answers to the same names (`A64_BeginBlock`, ...) and
  implements the `X86Emit_*` primitives by passing them to `WasmBlock`
  (`src/wasm_emit.*`, the translator of the earlier speed test; addresses are
  plain WebAssembly addresses). So the block compiler, chains, delay slots,
  counters and the differential test are the Arm64 ones, unchanged. 127 of the
  365 primitives are implemented, the ones the block compiler uses; the rest
  end the block as "unsupported" if ever reached.
- A block is one WebAssembly module with one function. It imports the core's
  memory and the core's function table (for the five C++ helpers blocks call).
  JavaScript compiles it synchronously (`NuanceWasmInstantiate`) and puts the
  function in a free slot of the table; the slot number is the block's entry
  point and C++ calls it as a function pointer. A cache flush empties the
  slots.
- Each thread has its own table, so a block can only be called on the thread
  that compiled it. Each MPE's cache has an owner thread; `WasmAdopt()` (top
  of `MPE::FetchDecodeExecute`) starts the cache afresh if the thread changes.
  With a thread per MPE it never does.
- `src/discimage.cpp`: under Emscripten a disc is read through JavaScript in
  pieces (`HostImage`): from the real file in node, by HTTP range requests in
  a page (path `/disc/...`). The 743 MB image is never loaded whole.
- `src/mpe_threads.cpp`: `Peek`/`Poke` for the counters that need no ordering.
  See "What had to be found" below; native builds compile to what they did.
- `tools/wasm/host.cpp`: the libretro frontend. `main` starts one thread that
  loads the game, makes the WebGL 2 context on the canvas (handed over as an
  OffscreenCanvas) and calls `retro_run` 60 times a second. Buttons, counters
  and a ring of sound are in a shared struct that the page reads. It
  also replaces the C library's clock call (finding 2) and reports the
  engine's clock and sleep timing at each start.
- `tools/wasm/web/`: the page. Canvas, keyboard, sound through a
  ScriptProcessor node, a status line, a report to the app once a second.
- `tools/wasm/mac/`: the test app. A window with a WKWebView and a web server
  on localhost that sends the headers threads need (`Cross-Origin-Opener-Policy:
  same-origin`, `Cross-Origin-Embedder-Policy: require-corp`) and serves the
  disc with range requests. It logs the page's reports, the memory and
  processor time of the WebKit processes every 5 s, and saves pictures of the
  web view.

With the port off nothing changes: every change to a shared file is inside
`USE_WASM_JIT`, `__EMSCRIPTEN__` or `NUANCE_WASM`.

## Build and run

Emscripten 7.0.5 is in `/Volumes/External/dev/emsdk` (not in any shell
profile). Everything built goes to `build/`, which git ignores.

```
source /Volumes/External/dev/emsdk/emsdk_env.sh
emcmake cmake -S . -B build/wasm -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/wasm                      # build/wasm/nuance_wasm.{js,wasm}
tools/wasm/mac/build.sh build/wasm-app        # build/wasm-app/NuanceWasm.app
```

Headless, in node (26):

```
NUANCE_ARM64_JIT=1 NUANCE_MPE_THREADS=1 NUANCE_PERF=1 NUANCE_LOG_FILE=/host$PWD/build/run.log \
  node build/wasm/nuance_wasm.js 60 "/path/Tempest 3000.iso" nuance_mpe_speed=150% nuance_max_fps=30
```

`<seconds> <game> [core option=value ...]`. The JIT is off unless
`NUANCE_ARM64_JIT=1`. The host's file system is at `/host`, so log and save
paths start with `/host`. The JIT's self-test runs at every start (a line in
the log), and the differential test (`NUANCE_A64_DIFFTEST=<trials>,<seed>`)
works as on Arm64.

The app:

```
build/wasm-app/NuanceWasm.app/Contents/MacOS/NuanceWasm --web tools/wasm/web --core build/wasm \
  --game "/path/Tempest 3000.iso" --seconds 60 --log $PWD/build/app.log --shots $PWD/build/app --shot-every 20 \
  --volume 0.02 --env NUANCE_ARM64_JIT=1 --env NUANCE_MPE_THREADS=1 --env NUANCE_PERF=1 \
  --option nuance_mpe_speed=150% --option nuance_max_fps=30
```

`--seconds 0` runs until the window is closed. Keys: arrows, Enter (START),
right Shift (SELECT), Z (A), X (B), A (L), S (R), C, V. `--keys
"60-63:Enter;250-253:KeyZ"` presses keys by game frame for runs nobody sits
at; `--env NUANCE_INPUT_SCRIPT=...` is the core's own script, as native.
`--scheme` serves the page from a custom scheme instead of localhost: it runs,
but at about half speed (see "Not known, not done").

The scripts used for the figures are in `build/m2`, `build/m3`, `build/m4`
(`run.sh`, `difftest.sh`, `app.sh`, `native.sh`, `measure.sh`, `report.py`),
with their logs.

## What had to be found

1. **WebAssembly's only atomic accesses are the strictest kind.** C++
   `memory_order_relaxed` loads and stores, plain instructions on Arm64, become
   full atomic ones. `mpe_threads.cpp` does about ten in every turn, on lines
   that MPE3's thread reads all the time. Measured: a counter step takes 1.8 ns
   alone and 13.5 ns (JavaScriptCore) or 28 ns (V8) while another thread reads
   it. In the web view MPE0 spent 87% of its time on them (sampled: 13% in
   `FetchDecodeExecute`) and reached 24M packets/s instead of about 110M; the
   game ran at a third of its speed while the log still said 81M, because the
   packet counter is pulled up to the limit when an MPE falls behind.
   `Peek`/`Poke` make them plain accesses in this build. Node gained too: MPE0
   from about 105M to 145M with no limit.
2. **The C library's clock call leaks in a web view.** `clock_gettime` asks
   JavaScript through a call with 64-bit values, which become BigInt objects.
   On threads that never return to their event loop (the MPEs', the
   emulation's) JavaScriptCore did not collect them: about 70 bytes a call, and
   naps and pacing read the clock tens of thousands of times a second. The web
   process grew by 200 to 330 MB a minute (2.2 GB after 5.5 minutes). The host
   now defines `__wasi_clock_time_get` itself and asks for plain numbers:
   growth gone. `NUANCE_WASM_LEAKTEST=<n>` in the host is what found it. Any
   other library call that passes 64-bit values to JavaScript at a high rate
   would do the same; none is known.
3. **A page nobody can see is slowed.** About ten seconds after WebKit decides
   the window is covered (the Mac's screen was locked for all of this work),
   timers and the whole web process are throttled: 10 pictures a second, sound
   with holes. The test app switches that off with private WebKit settings
   (`_setWindowOcclusionDetectionEnabled:`, and two preferences). That is a
   measuring aid for this Mac. An iPhone app in front should not need it, but
   that is not tested, and what happens when the app goes to the background
   has to be handled in stage 2.
4. The CRT scanline shader had a `while` loop, which WebGL refuses. It ran
   once at most and is now an `if`. In a page the host answers "disabled" for
   `nuance_scanlines` unless it is given, as the core's own default is on.
5. `glMapBufferRange` as the core calls it fails in WebGL; the core falls back
   to `glTexSubImage2D` by itself (one line in the log).
6. With a canvas, `main` cannot be moved off the page's thread by Emscripten
   (`PROXY_TO_PTHREAD`): the host starts its own thread and hands it the canvas.
7. The clock in a web view worker steps by 20 us, and a sleep of 20 us takes
   37 us (100: 145; 1000: 1225). Node: 0.2 us steps, the same sleeps. The
   core's pacing copes.

Tried and not needed: a counted loop in place of `isb` when spinning; making
the MPE thread's loop return now and then for JavaScriptCore's tiering.

## Results

All on one Mac (M4 Pro, 10 performance cores), Tempest 3000, the input script
that starts a level (`build/m4/native.sh` has it). The native core is the
Arm64 build of the same commit, run headless by `perf_host`. Its figures and
the web view's are from runs side by side, one pair at a time.

### Each milestone

1. **Interpreter, headless (node).** The game boots and plays. The log and the
   `t3k state` lines match the native interpreter's (same values at frames 60
   and 120, and so on); about 8M packets/s per MPE, as native in a 16 ms frame.
2. **JIT.** The self-test passes in node and in the web view. The differential
   test (JIT against interpreter, inside the WebAssembly core): seed 1 with
   20,000 trials and seeds 2 to 11 with 200,000 each, 0 mismatches of about
   177,000 compared per seed, and every report line for line the native Arm64
   core's for the same seed (rerun on the final build: seed 3, 20,000). In the
   game about 13,000 blocks compile in the first minute and 3 packets are "not
   native-compilable": the same 3 as native. No primitive was reported
   unsupported in any run. Not done: the byte-exact replay of recorded chains
   that the speed test did for the translator.
3. **Threads.** Four runs of 330 s in node at once (150%/30, 150%/24, 100%/30,
   100%/24): none hung, no stall over 20 ms, no sound lost, 9852, 7895, 8289
   and 7430 game frames (native: 9867, 7901, 8382, 7472). The 150% runs nap
   (thousands of naps a second), the 100% ones mostly stay awake. The same four
   ran once before the two fixes above, also without a hang. The four web view
   runs below are 330 s each as well.
4. **Web view.** Picture: looked at in the saved pictures of the web view
   (logos, title, level 1 with the web and the player, score going up, high
   score table). Keyboard: a level started and shots fired with key events
   only (`--keys`, score 50 then 250 in the pictures); they are synthetic
   `KeyboardEvent`s sent to the page's own listener, nobody pressed a key.
   Sound: 32,000 frames a second reach the audio callback with no silence and
   peaks up to 21,000 of 32,767; nobody listened to it, and the measured runs
   were at volume 0.

### Web view beside native, 330 s each, a thread per MPE

| Speed, cap | | Game frames | Frames/s by minute (mean) | Lowest 5 s | Stalls >20 ms | Processor (cores) |
|---|---|---|---|---|---|---|
| 150%, 30 | web view | 9828 | 29.5 29.9 29.7 29.9 29.8 29.9 | 26.1 | 0 | 1.40 + 0.09 |
| | native | 9867 | 29.8 29.9 29.9 29.9 29.9 29.9 | 28.9 | 0 | 0.81 |
| 150%, 24 | web view | 7877 | 23.7 23.9 23.8 23.9 23.9 23.9 | 21.9 | 0 | 1.14 + 0.09 |
| | native | 7901 | 23.9 23.9 23.9 23.9 23.9 24.0 | 23.8 | 0 | 0.66 |
| 100%, 30 | web view | 8346 | 27.4 27.4 23.2 23.3 25.0 25.4 | 18.0 | 0 | 1.43 + 0.09 |
| | native | 8382 | 27.9 27.3 23.3 23.4 24.9 25.9 | 19.8 | 0 | 0.86 |
| 100%, 24 | web view | 7440 | 22.8 23.6 21.7 22.1 23.1 21.6 | 17.7 | 0 | 1.23 + 0.09 |
| | native | 7472 | 23.2 23.6 21.7 22.1 23.2 21.4 | 19.8 | 0 | 0.74 |

- The lowest web view figure of each run is in the first seconds (start-up);
  after that the lows are the native ones (at 100% the game itself runs at 20
  to 24 frames/s in its busy stretches, on both).
- Processor: the web content process, plus the GPU process. About 1.8 times
  native.
- Packets/s per MPE read 81.0M (150%) and 54.0M (100%) on every MPE in both.
  That figure cannot show a shortfall: the counter is pulled up to the limit
  when an MPE falls behind (finding 1). The game's frame count is the measure.
- Sound, web view: the core delivered 31,996 to 31,997 frames/s (lowest 5 s:
  31,619); the page played 32,000/s, no second with silence, nothing lost.
  Native delivered the same.
- Picture: 60.0 drawn a second, lowest second 58.7.
- Memory, web content process (footprint), at 30 s, 1, 2, 3, 4, 5 min and the
  end: 436, 469, 504, 580, 599, 612, 615 MB at 150%/30, and much the same in
  the other three (610 to 612 MB at the end). It follows the number of blocks (about 11 KB a
  block beyond the 0.75 KB module; nothing is given back until a cache flush)
  and flattens as fewer new blocks come: +3 MB in the last half minute. The
  WebAssembly memory itself stays at 307 MB. GPU process: 160 MB, flat. Native:
  264 MB rising to 281 MB. Longer than 5.5 minutes was not run.
- The `t3k state` lines of the two are the same at the sampled frames except a
  few lane values around frames 4100 to 4400 (the threads make timing differ
  a little from run to run).

### With no speed limit (what is in hand)

40 s of the same script, game frames reached:

| | A thread per MPE | One thread |
|---|---|---|
| Native | 5034 | 2056 |
| node (V8) | 3436 (68%) | 1365 (66%) |
| Web view | 2499 (50%) | 889 (43%) |

In the web view with threads MPE0 runs 95M to 116M packets/s (native: about
200M to 225M). The game needs 54M at 100% and 81M at 150%.

A module takes 62 us to make in the web view (18 us in node), one block each:
13,800 modules in the first two minutes, about 0.9 s in all, with no stall over
20 ms in the measured runs. Blocks are not gathered into larger modules.

## Not known, not done

- **Written before any iPhone run** (now see "Stage 2"). Web view threads there
  are 65-75% of this Mac's in the earlier speed test, and a phone has two fast
  cores, not ten. See "Is stage 2 worth it".
- The Mac's screen was locked throughout. Pictures are the web view's own
  snapshots, not screen captures; no person pressed a key or heard the sound.
- The private WebKit switches that keep a covered page running are for this
  test app only. What an iPhone app needs when it goes to the background and
  comes back is open.
- Shared memory needs the two headers; the app serves the page from localhost
  with them. **Use localhost on the iPhone too.** On a custom scheme
  (`--scheme`) the name `SharedArrayBuffer` is missing, which `pre.js` makes up
  for, but the clock also goes in steps of 1 ms instead of 0.02 and a 20 us
  sleep takes 1 ms. The threads are paced by both: 1576 game frames in 90 s
  against 2667 from localhost, same build and settings.
- Runs longer than 5.5 minutes, other games, saves (the
  page keeps `/saves` in memory only), pausing, a second game in one session:
  not tried.
- Memory: about 11 KB of the web process per compiled block, kept until the
  cache is flushed. A long session that keeps compiling would need the cache
  flushed sooner, or blocks gathered into fewer modules; neither is done.
  How much a web content process may use on an iPhone is not known here.
- A flush from another thread and a change of the thread that runs an MPE
  (`WasmAdopt`) are written but hardly exercised: with a thread per MPE they do
  not happen in Tempest 3000.
- Sound goes through a ScriptProcessor node on the page's thread (deprecated,
  and it stutters if the page is busy). An AudioWorklet reading the same ring
  would be the proper way.
- The first seconds: the web view starts slower than native (lowest 5 s of
  each run above).
- One thread in the web view cannot hold 150% (about 100M packets/s over all
  four MPEs, where 81M each is asked): threads are needed, as expected.
- `emscripten_get_now()` in a web view steps by 20 us.
- 238 of the 365 `X86Emit_*` primitives are stubs that end the block as
  unsupported. The block compiler did not reach one in any run here.

## Is stage 2 (iPhone) worth it

On the numbers, a short test is: the port runs at native frame rates here with
room to spare at the game's caps, and its two real problems were found and are
gone. It is not certain to work. With no limit this Mac's web view gives MPE0
95M to 116M packets/s. The earlier speed test put an iPhone 15 Pro's web view
at 65-75% of the Mac's, which would be about 62M to 87M: enough for 100%
(54M), at or below what 150% (81M) asks. And three MPEs are busy at once on a
phone with two fast cores. So: likely playable at 100% with a 24 or 30 frames/s
cap, 150% doubtful. The cheapest next step is this same page in a WKWebView on
the phone with `NUANCE_MPE_HZ=0`, reading game frames and packets/s per MPE,
before any app work.

## Stage 2: first runs on an iPhone 15 Pro (iOS 27.3, 2026-12-25)

`tools/wasm/ios` is a test app around the same page; `ios/build.sh` makes it.
The disc image is copied to its Documents folder and is not in the app.
Scripted runs of 270 s, back to back, web view against the native Mac core:

| Setting | iPhone frames/s, mean | worst 15 s | Mac native, mean | worst 15 s |
|---|---|---|---|---|
| 100%, 24 | 22.2 | 17.7 | 22.8 | 20.5 |
| 100%, 30 | 25.0 | 20.0 | 25.8 | 20.1 |
| 150%, 30 | 27.0 | 21.5 | 29.9 | 29.6 |
| no limit | 29.0 | 21.8 | - | - |

- No gap in the sound while the game was in front, and no crash in front.
- With no limit MPE0 does 40M to 64M packets/s, median 55M: about what 100%
  asks (54M), well short of 150% (81M). With a limit the packets/s report
  cannot show a shortfall: an MPE that falls behind has its count moved on
  (`mostAhead` in mpe_threads.cpp), so it reads as the target either way.
- Heat went from 0 to 1 within minutes and to 2 (of 3) after about 25 minutes.
- **Leaving the app could end the page**: WebKit killed the web process,
  "Received invalid IPC message: RemoteGraphicsContextGL_CopyNativeImage".
  Now it pauses first: see "Pause and resume".
- iOS logs the web process for using over 50% of a core for 180 s; the action
  taken was "none".

## Pause and resume (iPhone, 2026-12-26)

When the app is about to leave the front, it asks the page to pause
(`nuancePause`). The host then stops the core at once (`nuance_pause_now`,
`src/libretro.cpp`: the threads parked, no disc read under way), finishes all
drawing and says so; only then does the app let iOS suspend it. That takes
under 40 ms, plus up to half a second for the sound. Coming back shows
"Paused" and goes on at a tap.

- A suspended app's server is dead when it wakes. It is closed on the way out
  and opened on the same port on the way back, tried again until the port is
  free. Disc reads that fail are tried again for ten seconds.
- If iOS ends the web process anyway, the page starts afresh with a line that
  says so. The game in progress is lost: there are no save states.

Tempest 3000, left for Settings and returned to by `devicectl`: with the pause
10 of 10 trips of 5 s to 2 minutes went on, with sound, at the same frame
rate. Without it 1 of 3 trips ended the page, 30 s after leaving. A web process
ended on purpose while away gives the fresh start. Switches of the test app:
`-go-on`, `-no-pause`, `-kill-away`.

Not tried: the screen locked, a phone call, heavier apps (iOS may want the
600 MB back), absences over two minutes, leaving while the game loads.

## Console pace (2026-12-25)

Tempest 3000 slows down in busy moments on a real NUON and its pace follows its
frame rate. Two videos of real consoles, timed by the "x" at the top right
(its colours repeat every 128 game frames exactly), give 13 to 21 frames/s in
play and about 28 in the white tunnel (99 frames before level 1). At 100% with
no limit the emulator does 38 to 44 and 61. With `NUANCE_MPE_HZ=27000000` and
no frame limit the native core on the Mac does 17 to 19 and 27, sound complete;
its busiest 15 s were at 10, lower than any 5 s seen on a console (12.5). It is
the test app's default. Why half: probably memory and DMA waits that are not
modelled; not shown. No other game was looked at.

The title screen is too slow at 27M (9 to 12 frames/s, about 15 on a console),
and Merlin Racing drops to about 4 pictures/s in a race, against about 20 at
100%: the setting is for Tempest 3000 only.

The Android app has since gained a "Console pace" of 60%, because half speed
fell too low in busy scenes on a phone, and `nuance_mpe_speed` takes values
below 100%. The pace is still to be settled against a real console, so an
iPhone app should keep speed and frame limit as two settings in one place.

## Merlin Racing (2026-12-25)

It runs in the web view. It used to freeze in a race now and then, native as
well; found and fixed the same day, and not a fault of the threads or their
naps. See "Merlin Racing's freeze" in `mpe-threads.md` of the core.
