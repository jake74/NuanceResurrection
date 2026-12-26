// The X86Emit_* primitives as WebAssembly. See wasm_emit.h and docs/wasm-port.md.
#ifdef USE_WASM_JIT
#include "wasm_emit.h"
#include "ExecuteMEM.h"
#include <algorithm>
#include <cstring>

namespace {
// Locals: 0-7 are eax ecx edx ebx esp ebp esi edi.
enum { CY = 8, FA, FB, FC, FR, T0, T1, T2, AD, NUM_I32, L0 = NUM_I32, V0, VT = V0 + 8, NUM_LOCALS };

void AppendU32(std::vector<uint8_t> &out, uint32_t v)
{
  do { uint8_t b = v & 0x7F; v >>= 7; out.push_back(b | (v ? 0x80 : 0)); } while(v);
}
int SizeOf(const x86MemPtr p) { return p == x86MemPtr::x86MemPtr_byte ? 1 : p == x86MemPtr::x86MemPtr_word ? 2 : 4; }
}

// --- Assembling ---

void WasmBlock::Begin()
{
  segments.clear();
  bNewSegment = true;
  failReason = nullptr;
  producerUsed.clear();
  FlagsUnknown();
  for(int i = 0; i < 64; i++) { labels[i] = -1; labelBound[i] = false; }
  numLabels = 0;
  memset(bKnown, 0, sizeof(bKnown));
}

WasmBlock::Segment &WasmBlock::Out()
{
  if(bNewSegment || segments.empty())
  {
    segments.push_back({ Segment::Code, {}, {}, 0 });
    bNewSegment = false;
  }
  return segments.back();
}

void WasmBlock::StartOptional()
{
  segments.push_back({ Segment::SavesFlags, {}, {}, producer });
  bNewSegment = false;
}

void WasmBlock::U32(const uint32_t v) { AppendU32(Out().bytes, v); }

void WasmBlock::S64(int64_t v)
{
  std::vector<uint8_t> &out = Out().bytes;
  for(;;)
  {
    const uint8_t b = v & 0x7F;
    v >>= 7;
    if((v == 0 && !(b & 0x40)) || (v == -1 && (b & 0x40))) { out.push_back(b); return; }
    out.push_back(b | 0x80);
  }
}

void WasmBlock::Local(const uint8_t opcode, const int local)
{
  Segment &s = Out();
  s.bytes.push_back(opcode);
  s.locals.push_back((uint32_t)s.bytes.size());
  s.bytes.push_back((uint8_t)local);
  if(opcode != 0x20 && local < 8) bKnown[local] = false;
}

int WasmBlock::LabelFor(const uint32 index)
{
  // As in the Arm64 backend: an index already bound means a new label.
  if(labels[index] < 0 || labelBound[index]) { labels[index] = numLabels++; labelBound[index] = false; }
  return labels[index];
}

void WasmBlock::BindLabel(const uint32 index)
{
  if(index >= 64) { Fail("label index"); return; }
  const int label = LabelFor(index);
  labelBound[index] = true;
  segments.push_back({ Segment::Bind, {}, {}, label });
  bNewSegment = true;
  FlagsUnknown();
}

void WasmBlock::JMPI_Label(const uint32 index)
{
  if(index >= 64) { Fail("label index"); return; }
  segments.push_back({ Segment::Jump, {}, {}, LabelFor(index) });
  bNewSegment = true;
}

void WasmBlock::JCC_Label(const int8 cc, const uint32 index)
{
  if(index >= 64) { Fail("label index"); return; }
  if(!Condition(cc)) return;
  segments.push_back({ Segment::JumpIf, {}, {}, LabelFor(index) });
  bNewSegment = true;
}

