// The page's side of the WebAssembly build (docs/wasm-port.md). The core
// runs on threads of its own (tools/wasm/host.cpp) and draws on the canvas
// itself. This thread never waits for it: it plays the sound the core leaves
// in a ring of shared memory, writes the keys held into a shared word, and
// once a second reads the counters, for the status line and for the app.
'use strict';

// config.json, from whoever serves the page: { seconds, game, options: [],
// env: {}, volume, keys }. Query parameters of the same names override it.
var config = { seconds: 0, game: '/disc/game.iso', options: [], env: {}, volume: 0.02, keys: '' };
var statusLine = document.getElementById('status');
var app = window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.app;

function report(kind, text)
{
  if(app) app.postMessage({ kind: kind, text: text });
  else console.log(kind + ': ' + text);
}

// Offsets in the Shared structure of host.cpp.
var BUTTONS = 0, STATE = 1, AUDIO_WRITE = 2, AUDIO_READ = 3, RETRO_FRAMES = 4, GAME_FRAMES = 5, AUDIO_LOST = 6, RING_FRAMES = 7, PAUSE = 8, PAUSED = 9, RING = 64;
var shared = 0; // address, once the core is up

// Fresh views each time: the memory may have grown since the last look.
function words() { return new Int32Array(Module.wasmMemory.buffer, shared, 16); }

// --- Sound ---

var audio = null, audioSilence = 0, audioPlayed = 0, audioPeak = 0, bPrimed = false;

function startAudio()
{
  var Context = window.AudioContext || window.webkitAudioContext;
  audio = new Context({ sampleRate: 32000, latencyHint: 'interactive' });
  var node = audio.createScriptProcessor(1024, 0, 2), gain = audio.createGain();
  gain.gain.value = config.volume;
  node.onaudioprocess = function(event) {
    var left = event.outputBuffer.getChannelData(0), right = event.outputBuffer.getChannelData(1), n = left.length, got = 0;
    if(shared)
    {
      var w = words(), ringFrames = w[RING_FRAMES];
      var read = Atomics.load(w, AUDIO_READ) >>> 0, have = ((Atomics.load(w, AUDIO_WRITE) >>> 0) - read) >>> 0;
      var ring = new Int16Array(Module.wasmMemory.buffer, shared + RING, ringFrames * 2);
      // A sixteenth of a second in hand before playing (again): a batch that
      // comes late is then not heard as a click.
      if(!bPrimed && have >= 2048) bPrimed = true;
      if(bPrimed && have < n) bPrimed = false;
      got = bPrimed ? n : 0;
      for(var i = 0; i < got; i++)
      {
        var at = ((read + i) & (ringFrames - 1)) * 2;
        left[i] = ring[at] / 32768; right[i] = ring[at + 1] / 32768;
        var level = ring[at] < 0 ? -ring[at] : ring[at];
        if(level > audioPeak) audioPeak = level;
      }
      Atomics.store(w, AUDIO_READ, (read + got) | 0);
    }
    for(var j = got; j < n; j++) left[j] = right[j] = 0;
    audioPlayed += got; audioSilence += n - got;
  };
  node.connect(gain); gain.connect(audio.destination);
  var resume = function() { if(audio.state !== 'running' && !(shared && words()[PAUSE])) audio.resume(); };
  resume();
  window.addEventListener('keydown', resume);
  window.addEventListener('pointerdown', resume);
}

// --- Pause: called by the app before iOS suspends it, and by the overlay ---

// Reports "paused" to the app once the core stands still and the sound is
// off: only then may the app let itself be suspended.
function nuancePause(why)
{
  if(!shared || bDone || words()[STATE] !== 1) { report('paused', 'no game'); return; }
  Atomics.store(words(), BUTTONS, 0);
  Atomics.store(words(), PAUSE, 1);
  document.getElementById('paused').style.display = 'flex';
  var from = performance.now(), sound = audio ? audio.suspend().catch(function() {}) : Promise.resolve();
  (function look() {
    if(Atomics.load(words(), PAUSED) !== 1) { setTimeout(look, 5); return; }
    Promise.race([sound, new Promise(function(r) { setTimeout(r, 500); })]).then(function() {
      report('paused', why + ', after ' + (performance.now() - from).toFixed(0) + ' ms, sound ' + (audio && audio.state));
    });
  })();
}

