// The X86Emit_* primitives as WebAssembly, for the core built as WebAssembly
// itself (USE_WASM_JIT, see docs/wasm-port.md). WasmBlock takes the calls the
// handlers make while a block is compiled and builds the body of a
// WebAssembly function that does the same. Addresses are those of the core's
// own memory, which the block shares.
#ifndef WASM_EMIT_H
#define WASM_EMIT_H
#ifdef USE_WASM_JIT

#include "basetypes.h"
#include "X86EmitTypes.h"
#include <cstdint>
#include <string>
#include <vector>

// Function types a block's module declares, for its calls into the core.
enum { WASM_TYPE_BLOCK, WASM_TYPE_HELPER_VALUE, WASM_TYPE_HELPER_VOID };

class WasmBlock
{
public:
  void Begin();
  // The finished function body (locals, code, end), empty if it failed.
  std::vector<uint8_t> End();
  const char *FailReason() const { return failReason; }

  void Unsupported(const char *what) { Fail(what); }

  void BindLabel(uint32 index);
  void LoadBankPtr(uintptr_t table);

  void PUSHAD() {}
  void POPAD() {}
  void RETN(uint16 = 0);
  void CALLI(uintptr_t offset, uint16);
  void JMPI_Label(uint32 label);
  void JCC_Label(int8 cc, uint32 label);

  void MOVRR(x86Reg d, x86Reg s);
  void MOVRR64(x86Reg d, x86Reg s) { MOVRR(d, s); }
  void MOVZXRR(x86Reg d, x86Reg s);
  void MOVIR(intptr_t imm, x86Reg d);
  void MOVIR_Ptr(uintptr_t addr, x86Reg d);
  void MOVMR(x86Reg d, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp);
  void MOVRM(x86Reg r, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp);
  void MOVZXMR(x86Reg d, x86MemPtr p, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp);
  void MOVIM(int32 imm, x86MemPtr p, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp);
  void LEA(x86Reg d, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp);
  void BSWAP(x86Reg r);

#define WASM_BINARY(NAME, OP) \
  void NAME##RR(x86Reg d, x86Reg s) { BinaryRR(OP, d, s); } \
  void NAME##IR(intptr_t imm, x86Reg d) { BinaryIR(OP, imm, d); } \
  void NAME##MR(x86Reg d, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp) { BinaryMR(OP, d, b, i, s, disp); } \
  void NAME##RM(x86Reg r, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp) { BinaryRM(OP, r, b, i, s, disp); } \
  void NAME##IM(int32 imm, x86MemPtr p, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp) { BinaryIM(OP, imm, p, b, i, s, disp); }
  enum class Op { Add, Adc, Sub, Sbb, And, Or, Xor, Cmp, Test };
  WASM_BINARY(ADD, Op::Add) WASM_BINARY(ADC, Op::Adc) WASM_BINARY(SUB, Op::Sub) WASM_BINARY(SBB, Op::Sbb)
  WASM_BINARY(AND, Op::And) WASM_BINARY(OR, Op::Or) WASM_BINARY(XOR, Op::Xor) WASM_BINARY(CMP, Op::Cmp) WASM_BINARY(TEST, Op::Test)
#undef WASM_BINARY
  void ADDRR64(x86Reg d, x86Reg s);
  void NEGR(x86Reg r);
  void NOTR(x86Reg r);
  void INCR(x86Reg r) { BinaryIR(Op::Add, 1, r); bCarryKnown = false; }
  void DECR(x86Reg r) { BinaryIR(Op::Sub, 1, r); bCarryKnown = false; }

  void IMULRRR(x86Reg d, x86Reg s);
  void IMULIRR(x86Reg d, int32 imm, x86Reg s);
  void IMULRR(x86Reg s);
  void IMULMR(x86MemPtr p, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp);