// Every jump is forward, so each label is a block that opens at the top of the
// function and ends where the label is; the last to end is the outermost.
std::vector<uint8_t> WasmBlock::End()
{
  std::vector<int> order(numLabels, -1);  // label -> rank by where it ends
  std::vector<bool> used(numLabels, false);
  for(const Segment &s : segments)
    if(s.kind == Segment::Jump || s.kind == Segment::JumpIf) used[s.id] = true;
  int ranks = 0;
  for(const Segment &s : segments)
    if(s.kind == Segment::Bind && used[s.id]) order[s.id] = ranks++;
  for(int l = 0; l < numLabels; l++)
    if(used[l] && order[l] < 0) Fail("jump to a label that was never bound");
  if(failReason) return {};

  std::vector<uint8_t> code;
  std::vector<uint32_t> locals;
  int closed = 0;
  for(int i = 0; i < ranks; i++) { code.push_back(0x02); code.push_back(0x40); }
  for(const Segment &s : segments)
  {
    if(s.kind == Segment::SavesFlags && !producerUsed[s.id]) continue;
    if(s.kind == Segment::Bind)
    {
      if(used[s.id]) { code.push_back(0x0B); closed++; }
      continue;
    }
    if(s.kind == Segment::Jump || s.kind == Segment::JumpIf)
    {
      if(order[s.id] < closed) { Fail("backward jump"); return {}; }
      code.push_back(s.kind == Segment::Jump ? 0x0C : 0x0D);
      AppendU32(code, (uint32_t)(order[s.id] - closed));
      continue;
    }
    for(const uint32_t at : s.locals) locals.push_back((uint32_t)code.size() + at);
    code.insert(code.end(), s.bytes.begin(), s.bytes.end());
  }
  code.push_back(0x0B);

  // Declare only the locals in use.
  bool bUsed[NUM_LOCALS] = {};
  for(const uint32_t at : locals) bUsed[code[at]] = true;
  uint8_t number[NUM_LOCALS] = {};
  uint32_t count[3] = {}, next = 0;
  for(int i = 0; i < NUM_LOCALS; i++)
    if(bUsed[i]) { number[i] = (uint8_t)next++; count[i < NUM_I32 ? 0 : i == L0 ? 1 : 2]++; }
  for(const uint32_t at : locals) code[at] = number[code[at]];

  std::vector<uint8_t> body;
  static const uint8_t types[3] = { 0x7F, 0x7E, 0x7B };
  AppendU32(body, (count[0] != 0) + (count[1] != 0) + (count[2] != 0));
  for(int t = 0; t < 3; t++)
    if(count[t]) { AppendU32(body, count[t]); body.push_back(types[t]); }
  body.insert(body.end(), code.begin(), code.end());
  return body;
}

// --- Operands ---

WasmBlock::Operand WasmBlock::Decode(const x86Reg reg)
{
  const int v = (int)reg;
  if(v < 4) return { v, 8, 0 };
  if(v < 8) return { v - 4, 8, 8 };
  if(v < 16) return { v - 8, 16, 0 };
  if(v < 24) return { v - 16, 32, 0 };
  Fail("register");
  return { 0, 32, 0 };
}

int WasmBlock::Vec(const x86Reg reg)
{
  const int v = (int)reg - (int)x86Reg::x86Reg_xmm0;
  if(v < 0 || v > 7) { Fail("vector register"); return V0; }
  return V0 + v;
}

void WasmBlock::Read(const Operand &r, const bool bSigned)
{
  Get(r.reg);
  if(r.Is32()) return;
  if(bSigned)
  {
    if(r.shift) { Const(r.shift); Byte(0x76); }
    Byte(r.bits == 8 ? 0xC0 : 0xC1); // i32.extend8_s / extend16_s
    return;
  }
  if(r.shift) { Const(r.shift); Byte(0x76); }
  Const(r.bits == 8 ? 0xFF : 0xFFFF); Byte(0x71);
}

void WasmBlock::Write(const Operand &r)
{
  if(r.Is32()) { Set(r.reg); return; }
  const uint32_t mask = (r.bits == 8 ? 0xFFu : 0xFFFFu);
  Const(mask); Byte(0x71);
  if(r.shift) { Const(r.shift); Byte(0x74); }
  Get(r.reg); Const(~(mask << r.shift)); Byte(0x71);
  Byte(0x72);
  Set(r.reg);
}

uint32_t WasmBlock::Address(const uintptr_t base, const x86IndexReg index, const x86ScaleVal scale, const int32 disp)
{
  const bool bIndex = (index != x86IndexReg::x86IndexReg_none);
  auto pushIndex = [&]() { Get((int)index); if((int)scale) { Const((uint32_t)scale); Byte(0x74); } };

  uint32_t offset = 0;
  if(base != X86_NO_BASE && base > 7)
  {
    offset = (uint32_t)base + (uint32_t)disp;
    if(bIndex) pushIndex(); else Const(0);
    return offset;
  }
  if(base != X86_NO_BASE && bKnown[base])
  {
    offset = known[base] + (uint32_t)disp;
    if(bIndex) pushIndex(); else Const(0);
    return offset;
  }
  if(base != X86_NO_BASE) Get((int)base);
  if(bIndex) { pushIndex(); if(base != X86_NO_BASE) Byte(0x6A); }
  if(base == X86_NO_BASE && !bIndex) Const(0);
  if(disp < 0) { Const((uint32_t)disp); Byte(0x6A); return 0; }
  return (uint32_t)disp;
}

