// WebAssembly implementations of the NativeCodeCache::X86Emit_* primitives,
// for the core built as WebAssembly itself (USE_WASM_JIT): the port that runs
// in a web view where no machine code may be made. See docs/wasm-port.md.
//
// This backend stands in the Arm64 one's place. It is built with USE_A64_JIT
// defined as well and answers to the same names (A64_BeginBlock and so on), so
// everything the block compiler and the dispatcher do for Arm64 - delay slots,
// chains, the counters - holds here unchanged. nativecodecache_a64.cpp is not
// part of this build.
//
// A block becomes a WebAssembly module of one function (wasm_emit.cpp). The
// module imports the core's memory, and the core's function table for the few
// calls blocks make into C++. JavaScript compiles it on the spot and puts the
// function in a free slot of that table; the slot's number is the block's
// entry point, which C++ calls like any function pointer.
//
// Each thread has a function table of its own. A block can therefore only be
// called on the thread that compiled it, and its slot only be freed there.
// An MPE's blocks are compiled and run by one thread (its own, or the
// emulation thread for all four), and WasmAdopt() starts the cache afresh
// should that thread ever change.
#ifdef USE_WASM_JIT

#include "basetypes.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "mpe.h"
#include "NativeCodeCache.h"
#include "wasm_emit.h"
#include <emscripten.h>

namespace {

std::atomic<int> g_threads{0};
thread_local int t_thread = -1;
std::atomic<uint64> g_slotsAbandoned{0};
// For the NUANCE_PERF report: modules handed to the engine, their bytes, the
// time that took (ms; the clock is coarse, the sum is not), slots given back.
std::atomic<uint64> g_modules{0}, g_moduleBytes{0}, g_slotsReleased{0};
std::atomic<double> g_moduleMs{0};

int ThisThread()
{
  if(t_thread < 0) t_thread = g_threads.fetch_add(1);
  return t_thread;
}

void AppendU32(std::vector<uint8_t> &out, uint32_t v)
{
  do { uint8_t b = v & 0x7F; v >>= 7; out.push_back(b | (v ? 0x80 : 0)); } while(v);
}

// Everything of a block's module but the function body.
const uint8_t kModuleHead[] = {
  0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00,
  // types: the block; a helper with a result; a helper without (WASM_TYPE_*)
  0x01, 0x0F, 0x03, 0x60, 0x00, 0x00, 0x60, 0x02, 0x7F, 0x7F, 0x01, 0x7F, 0x60, 0x02, 0x7F, 0x7F, 0x00,
  // imports: e.m, the shared memory (up to 65536 pages); e.t, the function table
  0x02, 0x13, 0x02, 0x01, 'e', 0x01, 'm', 0x02, 0x03, 0x00, 0x80, 0x80, 0x04, 0x01, 'e', 0x01, 't', 0x01, 0x70, 0x00, 0x00,
  // one function of the first type, exported as f
  0x03, 0x02, 0x01, 0x00,
  0x07, 0x05, 0x01, 0x01, 'f', 0x00, 0x00,
};

} // namespace

// Compiles the module at 'module' and returns the table slot its function was
// put in, or 0 if the engine would not have it. Runs on the calling thread.
EM_JS(uint32_t, NuanceWasmInstantiate, (const uint8_t *module, uint32_t size), {
  var state = Module.nuanceBlocks || (Module.nuanceBlocks = { free: [], imports: { e: { m: wasmMemory, t: wasmTable } } });
  var bytes = new Uint8Array(size);
  bytes.set(new Uint8Array(wasmMemory.buffer, module, size)); // a copy: a module is not made from shared memory
  var instance;
  try { instance = new WebAssembly.Instance(new WebAssembly.Module(bytes), state.imports); }
  catch(e) { err('nuance: block not compiled: ' + e); return 0; }
  var slot = state.free.pop();
  if(slot === undefined)
  {
    slot = wasmTable.length;
    wasmTable.grow(1024);
    for(var i = slot + 1023; i > slot; i--) state.free.push(i);
  }
  wasmTable.set(slot, instance.exports.f);
  return slot;
});

EM_JS(void, NuanceWasmRelease, (const uint32_t *slots, uint32_t count), {
  var state = Module.nuanceBlocks;
  var list = new Uint32Array(wasmMemory.buffer, slots, count);
  for(var i = 0; i < count; i++) { wasmTable.set(list[i], null); state.free.push(list[i]); }
});

int WasmThisThread() { return ThisThread(); }

// --- Block management ---

void NativeCodeCache::A64_BeginBlock()
{
  if(!wasmBlock) wasmBlock = new WasmBlock;
  wasmBlock->Begin();
  a64Failure = A64_EMIT_OK;
  a64FailReason = nullptr;
  wasmEntryPoint = nullptr;
}

void NativeCodeCache::A64_AbortBlock()
{
  delete wasmBlock;
  wasmBlock = nullptr;
}

// Called from Flush(), on any thread. Only the owner can empty its table's
// slots; from elsewhere they are left for it (WasmAdopt).
void NativeCodeCache::WasmFlush()
{
  if(wasmSlots.empty()) return;
  if(wasmOwner != ThisThread()) { wasmFlushed.store(true, std::memory_order_release); return; }
  NuanceWasmRelease(wasmSlots.data(), (uint32_t)wasmSlots.size());
  g_slotsReleased.fetch_add(wasmSlots.size(), std::memory_order_relaxed);
  wasmSlots.clear();
  wasmFlushed.store(false, std::memory_order_release);
}

// Called by the thread about to look for this cache's blocks. True if they
// were another thread's: the caller then has nothing compiled.
bool NativeCodeCache::WasmAdopt()
{
  const int me = ThisThread();
  if(wasmOwner == me)
  {
    if(wasmFlushed.load(std::memory_order_acquire)) WasmFlush(); // flushed from elsewhere since
    return false;
  }
  const bool bHadBlocks = (wasmOwner >= 0);
  // The old slots are in a table that cannot be reached from here.
  g_slotsAbandoned.fetch_add(wasmSlots.size());
  wasmSlots.clear();
  wasmFlushed.store(false, std::memory_order_release);
  wasmOwner = me;
  if(bHadBlocks) Flush();
  return bHadBlocks;
}

uint32 NativeCodeCache::A64_EndBlock()
{
  if(!wasmBlock)
    return 0;
  if(a64Failure != A64_EMIT_OK)
    return 0;
  const std::vector<uint8_t> body = wasmBlock->End();
  if(body.empty())
  {
    a64Failure = A64_EMIT_UNSUPPORTED;
    a64FailReason = wasmBlock->FailReason() ? wasmBlock->FailReason() : "empty block";
    return 0;
  }

  std::vector<uint8_t> module(kModuleHead, kModuleHead + sizeof(kModuleHead));
  std::vector<uint8_t> section;
  section.push_back(0x01);
  AppendU32(section, (uint32_t)body.size());
  section.insert(section.end(), body.begin(), body.end());
  module.push_back(0x0A);
  AppendU32(module, (uint32_t)section.size());
  module.insert(module.end(), section.begin(), section.end());

  const uint32 size = (uint32)module.size();
  if(GetAvailableCodeBufferSize() < size + 64)
  {
    a64Failure = A64_EMIT_NO_ROOM;
    a64FailReason = "code buffer full";
    return 0;
  }
  // Kept in the buffer, where NUANCE_WASM_DUMP can find what a block was made of.
  memcpy(pEmitLoc, module.data(), size);
  const double start = emscripten_get_now();
  const uint32 slot = NuanceWasmInstantiate(pEmitLoc, size);
  g_moduleMs.store(g_moduleMs.load(std::memory_order_relaxed) + (emscripten_get_now() - start), std::memory_order_relaxed);
  g_modules.fetch_add(1, std::memory_order_relaxed);
  g_moduleBytes.fetch_add(size, std::memory_order_relaxed);
  if(!slot)
  {
    a64Failure = A64_EMIT_UNSUPPORTED;
    a64FailReason = "module rejected";
    return 0;
  }
  wasmSlots.push_back(slot);
  wasmEntryPoint = (NativeCodeCacheEntryPoint)(uintptr_t)slot;
  return size;
}

