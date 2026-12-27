// The frontend of the WebAssembly build (docs/wasm-port.md): what
// tools/perf_host.c is to the native core, linked into the same program.
// It loads a game and calls retro_run sixty times a second, from the event
// loop of a thread of its own (never the page's own thread, which may not
// block). In a page it also gives the core a WebGL context on
// the canvas, and shares a few words of memory with the page: the buttons
// held, and a ring of sound for the page to play.
//
//   nuance_wasm.js <seconds> <game> [key=value ...]
//
// 0 seconds: until stopped. The key=value pairs are core options. Environment
// variables (NUANCE_PERF and the rest) come from tools/wasm/pre.js.
#include "../../src/libretro.h"
#include <emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/threading.h>
#include <GLES3/gl3.h>
#include <pthread.h>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <deque>

extern "C" unsigned nuance_game_frame_count(void);
extern "C" void nuance_pause_now(void);

namespace {

constexpr uint32_t kRingFrames = 16384; // half a second at 32 kHz; a power of two

// What the page reads and writes directly. Offsets are fixed: page.js knows them.
struct Shared
{
  std::atomic<int32_t> buttons;      // 0: bit n set while the libretro joypad button n is held
  std::atomic<int32_t> state;        // 4: 0 loading, 1 running, 2 finished, -1 failed
  std::atomic<uint32_t> audioWrite;  // 8: frames put in the ring since the start
  std::atomic<uint32_t> audioRead;   // 12: frames the page has taken
  std::atomic<uint32_t> retroFrames; // 16: retro_run calls
  std::atomic<uint32_t> gameFrames;  // 20: frames the game has asked to show
  std::atomic<uint32_t> audioLost;   // 24: frames dropped because the ring was full
  uint32_t ringFrames;               // 28
  std::atomic<int32_t> pause;        // 32: set by the page to stop the game, cleared to go on
  std::atomic<int32_t> paused;       // 36: 1 once it stands still and nothing more is drawn
  std::atomic<int32_t> stickX;       // 40: the left stick, -32767 to 32767
  std::atomic<int32_t> stickY;       // 44
  std::atomic<int32_t> optionsWaiting; // 48: changes the core has yet to take (nuance_host_option)
  int32_t spare[3];
  int16_t ring[kRingFrames * 2];     // 64: stereo
};
Shared shared;

std::deque<std::string> options; // key=value; of one given twice the first counts
std::mutex changesLock;
std::deque<std::string> changes; // the page's, on their way into the above
char changeText[256];
const char *gamePath;
char optionValue[256];
double seconds, startMs, nextMs, pausedAt;
retro_hw_render_callback *hwRender;
bool bPage;

void LogLine(enum retro_log_level, const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
}

// Under node: the whole process, from whichever thread.
void Quit(const int code) { MAIN_THREAD_EM_ASM({ process.exit($0); }, code); }

// One change is taken each time the core asks, which is once a frame. So an
// "erase" of the high scores is seen before the "keep" that follows it.
bool TakeOptionChange()
{
  if(!shared.optionsWaiting.load()) return false;
  std::lock_guard<std::mutex> lock(changesLock);
  const std::string change = changes.front(), key = change.substr(0, change.find('=') + 1);
  changes.pop_front();
  for(auto it = options.begin(); it != options.end(); ) it = it->compare(0, key.size(), key) ? it + 1 : options.erase(it);
  options.push_back(change);
  shared.optionsWaiting.store((int32_t)changes.size());
  return true;
}

uintptr_t CurrentFramebuffer() { return 0; } // the canvas

bool Environment(unsigned cmd, void *data)
{
  switch(cmd)
  {
    case RETRO_ENVIRONMENT_GET_LOG_INTERFACE: ((retro_log_callback *)data)->log = LogLine; return true;
    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY: *(const char **)data = "/sys"; return true;
    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY: *(const char **)data = getenv("NUANCE_SAVE_DIR") ? getenv("NUANCE_SAVE_DIR") : "/saves"; return true;
    case RETRO_ENVIRONMENT_SET_HW_RENDER:
      // Accepted either way, as the headless native host does; only a page delivers a context.
      hwRender = (retro_hw_render_callback *)data;
      hwRender->get_current_framebuffer = CurrentFramebuffer;
      return true;
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
    case RETRO_ENVIRONMENT_SET_VARIABLES: case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME: return true;
    case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE: *(bool *)data = TakeOptionChange(); return true;
    case RETRO_ENVIRONMENT_GET_VARIABLE:
    {
      retro_variable * const var = (retro_variable *)data;
      for(const std::string &option : options)
      {
        const char * const text = option.c_str(), * const eq = strchr(text, '=');
        if(eq && var->key && strlen(var->key) == (size_t)(eq - text) && !strncmp(text, var->key, eq - text))
        {
          snprintf(optionValue, sizeof(optionValue), "%s", eq + 1);
          var->value = optionValue;
          return true;
        }
      }
      // Off unless asked for: the core's own default is on.
      if(bPage && var->key && !strcmp(var->key, "nuance_scanlines")) { var->value = "disabled"; return true; }
      var->value = nullptr;
      return false;
    }
    default: return false;
  }
}

void Video(const void *, unsigned, unsigned, size_t) {} // the picture is on the canvas when the frame's task ends
void AudioSample(int16_t, int16_t) {}

size_t AudioBatch(const int16_t *data, size_t frames)
{
  const uint32_t write = shared.audioWrite.load(std::memory_order_relaxed);
  // With nobody listening (no page) the ring is simply written round.
  const uint32_t room = bPage ? kRingFrames - (write - shared.audioRead.load(std::memory_order_acquire)) : (uint32_t)frames;
  const uint32_t take = frames < room ? (uint32_t)frames : room;
  for(uint32_t i = 0; i < take; i++)
  {
    const uint32_t at = (write + i) & (kRingFrames - 1);
    shared.ring[at * 2] = data[i * 2];
    shared.ring[at * 2 + 1] = data[i * 2 + 1];
  }
  shared.audioWrite.store(write + take, std::memory_order_release);
  if(take < frames) shared.audioLost.fetch_add((uint32_t)frames - take, std::memory_order_relaxed);
  return frames;
}

void InputPoll() {}

int16_t InputState(unsigned port, unsigned device, unsigned index, unsigned id)
{
  if(!port && device == RETRO_DEVICE_ANALOG && index == 0 && id < 2)
    return (int16_t)(id == 0 ? shared.stickX : shared.stickY).load(std::memory_order_relaxed);
  if(port || device != RETRO_DEVICE_JOYPAD || id > 15) return 0;
  return (shared.buttons.load(std::memory_order_relaxed) >> id) & 1;
}

void Frame()
{
  if(shared.pause.load())
  {
    if(!shared.paused.load())
    {
      const double from = emscripten_get_now();
      nuance_pause_now();
      if(bPage) glFinish(); // iOS ends a page that has drawing under way when it is suspended
      pausedAt = emscripten_get_now();
      fprintf(stderr, "wasm_host: paused at game frame %u, in %.1f ms\n", nuance_game_frame_count(), pausedAt - from);
      shared.paused.store(1);
    }
    emscripten_set_main_loop_timing(EM_TIMING_SETTIMEOUT, 50);
    return;
  }
  if(shared.paused.load())
  {
    shared.paused.store(0);
    const double now = emscripten_get_now();
    startMs += now - pausedAt; nextMs = now;
    fprintf(stderr, "wasm_host: going on after %.1f s\n", (now - pausedAt) / 1000.0);
  }
  retro_run();
  shared.retroFrames.fetch_add(1, std::memory_order_relaxed);
  shared.gameFrames.store(nuance_game_frame_count(), std::memory_order_relaxed);

  const double now = emscripten_get_now();
  if(seconds > 0 && now - startMs >= seconds * 1000.0)
  {
    fprintf(stderr, "wasm_host: %u frames in %.1f s\n", shared.retroFrames.load(), (now - startMs) / 1000.0);
    fprintf(stderr, "wasm_host: game frames %u\n", nuance_game_frame_count());
    fprintf(stderr, "wasm_host: audio frames %u, lost %u\n", shared.audioWrite.load(), shared.audioLost.load());
    fflush(stderr);
    shared.state.store(2);
    emscripten_cancel_main_loop();
    // As the native host: no unloading, the core's own shutdown wants a context.
    if(!bPage) Quit(0);
    return;
  }
  // Sixty a second by the clock; a late frame is not made up for.
  nextMs += 1000.0 / 60.0;
  if(nextMs < now) nextMs = now;
  emscripten_set_main_loop_timing(EM_TIMING_SETTIMEOUT, (int)(nextMs - now + 0.5));
}

} // namespace