// --- Flags: the operands of whatever set them, kept only when read ---

void WasmBlock::Result()
{
  switch(flags)
  {
    case Flags::Add: Get(FA); Get(FB); Byte(0x6A); break;
    case Flags::Adc: Get(FA); Get(FB); Byte(0x6A); Get(FC); Byte(0x6A); break;
    case Flags::Sub: Get(FA); Get(FB); Byte(0x6B); break;
    case Flags::Sbb: Get(FA); Get(FB); Byte(0x6B); Get(FC); Byte(0x6B); break;
    default: Get(FR); break;
  }
}

void WasmBlock::Zero()
{
  if(flags == Flags::Sub) { Get(FA); Get(FB); Byte(0x46); }
  else { Result(); Byte(0x45); }
}

void WasmBlock::Sign() { Result(); Const(31); Byte(0x76); }

void WasmBlock::Overflow()
{
  if(flags == Flags::Logic) { Const(0); return; }
  // Adding: both operands differ in sign from the result. Subtracting: the
  // operands differ from each other, and the result from the first.
  const bool bAdd = (flags == Flags::Add || flags == Flags::Adc);
  Get(FA); if(bAdd) Result(); else Get(FB); Byte(0x73);
  Get(bAdd ? FB : FA); Result(); Byte(0x73);
  Byte(0x71); Const(31); Byte(0x76);
}

void WasmBlock::Carry(const bool bZeroIfUnknown)
{
  if(bCarryInLocal) { Get(CY); return; }
  if(!bCarryKnown || flags == Flags::Unknown)
  {
    if(!bZeroIfUnknown) Fail("carry unknown");
    Const(0);
    return;
  }
  UseFlags();
  switch(flags)
  {
    case Flags::Add: Get(FA); Get(FB); Byte(0x6A); Get(FA); Byte(0x49); break;
    case Flags::Sub: Get(FA); Get(FB); Byte(0x49); break;
    case Flags::Adc: // bit 32 of the sum
      Get(FA); Byte(0xAD); Get(FB); Byte(0xAD); Byte(0x7C); Get(FC); Byte(0xAD); Byte(0x7C);
      Byte(0x42); S64(32); Byte(0x88); Byte(0xA7);
      break;
    case Flags::Sbb:
      Get(FA); Byte(0xAD); Get(FB); Byte(0xAD); Get(FC); Byte(0xAD); Byte(0x7C); Byte(0x54);
      break;
    default: Const(0); break;
  }
}

bool WasmBlock::Condition(const int cc)
{
  const int kind = cc & 0xE;
  if(kind == X86_CC_B) Carry(false);
  else
  {
    if(flags == Flags::Unknown || (flags == Flags::Zero && kind != X86_CC_Z) || kind == X86_CC_P) { Fail("condition on flags the last operation did not produce"); return false; }
    UseFlags();
    const bool bSub = (flags == Flags::Sub);
    switch(kind)
    {
      case X86_CC_O: Overflow(); break;
      case X86_CC_Z: Zero(); break;
      case X86_CC_S: Sign(); break;
      case X86_CC_BE: if(bSub && !bCarryInLocal) { Get(FA); Get(FB); Byte(0x4D); } else { Carry(false); Zero(); Byte(0x72); } break;
      case X86_CC_L: if(bSub) { Get(FA); Get(FB); Byte(0x48); } else { Sign(); Overflow(); Byte(0x73); } break;
      default: if(bSub) { Get(FA); Get(FB); Byte(0x4C); } else { Sign(); Overflow(); Byte(0x73); Zero(); Byte(0x72); } break;
    }
  }
  if(cc & 1) Byte(0x45);
  return !failReason;
}