  enum class Shift { Shl, Shr, Sar, Rol, Ror };
  void SHLIR(x86Reg d, uint8 n) { ShiftImm(Shift::Shl, d, n); }
  void SHRIR(x86Reg d, uint8 n) { ShiftImm(Shift::Shr, d, n); }
  void SARIR(x86Reg d, uint8 n) { ShiftImm(Shift::Sar, d, n); }
  void ROLIR(x86Reg d, uint8 n) { ShiftImm(Shift::Rol, d, n); }
  void RORIR(x86Reg d, uint8 n) { ShiftImm(Shift::Ror, d, n); }
  void SHLRR(x86Reg d) { ShiftCL(Shift::Shl, d); }
  void SHRRR(x86Reg d) { ShiftCL(Shift::Shr, d); }
  void SARRR(x86Reg d) { ShiftCL(Shift::Sar, d); }
  void ROLRR(x86Reg d) { ShiftCL(Shift::Rol, d); }
  void RORRR(x86Reg d) { ShiftCL(Shift::Ror, d); }
  void SHLRM(x86MemPtr p, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp);
  void RCRIR(x86Reg d, uint8 n);
  void SHLDRRR(x86Reg d, x86Reg s) { DoubleShift(true, d, s, -1); }
  void SHRDRRR(x86Reg d, x86Reg s) { DoubleShift(false, d, s, -1); }
  void SHLDIRR(x86Reg d, x86Reg s, uint8 n) { if(n & 31) DoubleShift(true, d, s, n & 31); }
  void SHRDIRR(x86Reg d, x86Reg s, uint8 n) { if(n & 31) DoubleShift(false, d, s, n & 31); }
  void BSRRR(x86Reg d, x86Reg s);

#define WASM_CC(NAME, CC) \
  void SET##NAME##R(x86Reg r) { SetCC(CC, r); } \
  void CMOV##NAME##RR(x86Reg d, x86Reg s) { CMov(CC, d, s); }
  WASM_CC(O, X86_CC_O) WASM_CC(NO, X86_CC_NO) WASM_CC(B, X86_CC_B) WASM_CC(NB, X86_CC_NB)
  WASM_CC(Z, X86_CC_Z) WASM_CC(NZ, X86_CC_NZ) WASM_CC(BE, X86_CC_BE) WASM_CC(NBE, X86_CC_NBE)
  WASM_CC(S, X86_CC_S) WASM_CC(NS, X86_CC_NS) WASM_CC(L, X86_CC_L) WASM_CC(NL, X86_CC_NL)
  WASM_CC(LE, X86_CC_LE) WASM_CC(NLE, X86_CC_NLE)
#undef WASM_CC

  void MOVDQUMR(x86Reg d, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp) { VecLoad(0x00, d, b, i, s, disp); }
  void MOVQMR(x86Reg d, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp) { VecLoad(0x5D, d, b, i, s, disp); }
  void MOVSSMR(x86Reg d, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp) { VecLoad(0x5C, d, b, i, s, disp); }
  void MOVDQURM(x86Reg r, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp) { VecStore(0x0B, r, b, i, s, disp); }
  void MOVQRM(x86Reg r, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp) { VecStore(0x5B, r, b, i, s, disp); }
  void MOVDRM(x86Reg r, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp) { VecStore(0x5A, r, b, i, s, disp); }
  void MOVDRR(x86Reg d, x86Reg s);
  void MOVDRR2(x86Reg d, x86Reg s);
  void PANDRR(x86Reg d, x86Reg s) { VecBinary(0x4E, d, s); }
  void PADDRR(x86Reg d, x86Reg s) { VecBinary(0xAE, d, s); }
  void PSUBDRR(x86Reg d, x86Reg s) { VecBinary(0xB1, d, s); }
  void PMULLDRR(x86Reg d, x86Reg s) { VecBinary(0xB5, d, s); }
  void PSHUFBRR(x86Reg d, x86Reg s) { VecBinary(0x0E, d, s); }
  void PHADDDRR(x86Reg d, x86Reg s);
  void UNPCKLRR(x86Reg d, x86Reg s) { static const uint8_t l[4] = { 0, 4, 1, 5 }; Shuffle(d, s, l); }
  void MOVLHRR(x86Reg d, x86Reg s) { static const uint8_t l[4] = { 0, 1, 4, 5 }; Shuffle(d, s, l); }
  void PSRADIR(x86Reg d, uint8 n);
  void PSLDIR(x86Reg d, uint8 n);
  void PSLDRR(x86Reg d, x86Reg s);
  void SHUFIR(x86Reg d, x86Reg s, uint8 n);

private:
  struct Operand { int reg; int bits; int shift; bool Is32() const { return bits == 32; } };
  // A run of code; code kept only if somebody reads the flags it saves; the
  // place a label is bound; or a jump to one.
  struct Segment
  {
    enum Kind { Code, SavesFlags, Bind, Jump, JumpIf } kind;
    std::vector<uint8_t> bytes;
    std::vector<uint32_t> locals;  // offsets in 'bytes' that hold a local's number
    int id;                        // SavesFlags: the producer; the others: the label
  };
  enum class Flags { Unknown, Add, Adc, Sub, Sbb, Logic, Zero };