function nuanceResume(why)
{
  if(!shared || !Atomics.load(words(), PAUSE)) return;
  document.getElementById('paused').style.display = 'none';
  if(audio) audio.resume().then(function() { report('log', 'page: sound ' + audio.state); }, function(e) { report('log', 'page: sound did not come back: ' + e); });
  bPrimed = false; last = null;
  Atomics.store(words(), PAUSE, 0);
  report('log', 'page: going on (' + why + ')');
}
document.getElementById('paused').addEventListener('click', function() { nuanceResume('tapped'); });

// --- Keys: the libretro joypad button each one holds ---

var keys = { ArrowUp: 4, ArrowDown: 5, ArrowLeft: 6, ArrowRight: 7, Enter: 3, ShiftRight: 2, KeyZ: 8, KeyX: 0, KeyA: 10, KeyS: 11, KeyC: 9, KeyV: 1 };

function key(event, bDown)
{
  var button = keys[event.code];
  if(button === undefined || !shared) return;
  event.preventDefault();
  if(bDown) Atomics.or(words(), BUTTONS, 1 << button); else Atomics.and(words(), BUTTONS, ~(1 << button));
}
window.addEventListener('keydown', function(e) { key(e, true); });
window.addEventListener('keyup', function(e) { key(e, false); });

// config.touch: buttons on the screen, for a phone. A finger may slide from one to another.
function touchButtons()
{
  var pad = document.getElementById('touch'), buttons = Array.from(pad.querySelectorAll('b')), fingers = {};
  pad.style.display = 'block';
  function update()
  {
    var on = Object.keys(fingers).map(function(id) { return fingers[id]; });
    buttons.forEach(function(b) {
      var bHeld = on.indexOf(b) >= 0, bit = 1 << Number(b.dataset.button);
      b.className = bHeld ? 'held' : '';
      if(!shared) return;
      if(bHeld) Atomics.or(words(), BUTTONS, bit); else Atomics.and(words(), BUTTONS, ~bit);
    });
  }
  function touched(event)
  {
    if(shared && words()[PAUSE]) return; // the overlay's tap
    event.preventDefault();
    fingers = {};
    for(var i = 0; i < event.touches.length; i++)
    {
      var at = document.elementFromPoint(event.touches[i].clientX, event.touches[i].clientY);
      if(at && buttons.indexOf(at) >= 0) fingers[event.touches[i].identifier] = at;
    }
    update();
  }
  ['touchstart', 'touchmove', 'touchend', 'touchcancel'].forEach(function(n) { document.addEventListener(n, touched, { passive: false }); });
}

// config.menu: the speed and the frame limit are chosen by hand first.
function askMenu(then)
{
  var menu = document.getElementById('menu');
  menu.style.display = 'block';
  document.getElementById('go').onclick = function() {
    var speed = document.getElementById('speed').value, cap = document.getElementById('cap').value;
    // A plain number is packets a second for each processor. 27 million is about
    // half the real chip's rate and gives Tempest 3000 a real console's pace,
    // slow moments included (docs/wasm-port.md, "Console pace").
    if(speed.indexOf('%') < 0) config.env.NUANCE_MPE_HZ = speed; else config.options.push('nuance_mpe_speed=' + speed);
    config.options.push('nuance_max_fps=' + cap);
    report('log', 'page: chosen speed ' + speed + ', frame limit ' + cap);
    menu.style.display = 'none';
    then();
  };
}