template<class L, class R> void WasmBlock::Binary(const Op op, L left, R right, const bool bFlags)
{
  static const uint8_t opcodes[] = { 0x6A, 0x6A, 0x6B, 0x6B, 0x71, 0x72, 0x73, 0x6B, 0x71 };
  const bool bCarryIn = (op == Op::Adc || op == Op::Sbb);
  if(!bFlags)
  {
    if(bCarryIn || op == Op::Cmp || op == Op::Test) Fail("flag-dependent op on a sub-register");
    left(); right(); Byte(opcodes[(int)op]);
    FlagsUnknown();
    return;
  }

  // The carry in is worked out from the previous operation's operands, before they go.
  if(bCarryIn) { Carry(false); Set(T2); }
  producer = (int)producerUsed.size();
  producerUsed.push_back(false);
  const bool bLogic = (op == Op::And || op == Op::Or || op == Op::Xor || op == Op::Test);
  if(!bLogic)
  {
    StartOptional();
    left(); Set(FA); right(); Set(FB);
    if(bCarryIn) { Get(T2); Set(FC); }
    EndOptional();
  }
  if(op != Op::Cmp)
  {
    left(); right(); Byte(opcodes[(int)op]);
    if(bCarryIn) { Get(T2); Byte(opcodes[(int)op]); }
    if(bLogic) { StartOptional(); Tee(FR); EndOptional(); }
  }
  SetFlags(op == Op::Add ? Flags::Add : op == Op::Adc ? Flags::Adc : op == Op::Sbb ? Flags::Sbb : bLogic ? Flags::Logic : Flags::Sub);
}

void WasmBlock::BinaryRR(const Op op, const x86Reg regD, const x86Reg regS)
{
  const Operand d = Decode(regD), s = Decode(regS);
  if(op == Op::Xor && regD == regS && d.Is32()) // clears the register
    Binary(op, [&]{ Const(0); }, [&]{ Const(0); }, true);
  else
    Binary(op, [&]{ Read(d); }, [&]{ Read(s); }, d.Is32());
  if(op == Op::Test) Byte(0x1A); else if(op != Op::Cmp) Write(d);
}

void WasmBlock::BinaryIR(const Op op, const intptr_t imm, const x86Reg regD)
{
  const Operand d = Decode(regD);
  const uint32_t value = (uint32_t)imm;
  Binary(op, [&]{ Read(d); }, [&]{ Const(value); }, d.Is32());
  if(op == Op::Test) Byte(0x1A); else if(op != Op::Cmp) Write(d);
}

void WasmBlock::BinaryMR(const Op op, const x86Reg regD, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp)
{
  const Operand d = Decode(regD);
  Load(d.bits / 8, Address(b, i, s, disp));
  Set(T1);
  Binary(op, [&]{ Read(d); }, [&]{ Get(T1); }, d.Is32());
  if(op == Op::Test) Byte(0x1A); else if(op != Op::Cmp) Write(d);
}

void WasmBlock::BinaryRM(const Op op, const x86Reg regS, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp)
{
  const Operand r = Decode(regS);
  const uint32_t offset = Address(b, i, s, disp);
  Tee(AD); Load(r.bits / 8, offset); Set(T0);
  if(op == Op::Cmp || op == Op::Test) { Fail("CMPRM"); return; }
  Binary(op, [&]{ Get(T0); }, [&]{ Read(r); }, r.Is32());
  Set(T1); Get(AD); Get(T1); Store(r.bits / 8, offset);
}

void WasmBlock::BinaryIM(const Op op, const int32 imm, const x86MemPtr p, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp)
{
  if(p == x86MemPtr::x86MemPtr_qword || op == Op::Cmp || op == Op::Test) { Fail("BinaryIM form"); return; }
  const int size = SizeOf(p);
  const uint32_t offset = Address(b, i, s, disp);
  Tee(AD); Load(size, offset); Set(T0);
  Binary(op, [&]{ Get(T0); }, [&]{ Const((uint32_t)imm); }, size == 4);
  Set(T1); Get(AD); Get(T1); Store(size, offset);
}

// --- The primitives ---

void WasmBlock::LoadBankPtr(const uintptr_t table)
{
  // ebx is the bank number times four, and pointers here are four bytes
  Get(3); Load(4, (uint32_t)table); Set(3);
}

void WasmBlock::RETN(uint16) { Byte(0x0F); }