  void Fail(const char *why) { if(!failReason) failReason = why; }
  Operand Decode(x86Reg r);
  int Vec(x86Reg r);

  Segment &Out();
  void Byte(uint8_t b) { Out().bytes.push_back(b); }
  void U32(uint32_t v);
  void S64(int64_t v);
  void Const(uint32_t v) { Byte(0x41); S64((int32_t)v); }
  void Local(uint8_t opcode, int local);
  void Get(int local) { Local(0x20, local); }
  void Set(int local) { Local(0x21, local); }
  void Tee(int local) { Local(0x22, local); }
  void Simd(uint32_t opcode) { Byte(0xFD); U32(opcode); }
  void StartOptional();
  void EndOptional() { bNewSegment = true; }

  void Read(const Operand &r, bool bSigned = false);
  void Write(const Operand &r);   // from the stack
  uint32_t Address(uintptr_t base, x86IndexReg index, x86ScaleVal scale, int32 disp); // base on the stack; returns the static offset
  void MemOp(uint8_t opcode, uint32_t offset) { Byte(opcode); Byte(0); U32(offset); }
  void Load(int size, uint32_t offset) { MemOp(size == 1 ? 0x2D : size == 2 ? 0x2F : 0x28, offset); }
  void Store(int size, uint32_t offset) { MemOp(size == 1 ? 0x3A : size == 2 ? 0x3B : 0x36, offset); }

  // Operands already in T0 and T1 or readable by the callbacks; leaves the result on the stack.
  template<class L, class R> void Binary(Op op, L left, R right, bool bFlags);
  void BinaryRR(Op op, x86Reg d, x86Reg s);
  void BinaryIR(Op op, intptr_t imm, x86Reg d);
  void BinaryMR(Op op, x86Reg d, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp);
  void BinaryRM(Op op, x86Reg r, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp);
  void BinaryIM(Op op, int32 imm, x86MemPtr p, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp);

  void FlagsUnknown() { flags = Flags::Unknown; bCarryKnown = bCarryInLocal = false; producer = -1; }
  void SetFlags(Flags f) { flags = f; bCarryKnown = (f != Flags::Zero); bCarryInLocal = false; }
  void UseFlags() { if(producer >= 0) producerUsed[producer] = true; }
  bool Condition(int cc);  // 0 or 1 on the stack
  void Carry(bool bZeroIfUnknown);
  void Zero();
  void Sign();
  void Overflow();
  void Result();

  void SetCC(int cc, x86Reg r);
  void CMov(int cc, x86Reg d, x86Reg s);
  void ShiftImm(Shift kind, x86Reg d, uint32 n);
  void ShiftCL(Shift kind, x86Reg d);
  void DoubleShift(bool bLeft, x86Reg d, x86Reg s, int count);
  void VecLoad(uint32_t opcode, x86Reg d, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp);
  void VecStore(uint32_t opcode, x86Reg r, uintptr_t b, x86IndexReg i, x86ScaleVal s, int32 disp);
  void VecBinary(uint32_t opcode, x86Reg d, x86Reg s);
  void Shuffle(x86Reg d, x86Reg s, const uint8_t lanes[4]);
  int LabelFor(uint32 index);

  std::vector<Segment> segments;
  bool bNewSegment = true;
  const char *failReason = nullptr;
  std::vector<bool> producerUsed;
  int producer = -1;
  Flags flags = Flags::Unknown;
  bool bCarryKnown = false, bCarryInLocal = false;
  int labels[64];
  bool labelBound[64];
  int numLabels = 0;
  bool bKnown[8];          // the register holds a constant address (esi and edi do)
  uint32_t known[8];
};

#endif
#endif
