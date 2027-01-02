#ifndef AETHER_ASSEMBLER_H
#define AETHER_ASSEMBLER_H

#include "aether/common.h"
#include <vector>
#include <cstdint>
#include <cassert>
#include <memory>

namespace aether {

enum class X86Reg : uint8_t {
    RAX = 0,
    RCX = 1,
    RDX = 2,
    RBX = 3,
    RSP = 4,
    RBP = 5,
    RSI = 6,
    RDI = 7,
    R8  = 8,
    R9  = 9,
    R10 = 10,
    R11 = 11,
    R12 = 12,
    R13 = 13,
    R14 = 14,
    R15 = 15
};

#if defined(_WIN32)
inline constexpr X86Reg kJITArg0Reg = X86Reg::RCX;
inline constexpr X86Reg kJITArg1Reg = X86Reg::RDX;
inline constexpr X86Reg kJITArg2Reg = X86Reg::R8;
inline constexpr X86Reg kJITArg3Reg = X86Reg::R9;
#else
inline constexpr X86Reg kJITArg0Reg = X86Reg::RDI;
inline constexpr X86Reg kJITArg1Reg = X86Reg::RSI;
inline constexpr X86Reg kJITArg2Reg = X86Reg::RDX;
inline constexpr X86Reg kJITArg3Reg = X86Reg::RCX;
#endif

enum class Condition : uint8_t {
    Overflow            = 0x80, // jo
    NotOverflow         = 0x81, // jno
    Below               = 0x82, // jb  (unsigned <)
    AboveOrEqual        = 0x83, // jae (unsigned >=)
    Equal               = 0x84, // je
    NotEqual            = 0x85, // jne
    BelowOrEqual        = 0x86, // jbe (unsigned <=)
    Above               = 0x87, // ja  (unsigned >)
    Parity              = 0x8A, // jp  (NaN)
    NotParity           = 0x8B, // jnp
    Less                = 0x8C, // jl
    LessOrEqual         = 0x8E, // jle
    Greater             = 0x8F, // jg
    GreaterOrEqual      = 0x8D  // jge
};

struct JITLabel {
    int32_t offset{-1};
    std::vector<size_t> unresolved_branches;
};

/**
 * @brief Executable memory buffer managing native machine code with W^X safety.
 */
class ExecutableMemory {
public:
    explicit ExecutableMemory(const std::vector<uint8_t>& machine_code);
    ~ExecutableMemory();

    const void* CodeAddress() const noexcept { return address_; }
    size_t Size() const noexcept { return size_; }

    int32_t AddressByteOffset() const noexcept {
        return static_cast<int32_t>(reinterpret_cast<const char*>(&address_) - reinterpret_cast<const char*>(this));
    }

    template <typename Signature>
    Signature AsFunction() const noexcept {
        return reinterpret_cast<Signature>(address_);
    }

private:
    void* address_{nullptr};
    size_t size_{0};
};

/**
 * @brief x86-64 MacroAssembler emitting native machine code instructions.
 */
class MacroAssembler {
public:
    MacroAssembler() = default;

    // Control and Frame
    void Prologue(size_t stack_frame_size);
    void Epilogue();

    // Data Transfer
    void MovRegImm64(X86Reg dst, uint64_t imm);
    void MovRegReg(X86Reg dst, X86Reg src);
    void MovRegReg32(X86Reg dst, X86Reg src);
    void MovMemToReg(X86Reg dst, X86Reg base, int32_t disp);
    void MovzxByteMemToReg(X86Reg dst, X86Reg base, int32_t disp);
    void MovRegToMem(X86Reg base, int32_t disp, X86Reg src);
    void LeaMemToReg(X86Reg dst, X86Reg base, int32_t disp);

