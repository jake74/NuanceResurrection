// On a custom URL scheme WebKit has shared memory but not its name, which
// Emscripten asks for before it starts a thread. In the page and in each worker.
if(typeof SharedArrayBuffer === 'undefined')
{
  try
  {
    var sharedType = new WebAssembly.Memory({ initial: 1, maximum: 1, shared: true }).buffer.constructor;
    if(sharedType !== ArrayBuffer) globalThis.SharedArrayBuffer = sharedType;
  }
  catch(e) {}
}

// Before the core starts (docs/wasm-port.md): its environment variables, and
// under node the real file system at /host for logs, saves and captures.
// In a page, Module.nuanceEnv holds the variables, and Module.nuanceSaves the
// saves of earlier days ({ name: bytes }), which must be there before the game is.
Module.preRun = Module.preRun || [];
Module.preRun.push(function() {
  var source = (typeof process !== 'undefined' && process.env) ? process.env : (Module.nuanceEnv || {});
  for(var key in source)
    if(key.indexOf('NUANCE_') === 0) ENV[key] = source[key];
  FS.mkdir('/saves');
  for(var name in Module.nuanceSaves || {}) FS.writeFile('/saves/' + name, Module.nuanceSaves[name]);
  if(typeof process !== 'undefined' && process.versions && process.versions.node)
  {
    FS.mkdir('/host');
    FS.mount(NODEFS, { root: '/' }, '/host');
  }
});