namespace {

// The core's pacing leans on short sleeps and a fine clock; what this engine
// gives is worth a line in every log.
void ReportTiming()
{
  double step = 1e9;
  for(int i = 0; i < 2000; i++)
  {
    const double a = emscripten_get_now();
    double b;
    while((b = emscripten_get_now()) == a) {}
    if(b - a < step) step = b - a;
  }
  double took[3];
  const unsigned asked[3] = { 20, 100, 1000 };
  for(int k = 0; k < 3; k++)
  {
    const double a = emscripten_get_now();
    for(int i = 0; i < 50; i++) usleep(asked[k]);
    took[k] = (emscripten_get_now() - a) * 1000.0 / 50.0;
  }
  fprintf(stderr, "wasm_host: clock step %.1f us; a sleep of 20 us takes %.0f, of 100 us %.0f, of 1000 us %.0f\n", step * 1000.0, took[0], took[1], took[2]);

  // What a store to and a load from a shared counter cost, alone and while
  // another thread reads it: the MPEs' threads do both in every turn.
  struct alignas(128) Cell { std::atomic<uint64_t> a{0}; volatile uint64_t plain = 0; };
  static Cell cell;
  static std::atomic<bool> bReader{false}, bEnd{false};
  static volatile uint64_t sink;
  double cost[4];
  for(int pass = 0; pass < 2; pass++)
  {
    pthread_t reader;
    if(pass)
    {
      bEnd.store(false);
      pthread_create(&reader, nullptr, [](void *) -> void * { bReader.store(true); uint64_t n = 0; while(!bEnd.load(std::memory_order_relaxed)) n += cell.a.load(std::memory_order_relaxed) + cell.plain; sink = n; return nullptr; }, nullptr);
      while(!bReader.load()) usleep(100);
    }
    const int count = 4000000;
    double a0 = emscripten_get_now();
    for(int i = 0; i < count; i++) cell.a.store(cell.a.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    cost[pass * 2] = (emscripten_get_now() - a0) * 1e6 / count;
    a0 = emscripten_get_now();
    for(int i = 0; i < count; i++) cell.plain = cell.plain + 1;
    cost[pass * 2 + 1] = (emscripten_get_now() - a0) * 1e6 / count;
    if(pass) { bEnd.store(true); pthread_join(reader, nullptr); }
  }
  fprintf(stderr, "wasm_host: a counter step takes %.1f ns as an atomic and %.1f ns plain; read meanwhile by another thread, %.1f and %.1f\n", cost[0], cost[1], cost[2], cost[3]);
}

// The C library asks JavaScript for the time through a call that takes and
// gives 64-bit numbers, which JavaScript makes objects of. In a web view the
// threads that never go back to their event loop (the MPEs', the emulation's)
// never have those collected: with the tens of thousands of clock readings a
// second that naps and pacing make, the web process grew by 200 to 300 MB a
// minute. This takes the call's place and asks for plain numbers.
extern "C" uint16_t __wasi_clock_time_get(uint32_t clock, uint64_t, uint64_t *time)
{
  *time = (uint64_t)((clock == 0 ? emscripten_date_now() : emscripten_get_now()) * 1000000.0);
  return 0;
}

std::mutex testLock;
std::condition_variable testCall;

void *HostThread(void *)
{
  ReportTiming();
  // NUANCE_WASM_LEAKTEST=<n>: a thread that does one thing only, for ever, to
  // see what a web view's memory grows with (docs/wasm-port.md): 1 reads the
  // clock, 2 waits on a word of memory, 3 sleeps, 4 wakes nobody, 5 waits on a
  // condition variable, 6 the same and is called, 7 and 8 read the time of day.
  if(const char * const test = getenv("NUANCE_WASM_LEAKTEST"))
  {
    static int kind; kind = atoi(test);
    pthread_t thread;
    pthread_create(&thread, nullptr, [](void *) -> void * {
      static volatile uint32_t word = 0; static volatile double sink;
      unsigned long long n = 0; double last = emscripten_get_now();
      for(;;)
      {
        if(kind == 1) { for(int i = 0; i < 20; i++) sink = emscripten_get_now(); emscripten_futex_wait(&word, 0, 0); n += 20; }
        else if(kind == 2) { emscripten_futex_wait(&word, 0, 0.02); n++; }
        else if(kind == 7) { timespec ts; clock_gettime(CLOCK_REALTIME, &ts); sink = ts.tv_nsec; usleep(20); n++; }
        else if(kind == 8) { sink = emscripten_date_now(); usleep(20); n++; }
        else if(kind == 4) { emscripten_futex_wake(&word, 1); n++; }
        else if(kind == 5) { std::unique_lock<std::mutex> lock(testLock); testCall.wait_for(lock, std::chrono::microseconds(50)); n++; }
        else if(kind == 6)
        {
          // a second thread that calls this one, as an exclusive's end does a napping MPE
          static bool bCaller = false;
          if(!bCaller) { bCaller = true; std::thread([] { for(;;) { { std::lock_guard<std::mutex> lock(testLock); } testCall.notify_one(); usleep(20); } }).detach(); }
          std::unique_lock<std::mutex> lock(testLock); testCall.wait_for(lock, std::chrono::microseconds(1000)); n++;
        }
        else { usleep(20); n++; }
        if((n & 0xFFFF) == 0) { const double now = emscripten_get_now(); if(now - last > 5000) { fprintf(stderr, "wasm_host: leak test %d: %.0f a second\n", kind, n * 1000.0 / (now - last)); n = 0; last = now; } }
      }
      return nullptr; }, nullptr);
  }
  retro_set_environment(Environment);
  retro_set_video_refresh(Video);
  retro_set_audio_sample(AudioSample);
  retro_set_audio_sample_batch(AudioBatch);
  retro_set_input_poll(InputPoll);
  retro_set_input_state(InputState);
  retro_init();
  retro_game_info game = { gamePath, nullptr, 0, nullptr };
  if(!retro_load_game(&game))
  {
    fprintf(stderr, "wasm_host: the core could not load %s\n", gamePath);
    shared.state.store(-1);
    if(!bPage) Quit(1);
    return nullptr;
  }

  if(bPage && hwRender)
  {
    EmscriptenWebGLContextAttributes attributes;
    emscripten_webgl_init_context_attributes(&attributes);
    attributes.majorVersion = 2;
    attributes.alpha = attributes.depth = attributes.stencil = attributes.antialias = false;
    const EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context = emscripten_webgl_create_context("#canvas", &attributes);
    if(context > 0 && emscripten_webgl_make_context_current(context) == EMSCRIPTEN_RESULT_SUCCESS)
      hwRender->context_reset();
    else
      fprintf(stderr, "wasm_host: no WebGL 2 context (%d): no picture\n", (int)context);
  }

  shared.state.store(1);
  startMs = nextMs = emscripten_get_now();
  // The thread's function returns; its event loop then calls Frame.
  emscripten_set_main_loop(Frame, 0, 0);
  emscripten_set_main_loop_timing(EM_TIMING_SETTIMEOUT, 0);
  return nullptr;
}

} // namespace

extern "C" EMSCRIPTEN_KEEPALIVE void *nuance_host_shared(void) { return &shared; }

// For the page to change a core option during play: it writes "key=value" at
// nuance_host_option_text (up to 255 bytes and a zero), then calls this. The
// core takes it with the next frame it runs, or, paused, once it goes on.
extern "C" EMSCRIPTEN_KEEPALIVE char *nuance_host_option_text(void) { return changeText; }
extern "C" EMSCRIPTEN_KEEPALIVE void nuance_host_option(void)
{
  const std::string change(changeText, strnlen(changeText, sizeof(changeText)));
  if(change.find('=') == std::string::npos) return;
  std::lock_guard<std::mutex> lock(changesLock);
  // A slider leaves many: only the last counts.
  if(!changes.empty() && changes.back().compare(0, change.find('=') + 1, change, 0, change.find('=') + 1) == 0 && changes.back().find("=erase") == std::string::npos) changes.back() = change;
  else changes.push_back(change);
  shared.optionsWaiting.store((int32_t)changes.size());
}

// Only starts the thread that does everything, and returns: in a page this
// is the page's own thread, which must stay free (the runtime stays up).
int main(int argc, char **argv)
{
  if(argc < 3)
  {
    fprintf(stderr, "usage: nuance_wasm.js <seconds> <game> [key=value ...]\n");
    return 2;
  }
  seconds = atof(argv[1]);
  gamePath = argv[2];
  options.assign(argv + 3, argv + argc);
  shared.ringFrames = kRingFrames;
  bPage = EM_ASM_INT({ return typeof document !== 'undefined' ? 1 : 0; });
  chdir("/sys");

  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  // In a page the canvas goes to that thread, which draws on it.
  emscripten_pthread_attr_settransferredcanvases(&attr, bPage ? "#canvas" : "");
  pthread_t thread;
  if(pthread_create(&thread, &attr, HostThread, nullptr))
  {
    fprintf(stderr, "wasm_host: could not start a thread\n");
    return 1;
  }
  // node ends when its first thread has nothing left to wait for.
  if(!bPage) EM_ASM({ setInterval(function() {}, 1000); });
  return 0;
}