void WasmBlock::CALLI(const uintptr_t offset, uint16)
{
  // A C++ function's address is its number in the core's table, which the
  // block's module imports. The type has to be the function's own.
  const bool bVoid = (offset == (uintptr_t)_LoadPixelAbsolute || offset == (uintptr_t)_LoadPixelZAbsolute ||
    offset == (uintptr_t)_StorePixelAbsolute || offset == (uintptr_t)_StorePixelZAbsolute);
  Get(1); Get(2); Const((uint32_t)offset);
  Byte(0x11); U32(bVoid ? WASM_TYPE_HELPER_VOID : WASM_TYPE_HELPER_VALUE); Byte(0);
  if(!bVoid) Set(0);
  FlagsUnknown();
}

void WasmBlock::MOVRR(const x86Reg d, const x86Reg s) { Read(Decode(s)); Write(Decode(d)); }
void WasmBlock::MOVZXRR(const x86Reg d, const x86Reg s) { Read(Decode(s)); Write(Decode(d)); }

void WasmBlock::MOVIR(const intptr_t imm, const x86Reg d)
{
  Const((uint32_t)imm); Write(Decode(d));
}

void WasmBlock::MOVIR_Ptr(const uintptr_t addr, const x86Reg regD)
{
  const Operand d = Decode(regD);
  const uint32_t a = (uint32_t)addr;
  Const(a); Write(d);
  if(d.reg == 6 || d.reg == 7) { bKnown[d.reg] = true; known[d.reg] = a; }
}

void WasmBlock::MOVMR(const x86Reg regD, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp)
{
  const Operand d = Decode(regD);
  Load(d.bits / 8, Address(b, i, s, disp));
  Write(d);
}

void WasmBlock::MOVRM(const x86Reg regS, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp)
{
  const Operand r = Decode(regS);
  const uint32_t offset = Address(b, i, s, disp);
  if(r.shift) Read(r); else Get(r.reg);
  Store(r.bits / 8, offset);
}

void WasmBlock::MOVZXMR(const x86Reg d, const x86MemPtr p, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp)
{
  Load(SizeOf(p), Address(b, i, s, disp));
  Write(Decode(d));
}

void WasmBlock::MOVIM(const int32 imm, const x86MemPtr p, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp)
{
  if(p == x86MemPtr::x86MemPtr_qword) { Fail("MOVIM qword"); return; }
  const uint32_t offset = Address(b, i, s, disp);
  Const((uint32_t)imm);
  Store(SizeOf(p), offset);
}

void WasmBlock::LEA(const x86Reg d, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp)
{
  const uint32_t offset = Address(b, i, s, disp);
  if(offset) { Const(offset); Byte(0x6A); }
  Write(Decode(d));
}

void WasmBlock::BSWAP(const x86Reg reg)
{
  const int r = Decode(reg).reg;
  Get(r); Const(8); Byte(0x77); Const(0x00FF00FF); Byte(0x71);
  Get(r); Const(24); Byte(0x77); Const(0xFF00FF00); Byte(0x71);
  Byte(0x72); Set(r);
}

void WasmBlock::ADDRR64(const x86Reg d, const x86Reg s)
{
  Read(Decode(d)); Read(Decode(s)); Byte(0x6A); Write(Decode(d));
  FlagsUnknown();
}

void WasmBlock::NEGR(const x86Reg reg)
{
  const Operand r = Decode(reg);
  Binary(Op::Sub, [&]{ Const(0); }, [&]{ Read(r); }, true);
  Write(r);
}

void WasmBlock::NOTR(const x86Reg reg) { const Operand r = Decode(reg); Read(r); Const(~0u); Byte(0x73); Write(r); }

void WasmBlock::IMULRRR(const x86Reg d, const x86Reg s) { Read(Decode(d)); Read(Decode(s)); Byte(0x6C); Write(Decode(d)); FlagsUnknown(); }
void WasmBlock::IMULIRR(const x86Reg d, const int32 imm, const x86Reg s) { Read(Decode(s)); Const((uint32_t)imm); Byte(0x6C); Write(Decode(d)); FlagsUnknown(); }

void WasmBlock::IMULRR(const x86Reg s)
{
  Get(0); Byte(0xAC); Read(Decode(s)); Byte(0xAC); Byte(0x7E); Tee(L0);
  Byte(0xA7); Set(0);
  Get(L0); Byte(0x42); S64(32); Byte(0x88); Byte(0xA7); Set(2);
  FlagsUnknown();
}