void NativeCodeCache::A64_Unsupported(const char * const what)
{
  if(a64Failure == A64_EMIT_OK)
  {
    a64Failure = A64_EMIT_UNSUPPORTED;
    a64FailReason = what;
  }
}

void NativeCodeCache::A64_BindLabel(const uint32 labelIndex) { wasmBlock->BindLabel(labelIndex); }
void NativeCodeCache::A64_LoadBankPtr(const uintptr_t table) { wasmBlock->LoadBankPtr(table); }

// --- The primitives: each is handed to the block under construction ---

void NativeCodeCache::X86Emit_PUSHAD() { wasmBlock->PUSHAD(); }
void NativeCodeCache::X86Emit_POPAD() { wasmBlock->POPAD(); }
void NativeCodeCache::X86Emit_RETN(uint16) { wasmBlock->RETN(0); }
void NativeCodeCache::X86Emit_CALLI(uintptr_t offset, uint16) { wasmBlock->CALLI(offset, 0); }
void NativeCodeCache::X86Emit_JMPI_Label(const uint32 labelIndex) { wasmBlock->JMPI_Label(labelIndex); }
void NativeCodeCache::X86Emit_JCC_Label(const int8 conditionCode, const uint32 labelIndex) { wasmBlock->JCC_Label(conditionCode, labelIndex); }
void NativeCodeCache::X86Emit_MOVRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->MOVRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_MOVRR64(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->MOVRR64(regDest, regSrc); }
void NativeCodeCache::X86Emit_MOVZXRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->MOVZXRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_MOVIR(const intptr_t imm, const x86Reg regDest) { wasmBlock->MOVIR(imm, regDest); }
void NativeCodeCache::X86Emit_MOVIR_Ptr(const uintptr_t addr, const x86Reg regDest) { wasmBlock->MOVIR_Ptr(addr, regDest); }
void NativeCodeCache::X86Emit_MOVMR(const x86Reg regDest, const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp) { wasmBlock->MOVMR(regDest, base, index, scale, disp); }
void NativeCodeCache::X86Emit_MOVRM(const x86Reg regSrc, const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp) { wasmBlock->MOVRM(regSrc, base, index, scale, disp); }
void NativeCodeCache::X86Emit_MOVZXMR(const x86Reg regDest, const x86MemPtr ptrType, const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp) { wasmBlock->MOVZXMR(regDest, ptrType, base, index, scale, disp); }
void NativeCodeCache::X86Emit_MOVIM(const int32 imm, const x86MemPtr ptrType, const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp) { wasmBlock->MOVIM(imm, ptrType, base, index, scale, disp); }
void NativeCodeCache::X86Emit_LEA(const x86Reg regDest, const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp) { wasmBlock->LEA(regDest, base, index, scale, disp); }
void NativeCodeCache::X86Emit_BSWAP(const x86Reg reg) { wasmBlock->BSWAP(reg); }
void NativeCodeCache::X86Emit_ADDRR(const x86Reg d, const x86Reg s) { wasmBlock->ADDRR(d, s); }
void NativeCodeCache::X86Emit_ADCRR(const x86Reg d, const x86Reg s) { wasmBlock->ADCRR(d, s); }
void NativeCodeCache::X86Emit_SUBRR(const x86Reg d, const x86Reg s) { wasmBlock->SUBRR(d, s); }
void NativeCodeCache::X86Emit_SBBRR(const x86Reg d, const x86Reg s) { wasmBlock->SBBRR(d, s); }
void NativeCodeCache::X86Emit_ANDRR(const x86Reg d, const x86Reg s) { wasmBlock->ANDRR(d, s); }
void NativeCodeCache::X86Emit_ORRR(const x86Reg d, const x86Reg s) { wasmBlock->ORRR(d, s); }
void NativeCodeCache::X86Emit_CMPRR(const x86Reg d, const x86Reg s) { wasmBlock->CMPRR(d, s); }
void NativeCodeCache::X86Emit_TESTRR(const x86Reg d, const x86Reg s) { wasmBlock->TESTRR(d, s); }
void NativeCodeCache::X86Emit_XORRR(const x86Reg d, const x86Reg s) { wasmBlock->XORRR(d, s); }
void NativeCodeCache::X86Emit_ADDIR(const intptr_t imm, const x86Reg d) { wasmBlock->ADDIR(imm, d); }
void NativeCodeCache::X86Emit_ADCIR(const intptr_t imm, const x86Reg d) { wasmBlock->ADCIR(imm, d); }
void NativeCodeCache::X86Emit_SUBIR(const intptr_t imm, const x86Reg d) { wasmBlock->SUBIR(imm, d); }
void NativeCodeCache::X86Emit_SBBIR(const intptr_t imm, const x86Reg d) { wasmBlock->SBBIR(imm, d); }
void NativeCodeCache::X86Emit_ANDIR(const intptr_t imm, const x86Reg d) { wasmBlock->ANDIR(imm, d); }
void NativeCodeCache::X86Emit_ORIR(const intptr_t imm, const x86Reg d) { wasmBlock->ORIR(imm, d); }
void NativeCodeCache::X86Emit_XORIR(const intptr_t imm, const x86Reg d) { wasmBlock->XORIR(imm, d); }
void NativeCodeCache::X86Emit_CMPIR(const intptr_t imm, const x86Reg d) { wasmBlock->CMPIR(imm, d); }
void NativeCodeCache::X86Emit_TESTIR(const uint32 imm, const x86Reg s) { wasmBlock->TESTIR(imm, s); }
void NativeCodeCache::X86Emit_ADDMR(const x86Reg d, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->ADDMR(d, b, i, s, disp); }
void NativeCodeCache::X86Emit_ADCMR(const x86Reg d, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->ADCMR(d, b, i, s, disp); }
void NativeCodeCache::X86Emit_SUBMR(const x86Reg d, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->SUBMR(d, b, i, s, disp); }
void NativeCodeCache::X86Emit_SBBMR(const x86Reg d, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->SBBMR(d, b, i, s, disp); }
void NativeCodeCache::X86Emit_ANDMR(const x86Reg d, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->ANDMR(d, b, i, s, disp); }
void NativeCodeCache::X86Emit_ORMR(const x86Reg d, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->ORMR(d, b, i, s, disp); }
void NativeCodeCache::X86Emit_XORMR(const x86Reg d, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->XORMR(d, b, i, s, disp); }
void NativeCodeCache::X86Emit_CMPMR(const x86Reg d, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->CMPMR(d, b, i, s, disp); }
void NativeCodeCache::X86Emit_ADDRM(const x86Reg r, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->ADDRM(r, b, i, s, disp); }
void NativeCodeCache::X86Emit_SUBRM(const x86Reg r, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->SUBRM(r, b, i, s, disp); }
void NativeCodeCache::X86Emit_ANDRM(const x86Reg r, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->ANDRM(r, b, i, s, disp); }
void NativeCodeCache::X86Emit_ORRM(const x86Reg r, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->ORRM(r, b, i, s, disp); }
void NativeCodeCache::X86Emit_XORRM(const x86Reg r, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->XORRM(r, b, i, s, disp); }
void NativeCodeCache::X86Emit_ADDIM(const int32 imm, const x86MemPtr p, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->ADDIM(imm, p, b, i, s, disp); }
void NativeCodeCache::X86Emit_SUBIM(const int32 imm, const x86MemPtr p, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->SUBIM(imm, p, b, i, s, disp); }
void NativeCodeCache::X86Emit_ANDIM(const int32 imm, const x86MemPtr p, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->ANDIM(imm, p, b, i, s, disp); }
void NativeCodeCache::X86Emit_ORIM(const int32 imm, const x86MemPtr p, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->ORIM(imm, p, b, i, s, disp); }
void NativeCodeCache::X86Emit_XORIM(const int32 imm, const x86MemPtr p, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp) { wasmBlock->XORIM(imm, p, b, i, s, disp); }
void NativeCodeCache::X86Emit_ADDRR64(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->ADDRR64(regDest, regSrc); }
void NativeCodeCache::X86Emit_NEGR(const x86Reg regDest) { wasmBlock->NEGR(regDest); }
void NativeCodeCache::X86Emit_NOTR(const x86Reg regDest) { wasmBlock->NOTR(regDest); }
void NativeCodeCache::X86Emit_INCR(const x86Reg reg) { wasmBlock->INCR(reg); }
void NativeCodeCache::X86Emit_DECR(const x86Reg reg) { wasmBlock->DECR(reg); }
void NativeCodeCache::X86Emit_IMULRRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->IMULRRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_IMULIRR(const x86Reg regDest, const int32 imm, const x86Reg regSrc) { wasmBlock->IMULIRR(regDest, imm, regSrc); }
void NativeCodeCache::X86Emit_IMULRR(const x86Reg regSrc) { wasmBlock->IMULRR(regSrc); }
void NativeCodeCache::X86Emit_IMULMR(const x86MemPtr ptrType, const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp) { wasmBlock->IMULMR(ptrType, base, index, scale, disp); }
void NativeCodeCache::X86Emit_SHLIR(const x86Reg d, const uint8 n) { wasmBlock->SHLIR(d, n); }
void NativeCodeCache::X86Emit_SHRIR(const x86Reg d, const uint8 n) { wasmBlock->SHRIR(d, n); }
void NativeCodeCache::X86Emit_SARIR(const x86Reg d, const uint8 n) { wasmBlock->SARIR(d, n); }
void NativeCodeCache::X86Emit_ROLIR(const x86Reg d, const uint8 n) { wasmBlock->ROLIR(d, n); }
void NativeCodeCache::X86Emit_RORIR(const x86Reg d, const uint8 n) { wasmBlock->RORIR(d, n); }
void NativeCodeCache::X86Emit_SHLRR(const x86Reg d) { wasmBlock->SHLRR(d); }
void NativeCodeCache::X86Emit_SHRRR(const x86Reg d) { wasmBlock->SHRRR(d); }
void NativeCodeCache::X86Emit_SARRR(const x86Reg d) { wasmBlock->SARRR(d); }
void NativeCodeCache::X86Emit_ROLRR(const x86Reg d) { wasmBlock->ROLRR(d); }
void NativeCodeCache::X86Emit_RORRR(const x86Reg d) { wasmBlock->RORRR(d); }
void NativeCodeCache::X86Emit_SHLRM(const x86MemPtr ptrType, const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp) { wasmBlock->SHLRM(ptrType, base, index, scale, disp); }
void NativeCodeCache::X86Emit_RCRIR(const x86Reg regDest, const uint8 shiftCount) { wasmBlock->RCRIR(regDest, shiftCount); }
void NativeCodeCache::X86Emit_SHLDRRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->SHLDRRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_SHRDRRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->SHRDRRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_SHLDIRR(const x86Reg regDest, const x86Reg regSrc, const uint8 shiftCount) { wasmBlock->SHLDIRR(regDest, regSrc, shiftCount); }
void NativeCodeCache::X86Emit_SHRDIRR(const x86Reg regDest, const x86Reg regSrc, const uint8 shiftCount) { wasmBlock->SHRDIRR(regDest, regSrc, shiftCount); }
void NativeCodeCache::X86Emit_BSRRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->BSRRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_SETOR(const x86Reg r) { wasmBlock->SETOR(r); }
void NativeCodeCache::X86Emit_SETNOR(const x86Reg r) { wasmBlock->SETNOR(r); }
void NativeCodeCache::X86Emit_SETBR(const x86Reg r) { wasmBlock->SETBR(r); }
void NativeCodeCache::X86Emit_SETNBR(const x86Reg r) { wasmBlock->SETNBR(r); }
void NativeCodeCache::X86Emit_SETZR(const x86Reg r) { wasmBlock->SETZR(r); }
void NativeCodeCache::X86Emit_SETNZR(const x86Reg r) { wasmBlock->SETNZR(r); }
void NativeCodeCache::X86Emit_SETBER(const x86Reg r) { wasmBlock->SETBER(r); }
void NativeCodeCache::X86Emit_SETNBER(const x86Reg r) { wasmBlock->SETNBER(r); }
void NativeCodeCache::X86Emit_SETSR(const x86Reg r) { wasmBlock->SETSR(r); }
void NativeCodeCache::X86Emit_SETNSR(const x86Reg r) { wasmBlock->SETNSR(r); }
void NativeCodeCache::X86Emit_SETLR(const x86Reg r) { wasmBlock->SETLR(r); }
void NativeCodeCache::X86Emit_SETNLR(const x86Reg r) { wasmBlock->SETNLR(r); }
void NativeCodeCache::X86Emit_SETLER(const x86Reg r) { wasmBlock->SETLER(r); }
void NativeCodeCache::X86Emit_SETNLER(const x86Reg r) { wasmBlock->SETNLER(r); }
void NativeCodeCache::X86Emit_CMOVORR(const x86Reg d, const x86Reg s) { wasmBlock->CMOVORR(d, s); }
void NativeCodeCache::X86Emit_CMOVNORR(const x86Reg d, const x86Reg s) { wasmBlock->CMOVNORR(d, s); }
void NativeCodeCache::X86Emit_CMOVBRR(const x86Reg d, const x86Reg s) { wasmBlock->CMOVBRR(d, s); }
void NativeCodeCache::X86Emit_CMOVNBRR(const x86Reg d, const x86Reg s) { wasmBlock->CMOVNBRR(d, s); }
void NativeCodeCache::X86Emit_CMOVZRR(const x86Reg d, const x86Reg s) { wasmBlock->CMOVZRR(d, s); }
void NativeCodeCache::X86Emit_CMOVNZRR(const x86Reg d, const x86Reg s) { wasmBlock->CMOVNZRR(d, s); }
void NativeCodeCache::X86Emit_CMOVBERR(const x86Reg d, const x86Reg s) { wasmBlock->CMOVBERR(d, s); }
void NativeCodeCache::X86Emit_CMOVNBERR(const x86Reg d, const x86Reg s) { wasmBlock->CMOVNBERR(d, s); }
void NativeCodeCache::X86Emit_CMOVSRR(const x86Reg d, const x86Reg s) { wasmBlock->CMOVSRR(d, s); }
void NativeCodeCache::X86Emit_CMOVNSRR(const x86Reg d, const x86Reg s) { wasmBlock->CMOVNSRR(d, s); }
void NativeCodeCache::X86Emit_CMOVLRR(const x86Reg d, const x86Reg s) { wasmBlock->CMOVLRR(d, s); }
void NativeCodeCache::X86Emit_CMOVNLRR(const x86Reg d, const x86Reg s) { wasmBlock->CMOVNLRR(d, s); }
void NativeCodeCache::X86Emit_CMOVLERR(const x86Reg d, const x86Reg s) { wasmBlock->CMOVLERR(d, s); }
void NativeCodeCache::X86Emit_CMOVNLERR(const x86Reg d, const x86Reg s) { wasmBlock->CMOVNLERR(d, s); }
void NativeCodeCache::X86Emit_MOVDQUMR(const x86Reg regDest, const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp) { wasmBlock->MOVDQUMR(regDest, base, index, scale, disp); }
void NativeCodeCache::X86Emit_MOVDQURM(const x86Reg regSrc, const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp) { wasmBlock->MOVDQURM(regSrc, base, index, scale, disp); }
void NativeCodeCache::X86Emit_MOVQMR(const x86Reg regDest, const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp) { wasmBlock->MOVQMR(regDest, base, index, scale, disp); }
void NativeCodeCache::X86Emit_MOVQRM(const x86Reg regSrc, const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp) { wasmBlock->MOVQRM(regSrc, base, index, scale, disp); }
void NativeCodeCache::X86Emit_MOVSSMR(const x86Reg regDest, const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp) { wasmBlock->MOVSSMR(regDest, base, index, scale, disp); }
void NativeCodeCache::X86Emit_MOVDRM(const x86Reg regSrc, const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp) { wasmBlock->MOVDRM(regSrc, base, index, scale, disp); }
void NativeCodeCache::X86Emit_MOVDRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->MOVDRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_MOVDRR2(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->MOVDRR2(regDest, regSrc); }
void NativeCodeCache::X86Emit_PANDRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->PANDRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_PADDRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->PADDRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_PSUBDRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->PSUBDRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_PMULLDRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->PMULLDRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_PHADDDRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->PHADDDRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_UNPCKLRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->UNPCKLRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_MOVLHRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->MOVLHRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_PSHUFBRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->PSHUFBRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_PSRADIR(const x86Reg regDest, const uint8 shiftCount) { wasmBlock->PSRADIR(regDest, shiftCount); }
void NativeCodeCache::X86Emit_PSLDIR(const x86Reg regDest, const uint8 shiftCount) { wasmBlock->PSLDIR(regDest, shiftCount); }
void NativeCodeCache::X86Emit_PSLDRR(const x86Reg regDest, const x86Reg regSrc) { wasmBlock->PSLDRR(regDest, regSrc); }
void NativeCodeCache::X86Emit_SHUFIR(const x86Reg regDest, const x86Reg regSrc, const uint8 shiftCount) { wasmBlock->SHUFIR(regDest, regSrc, shiftCount); }
void NativeCodeCache::X86Emit_ModRegRM(const x86ModType, const x86ModReg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("ModRegRM"); }
void NativeCodeCache::X86Emit_Group1RR(const x86Reg, const x86Reg, const uint8) { A64_Unsupported("Group1RR"); }
void NativeCodeCache::X86Emit_Group1RM(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32, const uint8) { A64_Unsupported("Group1RM"); }
void NativeCodeCache::X86Emit_Group1MR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32, const uint8) { A64_Unsupported("Group1MR"); }
void NativeCodeCache::X86Emit_Group1IR(const intptr_t, const x86Reg, const uint8) { A64_Unsupported("Group1IR"); }
void NativeCodeCache::X86Emit_Group1IM(const int32, const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32, const uint8) { A64_Unsupported("Group1IM"); }
void NativeCodeCache::X86Emit_Group2IR(const x86Reg, const uint8, const uint8) { A64_Unsupported("Group2IR"); }
void NativeCodeCache::X86Emit_Group2IM(const x86MemPtr, const uint8, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32, const uint8) { A64_Unsupported("Group2IM"); }
void NativeCodeCache::X86Emit_Group2RR(const x86Reg, const uint8) { A64_Unsupported("Group2RR"); }
void NativeCodeCache::X86Emit_Group2RM(const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32, const uint8) { A64_Unsupported("Group2RM"); }
void NativeCodeCache::X86Emit_PUSHES() { A64_Unsupported("PUSHES"); }
void NativeCodeCache::X86Emit_POPES() { A64_Unsupported("POPES"); }
void NativeCodeCache::X86Emit_PUSHCS() { A64_Unsupported("PUSHCS"); }
void NativeCodeCache::X86Emit_ADCRM(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("ADCRM"); }
void NativeCodeCache::X86Emit_ADCIM(const int32, const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("ADCIM"); }
void NativeCodeCache::X86Emit_PUSHSS() { A64_Unsupported("PUSHSS"); }
void NativeCodeCache::X86Emit_POPSS() { A64_Unsupported("POPSS"); }
void NativeCodeCache::X86Emit_SBBRM(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SBBRM"); }
void NativeCodeCache::X86Emit_SBBIM(const int32, const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SBBIM"); }
void NativeCodeCache::X86Emit_PUSHDS() { A64_Unsupported("PUSHDS"); }
void NativeCodeCache::X86Emit_POPDS() { A64_Unsupported("POPDS"); }
void NativeCodeCache::X86Emit_ES() { A64_Unsupported("ES"); }
void NativeCodeCache::X86Emit_DAA() { A64_Unsupported("DAA"); }
void NativeCodeCache::X86Emit_CS() { A64_Unsupported("CS"); }
void NativeCodeCache::X86Emit_DAS() { A64_Unsupported("DAS"); }
void NativeCodeCache::X86Emit_SS() { A64_Unsupported("SS"); }
void NativeCodeCache::X86Emit_AAA() { A64_Unsupported("AAA"); }
void NativeCodeCache::X86Emit_CMPRM(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMPRM"); }
void NativeCodeCache::X86Emit_CMPIM(const int32, const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMPIM"); }
void NativeCodeCache::X86Emit_DS() { A64_Unsupported("DS"); }
void NativeCodeCache::X86Emit_AAS() { A64_Unsupported("AAS"); }
void NativeCodeCache::X86Emit_PUSHR(const x86Reg) { A64_Unsupported("PUSHR"); }
void NativeCodeCache::X86Emit_POPR(const x86Reg) { A64_Unsupported("POPR"); }
void NativeCodeCache::X86Emit_PUSHAW() { A64_Unsupported("PUSHAW"); }
void NativeCodeCache::X86Emit_POPAW() { A64_Unsupported("POPAW"); }
void NativeCodeCache::X86Emit_FS() { A64_Unsupported("FS"); }
void NativeCodeCache::X86Emit_GS() { A64_Unsupported("GS"); }
void NativeCodeCache::X86Emit_OPSIZE() { A64_Unsupported("OPSIZE"); }
void NativeCodeCache::X86Emit_ADSIZE() { A64_Unsupported("ADSIZE"); }
void NativeCodeCache::X86Emit_PUSHID(const int32) { A64_Unsupported("PUSHID"); }
void NativeCodeCache::X86Emit_PUSHIW(const int16) { A64_Unsupported("PUSHIW"); }
void NativeCodeCache::X86Emit_IMULIMR(const x86Reg, const int32, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("IMULIMR"); }
void NativeCodeCache::X86Emit_IMULMRR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("IMULMRR"); }
void NativeCodeCache::X86Emit_PUSHIB(const int8) { A64_Unsupported("PUSHIB"); }
void NativeCodeCache::X86Emit_INSB() { A64_Unsupported("INSB"); }
void NativeCodeCache::X86Emit_INSW() { A64_Unsupported("INSW"); }
void NativeCodeCache::X86Emit_INSD() { A64_Unsupported("INSD"); }
void NativeCodeCache::X86Emit_OUTSB() { A64_Unsupported("OUTSB"); }
void NativeCodeCache::X86Emit_OUTSW() { A64_Unsupported("OUTSW"); }
void NativeCodeCache::X86Emit_OUTSD() { A64_Unsupported("OUTSD"); }
void NativeCodeCache::X86Emit_JCC(uint8 *, const int8) { A64_Unsupported("JCC"); }
void NativeCodeCache::X86Emit_JO(uint8 *) { A64_Unsupported("JO"); }
void NativeCodeCache::X86Emit_JNO(uint8 *) { A64_Unsupported("JNO"); }
void NativeCodeCache::X86Emit_JB(uint8 *) { A64_Unsupported("JB"); }
void NativeCodeCache::X86Emit_JNB(uint8 *) { A64_Unsupported("JNB"); }
void NativeCodeCache::X86Emit_JZ(uint8 *) { A64_Unsupported("JZ"); }
void NativeCodeCache::X86Emit_JNZ(uint8 *) { A64_Unsupported("JNZ"); }
void NativeCodeCache::X86Emit_JBE(uint8 *) { A64_Unsupported("JBE"); }
void NativeCodeCache::X86Emit_JNBE(uint8 *) { A64_Unsupported("JNBE"); }
void NativeCodeCache::X86Emit_JS(uint8 *) { A64_Unsupported("JS"); }
void NativeCodeCache::X86Emit_JNS(uint8 *) { A64_Unsupported("JNS"); }
void NativeCodeCache::X86Emit_JP(uint8 *) { A64_Unsupported("JP"); }
void NativeCodeCache::X86Emit_JNP(uint8 *) { A64_Unsupported("JNP"); }
void NativeCodeCache::X86Emit_JL(uint8 *) { A64_Unsupported("JL"); }
void NativeCodeCache::X86Emit_JNL(uint8 *) { A64_Unsupported("JNL"); }
void NativeCodeCache::X86Emit_JLE(uint8 *) { A64_Unsupported("JLE"); }
void NativeCodeCache::X86Emit_JNLE(uint8 *) { A64_Unsupported("JNLE"); }
void NativeCodeCache::X86Emit_TESTRM(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("TESTRM"); }
void NativeCodeCache::X86Emit_TESTIM(const uint32, const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("TESTIM"); }
void NativeCodeCache::X86Emit_XCHGRM(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("XCHGRM"); }
void NativeCodeCache::X86Emit_POPM(const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("POPM"); }
void NativeCodeCache::X86Emit_NOP() { A64_Unsupported("NOP"); }
void NativeCodeCache::X86Emit_XCHGRR(const x86Reg, const x86Reg) { A64_Unsupported("XCHGRR"); }
void NativeCodeCache::X86Emit_CBW() { A64_Unsupported("CBW"); }
void NativeCodeCache::X86Emit_CWDE() { A64_Unsupported("CWDE"); }
void NativeCodeCache::X86Emit_CWD() { A64_Unsupported("CWD"); }
void NativeCodeCache::X86Emit_CDQ() { A64_Unsupported("CDQ"); }
void NativeCodeCache::X86Emit_JMPI(uint8 *, uint16) { A64_Unsupported("JMPI"); }
void NativeCodeCache::X86Emit_WAIT() { A64_Unsupported("WAIT"); }
void NativeCodeCache::X86Emit_PUSHFW() { A64_Unsupported("PUSHFW"); }
void NativeCodeCache::X86Emit_PUSHFD() { A64_Unsupported("PUSHFD"); }
void NativeCodeCache::X86Emit_POPFW() { A64_Unsupported("POPFW"); }
void NativeCodeCache::X86Emit_POPFD() { A64_Unsupported("POPFD"); }
void NativeCodeCache::X86Emit_SAHF() { A64_Unsupported("SAHF"); }
void NativeCodeCache::X86Emit_LAHF() { A64_Unsupported("LAHF"); }
void NativeCodeCache::X86Emit_MOVSB() { A64_Unsupported("MOVSB"); }
void NativeCodeCache::X86Emit_MOVSW() { A64_Unsupported("MOVSW"); }
void NativeCodeCache::X86Emit_MOVSD() { A64_Unsupported("MOVSD"); }
void NativeCodeCache::X86Emit_CMPSB() { A64_Unsupported("CMPSB"); }
void NativeCodeCache::X86Emit_CMPSW() { A64_Unsupported("CMPSW"); }
void NativeCodeCache::X86Emit_CMPSD() { A64_Unsupported("CMPSD"); }
void NativeCodeCache::X86Emit_STOSB() { A64_Unsupported("STOSB"); }
void NativeCodeCache::X86Emit_STOSW() { A64_Unsupported("STOSW"); }
void NativeCodeCache::X86Emit_STOSD() { A64_Unsupported("STOSD"); }
void NativeCodeCache::X86Emit_LODSB() { A64_Unsupported("LODSB"); }
void NativeCodeCache::X86Emit_LODSW() { A64_Unsupported("LODSW"); }
void NativeCodeCache::X86Emit_LODSD() { A64_Unsupported("LODSD"); }
void NativeCodeCache::X86Emit_SCASB() { A64_Unsupported("SCASB"); }
void NativeCodeCache::X86Emit_SCASW() { A64_Unsupported("SCASW"); }
void NativeCodeCache::X86Emit_SCASD() { A64_Unsupported("SCASD"); }
void NativeCodeCache::X86Emit_RCLIR(const x86Reg, const uint8) { A64_Unsupported("RCLIR"); }
void NativeCodeCache::X86Emit_SHLDIMR(const x86Reg, const x86MemPtr, const uint8, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SHLDIMR"); }
void NativeCodeCache::X86Emit_SHRDIMR(const x86Reg, const x86MemPtr, const uint8, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SHRDIMR"); }
void NativeCodeCache::X86Emit_SHLDRMR(const x86Reg, const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SHLDRMR"); }
void NativeCodeCache::X86Emit_SHRDRMR(const x86Reg, const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SHRDRMR"); }
void NativeCodeCache::X86Emit_SALIR(const x86Reg, const uint8) { A64_Unsupported("SALIR"); }
void NativeCodeCache::X86Emit_ROLIM(const x86MemPtr, const uint8, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("ROLIM"); }
void NativeCodeCache::X86Emit_RORIM(const x86MemPtr, const uint8, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("RORIM"); }
void NativeCodeCache::X86Emit_RCLIM(const x86MemPtr, const uint8, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("RCLIM"); }
void NativeCodeCache::X86Emit_RCRIM(const x86MemPtr, const uint8, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("RCRIM"); }
void NativeCodeCache::X86Emit_SHLIM(const x86MemPtr, const uint8, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SHLIM"); }
void NativeCodeCache::X86Emit_SHRIM(const x86MemPtr, const uint8, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SHRIM"); }
void NativeCodeCache::X86Emit_SALIM(const x86MemPtr, const uint8, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SALIM"); }
void NativeCodeCache::X86Emit_SARIM(const x86MemPtr, const uint8, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SARIM"); }
void NativeCodeCache::X86Emit_ROLRM(const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("ROLRM"); }
void NativeCodeCache::X86Emit_RORRM(const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("RORRM"); }
void NativeCodeCache::X86Emit_RCLRM(const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("RCLRM"); }
void NativeCodeCache::X86Emit_RCRRM(const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("RCRRM"); }
void NativeCodeCache::X86Emit_SHRRM(const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SHRRM"); }
void NativeCodeCache::X86Emit_SALRM(const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SALRM"); }
void NativeCodeCache::X86Emit_SARRM(const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SARRM"); }
void NativeCodeCache::X86Emit_LEAVE() { A64_Unsupported("LEAVE"); }
void NativeCodeCache::X86Emit_RETF(uint16) { A64_Unsupported("RETF"); }
void NativeCodeCache::X86Emit_INT3() { A64_Unsupported("INT3"); }
void NativeCodeCache::X86Emit_INT(int8) { A64_Unsupported("INT"); }
void NativeCodeCache::X86Emit_INTO() { A64_Unsupported("INTO"); }
void NativeCodeCache::X86Emit_IRET() { A64_Unsupported("IRET"); }
void NativeCodeCache::X86Emit_RCLRR(const x86Reg) { A64_Unsupported("RCLRR"); }
void NativeCodeCache::X86Emit_RCRRR(const x86Reg) { A64_Unsupported("RCRRR"); }
void NativeCodeCache::X86Emit_SALRR(const x86Reg) { A64_Unsupported("SALRR"); }
void NativeCodeCache::X86Emit_AAM(uint8) { A64_Unsupported("AAM"); }
void NativeCodeCache::X86Emit_AAD(uint8) { A64_Unsupported("AAD"); }
void NativeCodeCache::X86Emit_XLAT() { A64_Unsupported("XLAT"); }
void NativeCodeCache::X86Emit_ESC0() { A64_Unsupported("ESC0"); }
void NativeCodeCache::X86Emit_ESC1() { A64_Unsupported("ESC1"); }
void NativeCodeCache::X86Emit_ESC2() { A64_Unsupported("ESC2"); }
void NativeCodeCache::X86Emit_ESC3() { A64_Unsupported("ESC3"); }
void NativeCodeCache::X86Emit_ESC4() { A64_Unsupported("ESC4"); }
void NativeCodeCache::X86Emit_ESC5() { A64_Unsupported("ESC5"); }
void NativeCodeCache::X86Emit_ESC6() { A64_Unsupported("ESC6"); }
void NativeCodeCache::X86Emit_ESC7() { A64_Unsupported("ESC7"); }
void NativeCodeCache::X86Emit_LOOPNE(uint8 *) { A64_Unsupported("LOOPNE"); }
void NativeCodeCache::X86Emit_LOOPNE_Label(const uint32) { A64_Unsupported("LOOPNE_Label"); }
void NativeCodeCache::X86Emit_LOOPE(uint8 *) { A64_Unsupported("LOOPE"); }
void NativeCodeCache::X86Emit_LOOPE_Label(const uint32) { A64_Unsupported("LOOPE_Label"); }
void NativeCodeCache::X86Emit_LOOP(uint8 *) { A64_Unsupported("LOOP"); }
void NativeCodeCache::X86Emit_LOOP_Label(const uint32) { A64_Unsupported("LOOP_Label"); }
void NativeCodeCache::X86Emit_JCXZ(uint8 *) { A64_Unsupported("JCXZ"); }
void NativeCodeCache::X86Emit_JCXZ_Label(const uint32) { A64_Unsupported("JCXZ_Label"); }
void NativeCodeCache::X86Emit_JECXZ(uint8 *) { A64_Unsupported("JECXZ"); }
void NativeCodeCache::X86Emit_JECXZ_Label(const uint32) { A64_Unsupported("JECXZ_Label"); }
void NativeCodeCache::X86Emit_INI(const x86Reg, uint8) { A64_Unsupported("INI"); }
void NativeCodeCache::X86Emit_OUTI(const x86Reg, uint8) { A64_Unsupported("OUTI"); }
void NativeCodeCache::X86Emit_INR(const x86Reg) { A64_Unsupported("INR"); }
void NativeCodeCache::X86Emit_OUTR(const x86Reg) { A64_Unsupported("OUTR"); }
void NativeCodeCache::X86Emit_LOCK() { A64_Unsupported("LOCK"); }
void NativeCodeCache::X86Emit_INT1() { A64_Unsupported("INT1"); }
void NativeCodeCache::X86Emit_REPNE() { A64_Unsupported("REPNE"); }
void NativeCodeCache::X86Emit_REPE() { A64_Unsupported("REPE"); }
void NativeCodeCache::X86Emit_HLT() { A64_Unsupported("HLT"); }
void NativeCodeCache::X86Emit_CMC() { A64_Unsupported("CMC"); }
void NativeCodeCache::X86Emit_NOTM(const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("NOTM"); }
void NativeCodeCache::X86Emit_NEGM(const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("NEGM"); }
void NativeCodeCache::X86Emit_CLC() { A64_Unsupported("CLC"); }
void NativeCodeCache::X86Emit_STC() { A64_Unsupported("STC"); }
void NativeCodeCache::X86Emit_CLI() { A64_Unsupported("CLI"); }
void NativeCodeCache::X86Emit_STI() { A64_Unsupported("STI"); }
void NativeCodeCache::X86Emit_CLD() { A64_Unsupported("CLD"); }
void NativeCodeCache::X86Emit_STD() { A64_Unsupported("STD"); }
void NativeCodeCache::X86Emit_INCM(const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("INCM"); }
void NativeCodeCache::X86Emit_DECM(const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("DECM"); }
void NativeCodeCache::X86Emit_CALLNM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CALLNM"); }
void NativeCodeCache::X86Emit_CALLR(const x86Reg) { A64_Unsupported("CALLR"); }
void NativeCodeCache::X86Emit_CALLFM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CALLFM"); }
void NativeCodeCache::X86Emit_JMPR(const x86Reg) { A64_Unsupported("JMPR"); }
void NativeCodeCache::X86Emit_JMPNM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("JMPNM"); }
void NativeCodeCache::X86Emit_JMPFM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("JMPFM"); }
void NativeCodeCache::X86Emit_PUSHM(const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("PUSHM"); }
void NativeCodeCache::X86Emit_INVD(const x86Reg) { A64_Unsupported("INVD"); }
void NativeCodeCache::X86Emit_WBINVD(const x86Reg) { A64_Unsupported("WBINVD"); }
void NativeCodeCache::X86Emit_UD1(const x86Reg) { A64_Unsupported("UD1"); }
void NativeCodeCache::X86Emit_SETOM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETOM"); }
void NativeCodeCache::X86Emit_SETNOM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETNOM"); }
void NativeCodeCache::X86Emit_SETBM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETBM"); }
void NativeCodeCache::X86Emit_SETNBM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETNBM"); }
void NativeCodeCache::X86Emit_SETZM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETZM"); }
void NativeCodeCache::X86Emit_SETNZM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETNZM"); }
void NativeCodeCache::X86Emit_SETBEM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETBEM"); }
void NativeCodeCache::X86Emit_SETNBEM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETNBEM"); }
void NativeCodeCache::X86Emit_SETSM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETSM"); }
void NativeCodeCache::X86Emit_SETNSM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETNSM"); }
void NativeCodeCache::X86Emit_SETPR(const x86Reg) { A64_Unsupported("SETPR"); }
void NativeCodeCache::X86Emit_SETPM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETPM"); }
void NativeCodeCache::X86Emit_SETNPR(const x86Reg) { A64_Unsupported("SETNPR"); }
void NativeCodeCache::X86Emit_SETNPM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETNPM"); }
void NativeCodeCache::X86Emit_SETLM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETLM"); }
void NativeCodeCache::X86Emit_SETNLM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETNLM"); }
void NativeCodeCache::X86Emit_SETLEM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETLEM"); }
void NativeCodeCache::X86Emit_SETNLEM(const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("SETNLEM"); }
void NativeCodeCache::X86Emit_CMOVOMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVOMR"); }
void NativeCodeCache::X86Emit_CMOVNOMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVNOMR"); }
void NativeCodeCache::X86Emit_CMOVBMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVBMR"); }
void NativeCodeCache::X86Emit_CMOVNBRR64(const x86Reg, const x86Reg) { A64_Unsupported("CMOVNBRR64"); }
void NativeCodeCache::X86Emit_CMOVNBMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVNBMR"); }
void NativeCodeCache::X86Emit_CMOVZMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVZMR"); }
void NativeCodeCache::X86Emit_CMOVNZMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVNZMR"); }
void NativeCodeCache::X86Emit_CMOVBEMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVBEMR"); }
void NativeCodeCache::X86Emit_CMOVNBEMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVNBEMR"); }
void NativeCodeCache::X86Emit_CMOVSMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVSMR"); }
void NativeCodeCache::X86Emit_CMOVNSMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVNSMR"); }
void NativeCodeCache::X86Emit_CMOVPRR(const x86Reg, const x86Reg) { A64_Unsupported("CMOVPRR"); }
void NativeCodeCache::X86Emit_CMOVPMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVPMR"); }
void NativeCodeCache::X86Emit_CMOVNPRR(const x86Reg, const x86Reg) { A64_Unsupported("CMOVNPRR"); }
void NativeCodeCache::X86Emit_CMOVNPMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVNPMR"); }
void NativeCodeCache::X86Emit_CMOVLMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVLMR"); }
void NativeCodeCache::X86Emit_CMOVNLMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVNLMR"); }
void NativeCodeCache::X86Emit_CMOVLEMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVLEMR"); }
void NativeCodeCache::X86Emit_CMOVNLEMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("CMOVNLEMR"); }
void NativeCodeCache::X86Emit_MOVSXRR(const x86Reg, const x86Reg) { A64_Unsupported("MOVSXRR"); }
void NativeCodeCache::X86Emit_MOVSXMR(const x86Reg, const x86MemPtr, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("MOVSXMR"); }
void NativeCodeCache::X86Emit_PSRADRR(const x86Reg, const x86Reg) { A64_Unsupported("PSRADRR"); }
void NativeCodeCache::X86Emit_PSRLDRR(const x86Reg, const x86Reg) { A64_Unsupported("PSRLDRR"); }
void NativeCodeCache::X86Emit_PSRLDIR(const x86Reg, const uint8) { A64_Unsupported("PSRLDIR"); }
void NativeCodeCache::X86Emit_DPPSRR(const x86Reg, const x86Reg, const uint8) { A64_Unsupported("DPPSRR"); }
void NativeCodeCache::X86Emit_MOVQRR(const x86Reg, const x86Reg) { A64_Unsupported("MOVQRR"); }
void NativeCodeCache::X86Emit_PANDMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("PANDMR"); }
void NativeCodeCache::X86Emit_PANDRM(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("PANDRM"); }
void NativeCodeCache::X86Emit_PANDBRR(const x86Reg, const x86Reg) { A64_Unsupported("PANDBRR"); }
void NativeCodeCache::X86Emit_PANDNMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("PANDNMR"); }
void NativeCodeCache::X86Emit_PANDNRM(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("PANDNRM"); }
void NativeCodeCache::X86Emit_PSUBDMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("PSUBDMR"); }
void NativeCodeCache::X86Emit_PSUBDRM(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("PSUBDRM"); }
void NativeCodeCache::X86Emit_PADDMR(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("PADDMR"); }
void NativeCodeCache::X86Emit_PADDRM(const x86Reg, const uintptr_t, const x86IndexReg, const x86ScaleVal, const int32) { A64_Unsupported("PADDRM"); }
void NativeCodeCache::X86Emit_EMMS() { A64_Unsupported("EMMS"); }
void NativeCodeCache::X86Emit_FEMMS() { A64_Unsupported("FEMMS"); }
void NativeCodeCache::X86Emit_MOVDQAMR(const x86Reg regDest, const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp) { X86Emit_MOVDQUMR(regDest, base, index, scale, disp); }
void NativeCodeCache::X86Emit_MOVDQARM(const x86Reg regSrc, const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp) { X86Emit_MOVDQURM(regSrc, base, index, scale, disp); }

// --- What the Arm64 backend also keeps: the same, for the same readers ---

volatile unsigned a64DebugBlockPc = 0;
volatile unsigned a64DebugBlockMpe = 0;
volatile unsigned a64DebugBlockRunning = 0;
unsigned a64ChainPackets = 32;
unsigned long long a64PerfNativeBlocks[4], a64PerfInterpreted[4], a64PerfNeverCompile[4], a64PerfWhy[4][4];
unsigned long long a64PerfTurnEnd[4][A64END_COUNT], a64PerfPackets[4], a64PerfPolling[4], a64PerfNoBlock[4][A64NOBLOCK_COUNT], a64PerfIntReason[4][A64INT_COUNT], a64PerfPacketsPerTurn[4][7];
unsigned long long a64PerfFlushEvents[4][4], a64PerfFlushCalls[4], a64PerfFlushAddresses[4];
unsigned long long a64PerfRounds, a64PerfEmptyRounds, a64PerfIdleRounds;
unsigned a64PerfLastTurnPc[4];
unsigned a64IramThreshold = 3, a64RecompileMarked = 0, a64CompileSlotBranches = 1, a64CompileNested = 1, a64CompileSlotMemory = 1;

// --- Which packets the interpreter still runs ---

bool a64PerfSampleInterpreted = false;

namespace {

constexpr unsigned kInterpTableSize = 4096; // open addressing, power of two
A64InterpretedPacket g_interpTable[kInterpTableSize];

} // namespace

void A64_NoteInterpretedPacket(const unsigned mpeIndex, const unsigned address, const unsigned packetInfo)
{
  unsigned slot = ((address >> 1) * 2654435761u + mpeIndex) & (kInterpTableSize - 1);
  for(unsigned probe = 0; probe < 16; probe++, slot = (slot + 1) & (kInterpTableSize - 1))
  {
    A64InterpretedPacket &entry = g_interpTable[slot];
    if(entry.count && (entry.address != address || entry.mpeIndex != mpeIndex))
      continue;
    entry.mpeIndex = mpeIndex;
    entry.address = address;
    entry.packetInfo = packetInfo;
    entry.count++;
    return;
  }
  // Table crowded around here: the packet goes uncounted, which only matters
  // for ones too rare to make the list anyway.
}

unsigned A64_TopInterpretedPackets(A64InterpretedPacket * const out, const unsigned maxEntries)
{
  unsigned found = 0;
  for(; found < maxEntries; found++)
  {
    unsigned best = kInterpTableSize;
    for(unsigned i = 0; i < kInterpTableSize; i++)
    {
      if(g_interpTable[i].count && (best == kInterpTableSize || g_interpTable[i].count > g_interpTable[best].count))
        best = i;
    }
    if(best == kInterpTableSize)
      break;
    out[found] = g_interpTable[best];
    g_interpTable[best].count = 0;
  }
  memset(g_interpTable, 0, sizeof(g_interpTable));
  return found;
}

// --- Statistics ---

namespace {

struct ReasonCount
{
  const char *reason;
  uint64 count;
};

constexpr int kMaxReasons = 128;
ReasonCount g_reasons[kMaxReasons];
int g_numReasons = 0;
uint64 g_blocksNative = 0;
uint64 g_blocksNotNative = 0;

} // namespace

void A64_NoteBlock(const unsigned failure, const char *reason)
{
  if(!failure)
  {
    g_blocksNative++;
    return;
  }

  g_blocksNotNative++;
  if(!reason)
    reason = "unknown";

  for(int i = 0; i < g_numReasons; i++)
  {
    if(!strcmp(g_reasons[i].reason, reason))
    {
      g_reasons[i].count++;
      return;
    }
  }

  if(g_numReasons < kMaxReasons)
  {
    // Reasons are string literals, or messages owned by asmjit for the life of
    // the process, so the pointer can be kept.
    g_reasons[g_numReasons].reason = reason;
    g_reasons[g_numReasons].count = 1;
    g_numReasons++;
  }
}

void A64_FormatStats(char * const buffer, const size_t bufferSize)
{
  int used = snprintf(buffer, bufferSize, "blocks: %llu native, %llu left to the interpreter",
    (unsigned long long)g_blocksNative, (unsigned long long)g_blocksNotNative);

  bool taken[kMaxReasons] = {};
  for(int n = 0; n < 12 && n < g_numReasons && used > 0 && (size_t)used < bufferSize; n++)
  {
    int best = -1;
    for(int i = 0; i < g_numReasons; i++)
    {
      if(!taken[i] && (best < 0 || g_reasons[i].count > g_reasons[best].count))
        best = i;
    }
    taken[best] = true;
    used += snprintf(buffer + used, bufferSize - used, "%s%s (%llu)", n ? ", " : "; stopped by: ",
      g_reasons[best].reason, (unsigned long long)g_reasons[best].count);
  }
  if(used > 0 && (size_t)used < bufferSize)
  {
    const uint64 modules = g_modules.load(std::memory_order_relaxed);
    snprintf(buffer + used, bufferSize - used, "; WebAssembly modules: %llu made (%llu KB, %.0f us each), %llu given back, %llu left behind",
      (unsigned long long)modules, (unsigned long long)(g_moduleBytes.load(std::memory_order_relaxed) >> 10), modules ? g_moduleMs.load(std::memory_order_relaxed) * 1000.0 / modules : 0.0,
      (unsigned long long)g_slotsReleased.load(std::memory_order_relaxed), (unsigned long long)g_slotsAbandoned.load(std::memory_order_relaxed));
  }
}

// --- Self-test ---

namespace {

uint32 SelfTestHelper(const uint32 a, const uint32 b)
{
  return a + b;
}

// Ends the block under construction and runs it.
bool RunSelfTestBlock(NativeCodeCache &cache)
{
  if(!cache.A64_EndBlock())
    return false;
  cache.wasmEntryPoint();
  return true;
}

} // namespace

// The Arm64 backend's test, with the same blocks: that a module can be
// compiled and called here, calls C++, jumps forward, and that a primitive
// with no body fails its block.
bool A64_JitSelfTest(char * const message, const size_t messageSize)
{
  NativeCodeCache cache(64U*1024U);
  cache.WasmAdopt();
  if(!cache.GetBuffer())
  {
    snprintf(message, messageSize, "no memory for blocks");
    return false;
  }

  static volatile uint32 cells[4];
  static volatile uint32 out;
  const uintptr_t cellsAddr = (uintptr_t)&cells[0];
  const uintptr_t outAddr = (uintptr_t)&out;

  cells[0] = cells[1] = cells[2] = cells[3] = 0;
  out = 0;
  cache.A64_BeginBlock();
  cache.X86Emit_PUSHAD();
  cache.X86Emit_MOVIR_Ptr(cellsAddr, x86Reg::x86Reg_esi);
  cache.X86Emit_MOVIR_Ptr(cellsAddr, x86Reg::x86Reg_edi);
  cache.X86Emit_MOVIM((int32)0x80001234, x86MemPtr::x86MemPtr_dword, outAddr);
  cache.X86Emit_POPAD();
  cache.X86Emit_RETN();
  if(!RunSelfTestBlock(cache) || out != 0x80001234U)
  {
    snprintf(message, messageSize, "empty block failed (%s, wrote %08X)", cache.A64_FailReason() ? cache.A64_FailReason() : "ran", (unsigned)out);
    return false;
  }

  cells[0] = cells[1] = cells[2] = cells[3] = 0;
  out = 0;
  cache.A64_BeginBlock();
  cache.X86Emit_PUSHAD();
  cache.X86Emit_MOVIR_Ptr(cellsAddr, x86Reg::x86Reg_esi);
  cache.X86Emit_MOVIR(1000, x86Reg::x86Reg_ebx);
  cache.X86Emit_MOVIR(7, x86Reg::x86Reg_ecx);
  cache.X86Emit_MOVIR(35, x86Reg::x86Reg_edx);
  cache.X86Emit_CALLI((uintptr_t)SelfTestHelper, 0);
  cache.X86Emit_MOVRM(x86Reg::x86Reg_eax, x86BaseReg::x86BaseReg_esi, x86IndexReg::x86IndexReg_none, x86ScaleVal::x86Scale_1, 8);
  cache.X86Emit_MOVRM(x86Reg::x86Reg_ebx, x86BaseReg::x86BaseReg_esi, x86IndexReg::x86IndexReg_none, x86ScaleVal::x86Scale_1, 4);
  cache.X86Emit_MOVMR(x86Reg::x86Reg_ebp, x86BaseReg::x86BaseReg_esi, x86IndexReg::x86IndexReg_none, x86ScaleVal::x86Scale_1, 8);
  cache.X86Emit_MOVRR(x86Reg::x86Reg_edx, x86Reg::x86Reg_ebp);
  cache.X86Emit_MOVRM(x86Reg::x86Reg_edx, outAddr);
  cache.X86Emit_POPAD();
  cache.X86Emit_RETN();
  if(!RunSelfTestBlock(cache) || cells[2] != 42 || cells[1] != 1000 || out != 42)
  {
    snprintf(message, messageSize, "helper-call block failed (%s, got %u %u %u)", cache.A64_FailReason() ? cache.A64_FailReason() : "ran",
      (unsigned)cells[2], (unsigned)cells[1], (unsigned)out);
    return false;
  }

  cells[0] = cells[1] = cells[2] = cells[3] = 0;
  out = 0;
  cache.A64_BeginBlock();
  cache.X86Emit_PUSHAD();
  cache.X86Emit_MOVIR_Ptr(cellsAddr, x86Reg::x86Reg_esi);
  cache.X86Emit_MOVIM(1, x86MemPtr::x86MemPtr_dword, outAddr);
  cache.X86Emit_JMPI_Label(0);
  cache.X86Emit_MOVIM(2, x86MemPtr::x86MemPtr_dword, outAddr);
  cache.SetLabelPointer(0);
  cache.X86Emit_MOVIR(3, x86Reg::x86Reg_ecx);
  cache.X86Emit_MOVIM(77, x86MemPtr::x86MemPtr_dword, (uintptr_t)x86BaseReg::x86BaseReg_esi, x86IndexReg::x86IndexReg_ecx, x86ScaleVal::x86Scale_4, 0);
  cache.X86Emit_POPAD();
  cache.X86Emit_RETN();
  if(!RunSelfTestBlock(cache) || out != 1 || cells[3] != 77)
  {
    snprintf(message, messageSize, "jump block failed (%s, got %u %u)", cache.A64_FailReason() ? cache.A64_FailReason() : "ran", (unsigned)out, (unsigned)cells[3]);
    return false;
  }

  cache.A64_BeginBlock();
  cache.X86Emit_PUSHAD();
  cache.X86Emit_EMMS();
  cache.X86Emit_POPAD();
  cache.X86Emit_RETN();
  if(cache.A64_EndBlock() || cache.A64_Failure() != A64_EMIT_UNSUPPORTED)
  {
    snprintf(message, messageSize, "an unimplemented primitive did not fail its block");
    return false;
  }

  cache.Flush();
  snprintf(message, messageSize, "passed (empty block, helper call, forward jump, unsupported-primitive fallback)");
  return true;
}

#endif // USE_WASM_JIT