// config.keys, for runs nobody sits at: "60-63:Enter;250-253:KeyZ" presses
// each key while the game shows those frames, as a keyboard event like any other.
function scriptKeys(spec)
{
  var steps = spec.split(';').filter(Boolean).map(function(s) {
    var m = /^(\d+)-(\d+):(\w+)$/.exec(s.trim());
    return m ? { from: Number(m[1]), to: Number(m[2]), code: m[3], held: false } : null;
  }).filter(Boolean);
  setInterval(function() {
    if(!shared) return;
    var frame = words()[GAME_FRAMES] >>> 0;
    steps.forEach(function(step) {
      var hold = frame >= step.from && frame <= step.to;
      if(hold !== step.held)
      {
        step.held = hold;
        window.dispatchEvent(new KeyboardEvent(hold ? 'keydown' : 'keyup', { code: step.code, cancelable: true }));
        report('log', 'page: key ' + step.code + (hold ? ' down' : ' up') + ' at game frame ' + frame);
      }
    });
  }, 4);
}

// --- The figures, once a second ---

var last = null, started = 0, bDone = false;

function second()
{
  if(!shared || bDone || words()[PAUSE]) return;
  var w = words(), now = performance.now();
  var sample = { t: now, retro: w[RETRO_FRAMES] >>> 0, game: w[GAME_FRAMES] >>> 0, written: w[AUDIO_WRITE] >>> 0, lost: w[AUDIO_LOST] >>> 0, played: audioPlayed, silence: audioSilence };
  if(last)
  {
    var dt = (sample.t - last.t) / 1000;
    var line = 't ' + ((now - started) / 1000).toFixed(0) + ' s: game ' + ((sample.game - last.game) / dt).toFixed(1) + ' fps, drawn ' + ((sample.retro - last.retro) / dt).toFixed(1) +
      ' fps, sound (peak ' + audioPeak + ') in ' + ((sample.written - last.written) / dt).toFixed(0) + '/s played ' + ((sample.played - last.played) / dt).toFixed(0) + '/s silence ' + ((sample.silence - last.silence) / dt).toFixed(0) +
      '/s lost ' + (sample.lost - last.lost) + ', game frame ' + sample.game + ', memory ' + (Module.wasmMemory.buffer.byteLength >> 20) + ' MB';
    audioPeak = 0;
    statusLine.textContent = line;
    report('stat', line);
  }
  else if(!started) started = now;
  last = sample;
  var state = w[STATE];
  if(state === 2 || state === -1)
  {
    bDone = true;
    report('done', state === 2 ? 'finished' : 'failed');
  }
}

// --- Starting the core ---

var Module = {
  canvas: document.getElementById('canvas'),
  print: function(text) { report('out', text); },
  printErr: function(text) { report('log', text); },
  onAbort: function(what) { report('log', 'aborted: ' + what); report('done', 'failed'); },
  onRuntimeInitialized: function() { shared = Module._nuance_host_shared(); }
};

window.addEventListener('error', function(e) { report('log', 'page error: ' + e.message + ' at ' + e.filename + ':' + e.lineno); });

fetch('config.json').then(function(r) { return r.ok ? r.json() : {}; }).catch(function() { return {}; }).then(function(given) {
  for(var k in given) config[k] = given[k];
  var query = new URLSearchParams(location.search);
  if(query.has('seconds')) config.seconds = Number(query.get('seconds'));
  if(query.has('volume')) config.volume = Number(query.get('volume'));
  report('log', 'page: shared memory ' + (typeof SharedArrayBuffer !== 'undefined') + ', isolated ' + window.crossOriginIsolated + ', ' + navigator.hardwareConcurrency + ' cores, ' + navigator.userAgent);
  if(query.has('ended')) document.getElementById('ended').style.display = 'block';
  if(config.menu || query.has('ended')) askMenu(start); else start();
});

function start()
{
  Module.arguments = [String(config.seconds), config.game].concat(config.options);
  Module.nuanceEnv = config.env;
  if(config.touch) touchButtons();
  if(config.keys) scriptKeys(config.keys);
  startAudio(); // at volume 0 too: the ring is emptied the same way
  setInterval(second, 1000);
  var script = document.createElement('script');
  script.src = 'nuance_wasm.js';
  script.onerror = function() { report('log', 'page: nuance_wasm.js did not load'); };
  document.body.appendChild(script);
}