void WasmBlock::IMULMR(const x86MemPtr p, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp)
{
  if(p != x86MemPtr::x86MemPtr_dword) { Fail("IMULMR size"); return; }
  Load(4, Address(b, i, s, disp)); Byte(0xAC); Get(0); Byte(0xAC); Byte(0x7E); Tee(L0);
  Byte(0xA7); Set(0);
  Get(L0); Byte(0x42); S64(32); Byte(0x88); Byte(0xA7); Set(2);
  FlagsUnknown();
}

static uint8_t ShiftOpcode(const WasmBlock::Shift kind)
{
  switch(kind)
  {
    case WasmBlock::Shift::Shl: return 0x74;
    case WasmBlock::Shift::Sar: return 0x75;
    case WasmBlock::Shift::Shr: return 0x76;
    case WasmBlock::Shift::Rol: return 0x77;
    default: return 0x78;
  }
}

void WasmBlock::ShiftImm(const Shift kind, const x86Reg regD, const uint32 raw)
{
  const Operand d = Decode(regD);
  const uint32 n = raw & 31;
  if(!n) return;
  if(!d.Is32() && (kind == Shift::Rol || kind == Shift::Ror)) { Fail("rotate of a sub-register"); return; }
  Read(d, kind == Shift::Sar); Const(n); Byte(ShiftOpcode(kind)); Write(d);
  FlagsUnknown();
}

void WasmBlock::ShiftCL(const Shift kind, const x86Reg regD)
{
  const Operand d = Decode(regD);
  if(!d.Is32() && (kind == Shift::Rol || kind == Shift::Ror)) { Fail("rotate of a sub-register"); return; }
  Read(d, kind == Shift::Sar); Get(1); Byte(ShiftOpcode(kind)); Write(d);
  FlagsUnknown();
}

void WasmBlock::SHLRM(const x86MemPtr p, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp)
{
  if(p == x86MemPtr::x86MemPtr_qword) { Fail("SHLRM qword"); return; }
  const int size = SizeOf(p);
  const uint32_t offset = Address(b, i, s, disp);
  Tee(AD); Get(AD); Load(size, offset); Get(1); Byte(0x74); Store(size, offset);
  FlagsUnknown();
}

void WasmBlock::RCRIR(const x86Reg regD, const uint8 shift)
{
  const Operand d = Decode(regD);
  const uint32 n = shift & 31;
  if(!d.Is32()) { Fail("RCRIR sub-register"); return; }
  if(!n) return;
  Carry(true); Set(CY);
  Read(d); Set(T0);
  Get(T0); Const(n); Byte(0x76);
  Get(CY); Const(32 - n); Byte(0x74); Byte(0x72);
  if(n > 1) { Get(T0); Const(33 - n); Byte(0x74); Byte(0x72); }
  Write(d);
  Get(T0); Const(n - 1); Byte(0x76); Const(1); Byte(0x71); Set(CY);
  bCarryInLocal = true; // the other flags stay as they were
}

void WasmBlock::DoubleShift(const bool bLeft, const x86Reg regD, const x86Reg regS, const int count)
{
  const Operand d = Decode(regD), s = Decode(regS);
  if(!d.Is32() || !s.Is32()) { Fail("double shift of a sub-register"); return; }
  // high:low, shifted, on 64 bits
  Read(bLeft ? d : s); Byte(0xAD); Byte(0x42); S64(32); Byte(0x86);
  Read(bLeft ? s : d); Byte(0xAD); Byte(0x84);
  if(count >= 0) { Byte(0x42); S64(count); } else { Get(1); Const(31); Byte(0x71); Byte(0xAD); }
  Byte(bLeft ? 0x86 : 0x88);
  if(bLeft) { Byte(0x42); S64(32); Byte(0x88); }
  Byte(0xA7); Write(d);
  FlagsUnknown();
}

void WasmBlock::BSRRR(const x86Reg regD, const x86Reg regS)
{
  const Operand d = Decode(regD), s = Decode(regS);
  producer = (int)producerUsed.size();
  producerUsed.push_back(false);
  StartOptional(); Read(s); Set(FR); EndOptional();
  Read(d); Const(31); Read(s); Byte(0x67); Byte(0x6B); Read(s); Byte(0x45); Byte(0x1B); Write(d);
  SetFlags(Flags::Zero);
}

