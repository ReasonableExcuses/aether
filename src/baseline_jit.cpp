#include "aether/baseline_jit.h"

extern "C" uint64_t Aether_ToBoolean(uint64_t raw_bits) {
    return aether::TaggedValue(raw_bits).ToBoolean() ? 1ULL : 0ULL;
}

namespace aether {

bool BaselineJIT::CanCompile(const BytecodeArray& bytecode) {
    const auto& code = bytecode.Code();
    size_t pc = 0;
    while (pc < code.size()) {
        Opcode op = static_cast<Opcode>(code[pc++]);
        switch (op) {
            case Opcode::LdaZero:
            case Opcode::LdaUndefined:
            case Opcode::LdaNull:
            case Opcode::LdaTrue:
            case Opcode::LdaFalse:
            case Opcode::LdaEmpty:
            case Opcode::LogicalNot:
            case Opcode::Negate:
            case Opcode::BitwiseNot:
            case Opcode::TestNull:
            case Opcode::TestUndefined:
            case Opcode::ToNumber:
            case Opcode::ToNumeric:
            case Opcode::Inc:
            case Opcode::Dec:
            case Opcode::Debugger:
            case Opcode::Return:
                break;
            case Opcode::LdaSmi:
                pc += 4;
                break;
            case Opcode::LdaConstant:
                pc += 2;
                break;
            case Opcode::Star:
            case Opcode::Ldar:
                pc += 1;
                break;
            case Opcode::Mov:
                pc += 2;
                break;
            case Opcode::Add:
            case Opcode::Sub:
            case Opcode::Mul:
            case Opcode::Div:
            case Opcode::Mod:
                pc += 3;
                break;
            case Opcode::AddSmi:
            case Opcode::SubSmi:
            case Opcode::MulSmi:
            case Opcode::DivSmi:
            case Opcode::ModSmi:
                pc += 6;
                break;
            case Opcode::BitwiseAndSmi:
            case Opcode::BitwiseOrSmi:
            case Opcode::BitwiseXorSmi:
                pc += 4;
                break;
            case Opcode::ShiftLeftSmi:
            case Opcode::ShiftRightSmi:
            case Opcode::ShiftRightUnsignedSmi:
                pc += 1;
                break;
            case Opcode::BitwiseAnd:
            case Opcode::BitwiseOr:
            case Opcode::BitwiseXor:
            case Opcode::ShiftLeft:
            case Opcode::ShiftRight:
            case Opcode::ShiftRightUnsigned:
            case Opcode::TestLessThan:
            case Opcode::TestLessThanOrEqual:
            case Opcode::TestGreaterThan:
            case Opcode::TestGreaterThanOrEqual:
            case Opcode::TestEqual:
            case Opcode::TestStrictEqual:
            case Opcode::TestNotEqual:
            case Opcode::TestStrictNotEqual:
                pc += 1;
                break;
            case Opcode::Jump:
            case Opcode::JumpIfTrue:
            case Opcode::JumpIfFalse:
            case Opcode::JumpIfNotNullish:
            case Opcode::JumpIfNullish:
            case Opcode::JumpIfUndefined:
            case Opcode::JumpIfNotUndefined:
            case Opcode::JumpIfNull:
            case Opcode::JumpIfNotNull:
                pc += 4;
                break;
            default:
                return false;
        }
    }
    return true;
}

std::unique_ptr<ExecutableMemory> BaselineJIT::Compile(const BytecodeArray& bytecode) {
    if (!CanCompile(bytecode)) {
        return nullptr;
    }

    MacroAssembler masm;
    size_t stack_frame_size = (bytecode.RegisterCount() + 4) * 8;
    masm.Prologue(stack_frame_size);

    // Initialize parameters into virtual register slots
    for (uint32_t i = 0; i < bytecode.ParameterCount(); ++i) {
        // Missing arguments are represented as undefined.  Check the
        // argument count before touching the caller-owned argument vector.
        JITLabel missing_parameter;
        JITLabel parameter_ready;
        masm.CmpRegImm32(kJITArg1Reg, static_cast<int32_t>(i + 1));
        masm.Jcc(Condition::Less, missing_parameter);
        masm.MovMemToReg(X86Reg::RAX, kJITArg0Reg, static_cast<int32_t>(i * 8));
        masm.Jmp(parameter_ready);
        masm.Bind(missing_parameter);
        masm.MovRegImm64(X86Reg::RAX, TaggedValue::Undefined().RawBits());
        masm.Bind(parameter_ready);
        masm.MovRegToMem(X86Reg::RBP, GetRegisterOffset(static_cast<uint8_t>(i)), X86Reg::RAX);
    }

    // Mark bytecode offsets targeted by branches so peepholes never skip a label.
    const auto& code = bytecode.Code();
    std::vector<uint8_t> is_jump_target(code.size() + 1, 0);
    {
        size_t scan = 0;
        while (scan < code.size()) {
            Opcode sop = static_cast<Opcode>(code[scan++]);
            switch (sop) {
                case Opcode::LdaZero: case Opcode::LdaUndefined: case Opcode::LdaNull:
                case Opcode::LdaTrue: case Opcode::LdaFalse: case Opcode::LdaEmpty:
                case Opcode::LogicalNot: case Opcode::Negate: case Opcode::BitwiseNot:
                case Opcode::TestNull: case Opcode::TestUndefined:
                case Opcode::ToNumber: case Opcode::ToNumeric:
                case Opcode::Inc: case Opcode::Dec: case Opcode::Debugger: case Opcode::Return:
                    break;
                case Opcode::LdaSmi: case Opcode::BitwiseAndSmi: case Opcode::BitwiseOrSmi: case Opcode::BitwiseXorSmi:
                    scan += 4; break;
                case Opcode::LdaConstant: case Opcode::Mov:
                    scan += 2; break;
                case Opcode::Star: case Opcode::Ldar:
                case Opcode::ShiftLeftSmi: case Opcode::ShiftRightSmi: case Opcode::ShiftRightUnsignedSmi:
                case Opcode::BitwiseAnd: case Opcode::BitwiseOr: case Opcode::BitwiseXor:
                case Opcode::ShiftLeft: case Opcode::ShiftRight: case Opcode::ShiftRightUnsigned:
                case Opcode::TestLessThan: case Opcode::TestLessThanOrEqual:
                case Opcode::TestGreaterThan: case Opcode::TestGreaterThanOrEqual:
                case Opcode::TestEqual: case Opcode::TestStrictEqual:
                case Opcode::TestNotEqual: case Opcode::TestStrictNotEqual:
                    scan += 1; break;
                case Opcode::Add: case Opcode::Sub: case Opcode::Mul: case Opcode::Div: case Opcode::Mod:
                    scan += 3; break;
                case Opcode::AddSmi: case Opcode::SubSmi: case Opcode::MulSmi: case Opcode::DivSmi: case Opcode::ModSmi:
                    scan += 6; break;
                case Opcode::Jump: case Opcode::JumpIfTrue: case Opcode::JumpIfFalse:
                case Opcode::JumpIfNotNullish: case Opcode::JumpIfNullish:
                case Opcode::JumpIfUndefined: case Opcode::JumpIfNotUndefined:
                case Opcode::JumpIfNull: case Opcode::JumpIfNotNull: {
                    int32_t offset = static_cast<int32_t>(code[scan] | (code[scan + 1] << 8) | (code[scan + 2] << 16) | (code[scan + 3] << 24));
                    scan += 4;
                    int64_t target = static_cast<int64_t>(scan) + offset;
                    if (target >= 0 && static_cast<size_t>(target) <= code.size()) {
                        is_jump_target[static_cast<size_t>(target)] = 1;
                    }
                    break;
                }
                default:
                    break;
            }
        }
    }
    auto next_is_or_zero = [&](size_t off) -> bool {
        if (off + 5 > code.size() || is_jump_target[off]) return false;
        if (static_cast<Opcode>(code[off]) != Opcode::BitwiseOrSmi) return false;
        int32_t imm = static_cast<int32_t>(code[off + 1] | (code[off + 2] << 8) | (code[off + 3] << 16) | (code[off + 4] << 24));
        return imm == 0;
    };

    // Label per bytecode offset
    std::vector<JITLabel> labels(code.size() + 1);
    JITLabel deopt_bailout_label;

    size_t pc = 0;

    while (pc < code.size()) {
        masm.Bind(labels[pc]);
        Opcode op = static_cast<Opcode>(code[pc++]);

        switch (op) {
            case Opcode::LdaZero: {
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::FromSmi(0).RawBits());
                break;
            }
            case Opcode::LdaSmi: {
                int32_t imm = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::FromSmi(imm).RawBits());
                break;
            }
            case Opcode::LdaTrue: {
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::True().RawBits());
                break;
            }
            case Opcode::LdaFalse: {
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::False().RawBits());
                break;
            }
            case Opcode::LdaEmpty: {
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::Empty().RawBits());
                break;
            }
            case Opcode::LdaUndefined: {
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::Undefined().RawBits());
                break;
            }
            case Opcode::LdaNull: {
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::Null().RawBits());
                break;
            }
            case Opcode::LdaConstant: {
                uint16_t idx = code[pc] | (code[pc + 1] << 8);
                pc += 2;
                const auto& c = bytecode.Constants()[idx];
                if (!c.IsHeapObject()) {
                    masm.MovRegImm64(X86Reg::RAX, c.RawBits());
                } else {
                    const TaggedValue* cell_ptr = &bytecode.Constants()[idx];
                    masm.MovRegImm64(X86Reg::RAX, reinterpret_cast<uint64_t>(cell_ptr));
                    masm.MovMemToReg(X86Reg::RAX, X86Reg::RAX, 0);
                }
                break;
            }
            case Opcode::Star: {
                uint8_t reg = code[pc++];
                masm.MovRegToMem(X86Reg::RBP, GetRegisterOffset(reg), X86Reg::RAX);
                break;
            }
            case Opcode::Ldar: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RAX, X86Reg::RBP, GetRegisterOffset(reg));
                break;
            }
            case Opcode::Mov: {
                uint8_t src = code[pc++];
                uint8_t dst = code[pc++];
                masm.MovMemToReg(X86Reg::RAX, X86Reg::RBP, GetRegisterOffset(src));
                masm.MovRegToMem(X86Reg::RBP, GetRegisterOffset(dst), X86Reg::RAX);
                break;
            }
            case Opcode::Add: {
                uint8_t reg = code[pc++];
                pc += 2; // slot
                const bool wrap_i32 = next_is_or_zero(pc);
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.Movsxd(X86Reg::R8, X86Reg::RCX);
                masm.AddRegReg32(X86Reg::RDX, X86Reg::R8);
                if (wrap_i32) {
                    pc += 5; // fuse exact ES2024 ToInt32((int32+int32)|0)
                } else {
                    masm.Jcc(Condition::Overflow, deopt_bailout_label);
                }
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::Sub: {
                uint8_t reg = code[pc++];
                pc += 2;
                const bool wrap_i32 = next_is_or_zero(pc);
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.Movsxd(X86Reg::R8, X86Reg::RCX);
                masm.SubRegReg32(X86Reg::RDX, X86Reg::R8);
                if (wrap_i32) {
                    pc += 5; // fuse exact ES2024 ToInt32((int32-int32)|0)
                } else {
                    masm.Jcc(Condition::Overflow, deopt_bailout_label);
                }
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::Mul: {
                uint8_t reg = code[pc++];
                pc += 2;
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.Movsxd(X86Reg::R8, X86Reg::RCX);
                masm.ImulRegReg32(X86Reg::RDX, X86Reg::R8);
                masm.Jcc(Condition::Overflow, deopt_bailout_label);
                // In ECMAScript, 0 * negative produces -0.0, which cannot be represented as Smi
                masm.CmpRegImm32(X86Reg::RDX, 0);
                JITLabel not_zero_prod;
                masm.Jcc(Condition::NotEqual, not_zero_prod);
                masm.MovRegReg32(X86Reg::R8, X86Reg::RAX);
                masm.OrRegReg32(X86Reg::R8, X86Reg::RCX);
                masm.CmpRegImm32(X86Reg::R8, 0);
                masm.Jcc(Condition::Less, deopt_bailout_label);
                masm.Bind(not_zero_prod);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::Div: {
                uint8_t reg = code[pc++];
                pc += 2;
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RCX);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::Equal, deopt_bailout_label);
                masm.Movsxd(X86Reg::RAX, X86Reg::RAX);
                // In ECMAScript, 0 / negative produces -0.0, which cannot be represented as Smi
                masm.CmpRegImm32(X86Reg::RAX, 0);
                JITLabel not_zero_div;
                masm.Jcc(Condition::NotEqual, not_zero_div);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::Less, deopt_bailout_label);
                masm.Bind(not_zero_div);
                masm.CmpRegImm32(X86Reg::RAX, static_cast<int32_t>(0x80000000));
                JITLabel not_min;
                masm.Jcc(Condition::NotEqual, not_min);
                masm.CmpRegImm32(X86Reg::RDX, -1);
                masm.Jcc(Condition::Equal, deopt_bailout_label);
                masm.Bind(not_min);
                masm.Cdq();
                masm.IdivReg32(X86Reg::RCX);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::NotEqual, deopt_bailout_label);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RAX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::Mod: {
                uint8_t reg = code[pc++];
                pc += 2;
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RCX);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::Equal, deopt_bailout_label);
                masm.Movsxd(X86Reg::RAX, X86Reg::RAX);
                // x86 idiv faults for INT32_MIN % -1.  Deopt so the
                // interpreter can produce ECMAScript's numeric result.
                masm.CmpRegImm32(X86Reg::RDX, -1);
                JITLabel safe_mod;
                masm.Jcc(Condition::NotEqual, safe_mod);
                masm.CmpRegImm32(X86Reg::RAX, static_cast<int32_t>(0x80000000));
                masm.Jcc(Condition::Equal, deopt_bailout_label);
                masm.Bind(safe_mod);
                masm.Cdq();
                masm.IdivReg32(X86Reg::RCX);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::BitwiseAnd: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.AndRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::BitwiseOr: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::BitwiseXor: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.XorRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::ShiftLeft: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.ShlRegCl(X86Reg::RDX);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::ShiftRight: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.SarRegCl(X86Reg::RDX);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::ShiftRightUnsigned: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.ShrRegCl(X86Reg::RDX);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::Less, deopt_bailout_label);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::AddSmi: {
                int32_t imm = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                pc += 2;
                const bool wrap_i32 = next_is_or_zero(pc);
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.AddRegImm32(X86Reg::RDX, imm);
                if (wrap_i32) {
                    pc += 5;
                } else {
                    masm.Jcc(Condition::Overflow, deopt_bailout_label);
                }
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::SubSmi: {
                int32_t imm = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                pc += 2;
                const bool wrap_i32 = next_is_or_zero(pc);
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.SubRegImm32(X86Reg::RDX, imm);
                if (wrap_i32) {
                    pc += 5;
                } else {
                    masm.Jcc(Condition::Overflow, deopt_bailout_label);
                }
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::MulSmi: {
                int32_t imm = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                pc += 2;
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.MovRegImm32(X86Reg::R8, imm);
                masm.ImulRegReg32(X86Reg::RDX, X86Reg::R8);
                masm.Jcc(Condition::Overflow, deopt_bailout_label);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                JITLabel not_zero_prod_smi;
                masm.Jcc(Condition::NotEqual, not_zero_prod_smi);
                masm.MovRegReg32(X86Reg::R8, X86Reg::RAX);
                masm.OrRegImm32(X86Reg::R8, imm);
                masm.CmpRegImm32(X86Reg::R8, 0);
                masm.Jcc(Condition::Less, deopt_bailout_label);
                masm.Bind(not_zero_prod_smi);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::DivSmi: {
                int32_t imm = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                pc += 2;
                if (imm == 0) {
                    masm.Jmp(deopt_bailout_label);
                    break;
                }
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RAX, X86Reg::RAX);
                masm.CmpRegImm32(X86Reg::RAX, 0);
                JITLabel not_zero_div_smi;
                masm.Jcc(Condition::NotEqual, not_zero_div_smi);
                if (imm < 0) {
                    masm.Jmp(deopt_bailout_label);
                }
                masm.Bind(not_zero_div_smi);
                masm.CmpRegImm32(X86Reg::RAX, static_cast<int32_t>(0x80000000));
                JITLabel not_min_smi;
                masm.Jcc(Condition::NotEqual, not_min_smi);
                if (imm == -1) {
                    masm.Jmp(deopt_bailout_label);
                }
                masm.Bind(not_min_smi);
                masm.Cdq();
                masm.MovRegImm32(X86Reg::RCX, imm);
                masm.IdivReg32(X86Reg::RCX);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::NotEqual, deopt_bailout_label);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RAX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::ModSmi: {
                int32_t imm = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                pc += 2;
                if (imm == 0) {
                    masm.Jmp(deopt_bailout_label);
                    break;
                }
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RAX, X86Reg::RAX);
                if (imm == -1) {
                    masm.CmpRegImm32(X86Reg::RAX, static_cast<int32_t>(0x80000000));
                    masm.Jcc(Condition::Equal, deopt_bailout_label);
                }
                masm.Cdq();
                masm.MovRegImm32(X86Reg::RCX, imm);
                masm.IdivReg32(X86Reg::RCX);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::BitwiseAndSmi: {
                int32_t imm = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.AndRegImm32(X86Reg::RAX, imm);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::BitwiseOrSmi: {
                int32_t imm = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.OrRegImm32(X86Reg::RAX, imm);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::BitwiseXorSmi: {
                int32_t imm = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.XorRegImm32(X86Reg::RAX, imm);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::ShiftLeftSmi: {
                uint8_t imm = code[pc++];
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.ShlRegImm8(X86Reg::RDX, static_cast<uint8_t>(imm & 0x1F));
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::ShiftRightSmi: {
                uint8_t imm = code[pc++];
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.SarRegImm8(X86Reg::RDX, static_cast<uint8_t>(imm & 0x1F));
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::ShiftRightUnsignedSmi: {
                uint8_t imm = code[pc++];
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.ShrRegImm8(X86Reg::RDX, static_cast<uint8_t>(imm & 0x1F));
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::Less, deopt_bailout_label);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::TestLessThan: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.Movsxd(X86Reg::R8, X86Reg::RCX);
                masm.CmpRegReg(X86Reg::RDX, X86Reg::R8);
                JITLabel is_true;
                JITLabel done;
                masm.Jcc(Condition::Less, is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::False().RawBits());
                masm.Jmp(done);
                masm.Bind(is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::True().RawBits());
                masm.Bind(done);
                break;
            }
            case Opcode::TestLessThanOrEqual: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.Movsxd(X86Reg::R8, X86Reg::RCX);
                masm.CmpRegReg(X86Reg::RDX, X86Reg::R8);
                JITLabel is_true;
                JITLabel done;
                masm.Jcc(Condition::LessOrEqual, is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::False().RawBits());
                masm.Jmp(done);
                masm.Bind(is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::True().RawBits());
                masm.Bind(done);
                break;
            }
            case Opcode::TestGreaterThan: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.Movsxd(X86Reg::R8, X86Reg::RCX);
                masm.CmpRegReg(X86Reg::RDX, X86Reg::R8);
                JITLabel is_true;
                JITLabel done;
                masm.Jcc(Condition::Greater, is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::False().RawBits());
                masm.Jmp(done);
                masm.Bind(is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::True().RawBits());
                masm.Bind(done);
                break;
            }
            case Opcode::TestGreaterThanOrEqual: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.Movsxd(X86Reg::R8, X86Reg::RCX);
                masm.CmpRegReg(X86Reg::RDX, X86Reg::R8);
                JITLabel is_true;
                JITLabel done;
                masm.Jcc(Condition::GreaterOrEqual, is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::False().RawBits());
                masm.Jmp(done);
                masm.Bind(is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::True().RawBits());
                masm.Bind(done);
                break;
            }
            case Opcode::TestEqual:
            case Opcode::TestStrictEqual: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                JITLabel is_true;
                JITLabel done;
                masm.Jcc(Condition::Equal, is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::False().RawBits());
                masm.Jmp(done);
                masm.Bind(is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::True().RawBits());
                masm.Bind(done);
                break;
            }
            case Opcode::TestNotEqual:
            case Opcode::TestStrictNotEqual: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetRegisterOffset(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, deopt_bailout_label);
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                JITLabel is_true;
                JITLabel done;
                masm.Jcc(Condition::NotEqual, is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::False().RawBits());
                masm.Jmp(done);
                masm.Bind(is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::True().RawBits());
                masm.Bind(done);
                break;
            }
            case Opcode::TestNull: {
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Null().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                JITLabel is_true;
                JITLabel done;
                masm.Jcc(Condition::Equal, is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::False().RawBits());
                masm.Jmp(done);
                masm.Bind(is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::True().RawBits());
                masm.Bind(done);
                break;
            }
            case Opcode::TestUndefined: {
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Undefined().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                JITLabel is_true;
                JITLabel done;
                masm.Jcc(Condition::Equal, is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::False().RawBits());
                masm.Jmp(done);
                masm.Bind(is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::True().RawBits());
                masm.Bind(done);
                break;
            }
            case Opcode::Jump: {
                int32_t offset = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                size_t target_pc = pc + offset;
                masm.Jmp(labels[target_pc]);
                break;
            }
            case Opcode::JumpIfTrue: {
                int32_t offset = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                size_t target_pc = pc + offset;
                // Preserve accumulator in RBX (callee-saved)
                masm.MovRegReg(X86Reg::RBX, X86Reg::RAX);
                masm.MovRegReg(kJITArg0Reg, X86Reg::RAX);
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_ToBoolean));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                // RAX has boolean result (0 or 1). Move to RCX, restore original acc into RAX.
                masm.MovRegReg(X86Reg::RCX, X86Reg::RAX);
                masm.MovRegReg(X86Reg::RAX, X86Reg::RBX);
                // Check if result was truthy (RCX != 0)
                masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                masm.Jcc(Condition::NotEqual, labels[target_pc]);
                break;
            }
            case Opcode::JumpIfFalse: {
                int32_t offset = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                size_t target_pc = pc + offset;
                // Preserve accumulator in RBX (callee-saved)
                masm.MovRegReg(X86Reg::RBX, X86Reg::RAX);
                masm.MovRegReg(kJITArg0Reg, X86Reg::RAX);
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_ToBoolean));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                // RAX has boolean result (0 or 1). Move to RCX, restore original acc into RAX.
                masm.MovRegReg(X86Reg::RCX, X86Reg::RAX);
                masm.MovRegReg(X86Reg::RAX, X86Reg::RBX);
                // Check if result was falsy (RCX == 0)
                masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, labels[target_pc]);
                break;
            }
            case Opcode::JumpIfNotNullish: {
                int32_t offset = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                size_t target_pc = pc + offset;
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Null().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, labels[pc]);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Undefined().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::NotEqual, labels[target_pc]);
                break;
            }
            case Opcode::JumpIfNullish: {
                int32_t offset = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                size_t target_pc = pc + offset;
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Null().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, labels[target_pc]);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Undefined().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, labels[target_pc]);
                break;
            }
            case Opcode::JumpIfUndefined: {
                int32_t offset = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                size_t target_pc = pc + offset;
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Undefined().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, labels[target_pc]);
                break;
            }
            case Opcode::JumpIfNotUndefined: {
                int32_t offset = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                size_t target_pc = pc + offset;
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Undefined().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::NotEqual, labels[target_pc]);
                break;
            }
            case Opcode::JumpIfNull: {
                int32_t offset = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                size_t target_pc = pc + offset;
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Null().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, labels[target_pc]);
                break;
            }
            case Opcode::JumpIfNotNull: {
                int32_t offset = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                size_t target_pc = pc + offset;
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Null().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::NotEqual, labels[target_pc]);
                break;
            }
            case Opcode::LogicalNot: {
                masm.MovRegReg(kJITArg0Reg, X86Reg::RAX);
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_ToBoolean));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                // RAX now has boolean result (0 or 1).
                // If it was truthy (RAX != 0), output False. If falsy (RAX == 0), output True.
                masm.TestRegReg(X86Reg::RAX, X86Reg::RAX);
                JITLabel was_truthy;
                JITLabel done;
                masm.Jcc(Condition::NotEqual, was_truthy);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::True().RawBits());
                masm.Jmp(done);
                masm.Bind(was_truthy);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::False().RawBits());
                masm.Bind(done);
                break;
            }
            case Opcode::Negate: {
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::Equal, deopt_bailout_label);
                masm.NegReg32(X86Reg::RDX);
                masm.Jcc(Condition::Overflow, deopt_bailout_label);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::BitwiseNot: {
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.NotReg32(X86Reg::RDX);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::ToNumber:
            case Opcode::ToNumeric: {
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                break;
            }
            case Opcode::Inc: {
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.MovRegImm32(X86Reg::R8, 1);
                masm.AddRegReg32(X86Reg::RDX, X86Reg::R8);
                masm.Jcc(Condition::Overflow, deopt_bailout_label);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::Dec: {
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.MovRegImm32(X86Reg::R8, 1);
                masm.SubRegReg32(X86Reg::RDX, X86Reg::R8);
                masm.Jcc(Condition::Overflow, deopt_bailout_label);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::Debugger: {
                break;
            }
            case Opcode::Return: {
                masm.Epilogue();
                break;
            }
            default:
                break;
        }
    }

    masm.Epilogue();

    // Deoptimization Bailout Stub
    masm.Bind(deopt_bailout_label);
    masm.MovRegImm64(X86Reg::RAX, TaggedValue::Empty().RawBits());
    masm.Epilogue();

    return std::make_unique<ExecutableMemory>(masm.Code());
}

} // namespace aether