    // SSE2 Scalar Double
    void MovqXmmReg(uint8_t xmm, X86Reg src);
    void MovqRegXmm(X86Reg dst, uint8_t xmm);
    void Movsd(uint8_t dst, uint8_t src);
    void MovsdMemToXmm(uint8_t xmm, X86Reg base, int32_t disp);
    void MovsdXmmToMem(X86Reg base, int32_t disp, uint8_t xmm);
    void Addsd(uint8_t dst, uint8_t src);
    void Subsd(uint8_t dst, uint8_t src);
    void Mulsd(uint8_t dst, uint8_t src);
    void Divsd(uint8_t dst, uint8_t src);
    void Sqrtsd(uint8_t dst, uint8_t src);
    void Cvtsi2sd(uint8_t xmm, X86Reg src);
    void Ucomisd(uint8_t a, uint8_t b);

    // Arithmetic & Logic (64-bit)
    void AddRegReg(X86Reg dst, X86Reg src);
    void SubRegReg(X86Reg dst, X86Reg src);
    void ImulRegReg(X86Reg dst, X86Reg src);
    void AndRegReg(X86Reg dst, X86Reg src);
    void OrRegReg(X86Reg dst, X86Reg src);
    void XorRegReg(X86Reg dst, X86Reg src);

    // Arithmetic & Logic (32-bit unboxed)
    void AddRegReg32(X86Reg dst, X86Reg src);
    void SubRegReg32(X86Reg dst, X86Reg src);
    void ImulRegReg32(X86Reg dst, X86Reg src);
    void AndRegReg32(X86Reg dst, X86Reg src);
    void OrRegReg32(X86Reg dst, X86Reg src);
    void XorRegReg32(X86Reg dst, X86Reg src);
    void NegReg32(X86Reg dst);
    void NotReg32(X86Reg dst);
    void ShlRegImm8(X86Reg dst, uint8_t imm);
    void SarRegImm8(X86Reg dst, uint8_t imm);
    void ShlRegCl(X86Reg dst);
    void SarRegCl(X86Reg dst);
    void ShrRegCl(X86Reg dst);
    void AddRegImm32(X86Reg dst, int32_t imm);
    void SubRegImm32(X86Reg dst, int32_t imm);
    void AndRegImm32(X86Reg dst, uint32_t imm);
    void OrRegImm32(X86Reg dst, uint32_t imm);
    void XorRegImm32(X86Reg dst, uint32_t imm);
    void MovRegImm32(X86Reg dst, uint32_t imm);
    void Cdq();
    void IdivReg32(X86Reg src);

    // Smi Unboxing & Fast Arithmetic (32-bit sign extension)
    void Movsxd(X86Reg dst, X86Reg src);
    void ShrRegImm8(X86Reg dst, uint8_t imm);
    void TestSmiAndBranchIfNot(X86Reg reg, JITLabel& label);

    // Comparisons
    void CmpRegReg(X86Reg r1, X86Reg r2);
    void CmpRegReg32(X86Reg r1, X86Reg r2);
    void CmpRegImm32(X86Reg r, int32_t imm);
    void CmpRegImm64(X86Reg r, int32_t imm);
    void TestRegReg(X86Reg r1, X86Reg r2);

    // Branching & Labels
    void Jmp(JITLabel& label);
    void Jcc(Condition cond, JITLabel& label);
    void Bind(JITLabel& label);
    void CallReg(X86Reg reg);
    void CallLabel(JITLabel& label);

    // Stack Adjustment
    void SubRspImm32(int32_t imm);
    void AddRspImm32(int32_t imm);

    // Utilities
    size_t CurrentOffset() const noexcept { return code_.size(); }
    const std::vector<uint8_t>& Code() const noexcept { return code_; }

    void Emit8(uint8_t byte) { code_.push_back(byte); }
    void Emit32(uint32_t u32);
    void Emit64(uint64_t u64);

private:
    void EmitRex(bool w, X86Reg r, X86Reg b);
    void EmitModRM(uint8_t mod, X86Reg reg, X86Reg rm);

    std::vector<uint8_t> code_;
};

} // namespace aether

#endif // AETHER_ASSEMBLER_H