void WasmBlock::SetCC(const int cc, const x86Reg reg)
{
  Operand r = Decode(reg);
  if(r.bits != 8) { r.bits = 8; r.shift = 0; }
  if(Condition(cc)) Write(r);
}

void WasmBlock::CMov(const int cc, const x86Reg regD, const x86Reg regS)
{
  const Operand d = Decode(regD), s = Decode(regS);
  if(!d.Is32() || !s.Is32()) { Fail("CMOVcc sub-register"); return; }
  Read(s); Read(d);
  if(!Condition(cc)) return;
  Byte(0x1B); Write(d);
}

// --- Vectors ---

void WasmBlock::VecLoad(const uint32_t opcode, const x86Reg d, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp)
{
  const uint32_t offset = Address(b, i, s, disp);
  Simd(opcode); Byte(0); U32(offset); Set(Vec(d));
}

void WasmBlock::VecStore(const uint32_t opcode, const x86Reg r, const uintptr_t b, const x86IndexReg i, const x86ScaleVal s, const int32 disp)
{
  const uint32_t offset = Address(b, i, s, disp);
  Get(Vec(r)); Simd(opcode); Byte(0); U32(offset);
  if(opcode != 0x0B) Byte(0); // lane 0
}

void WasmBlock::VecBinary(const uint32_t opcode, const x86Reg d, const x86Reg s) { Get(Vec(d)); Get(Vec(s)); Simd(opcode); Set(Vec(d)); }

void WasmBlock::Shuffle(const x86Reg d, const x86Reg s, const uint8_t lanes[4])
{
  Get(Vec(d)); Get(Vec(s)); Simd(0x0D);
  for(int l = 0; l < 4; l++) for(int b = 0; b < 4; b++) Byte(lanes[l] * 4 + b);
  Set(Vec(d));
}

void WasmBlock::SHUFIR(const x86Reg d, const x86Reg s, const uint8 n)
{
  const uint8_t lanes[4] = { (uint8_t)(n & 3), (uint8_t)((n >> 2) & 3), (uint8_t)(4 + ((n >> 4) & 3)), (uint8_t)(4 + ((n >> 6) & 3)) };
  Shuffle(d, s, lanes);
}

void WasmBlock::PHADDDRR(const x86Reg d, const x86Reg s)
{
  static const uint8_t even[4] = { 0, 2, 4, 6 }, odd[4] = { 1, 3, 5, 7 };
  Get(Vec(d)); Get(Vec(s)); Simd(0x0D);
  for(int l = 0; l < 4; l++) for(int b = 0; b < 4; b++) Byte(even[l] * 4 + b);
  Get(Vec(d)); Get(Vec(s)); Simd(0x0D);
  for(int l = 0; l < 4; l++) for(int b = 0; b < 4; b++) Byte(odd[l] * 4 + b);
  Simd(0xAE); Set(Vec(d));
}

void WasmBlock::MOVDRR(const x86Reg d, const x86Reg s)
{
  Simd(0x0C); for(int i = 0; i < 16; i++) Byte(0);
  Read(Decode(s)); Simd(0x1C); Byte(0); Set(Vec(d));
}

void WasmBlock::MOVDRR2(const x86Reg d, const x86Reg s) { Get(Vec(s)); Simd(0x1B); Byte(0); Write(Decode(d)); }

void WasmBlock::PSRADIR(const x86Reg d, const uint8 n) { if(n) { Get(Vec(d)); Const(n > 31 ? 31 : n); Simd(0xAC); Set(Vec(d)); } }

void WasmBlock::PSLDIR(const x86Reg d, const uint8 n)
{
  if(n > 31) { Simd(0x0C); for(int i = 0; i < 16; i++) Byte(0); Set(Vec(d)); }
  else if(n) { Get(Vec(d)); Const(n); Simd(0xAB); Set(Vec(d)); }
}

void WasmBlock::PSLDRR(const x86Reg d, const x86Reg s)
{
  Get(Vec(s)); Simd(0x1B); Byte(0); Set(T0);
  Get(Vec(d)); Get(T0); Simd(0xAB);
  Simd(0x0C); for(int i = 0; i < 16; i++) Byte(0);
  Get(T0); Const(32); Byte(0x49); Byte(0x1B); Set(Vec(d));
}
#endif
