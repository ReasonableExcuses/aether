#include "aether/baseline_jit.h"
#include "aether/heap_object.h"
#include "aether/gc.h"
#include <cstddef>

extern "C" uint64_t Aether_ToBoolean(uint64_t raw_bits) {
    return aether::TaggedValue(raw_bits).ToBoolean() ? 1ULL : 0ULL;
}
extern "C" uint64_t Aether_JIT_LdaGlobal(const uint64_t* name_cell);
extern "C" uint64_t Aether_JIT_Call(uint64_t callee_raw, const uint64_t* args_ptr, uint32_t count);
extern "C" uint64_t Aether_JIT_CallMethod(uint64_t callee_raw, uint64_t receiver_raw, const uint64_t* args_ptr, uint32_t count);
extern "C" uint64_t Aether_JIT_Construct(uint64_t ctor_raw, const uint64_t* args_ptr, uint32_t count);
extern "C" uint64_t Aether_JIT_AddString(uint64_t lhs_raw, uint64_t rhs_raw);
extern "C" void* Aether_JIT_CurrentEnv();
extern "C" void* Aether_JIT_CurrentEnvPtr();
extern "C" uint64_t Aether_JIT_CurrentThis();
extern "C" uint64_t Aether_JIT_TryPromoteTier2(const aether::BytecodeArray* bc);
extern "C" void* Aether_JIT_GetProtoCleanTable();
extern "C" const void* Aether_JIT_GetProtoAttrEpochPtr();
extern "C" void* Aether_JIT_GetGlobalICTable();
extern "C" const void* Aether_JIT_GetGlobalObjectSlot();
extern "C" const void* Aether_JIT_GetCurrentRealmPtr();
extern "C" const uint64_t* Aether_JIT_GetMathSqrtSlot();
extern "C" const uint64_t* Aether_JIT_GetArrayPushSlot();
extern "C" void* Aether_JIT_GetFastAllocState();
extern "C" uint64_t Aether_JIT_LdaCurrentContextSlot(uint32_t slot);
extern "C" uint64_t Aether_JIT_StaCurrentContextSlot(uint32_t slot, uint64_t val_raw);
extern "C" uint64_t Aether_JIT_LdaContextSlot(uint32_t depth, uint32_t slot);
extern "C" uint64_t Aether_JIT_CreateObject();
extern "C" uint64_t Aether_JIT_CreateEmptyArray();
extern "C" uint64_t Aether_JIT_LdaNamed(const aether::BytecodeArray* bc, uint64_t obj_raw, uint32_t name_and_slot);
extern "C" uint64_t Aether_JIT_StaNamed(const aether::BytecodeArray* bc, uint64_t obj_raw, uint32_t name_and_slot, uint64_t val_raw);
extern "C" uint64_t Aether_JIT_LdaKeyed(uint64_t obj_raw, uint64_t key_raw);
extern "C" uint64_t Aether_JIT_StaKeyed(uint64_t obj_raw, uint64_t key_raw, uint64_t val_raw);

namespace {
void ScanBytecodeTraits(const aether::BytecodeArray& bc, bool& uses_ctx, bool& uses_this) {
    uses_ctx = false;
    uses_this = false;
    const auto& code = bc.Code();
    size_t s = 0;
    while (s < code.size()) {
        aether::Opcode op = static_cast<aether::Opcode>(code[s++]);
        switch (op) {
            case aether::Opcode::LdaCurrentContextSlot:
            case aether::Opcode::StaCurrentContextSlot:
                uses_ctx = true;
                s += 2;
                break;
            case aether::Opcode::LdaContextSlot:
            case aether::Opcode::StaContextSlot:
                uses_ctx = true;
                s += 3;
                break;
            case aether::Opcode::LdaThis:
                uses_this = true;
                break;
            case aether::Opcode::LdaZero: case aether::Opcode::LdaUndefined: case aether::Opcode::LdaNull:
            case aether::Opcode::LdaTrue: case aether::Opcode::LdaFalse: case aether::Opcode::LdaEmpty:
            case aether::Opcode::LogicalNot: case aether::Opcode::Negate: case aether::Opcode::BitwiseNot:
            case aether::Opcode::TestNull: case aether::Opcode::TestUndefined:
            case aether::Opcode::ToNumber: case aether::Opcode::ToNumeric:
            case aether::Opcode::Inc: case aether::Opcode::Dec: case aether::Opcode::Debugger:
            case aether::Opcode::CreateObject: case aether::Opcode::CreateEmptyArrayLiteral:
            case aether::Opcode::Return:
                break;
            case aether::Opcode::LdaSmi: case aether::Opcode::BitwiseAndSmi:
            case aether::Opcode::BitwiseOrSmi: case aether::Opcode::BitwiseXorSmi:
                s += 4; break;
            case aether::Opcode::LdaConstant: case aether::Opcode::LdaGlobal: case aether::Opcode::Mov:
                s += 2; break;
            case aether::Opcode::LdaNamed: case aether::Opcode::StaNamed:
            case aether::Opcode::Call: case aether::Opcode::Construct:
                s += 5; break;
            case aether::Opcode::CallMethod:
                s += 6; break;
            case aether::Opcode::LdaKeyed: case aether::Opcode::StaKeyed:
                s += 4; break;
            case aether::Opcode::Star: case aether::Opcode::Ldar:
            case aether::Opcode::ShiftLeftSmi: case aether::Opcode::ShiftRightSmi:
            case aether::Opcode::ShiftRightUnsignedSmi:
            case aether::Opcode::BitwiseAnd: case aether::Opcode::BitwiseOr: case aether::Opcode::BitwiseXor:
            case aether::Opcode::ShiftLeft: case aether::Opcode::ShiftRight: case aether::Opcode::ShiftRightUnsigned:
            case aether::Opcode::TestLessThan: case aether::Opcode::TestLessThanOrEqual:
            case aether::Opcode::TestGreaterThan: case aether::Opcode::TestGreaterThanOrEqual:
            case aether::Opcode::TestEqual: case aether::Opcode::TestStrictEqual:
            case aether::Opcode::TestNotEqual: case aether::Opcode::TestStrictNotEqual:
                s += 1; break;
            case aether::Opcode::Add: case aether::Opcode::Sub: case aether::Opcode::Mul:
            case aether::Opcode::Div: case aether::Opcode::Mod:
                s += 3; break;
            case aether::Opcode::AddSmi: case aether::Opcode::SubSmi: case aether::Opcode::MulSmi:
            case aether::Opcode::DivSmi: case aether::Opcode::ModSmi:
                s += 6; break;
            case aether::Opcode::Jump: case aether::Opcode::JumpIfTrue: case aether::Opcode::JumpIfFalse:
            case aether::Opcode::JumpIfNotNullish: case aether::Opcode::JumpIfNullish:
            case aether::Opcode::JumpIfUndefined: case aether::Opcode::JumpIfNotUndefined:
            case aether::Opcode::JumpIfNull: case aether::Opcode::JumpIfNotNull:
                s += 4; break;
            default:
                // Unknown opcode conservatively marked as using context so we never skip env setup.
                uses_ctx = true;
                return;
        }
    }
}

bool CanInlineSmallCallee(const aether::BytecodeArray& bc, bool allow_this, uint32_t& out_max_ic_slot) {
    out_max_ic_slot = 0;
    const auto& code = bc.Code();
    if (code.empty() || code.size() > 160) return false;
    if (bc.RegisterCount() > 16 || bc.ParameterCount() > 16) return false;
    const uint32_t rc = bc.RegisterCount();
    std::vector<uint8_t> boundary(code.size() + 1, 0);
    std::vector<size_t> jump_targets;
    size_t s = 0;
    while (s < code.size()) {
        boundary[s] = 1;
        aether::Opcode op = static_cast<aether::Opcode>(code[s++]);
        switch (op) {
            case aether::Opcode::LdaZero:
            case aether::Opcode::LdaTrue:
            case aether::Opcode::LdaFalse:
            case aether::Opcode::LdaUndefined:
            case aether::Opcode::LdaNull:
            case aether::Opcode::CreateEmptyArrayLiteral:
            case aether::Opcode::Return:
            case aether::Opcode::LogicalNot:
            case aether::Opcode::Negate:
                break;
            case aether::Opcode::LdaThis:
                if (!allow_this) return false;
                break;
            case aether::Opcode::Ldar:
            case aether::Opcode::Star:
                if (s + 1 > code.size() || code[s] >= rc) return false;
                s += 1;
                break;
            case aether::Opcode::LdaConstant:
                if (s + 2 > code.size()) return false;
                {
                    uint16_t ci = static_cast<uint16_t>(code[s] | (code[s + 1] << 8));
                    if (ci >= bc.Constants().size()) return false;
                }
                s += 2;
                break;
            case aether::Opcode::Mov:
                if (s + 2 > code.size() || code[s] >= rc || code[s + 1] >= rc) return false;
                s += 2;
                break;
            case aether::Opcode::LdaSmi:
                if (s + 4 > code.size()) return false;
                s += 4;
                break;
            case aether::Opcode::LdaNamed:
            case aether::Opcode::StaNamed: {
                if (s + 5 > code.size() || code[s] >= rc) return false;
                uint16_t ni = static_cast<uint16_t>(code[s + 1] | (code[s + 2] << 8));
                uint16_t si = static_cast<uint16_t>(code[s + 3] | (code[s + 4] << 8));
                if (ni >= bc.Constants().size()) return false;
                if (si > out_max_ic_slot) out_max_ic_slot = si;
                s += 5;
                break;
            }
            case aether::Opcode::Add:
            case aether::Opcode::Sub:
            case aether::Opcode::Mul:
            case aether::Opcode::Div:
                if (s + 3 > code.size() || code[s] >= rc) return false;
                s += 3;
                break;
            case aether::Opcode::AddSmi:
            case aether::Opcode::SubSmi:
            case aether::Opcode::MulSmi:
                if (s + 6 > code.size()) return false;
                s += 6;
                break;
            case aether::Opcode::Jump:
            case aether::Opcode::JumpIfFalse:
            case aether::Opcode::JumpIfTrue: {
                if (s + 4 > code.size()) return false;
                int32_t off = static_cast<int32_t>(
                    static_cast<uint32_t>(code[s]) |
                    (static_cast<uint32_t>(code[s + 1]) << 8) |
                    (static_cast<uint32_t>(code[s + 2]) << 16) |
                    (static_cast<uint32_t>(code[s + 3]) << 24));
                s += 4;
                int64_t tgt = static_cast<int64_t>(s) + off;
                // Strictly forward jumps only (acyclic, guaranteed termination).
                if (tgt <= static_cast<int64_t>(s) || tgt >= static_cast<int64_t>(code.size())) return false;
                jump_targets.push_back(static_cast<size_t>(tgt));
                break;
            }
            default:
                return false;
        }
    }
    if (s != code.size()) return false;
    for (size_t tgt : jump_targets) {
        if (!boundary[tgt]) return false;
    }
    return true;
}

// Helper: emits jump to `target` if `reg` holds an IEEE-754 double (not a NaN-box tag).
// Exact match with TaggedValue::IsDouble(): (raw - kTagBase) >= kTagRange
void EmitJumpIfDouble(aether::MacroAssembler& masm, aether::X86Reg reg, aether::JITLabel& target) {
    using namespace aether;
    masm.MovRegReg(X86Reg::R11, reg);
    masm.ShrRegImm8(X86Reg::R11, 48);
    masm.SubRegImm32(X86Reg::R11, 0x7FF9);
    masm.AndRegImm32(X86Reg::R11, 0xFFFF);
    masm.CmpRegImm32(X86Reg::R11, 7);
    masm.Jcc(Condition::AboveOrEqual, target);
}

// Helper: converts `src_reg` (must be Smi or Double) into `xmm_dst`. Bails if neither.
void EmitLoadAsDouble(aether::MacroAssembler& masm, uint8_t xmm_dst, aether::X86Reg src_reg, aether::JITLabel& bailout) {
    using namespace aether;
    JITLabel is_double, done;
    EmitJumpIfDouble(masm, src_reg, is_double);
    masm.TestSmiAndBranchIfNot(src_reg, bailout);
    masm.Movsxd(X86Reg::R11, src_reg);
    masm.Cvtsi2sd(xmm_dst, X86Reg::R11);
    masm.Jmp(done);
    masm.Bind(is_double);
    masm.MovqXmmReg(xmm_dst, src_reg);
    masm.Bind(done);
}

// Helper: boxes xmm0 into RAX, canonicalizing NaN to TaggedValue::kCanonicalNaN.
void EmitBoxDouble(aether::MacroAssembler& masm) {
    using namespace aether;
    JITLabel is_nan, done;
    masm.Ucomisd(0, 0);
    masm.Jcc(Condition::Parity, is_nan);
    masm.MovqRegXmm(X86Reg::RAX, 0);
    masm.Jmp(done);
    masm.Bind(is_nan);
    masm.MovRegImm64(X86Reg::RAX, TaggedValue::kCanonicalNaN);
    masm.Bind(done);
}
} // namespace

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
            case Opcode::CreateObject:
            case Opcode::CreateEmptyArrayLiteral:
            case Opcode::LdaThis:
            case Opcode::Return:
                break;
            case Opcode::LdaSmi:
                pc += 4;
                break;
            case Opcode::LdaConstant:
            case Opcode::LdaGlobal:
            case Opcode::LdaCurrentContextSlot:
            case Opcode::StaCurrentContextSlot:
                pc += 2;
                break;
            case Opcode::LdaContextSlot:
                pc += 3;
                break;
            case Opcode::LdaNamed:
            case Opcode::StaNamed:
                pc += 5;
                break;
            case Opcode::LdaKeyed:
            case Opcode::StaKeyed:
                pc += 4;
                break;
            case Opcode::Call: {
                // [Op, callee: u8, args_start: u8, count: u8, slot: u16]
                uint8_t count = code[pc + 2];
                if (count > 16) return false;
                pc += 5;
                break;
            }
            case Opcode::Construct: {
                // [Op, ctor: u8, args_start: u8, count: u8, slot: u16]
                uint8_t count = code[pc + 2];
                if (count > 16) return false;
                pc += 5;
                break;
            }
            case Opcode::CallMethod: {
                // [Op, callee: u8, this: u8, args_start: u8, count: u8, slot: u16]
                uint8_t count = code[pc + 3];
                if (count > 16) return false;
                pc += 6;
                break;
            }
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

bool BaselineJIT::CanCompileLoopOSR(const BytecodeArray& bytecode, size_t start_pc, size_t end_pc) {
    const auto& code = bytecode.Code();
    if (start_pc >= end_pc || end_pc > code.size()) return false;
    std::vector<uint8_t> op_boundary(end_pc - start_pc + 1, 0);
    std::vector<size_t> jump_targets;
    size_t pc = start_pc;
    while (pc < end_pc) {
        op_boundary[pc - start_pc] = 1;
        Opcode op = static_cast<Opcode>(code[pc++]);
        switch (op) {
            case Opcode::LdaZero: case Opcode::LdaUndefined: case Opcode::LdaNull:
            case Opcode::LdaTrue: case Opcode::LdaFalse: case Opcode::LdaEmpty:
            case Opcode::LogicalNot: case Opcode::Negate: case Opcode::BitwiseNot:
            case Opcode::TestNull: case Opcode::TestUndefined:
            case Opcode::ToNumber: case Opcode::ToNumeric:
            case Opcode::Inc: case Opcode::Dec: case Opcode::Debugger:
            case Opcode::CreateObject: case Opcode::CreateEmptyArrayLiteral:
                break;
            case Opcode::LdaSmi: case Opcode::BitwiseAndSmi: case Opcode::BitwiseOrSmi: case Opcode::BitwiseXorSmi:
                pc += 4; break;
            case Opcode::LdaConstant: case Opcode::LdaGlobal: case Opcode::LdaCurrentContextSlot: case Opcode::StaCurrentContextSlot: case Opcode::Mov:
                pc += 2; break;
            case Opcode::LdaContextSlot:
                pc += 3; break;
            case Opcode::LdaNamed: case Opcode::StaNamed:
                pc += 5; break;
            case Opcode::LdaKeyed: case Opcode::StaKeyed:
                pc += 4; break;
            case Opcode::Call:
            case Opcode::Construct:
                if (pc + 5 > end_pc || code[pc + 2] > 16) return false;
                pc += 5; break;
            case Opcode::CallMethod:
                if (pc + 6 > end_pc || code[pc + 3] > 16) return false;
                pc += 6; break;
            case Opcode::Star: case Opcode::Ldar:
            case Opcode::ShiftLeftSmi: case Opcode::ShiftRightSmi: case Opcode::ShiftRightUnsignedSmi:
            case Opcode::BitwiseAnd: case Opcode::BitwiseOr: case Opcode::BitwiseXor:
            case Opcode::ShiftLeft: case Opcode::ShiftRight: case Opcode::ShiftRightUnsigned:
            case Opcode::TestLessThan: case Opcode::TestLessThanOrEqual:
            case Opcode::TestGreaterThan: case Opcode::TestGreaterThanOrEqual:
            case Opcode::TestEqual: case Opcode::TestStrictEqual:
            case Opcode::TestNotEqual: case Opcode::TestStrictNotEqual:
                pc += 1; break;
            case Opcode::Add: case Opcode::Sub: case Opcode::Mul: case Opcode::Div: case Opcode::Mod:
                pc += 3; break;
            case Opcode::AddSmi: case Opcode::SubSmi: case Opcode::MulSmi: case Opcode::DivSmi: case Opcode::ModSmi:
                pc += 6; break;
            case Opcode::Jump: case Opcode::JumpIfTrue: case Opcode::JumpIfFalse:
            case Opcode::JumpIfNotNullish: case Opcode::JumpIfNullish:
            case Opcode::JumpIfUndefined: case Opcode::JumpIfNotUndefined:
            case Opcode::JumpIfNull: case Opcode::JumpIfNotNull: {
                if (pc + 4 > end_pc) return false;
                int32_t off = static_cast<int32_t>(
                    static_cast<uint32_t>(code[pc]) |
                    (static_cast<uint32_t>(code[pc + 1]) << 8) |
                    (static_cast<uint32_t>(code[pc + 2]) << 16) |
                    (static_cast<uint32_t>(code[pc + 3]) << 24));
                pc += 4;
                int64_t tgt = static_cast<int64_t>(pc) + off;
                if (tgt < static_cast<int64_t>(start_pc) || tgt > static_cast<int64_t>(end_pc)) return false;
                jump_targets.push_back(static_cast<size_t>(tgt));
                break;
            }
            default:
                return false;
        }
        if (pc > end_pc) return false;
    }
    if (pc != end_pc) return false;
    op_boundary[end_pc - start_pc] = 1;
    for (size_t tgt : jump_targets) {
        if (!op_boundary[tgt - start_pc]) return false;
    }
    return true;
}

static std::unique_ptr<ExecutableMemory> CompileBaselineImpl(const BytecodeArray& bytecode, size_t start_pc, size_t end_pc, bool is_osr) {
    if (!is_osr && !BaselineJIT::CanCompile(bytecode)) {
        return nullptr;
    }
    if (is_osr && !BaselineJIT::CanCompileLoopOSR(bytecode, start_pc, end_pc)) {
        return nullptr;
    }
    const X86Reg reg_base = is_osr ? X86Reg::R14 : X86Reg::RBP;
    auto reg_disp = [is_osr](uint8_t r) -> int32_t {
        return is_osr ? static_cast<int32_t>(r) * 8 : -(56 + (static_cast<int32_t>(r) + 1) * 8);
    };


    // Setup runtime JSFunction/JSObject/FeedbackSlot field offsets for inline GC-safe fast paths
    JSFunction dummy_fn("", static_cast<const BytecodeArray*>(nullptr));
    const int32_t kTypeOffset = dummy_fn.TypeByteOffset();
    const int32_t kShapeOffset = dummy_fn.ShapeByteOffset();
    const int32_t kInObjOffset = dummy_fn.InObjectSlotsByteOffset();
    const int32_t kExtraBitsOffset = dummy_fn.ExtraBitsByteOffset();
    const int32_t kGCMetaOffset = dummy_fn.GCMetadataByteOffset();
    const int32_t kProtoOffset = dummy_fn.PrototypeByteOffset();
    const int32_t kFnDataOffset = dummy_fn.FnDataByteOffset();
    const int32_t kFnDataBcOffset = JSFunction::FunctionDataBytecodeOffset();
    const int32_t kFnDataCtorProtoOffset = JSFunction::FunctionDataCtorPrototypeOffset();
    const int32_t kFnDataInstFieldsOffset = JSFunction::FunctionDataInstanceFieldsOffset();
    const int32_t kFnDataIsGenOffset = JSFunction::FunctionDataIsGeneratorOffset();
    const int32_t kFnDataIsAsyncOffset = JSFunction::FunctionDataIsAsyncOffset();
    const int32_t kFnDataIsArrowOffset = JSFunction::FunctionDataIsArrowOffset();
    const int32_t kBcUniqueIdOffset = bytecode.UniqueIdByteOffset();
    const int32_t kBcTier1RawOffset = bytecode.Tier1RawByteOffset();
    const int32_t kBcTier2RawOffset = bytecode.Tier2RawByteOffset();
    const uint64_t kSelfBytecodeAddr = reinterpret_cast<uint64_t>(&bytecode);

    // Pre-size FeedbackVector once so raw FeedbackSlot* addresses stay stable during execution.
    uint32_t max_ic_slot = 0;
    bool uses_cur_ctx_slot = false;
    bool uses_lda_this = false;
    bool has_alloc_for_env = false;
    size_t max_call_args = 8;
    size_t max_inline_regs = 0;
    {
        const auto& scan_code = bytecode.Code();
        size_t s = start_pc;
        while (s < end_pc) {
            Opcode sop = static_cast<Opcode>(scan_code[s++]);
            switch (sop) {
                case Opcode::LdaCurrentContextSlot:
                case Opcode::StaCurrentContextSlot:
                    uses_cur_ctx_slot = true;
                    s += 2; break;
                case Opcode::LdaThis:
                    uses_lda_this = true;
                    break;
                case Opcode::CreateObject: case Opcode::CreateEmptyArrayLiteral:
                    has_alloc_for_env = true;
                    break;
                case Opcode::LdaNamed: case Opcode::StaNamed: {
                    if (sop == Opcode::StaNamed) has_alloc_for_env = true;
                    uint16_t slot = static_cast<uint16_t>(scan_code[s + 3] | (scan_code[s + 4] << 8));
                    if (slot > max_ic_slot) max_ic_slot = slot;
                    s += 5; break;
                }
                case Opcode::LdaKeyed: case Opcode::StaKeyed:
                    if (sop == Opcode::StaKeyed) has_alloc_for_env = true;
                    s += 4; break;
                case Opcode::Call: {
                    const uint32_t call_pc = static_cast<uint32_t>(s - 1);
                    if (s + 2 < end_pc && scan_code[s + 2] > max_call_args) max_call_args = scan_code[s + 2];
                    BytecodeArray::CallICEntry ic;
                    if (bytecode.LookupCallIC(call_pc, ic) && !ic.is_construct && ic.callee_bc && ic.callee_bc != &bytecode) {
                        uint32_t callee_max_slot = 0;
                        if (CanInlineSmallCallee(*ic.callee_bc, /*allow_this=*/false, callee_max_slot)) {
                            if (ic.callee_bc->RegisterCount() > max_inline_regs) max_inline_regs = ic.callee_bc->RegisterCount();
                            const_cast<BytecodeArray*>(ic.callee_bc)->GetFeedbackVector().EnsureSlotCapacity(callee_max_slot + 1);
                        }
                    }
                    s += 5; break;
                }
                case Opcode::Construct: {
                    const uint32_t call_pc = static_cast<uint32_t>(s - 1);
                    if (s + 2 < end_pc && scan_code[s + 2] > max_call_args) max_call_args = scan_code[s + 2];
                    BytecodeArray::CallICEntry ic;
                    if (bytecode.LookupCallIC(call_pc, ic) && ic.is_construct && ic.callee_bc && ic.callee_bc != &bytecode) {
                        uint32_t callee_max_slot = 0;
                        if (CanInlineSmallCallee(*ic.callee_bc, /*allow_this=*/true, callee_max_slot)) {
                            if (ic.callee_bc->RegisterCount() > max_inline_regs) max_inline_regs = ic.callee_bc->RegisterCount();
                            const_cast<BytecodeArray*>(ic.callee_bc)->GetFeedbackVector().EnsureSlotCapacity(callee_max_slot + 1);
                        }
                    }
                    has_alloc_for_env = true; s += 5; break;
                }
                case Opcode::CallMethod: {
                    const uint32_t call_pc = static_cast<uint32_t>(s - 1);
                    if (s + 3 < end_pc && scan_code[s + 3] > max_call_args) max_call_args = scan_code[s + 3];
                    BytecodeArray::CallICEntry ic;
                    if (bytecode.LookupCallIC(call_pc, ic) && !ic.is_construct && ic.callee_bc && ic.callee_bc != &bytecode) {
                        uint32_t callee_max_slot = 0;
                        if (CanInlineSmallCallee(*ic.callee_bc, /*allow_this=*/true, callee_max_slot)) {
                            if (ic.callee_bc->RegisterCount() > max_inline_regs) max_inline_regs = ic.callee_bc->RegisterCount();
                            const_cast<BytecodeArray*>(ic.callee_bc)->GetFeedbackVector().EnsureSlotCapacity(callee_max_slot + 1);
                        }
                    }
                    has_alloc_for_env = true; s += 6; break;
                }
                case Opcode::LdaSmi: case Opcode::BitwiseAndSmi: case Opcode::BitwiseOrSmi: case Opcode::BitwiseXorSmi: s += 4; break;
                case Opcode::LdaConstant: case Opcode::LdaGlobal: case Opcode::Mov: s += 2; break;
                case Opcode::LdaContextSlot: case Opcode::Add: case Opcode::Sub: case Opcode::Mul: case Opcode::Div: case Opcode::Mod: s += 3; break;
                case Opcode::AddSmi: case Opcode::SubSmi: case Opcode::MulSmi: case Opcode::DivSmi: case Opcode::ModSmi: s += 6; break;
                case Opcode::Star: case Opcode::Ldar: case Opcode::ShiftLeftSmi: case Opcode::ShiftRightSmi: case Opcode::ShiftRightUnsignedSmi:
                case Opcode::BitwiseAnd: case Opcode::BitwiseOr: case Opcode::BitwiseXor: case Opcode::ShiftLeft: case Opcode::ShiftRight:
                case Opcode::ShiftRightUnsigned: case Opcode::TestLessThan: case Opcode::TestLessThanOrEqual:
                case Opcode::TestGreaterThan: case Opcode::TestGreaterThanOrEqual: case Opcode::TestEqual:
                case Opcode::TestStrictEqual: case Opcode::TestNotEqual: case Opcode::TestStrictNotEqual: s += 1; break;
                case Opcode::Jump: case Opcode::JumpIfTrue: case Opcode::JumpIfFalse: case Opcode::JumpIfNotNullish:
                case Opcode::JumpIfNullish: case Opcode::JumpIfUndefined: case Opcode::JumpIfNotUndefined:
                case Opcode::JumpIfNull: case Opcode::JumpIfNotNull: s += 4; break;
                default: break;
            }
        }
    }
    const bool inline_cur_ctx_env = !is_osr && uses_cur_ctx_slot && !has_alloc_for_env;
    alignas(JSArray) char dummy_arr_buf[sizeof(JSArray)]{};
    const int32_t kArrElemsOffset = reinterpret_cast<const JSArray*>(dummy_arr_buf)->ElementsByteOffset();
    alignas(LexicalEnvironment) char dummy_env_buf[sizeof(LexicalEnvironment)]{};
    const int32_t kEnvSlotsOffset = reinterpret_cast<const LexicalEnvironment*>(dummy_env_buf)->SlotsByteOffset();
    const_cast<BytecodeArray&>(bytecode).GetFeedbackVector().EnsureSlotCapacity(max_ic_slot + 1);
    alignas(FeedbackSlot) char dummy_fb_buf[sizeof(FeedbackSlot)]{};
    const auto* dummy_fb = reinterpret_cast<const FeedbackSlot*>(dummy_fb_buf);
    const int32_t kFbStateOff = static_cast<int32_t>(reinterpret_cast<const char*>(&dummy_fb->state) - dummy_fb_buf);
    const int32_t kFbIsProtoOff = static_cast<int32_t>(reinterpret_cast<const char*>(&dummy_fb->is_proto_load) - dummy_fb_buf);
    const int32_t kFbShapeOff = static_cast<int32_t>(reinterpret_cast<const char*>(&dummy_fb->cached_shape) - dummy_fb_buf);
    const int32_t kFbTargetShapeOff = static_cast<int32_t>(reinterpret_cast<const char*>(&dummy_fb->target_shape) - dummy_fb_buf);
    const int32_t kFbSlotOff = static_cast<int32_t>(reinterpret_cast<const char*>(&dummy_fb->cached_slot) - dummy_fb_buf);
    const int32_t kFbInObjOff = static_cast<int32_t>(reinterpret_cast<const char*>(&dummy_fb->cached_in_object) - dummy_fb_buf);
    alignas(ObjectExtraData) char dummy_extra_buf[sizeof(ObjectExtraData)]{};
    const auto* dummy_extra = reinterpret_cast<const ObjectExtraData*>(dummy_extra_buf);
    const int32_t kExtraOolOff = static_cast<int32_t>(reinterpret_cast<const char*>(&dummy_extra->out_of_line_slots) - dummy_extra_buf);
    const int32_t kExtraAccessorsOff = static_cast<int32_t>(reinterpret_cast<const char*>(&dummy_extra->accessors) - dummy_extra_buf);
    const int32_t kExtraDeletedOff = static_cast<int32_t>(reinterpret_cast<const char*>(&dummy_extra->deleted_properties) - dummy_extra_buf);
    static_assert(sizeof(dummy_extra->accessors) == sizeof(void*), "unique_ptr layout");

    MacroAssembler masm;
    // Reserve extra ascending arg buffer at top of frame, plus temps and 8-byte OSR countdown.
    const size_t total_regs = bytecode.RegisterCount() + max_inline_regs;
    const size_t call_arg_area = std::max<size_t>(144, max_call_args * 8 + 72);
    size_t stack_frame_size = ((total_regs + 4) * 8 + call_arg_area + 15) & ~static_cast<size_t>(15);
    const int32_t kOSRCounterOffset = -(56 + static_cast<int32_t>(stack_frame_size) - 8);
    const int32_t kThisSlotOffset = -(56 + static_cast<int32_t>(stack_frame_size) - 16);
    const int32_t kDeoptPcPtrOffset = -(56 + static_cast<int32_t>(stack_frame_size) - 24);
    const int32_t kCallTempOffset = -(56 + static_cast<int32_t>(stack_frame_size) - 32);
    const int32_t kCallTempOffset2 = -(56 + static_cast<int32_t>(stack_frame_size) - 40);
    const int32_t kInlineThisOffset = -(56 + static_cast<int32_t>(stack_frame_size) - 48);
    auto inline_reg_disp = [&](uint8_t r) -> int32_t {
        return -(56 + (static_cast<int32_t>(bytecode.RegisterCount() + r) + 1) * 8);
    };
    const uint32_t kOSRBackedgeThreshold = 4096;
    JITLabel deopt_bailout_label, body_entry_label, self_entry_label;
    if (is_osr) {
        // Loop OSR entry: (uint64_t* regs, uint64_t* acc_io, uint32_t* out_deopt_pc)
        masm.Prologue(stack_frame_size);
        masm.MovRegReg(X86Reg::R14, kJITArg0Reg);
        masm.MovRegReg(X86Reg::R15, kJITArg1Reg);
        masm.MovRegToMem(X86Reg::RBP, kDeoptPcPtrOffset, kJITArg2Reg);
        masm.MovMemToReg(X86Reg::RAX, X86Reg::R15, 0);
        masm.Jmp(body_entry_label);
    } else {
    // Outer entry (called by BaselineJIT::Invoke): initializes R12 recursion budget & R13 env cache.
    masm.Prologue(stack_frame_size);
    masm.MovRegImm32(X86Reg::R12, 512);
    if (inline_cur_ctx_env) {
        masm.MovRegReg(X86Reg::R14, kJITArg0Reg);
        masm.MovRegReg(X86Reg::R15, kJITArg1Reg);
        masm.SubRspImm32(40);
        masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_CurrentEnv));
        masm.CallReg(X86Reg::R10);
        masm.AddRspImm32(40);
        masm.MovRegReg(X86Reg::R13, X86Reg::RAX);
        masm.MovRegReg(kJITArg0Reg, X86Reg::R14);
        masm.MovRegReg(kJITArg1Reg, X86Reg::R15);
    }
    if (uses_lda_this) {
        masm.MovRegToMem(X86Reg::RBP, kThisSlotOffset, kJITArg2Reg);
    }
    masm.Jmp(body_entry_label);

    // Self-recursive entry (called via CallLabel): decrements R12 budget (100% thread-safe).
    masm.Bind(self_entry_label);
    masm.Prologue(stack_frame_size);
    masm.SubRegImm32(X86Reg::R12, 1);
    masm.CmpRegImm32(X86Reg::R12, 0);
    masm.Jcc(Condition::LessOrEqual, deopt_bailout_label);
    // Hot deep self-recursion: promote to Tier 2 once at depth 20 and unwind into Tier 2 via deopt.
    {
        JITLabel no_rec_promote;
        masm.CmpRegImm32(X86Reg::R12, 512 - 20);
        masm.Jcc(Condition::NotEqual, no_rec_promote);
        masm.MovRegReg(X86Reg::R14, kJITArg0Reg);
        masm.MovRegReg(X86Reg::R15, kJITArg1Reg);
        masm.SubRspImm32(40);
        masm.MovRegImm64(kJITArg0Reg, kSelfBytecodeAddr);
        masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_TryPromoteTier2));
        masm.CallReg(X86Reg::R10);
        masm.AddRspImm32(40);
        masm.TestRegReg(X86Reg::RAX, X86Reg::RAX);
        masm.Jcc(Condition::NotEqual, deopt_bailout_label);
        masm.MovRegReg(kJITArg0Reg, X86Reg::R14);
        masm.MovRegReg(kJITArg1Reg, X86Reg::R15);
        masm.Bind(no_rec_promote);
    }

    }
    masm.Bind(body_entry_label);
    if (!is_osr) {
    masm.MovRegImm32(X86Reg::RAX, kOSRBackedgeThreshold);
    masm.MovRegToMem(X86Reg::RBP, kOSRCounterOffset, X86Reg::RAX);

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
        masm.MovRegToMem(X86Reg::RBP, -(56 + (static_cast<int32_t>(i) + 1) * 8), X86Reg::RAX);
    }
    }

    // Mark bytecode offsets targeted by branches so peepholes never skip a label.
    const auto& code = bytecode.Code();
    std::vector<uint8_t> is_jump_target(code.size() + 1, 0);
    {
        size_t scan = start_pc;
        while (scan < end_pc) {
            Opcode sop = static_cast<Opcode>(code[scan++]);
            switch (sop) {
                case Opcode::LdaZero: case Opcode::LdaUndefined: case Opcode::LdaNull:
                case Opcode::LdaTrue: case Opcode::LdaFalse: case Opcode::LdaEmpty:
                case Opcode::LogicalNot: case Opcode::Negate: case Opcode::BitwiseNot:
                case Opcode::TestNull: case Opcode::TestUndefined:
                case Opcode::ToNumber: case Opcode::ToNumeric:
                case Opcode::Inc: case Opcode::Dec: case Opcode::Debugger:
                case Opcode::CreateObject: case Opcode::CreateEmptyArrayLiteral: case Opcode::LdaThis: case Opcode::Return:
                    break;
                case Opcode::LdaSmi: case Opcode::BitwiseAndSmi: case Opcode::BitwiseOrSmi: case Opcode::BitwiseXorSmi:
                    scan += 4; break;
                case Opcode::LdaConstant: case Opcode::LdaGlobal: case Opcode::LdaCurrentContextSlot: case Opcode::StaCurrentContextSlot: case Opcode::Mov:
                    scan += 2; break;
                case Opcode::LdaContextSlot:
                    scan += 3; break;
                case Opcode::LdaNamed: case Opcode::StaNamed:
                    scan += 5; break;
                case Opcode::LdaKeyed: case Opcode::StaKeyed:
                    scan += 4; break;
                case Opcode::Call:
                case Opcode::Construct:
                    scan += 5; break;
                case Opcode::CallMethod:
                    scan += 6; break;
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
        if (off + 5 > end_pc || is_jump_target[off]) return false;
        if (static_cast<Opcode>(code[off]) != Opcode::BitwiseOrSmi) return false;
        int32_t imm = static_cast<int32_t>(code[off + 1] | (code[off + 2] << 8) | (code[off + 3] << 16) | (code[off + 4] << 24));
        return imm == 0;
    };

    // Label per bytecode offset
    std::vector<JITLabel> labels(code.size() + 1);

    struct OSRDeoptStub {
        size_t op_pc{0};
        JITLabel label;
        bool keep_acc{false};
        bool acc_in_xmm0{false};
        int16_t xmm_owner[4]{-1, -1, -1, -1};
    };
    std::vector<OSRDeoptStub> osr_deopt_stubs;
    if (is_osr) osr_deopt_stubs.reserve(128);

    // Basic-block unboxed Float64 SSE2 register cache (volatile xmm2..xmm5, Win64 & SysV ABI-safe).
    bool acc_in_xmm0 = false;
    int8_t reg_xmm[256];
    std::fill_n(reg_xmm, 256, static_cast<int8_t>(-1));
    int16_t xmm_owner[6]{-1, -1, -1, -1, -1, -1};
    uint32_t xmm_last_use[6]{};
    uint32_t xmm_use_clock = 0;

    auto emit_box_xmm_to_reg = [&](X86Reg dst, uint8_t xmm) {
        JITLabel is_nan, done;
        masm.Ucomisd(xmm, xmm);
        masm.Jcc(Condition::Parity, is_nan);
        masm.MovqRegXmm(dst, xmm);
        masm.Jmp(done);
        masm.Bind(is_nan);
        masm.MovRegImm64(dst, TaggedValue::kCanonicalNaN);
        masm.Bind(done);
    };
    auto has_any_reg_xmm = [&]() -> bool {
        return xmm_owner[2] >= 0 || xmm_owner[3] >= 0 || xmm_owner[4] >= 0 || xmm_owner[5] >= 0;
    };
    auto materialize_acc = [&]() {
        if (acc_in_xmm0) {
            emit_box_xmm_to_reg(X86Reg::RAX, 0);
            acc_in_xmm0 = false;
        }
    };
    auto flush_reg_xmm = [&](uint8_t r) {
        int8_t k = reg_xmm[r];
        if (k >= 2) {
            emit_box_xmm_to_reg(X86Reg::R10, static_cast<uint8_t>(k));
            masm.MovRegToMem(reg_base, reg_disp(r), X86Reg::R10);
            xmm_owner[k] = -1;
            reg_xmm[r] = -1;
        }
    };
    auto invalidate_reg_xmm = [&](uint8_t r) {
        int8_t k = reg_xmm[r];
        if (k >= 2) {
            xmm_owner[k] = -1;
            reg_xmm[r] = -1;
        }
    };
    auto flush_all_regs_xmm = [&]() {
        for (int k = 2; k <= 5; ++k) {
            if (xmm_owner[k] >= 0) {
                flush_reg_xmm(static_cast<uint8_t>(xmm_owner[k]));
            }
        }
    };
    auto flush_all_xmm = [&]() {
        flush_all_regs_xmm();
        materialize_acc();
    };
    auto alloc_xmm_for_reg = [&](uint8_t r) -> uint8_t {
        if (reg_xmm[r] >= 2) {
            xmm_last_use[reg_xmm[r]] = ++xmm_use_clock;
            return static_cast<uint8_t>(reg_xmm[r]);
        }
        int chosen = -1;
        for (int k = 2; k <= 5; ++k) {
            if (xmm_owner[k] < 0) { chosen = k; break; }
        }
        if (chosen < 0) {
            chosen = 2;
            for (int k = 3; k <= 5; ++k) {
                if (xmm_last_use[k] < xmm_last_use[chosen]) chosen = k;
            }
            flush_reg_xmm(static_cast<uint8_t>(xmm_owner[chosen]));
        }
        reg_xmm[r] = static_cast<int8_t>(chosen);
        xmm_owner[chosen] = static_cast<int16_t>(r);
        xmm_last_use[chosen] = ++xmm_use_clock;
        return static_cast<uint8_t>(chosen);
    };
    auto emit_cold_save_xmm = [&]() -> bool {
        if (!has_any_reg_xmm()) return false;
        masm.SubRspImm32(72); // 32B shadow + 32B xmm2..5 + 8B align (same mod-16 as SubRspImm32(40))
        for (int k = 2; k <= 5; ++k) {
            if (xmm_owner[k] >= 0) masm.MovsdXmmToMem(X86Reg::RSP, 32 + (k - 2) * 8, static_cast<uint8_t>(k));
        }
        return true;
    };
    auto emit_cold_restore_xmm = [&](bool saved) {
        if (!saved) return;
        for (int k = 2; k <= 5; ++k) {
            if (xmm_owner[k] >= 0) masm.MovsdMemToXmm(static_cast<uint8_t>(k), X86Reg::RSP, 32 + (k - 2) * 8);
        }
        masm.AddRspImm32(72);
    };
    auto is_xmm_aware_op = [](Opcode candidate) -> bool {
        switch (candidate) {
            case Opcode::Star:
            case Opcode::Ldar:
            case Opcode::Add:
            case Opcode::Sub:
            case Opcode::Mul:
            case Opcode::Div:
            case Opcode::LdaNamed:
            case Opcode::StaNamed:
            case Opcode::LdaKeyed:
            case Opcode::StaKeyed:
            case Opcode::LdaGlobal:
            case Opcode::CallMethod:
                return true;
            default:
                return false;
        }
    };
    auto fb_is_fp_only = [&](uint16_t slot_id) -> bool {
        if (slot_id == 0) return false;
        const auto& fv = bytecode.GetFeedbackVector();
        if (slot_id >= fv.Size()) return false;
        uint8_t obs = fv.GetSlot(slot_id).observed_type;
        return (obs & static_cast<uint8_t>(FeedbackSlot::ObservedType::Number)) != 0 &&
               (obs & static_cast<uint8_t>(FeedbackSlot::ObservedType::Object)) == 0;
    };

    // Basic-block monomorphic object shape & OOL FixedArray bounds cache (eliminates redundant checks on chained field accesses).
    struct BBObjCacheEntry {
        Shape* shape{nullptr};
        FeedbackSlot* fb_slot{nullptr};
        bool valid{false};
        bool writable{false};
        bool checked_ool{false};
        uint32_t checked_ool_len{0};
    };
    BBObjCacheEntry bb_obj[256]{};
    bool has_side_effect_in_fn = false;
    auto clear_bb_obj = [&]() {
        for (auto& e : bb_obj) e.valid = false;
    };
    auto is_obj_cache_preserving_op = [](Opcode candidate) -> bool {
        switch (candidate) {
            case Opcode::LdaZero: case Opcode::LdaSmi: case Opcode::LdaTrue: case Opcode::LdaFalse:
            case Opcode::LdaEmpty: case Opcode::LdaUndefined: case Opcode::LdaNull: case Opcode::LdaConstant:
            case Opcode::Star: case Opcode::Ldar: case Opcode::Mov:
            case Opcode::Add: case Opcode::Sub: case Opcode::Mul: case Opcode::Div: case Opcode::Mod:
            case Opcode::AddSmi: case Opcode::SubSmi: case Opcode::MulSmi: case Opcode::DivSmi: case Opcode::ModSmi:
            case Opcode::BitwiseAnd: case Opcode::BitwiseOr: case Opcode::BitwiseXor:
            case Opcode::BitwiseAndSmi: case Opcode::BitwiseOrSmi: case Opcode::BitwiseXorSmi:
            case Opcode::ShiftLeft: case Opcode::ShiftRight: case Opcode::ShiftRightUnsigned:
            case Opcode::ShiftLeftSmi: case Opcode::ShiftRightSmi: case Opcode::ShiftRightUnsignedSmi:
            case Opcode::Negate: case Opcode::BitwiseNot: case Opcode::LogicalNot:
            case Opcode::ToNumber: case Opcode::ToNumeric: case Opcode::Inc: case Opcode::Dec:
            case Opcode::LdaNamed: case Opcode::StaNamed: case Opcode::LdaKeyed:
            case Opcode::LdaCurrentContextSlot: case Opcode::LdaThis: case Opcode::CallMethod:
                return true;
            default:
                return false;
        }
    };

    auto emit_inlined_callee = [&](const BytecodeArray& callee_bc, uint8_t args_start, uint8_t arg_count,
                                   bool has_this, int32_t this_src_disp, JITLabel& deopt_lbl) {
        const auto& ccode = callee_bc.Code();
        const uint32_t pcnt = callee_bc.ParameterCount();
        // Copy arguments into callee's frame slice [RBP + inline_reg_disp(i)]
        for (uint32_t i = 0; i < pcnt; ++i) {
            if (i < arg_count) {
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(static_cast<uint8_t>(args_start + i)));
            } else {
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Undefined().RawBits());
            }
            masm.MovRegToMem(X86Reg::RBP, inline_reg_disp(static_cast<uint8_t>(i)), X86Reg::RCX);
        }
        if (has_this) {
            masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, this_src_disp);
            masm.MovRegToMem(X86Reg::RBP, kInlineThisOffset, X86Reg::RCX);
        }

        std::vector<JITLabel> inl_labels(ccode.size() + 1);
        JITLabel inl_exit;
        void* fa_ptr_inl = Aether_JIT_GetFastAllocState();
        auto load_as_double = [&](uint8_t xmm_dst, X86Reg src) {
            EmitLoadAsDouble(masm, xmm_dst, src, deopt_lbl);
        };

        size_t ipc = 0;
        while (ipc < ccode.size()) {
            masm.Bind(inl_labels[ipc]);
            Opcode iop = static_cast<Opcode>(ccode[ipc++]);
            switch (iop) {
                case Opcode::LdaZero:
                    masm.MovRegImm64(X86Reg::RAX, TaggedValue::FromSmi(0).RawBits());
                    break;
                case Opcode::LdaSmi: {
                    int32_t imm = static_cast<int32_t>(
                        static_cast<uint32_t>(ccode[ipc]) |
                        (static_cast<uint32_t>(ccode[ipc + 1]) << 8) |
                        (static_cast<uint32_t>(ccode[ipc + 2]) << 16) |
                        (static_cast<uint32_t>(ccode[ipc + 3]) << 24));
                    ipc += 4;
                    masm.MovRegImm64(X86Reg::RAX, TaggedValue::FromSmi(imm).RawBits());
                    break;
                }
                case Opcode::LdaTrue:
                    masm.MovRegImm64(X86Reg::RAX, TaggedValue::True().RawBits());
                    break;
                case Opcode::LdaFalse:
                    masm.MovRegImm64(X86Reg::RAX, TaggedValue::False().RawBits());
                    break;
                case Opcode::LdaUndefined:
                    masm.MovRegImm64(X86Reg::RAX, TaggedValue::Undefined().RawBits());
                    break;
                case Opcode::LdaNull:
                    masm.MovRegImm64(X86Reg::RAX, TaggedValue::Null().RawBits());
                    break;
                case Opcode::LdaThis:
                    masm.MovMemToReg(X86Reg::RAX, X86Reg::RBP, kInlineThisOffset);
                    break;
                case Opcode::LdaConstant: {
                    uint16_t ci = static_cast<uint16_t>(ccode[ipc] | (ccode[ipc + 1] << 8));
                    ipc += 2;
                    masm.MovRegImm64(X86Reg::RAX, callee_bc.Constants()[ci].RawBits());
                    break;
                }
                case Opcode::Ldar: {
                    uint8_t r = ccode[ipc++];
                    masm.MovMemToReg(X86Reg::RAX, X86Reg::RBP, inline_reg_disp(r));
                    break;
                }
                case Opcode::Star: {
                    uint8_t r = ccode[ipc++];
                    masm.MovRegToMem(X86Reg::RBP, inline_reg_disp(r), X86Reg::RAX);
                    break;
                }
                case Opcode::Mov: {
                    uint8_t src = ccode[ipc++];
                    uint8_t dst = ccode[ipc++];
                    masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, inline_reg_disp(src));
                    masm.MovRegToMem(X86Reg::RBP, inline_reg_disp(dst), X86Reg::RCX);
                    break;
                }
                case Opcode::LogicalNot: {
                    JITLabel l_true, l_done;
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::False().RawBits());
                    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jcc(Condition::Equal, l_true);
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::Undefined().RawBits());
                    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jcc(Condition::Equal, l_true);
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::Null().RawBits());
                    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jcc(Condition::Equal, l_true);
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::True().RawBits());
                    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jcc(Condition::NotEqual, deopt_lbl);
                    masm.MovRegImm64(X86Reg::RAX, TaggedValue::False().RawBits());
                    masm.Jmp(l_done);
                    masm.Bind(l_true);
                    masm.MovRegImm64(X86Reg::RAX, TaggedValue::True().RawBits());
                    masm.Bind(l_done);
                    break;
                }
                case Opcode::Negate: {
                    JITLabel not_smi_neg, neg_done;
                    masm.TestSmiAndBranchIfNot(X86Reg::RAX, not_smi_neg);
                    masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                    masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                    masm.Jcc(Condition::Equal, not_smi_neg);
                    masm.CmpRegImm32(X86Reg::RDX, static_cast<int32_t>(0x80000000U));
                    masm.Jcc(Condition::Equal, not_smi_neg);
                    masm.NegReg32(X86Reg::RDX);
                    masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                    masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jmp(neg_done);
                    masm.Bind(not_smi_neg);
                    masm.Jmp(deopt_lbl);
                    masm.Bind(neg_done);
                    break;
                }
                case Opcode::AddSmi:
                case Opcode::SubSmi:
                case Opcode::MulSmi: {
                    int32_t imm = static_cast<int32_t>(
                        static_cast<uint32_t>(ccode[ipc]) |
                        (static_cast<uint32_t>(ccode[ipc + 1]) << 8) |
                        (static_cast<uint32_t>(ccode[ipc + 2]) << 16) |
                        (static_cast<uint32_t>(ccode[ipc + 3]) << 24));
                    ipc += 6;
                    JITLabel not_smi_op, op_done;
                    masm.TestSmiAndBranchIfNot(X86Reg::RAX, not_smi_op);
                    masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                    if (iop == Opcode::AddSmi) masm.AddRegImm32(X86Reg::RDX, imm);
                    else if (iop == Opcode::SubSmi) masm.SubRegImm32(X86Reg::RDX, imm);
                    else {
                        masm.MovRegImm32(X86Reg::R8, static_cast<uint32_t>(imm));
                        masm.ImulRegReg32(X86Reg::RDX, X86Reg::R8);
                    }
                    masm.Jcc(Condition::Overflow, deopt_lbl);
                    masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                    masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jmp(op_done);
                    masm.Bind(not_smi_op);
                    load_as_double(0, X86Reg::RAX);
                    masm.MovRegImm32(X86Reg::R8, static_cast<uint32_t>(imm));
                    masm.Cvtsi2sd(1, X86Reg::R8);
                    if (iop == Opcode::AddSmi) masm.Addsd(0, 1);
                    else if (iop == Opcode::SubSmi) masm.Subsd(0, 1);
                    else masm.Mulsd(0, 1);
                    EmitBoxDouble(masm);
                    masm.Bind(op_done);
                    break;
                }
                case Opcode::Add:
                case Opcode::Sub:
                case Opcode::Mul:
                case Opcode::Div: {
                    uint8_t r = ccode[ipc++];
                    ipc += 2;
                    JITLabel not_smi_bin, bin_done;
                    masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, inline_reg_disp(r));
                    if (iop != Opcode::Div) {
                        masm.TestSmiAndBranchIfNot(X86Reg::RAX, not_smi_bin);
                        masm.TestSmiAndBranchIfNot(X86Reg::RCX, not_smi_bin);
                        masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                        masm.Movsxd(X86Reg::R8, X86Reg::RCX);
                        if (iop == Opcode::Add) masm.AddRegReg32(X86Reg::RDX, X86Reg::R8);
                        else if (iop == Opcode::Sub) masm.SubRegReg32(X86Reg::RDX, X86Reg::R8);
                        else masm.ImulRegReg32(X86Reg::RDX, X86Reg::R8);
                        masm.Jcc(Condition::Overflow, deopt_lbl);
                        masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                        masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                        masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                        masm.Jmp(bin_done);
                        masm.Bind(not_smi_bin);
                    }
                    load_as_double(0, X86Reg::RAX);
                    load_as_double(1, X86Reg::RCX);
                    if (iop == Opcode::Add) masm.Addsd(0, 1);
                    else if (iop == Opcode::Sub) masm.Subsd(0, 1);
                    else if (iop == Opcode::Mul) masm.Mulsd(0, 1);
                    else masm.Divsd(0, 1);
                    EmitBoxDouble(masm);
                    masm.Bind(bin_done);
                    break;
                }
                case Opcode::CreateEmptyArrayLiteral: {
                    JITLabel slow_a, done_a;
                    if (fa_ptr_inl) {
                        masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(fa_ptr_inl));
                        masm.MovMemToReg(X86Reg::RCX, X86Reg::R10, 0);
                        masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                        masm.Jcc(Condition::Equal, slow_a);
                        masm.LeaMemToReg(X86Reg::RDX, X86Reg::RCX, static_cast<int32_t>(sizeof(JSArray)));
                        masm.MovMemToReg(X86Reg::R8, X86Reg::R10, 8);
                        masm.CmpRegReg(X86Reg::RDX, X86Reg::R8);
                        masm.Jcc(Condition::Above, slow_a);
                        masm.Emit8(0x45); masm.Emit8(0x8B); masm.Emit8(0x42); masm.Emit8(80);
                        masm.Emit8(0x45); masm.Emit8(0x3B); masm.Emit8(0x42); masm.Emit8(84);
                        masm.Jcc(Condition::AboveOrEqual, slow_a);
                        masm.MovRegToMem(X86Reg::R10, 0, X86Reg::RDX);
                        masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 24);
                        masm.MovRegToMem(X86Reg::RCX, 0, X86Reg::R9);
                        masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 48);
                        masm.MovRegToMem(X86Reg::RCX, 8, X86Reg::R9);
                        masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 40);
                        masm.MovRegToMem(X86Reg::RCX, 16, X86Reg::R9);
                        masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 64);
                        masm.MovRegToMem(X86Reg::RCX, 24, X86Reg::R9);
                        masm.MovRegImm64(X86Reg::R9, TaggedValue::Empty().RawBits());
                        masm.MovRegToMem(X86Reg::RCX, 32, X86Reg::R9);
                        masm.MovRegToMem(X86Reg::RCX, 40, X86Reg::R9);
                        masm.XorRegReg(X86Reg::R9, X86Reg::R9);
                        masm.MovRegToMem(X86Reg::RCX, 48, X86Reg::R9);
                        masm.MovRegToMem(X86Reg::RCX, 56, X86Reg::R9);
                        masm.MovRegImm64(X86Reg::RDX, ~static_cast<uint64_t>(kImmixBlockSize - 1));
                        masm.MovRegReg(X86Reg::R9, X86Reg::RCX);
                        masm.AndRegReg(X86Reg::R9, X86Reg::RDX);
                        masm.Emit8(0x49); masm.Emit8(0x81); masm.Emit8(0xC1);
                        masm.Emit32(static_cast<uint32_t>(offsetof(ImmixBlock, object_starts)));
                        masm.MovRegReg(X86Reg::R11, X86Reg::RCX);
                        masm.AndRegImm32(X86Reg::R11, static_cast<uint32_t>(kImmixBlockSize - 1));
                        masm.ShrRegImm8(X86Reg::R11, 3);
                        masm.Emit8(0x4D); masm.Emit8(0x0F); masm.Emit8(0xAB); masm.Emit8(0x19);
                        masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 72);
                        masm.MovRegReg32(X86Reg::R11, X86Reg::R8);
                        masm.ShlRegImm8(X86Reg::R11, 3);
                        masm.AddRegReg(X86Reg::R9, X86Reg::R11);
                        masm.MovRegToMem(X86Reg::R9, 0, X86Reg::RCX);
                        masm.AddRegImm32(X86Reg::R8, 1);
                        masm.Emit8(0x45); masm.Emit8(0x89); masm.Emit8(0x42); masm.Emit8(80);
                        masm.MovRegImm64(X86Reg::RAX, TaggedValue::kTagHeapObject);
                        masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                        masm.Jmp(done_a);
                    }
                    masm.Bind(slow_a);
                    masm.SubRspImm32(40);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_CreateEmptyArray));
                    masm.CallReg(X86Reg::R10);
                    masm.AddRspImm32(40);
                    masm.Bind(done_a);
                    break;
                }
                case Opcode::LdaNamed: {
                    uint8_t obj_r = ccode[ipc++];
                    uint16_t name_i = static_cast<uint16_t>(ccode[ipc] | (ccode[ipc + 1] << 8)); ipc += 2;
                    uint16_t slot_i = static_cast<uint16_t>(ccode[ipc] | (ccode[ipc + 1] << 8)); ipc += 2;
                    const uint32_t packed = static_cast<uint32_t>(name_i) | (static_cast<uint32_t>(slot_i) << 16);
                    FeedbackSlot* fb_p = const_cast<BytecodeArray&>(callee_bc).GetFeedbackVector().GetSlotPtr(slot_i);
                    JITLabel slow_l, done_l, holder_ok, ool_l, s1_l, ex_ok_l;
                    masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, inline_reg_disp(obj_r));
                    masm.MovRegReg(X86Reg::R8, X86Reg::RCX);
                    masm.ShrRegImm8(X86Reg::R8, 48);
                    masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                    masm.Jcc(Condition::NotEqual, slow_l);
                    masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                    masm.AndRegReg(X86Reg::RCX, X86Reg::R8);
                    masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
                    {
                        JITLabel t_ok;
                        masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSObject));
                        masm.Jcc(Condition::Equal, t_ok);
                        masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSArray));
                        masm.Jcc(Condition::NotEqual, slow_l);
                        masm.Bind(t_ok);
                    }
                    masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kExtraBitsOffset);
                    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                    masm.Jcc(Condition::Equal, ex_ok_l);
                    masm.AndRegImm32(X86Reg::R8, 1);
                    masm.CmpRegImm32(X86Reg::R8, 1);
                    masm.Jcc(Condition::NotEqual, slow_l);
                    masm.Bind(ex_ok_l);
                    masm.MovRegImm64(X86Reg::R9, reinterpret_cast<uint64_t>(fb_p));
                    masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFbStateOff);
                    masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(FeedbackSlot::State::Monomorphic));
                    masm.Jcc(Condition::NotEqual, slow_l);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbShapeOff);
                    masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kShapeOffset);
                    masm.CmpRegReg(X86Reg::R8, X86Reg::RDX);
                    masm.Jcc(Condition::NotEqual, slow_l);
                    masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFbIsProtoOff);
                    masm.CmpRegImm32(X86Reg::R8, 0);
                    masm.Jcc(Condition::NotEqual, slow_l);
                    masm.Bind(holder_ok);
                    masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFbInObjOff);
                    masm.CmpRegImm32(X86Reg::R8, 1);
                    masm.Jcc(Condition::NotEqual, ool_l);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbSlotOff);
                    masm.AndRegImm32(X86Reg::R8, 1);
                    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                    masm.Jcc(Condition::NotEqual, s1_l);
                    masm.MovMemToReg(X86Reg::RAX, X86Reg::RCX, kInObjOffset);
                    masm.Jmp(done_l);
                    masm.Bind(s1_l);
                    masm.MovMemToReg(X86Reg::RAX, X86Reg::RCX, kInObjOffset + 8);
                    masm.Jmp(done_l);
                    masm.Bind(ool_l);
                    masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kExtraBitsOffset);
                    masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                    masm.Jcc(Condition::Equal, slow_l);
                    masm.MovRegReg(X86Reg::R8, X86Reg::RDX);
                    masm.AndRegImm32(X86Reg::R8, 1);
                    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                    masm.Jcc(Condition::Equal, slow_l);
                    masm.MovRegImm64(X86Reg::R8, ~1ULL);
                    masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbSlotOff);
                    masm.MovRegReg32(X86Reg::R8, X86Reg::R8);
                    masm.SubRegImm32(X86Reg::R8, static_cast<int32_t>(Shape::kDefaultInObjectProperties));
                    masm.CmpRegImm32(X86Reg::R8, 0);
                    masm.Jcc(Condition::Less, slow_l);
                    masm.MovMemToReg(X86Reg::R11, X86Reg::RDX, static_cast<int32_t>(sizeof(HeapObject)));
                    masm.AndRegImm32(X86Reg::R11, 0x7FFFFFFF);
                    masm.CmpRegReg32(X86Reg::R8, X86Reg::R11);
                    masm.Jcc(Condition::AboveOrEqual, slow_l);
                    masm.ShlRegImm8(X86Reg::R8, 3);
                    masm.AddRegReg(X86Reg::RDX, X86Reg::R8);
                    masm.MovMemToReg(X86Reg::RAX, X86Reg::RDX, static_cast<int32_t>(FixedArray::kHeaderSize));
                    masm.Jmp(done_l);
                    masm.Bind(slow_l);
                    masm.MovRegImm64(kJITArg0Reg, reinterpret_cast<uint64_t>(&callee_bc));
                    masm.MovMemToReg(kJITArg1Reg, X86Reg::RBP, inline_reg_disp(obj_r));
                    masm.MovRegImm32(kJITArg2Reg, packed);
                    masm.SubRspImm32(40);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_LdaNamed));
                    masm.CallReg(X86Reg::R10);
                    masm.AddRspImm32(40);
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jcc(Condition::Equal, deopt_lbl);
                    masm.Bind(done_l);
                    break;
                }
                case Opcode::StaNamed: {
                    uint8_t obj_r = ccode[ipc++];
                    uint16_t name_i = static_cast<uint16_t>(ccode[ipc] | (ccode[ipc + 1] << 8)); ipc += 2;
                    uint16_t slot_i = static_cast<uint16_t>(ccode[ipc] | (ccode[ipc + 1] << 8)); ipc += 2;
                    const uint32_t packed = static_cast<uint32_t>(name_i) | (static_cast<uint32_t>(slot_i) << 16);
                    FeedbackSlot* fb_p = const_cast<BytecodeArray&>(callee_bc).GetFeedbackVector().GetSlotPtr(slot_i);
                    JITLabel slow_s, done_s, check_ow, inobj_w, ool_ow_w, trans_ex_ok, trans_proto_ok, grand_done, ool_trans_w, has_ool;
                    masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, inline_reg_disp(obj_r));
                    masm.MovRegReg(X86Reg::R8, X86Reg::RCX);
                    masm.ShrRegImm8(X86Reg::R8, 48);
                    masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                    masm.Jcc(Condition::NotEqual, slow_s);
                    masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                    masm.AndRegReg(X86Reg::RCX, X86Reg::R8);
                    masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
                    {
                        JITLabel t_ok;
                        masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSObject));
                        masm.Jcc(Condition::Equal, t_ok);
                        masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSArray));
                        masm.Jcc(Condition::NotEqual, slow_s);
                        masm.Bind(t_ok);
                    }
                    masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kGCMetaOffset);
                    constexpr uint32_t kFrozExtM = HeapObject::kFrozenBit | HeapObject::kExtensibleBit;
                    masm.AndRegImm32(X86Reg::R8, kFrozExtM);
                    masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObject::kExtensibleBit));
                    masm.Jcc(Condition::NotEqual, slow_s);
                    masm.MovRegImm64(X86Reg::R9, reinterpret_cast<uint64_t>(fb_p));
                    masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFbStateOff);
                    masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(FeedbackSlot::State::Monomorphic));
                    masm.Jcc(Condition::NotEqual, slow_s);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbShapeOff);
                    masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kShapeOffset);
                    masm.CmpRegReg(X86Reg::R8, X86Reg::RDX);
                    masm.Jcc(Condition::NotEqual, slow_s);
                    masm.MovMemToReg(X86Reg::RDX, X86Reg::R9, kFbTargetShapeOff);
                    masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                    masm.Jcc(Condition::Equal, check_ow);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kGCMetaOffset);
                    masm.AndRegImm32(X86Reg::R8, static_cast<uint32_t>(HeapObject::kOldGenBit));
                    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                    masm.Jcc(Condition::NotEqual, slow_s);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kExtraBitsOffset);
                    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                    masm.Jcc(Condition::Equal, trans_ex_ok);
                    masm.AndRegImm32(X86Reg::R8, 1);
                    masm.CmpRegImm32(X86Reg::R8, 1);
                    masm.Jcc(Condition::NotEqual, slow_s);
                    masm.Bind(trans_ex_ok);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kProtoOffset);
                    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                    masm.Jcc(Condition::Equal, trans_proto_ok);
                    {
                        const size_t pt_idx = (reinterpret_cast<uintptr_t>(fb_p) >> 5) & 511U;
                        const uint64_t entry_addr = reinterpret_cast<uint64_t>(
                            static_cast<uint8_t*>(Aether_JIT_GetProtoCleanTable()) + pt_idx * 40);
                        const uint64_t epoch_addr = reinterpret_cast<uint64_t>(Aether_JIT_GetProtoAttrEpochPtr());
                        auto cmp_r11 = [&](uint8_t disp) {
                            masm.Emit8(0x4D); masm.Emit8(0x3B); masm.Emit8(0x5A); masm.Emit8(disp);
                        };
                        masm.MovRegImm64(X86Reg::R10, entry_addr);
                        masm.MovMemToReg(X86Reg::R11, X86Reg::R10, 0);
                        masm.CmpRegReg(X86Reg::R11, X86Reg::R9);
                        masm.Jcc(Condition::NotEqual, slow_s);
                        masm.MovMemToReg(X86Reg::R11, X86Reg::RCX, kShapeOffset);
                        cmp_r11(8);
                        masm.Jcc(Condition::NotEqual, slow_s);
                        masm.MovMemToReg(X86Reg::R11, X86Reg::R8, kShapeOffset);
                        cmp_r11(16);
                        masm.Jcc(Condition::NotEqual, slow_s);
                        masm.MovMemToReg(X86Reg::R11, X86Reg::R8, kProtoOffset);
                        masm.TestRegReg(X86Reg::R11, X86Reg::R11);
                        masm.Jcc(Condition::Equal, grand_done);
                        masm.MovMemToReg(X86Reg::R8, X86Reg::R11, kProtoOffset);
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, slow_s);
                        masm.MovMemToReg(X86Reg::R11, X86Reg::R11, kShapeOffset);
                        masm.Bind(grand_done);
                        cmp_r11(24);
                        masm.Jcc(Condition::NotEqual, slow_s);
                        masm.MovRegImm64(X86Reg::R11, epoch_addr);
                        masm.MovMemToReg(X86Reg::R11, X86Reg::R11, 0);
                        cmp_r11(32);
                        masm.Jcc(Condition::NotEqual, slow_s);
                    }
                    masm.Bind(trans_proto_ok);
                    masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFbInObjOff);
                    masm.CmpRegImm32(X86Reg::R8, 1);
                    masm.Jcc(Condition::NotEqual, ool_trans_w);
                    masm.MovRegToMem(X86Reg::RCX, kShapeOffset, X86Reg::RDX);
                    masm.Jmp(inobj_w);
                    masm.Bind(ool_trans_w);
                    masm.MovMemToReg(X86Reg::R10, X86Reg::RCX, kExtraBitsOffset);
                    masm.TestRegReg(X86Reg::R10, X86Reg::R10);
                    masm.Jcc(Condition::NotEqual, has_ool);
                    if (fa_ptr_inl) {
                        masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbSlotOff);
                        masm.MovRegReg32(X86Reg::R8, X86Reg::R8);
                        masm.SubRegImm32(X86Reg::R8, static_cast<int32_t>(Shape::kDefaultInObjectProperties));
                        masm.CmpRegImm32(X86Reg::R8, 4);
                        masm.Jcc(Condition::AboveOrEqual, slow_s);
                        masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(fa_ptr_inl));
                        masm.MovMemToReg(X86Reg::R11, X86Reg::R10, 0);
                        masm.TestRegReg(X86Reg::R11, X86Reg::R11);
                        masm.Jcc(Condition::Equal, slow_s);
                        masm.LeaMemToReg(X86Reg::R9, X86Reg::R11, static_cast<int32_t>(FixedArray::ComputeAllocationSize(4)));
                        masm.MovMemToReg(X86Reg::RDX, X86Reg::R10, 8);
                        masm.CmpRegReg(X86Reg::R9, X86Reg::RDX);
                        masm.Jcc(Condition::Above, slow_s);
                        masm.Emit8(0x41); masm.Emit8(0x8B); masm.Emit8(0x52); masm.Emit8(80);
                        masm.Emit8(0x41); masm.Emit8(0x3B); masm.Emit8(0x52); masm.Emit8(84);
                        masm.Jcc(Condition::AboveOrEqual, slow_s);
                        masm.MovRegToMem(X86Reg::R10, 0, X86Reg::R9);
                        masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 72);
                        masm.Emit8(0x52);
                        masm.ShlRegImm8(X86Reg::RDX, 3);
                        masm.AddRegReg(X86Reg::R9, X86Reg::RDX);
                        masm.MovRegToMem(X86Reg::R9, 0, X86Reg::R11);
                        masm.Emit8(0x5A);
                        masm.AddRegImm32(X86Reg::RDX, 1);
                        masm.Emit8(0x41); masm.Emit8(0x89); masm.Emit8(0x52); masm.Emit8(80);
                        masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 88);
                        masm.MovRegToMem(X86Reg::R11, 0, X86Reg::R9);
                        masm.XorRegReg(X86Reg::R9, X86Reg::R9);
                        masm.MovRegToMem(X86Reg::R11, 8, X86Reg::R9);
                        masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 96);
                        masm.MovRegToMem(X86Reg::R11, 16, X86Reg::R9);
                        masm.MovRegImm64(X86Reg::R9, 4ULL << 32);
                        masm.MovRegReg32(X86Reg::RDX, X86Reg::R8);
                        masm.AddRegImm32(X86Reg::RDX, 1);
                        masm.OrRegReg(X86Reg::R9, X86Reg::RDX);
                        masm.MovRegToMem(X86Reg::R11, static_cast<int32_t>(sizeof(HeapObject)), X86Reg::R9);
                        masm.MovRegImm64(X86Reg::R9, TaggedValue::Empty().RawBits());
                        masm.MovRegToMem(X86Reg::R11, static_cast<int32_t>(FixedArray::kHeaderSize), X86Reg::R9);
                        masm.MovRegToMem(X86Reg::R11, static_cast<int32_t>(FixedArray::kHeaderSize + 8), X86Reg::R9);
                        masm.MovRegToMem(X86Reg::R11, static_cast<int32_t>(FixedArray::kHeaderSize + 16), X86Reg::R9);
                        masm.MovRegToMem(X86Reg::R11, static_cast<int32_t>(FixedArray::kHeaderSize + 24), X86Reg::R9);
                        masm.MovRegReg32(X86Reg::RDX, X86Reg::R8);
                        masm.ShlRegImm8(X86Reg::RDX, 3);
                        masm.AddRegReg(X86Reg::RDX, X86Reg::R11);
                        masm.MovRegToMem(X86Reg::RDX, static_cast<int32_t>(FixedArray::kHeaderSize), X86Reg::RAX);
                        masm.MovRegImm64(X86Reg::RDX, ~static_cast<uint64_t>(kImmixBlockSize - 1));
                        masm.MovRegReg(X86Reg::R9, X86Reg::R11);
                        masm.AndRegReg(X86Reg::R9, X86Reg::RDX);
                        masm.Emit8(0x49); masm.Emit8(0x81); masm.Emit8(0xC1);
                        masm.Emit32(static_cast<uint32_t>(offsetof(ImmixBlock, object_starts)));
                        masm.MovRegReg(X86Reg::R8, X86Reg::R11);
                        masm.AndRegImm32(X86Reg::R8, static_cast<uint32_t>(kImmixBlockSize - 1));
                        masm.ShrRegImm8(X86Reg::R8, 3);
                        masm.Emit8(0x4D); masm.Emit8(0x0F); masm.Emit8(0xAB); masm.Emit8(0x01);
                        masm.MovRegImm64(X86Reg::R8, 1);
                        masm.OrRegReg(X86Reg::R11, X86Reg::R8);
                        masm.MovRegToMem(X86Reg::RCX, kExtraBitsOffset, X86Reg::R11);
                        masm.MovRegImm64(X86Reg::R9, reinterpret_cast<uint64_t>(fb_p));
                        masm.MovMemToReg(X86Reg::RDX, X86Reg::R9, kFbTargetShapeOff);
                        masm.MovRegToMem(X86Reg::RCX, kShapeOffset, X86Reg::RDX);
                        masm.Jmp(done_s);
                    } else {
                        masm.Jmp(slow_s);
                    }
                    masm.Bind(has_ool);
                    masm.MovRegImm64(X86Reg::R8, ~1ULL);
                    masm.AndRegReg(X86Reg::R10, X86Reg::R8);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbSlotOff);
                    masm.MovRegReg32(X86Reg::R8, X86Reg::R8);
                    masm.SubRegImm32(X86Reg::R8, static_cast<int32_t>(Shape::kDefaultInObjectProperties));
                    masm.CmpRegImm32(X86Reg::R8, 0);
                    masm.Jcc(Condition::Less, slow_s);
                    masm.MovMemToReg(X86Reg::R11, X86Reg::R10, static_cast<int32_t>(sizeof(HeapObject)));
                    masm.MovRegReg(X86Reg::R9, X86Reg::R11);
                    masm.ShrRegImm8(X86Reg::R9, 32);
                    masm.CmpRegReg32(X86Reg::R8, X86Reg::R9);
                    masm.Jcc(Condition::AboveOrEqual, slow_s);
                    masm.AddRegImm32(X86Reg::R8, 1);
                    masm.CmpRegReg32(X86Reg::R8, X86Reg::R11);
                    {
                        JITLabel len_ok;
                        masm.Jcc(Condition::BelowOrEqual, len_ok);
                        masm.Emit8(0x45); masm.Emit8(0x89); masm.Emit8(0x42); masm.Emit8(static_cast<uint8_t>(sizeof(HeapObject)));
                        masm.Bind(len_ok);
                    }
                    masm.SubRegImm32(X86Reg::R8, 1);
                    masm.ShlRegImm8(X86Reg::R8, 3);
                    masm.AddRegReg(X86Reg::R8, X86Reg::R10);
                    masm.MovRegToMem(X86Reg::R8, static_cast<int32_t>(FixedArray::kHeaderSize), X86Reg::RAX);
                    masm.MovRegToMem(X86Reg::RCX, kShapeOffset, X86Reg::RDX);
                    masm.Jmp(done_s);

                    masm.Bind(check_ow);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kGCMetaOffset);
                    masm.AndRegImm32(X86Reg::R8, static_cast<uint32_t>(HeapObject::kOldGenBit));
                    {
                        JITLabel wb_ok;
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::Equal, wb_ok);
                        masm.MovRegReg(X86Reg::R8, X86Reg::RAX);
                        masm.ShrRegImm8(X86Reg::R8, 48);
                        masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                        masm.Jcc(Condition::Equal, slow_s);
                        masm.Bind(wb_ok);
                    }
                    masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kExtraBitsOffset);
                    {
                        JITLabel ex_ok;
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::Equal, ex_ok);
                        masm.AndRegImm32(X86Reg::R8, 1);
                        masm.CmpRegImm32(X86Reg::R8, 1);
                        masm.Jcc(Condition::NotEqual, slow_s);
                        masm.Bind(ex_ok);
                    }
                    masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFbInObjOff);
                    masm.CmpRegImm32(X86Reg::R8, 1);
                    masm.Jcc(Condition::NotEqual, ool_ow_w);
                    masm.Bind(inobj_w);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbSlotOff);
                    masm.AndRegImm32(X86Reg::R8, 1);
                    {
                        JITLabel ws1;
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, ws1);
                        masm.MovRegToMem(X86Reg::RCX, kInObjOffset, X86Reg::RAX);
                        masm.Jmp(done_s);
                        masm.Bind(ws1);
                        masm.MovRegToMem(X86Reg::RCX, kInObjOffset + 8, X86Reg::RAX);
                        masm.Jmp(done_s);
                    }
                    masm.Bind(ool_ow_w);
                    masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kExtraBitsOffset);
                    masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                    masm.Jcc(Condition::Equal, slow_s);
                    masm.MovRegReg(X86Reg::R8, X86Reg::RDX);
                    masm.AndRegImm32(X86Reg::R8, 1);
                    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                    masm.Jcc(Condition::Equal, slow_s);
                    masm.MovRegImm64(X86Reg::R8, ~1ULL);
                    masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbSlotOff);
                    masm.MovRegReg32(X86Reg::R8, X86Reg::R8);
                    masm.SubRegImm32(X86Reg::R8, static_cast<int32_t>(Shape::kDefaultInObjectProperties));
                    masm.CmpRegImm32(X86Reg::R8, 0);
                    masm.Jcc(Condition::Less, slow_s);
                    masm.MovMemToReg(X86Reg::R11, X86Reg::RDX, static_cast<int32_t>(sizeof(HeapObject)));
                    masm.AndRegImm32(X86Reg::R11, 0x7FFFFFFF);
                    masm.CmpRegReg32(X86Reg::R8, X86Reg::R11);
                    masm.Jcc(Condition::AboveOrEqual, slow_s);
                    masm.ShlRegImm8(X86Reg::R8, 3);
                    masm.AddRegReg(X86Reg::RDX, X86Reg::R8);
                    masm.MovRegToMem(X86Reg::RDX, static_cast<int32_t>(FixedArray::kHeaderSize), X86Reg::RAX);
                    masm.Jmp(done_s);

                    masm.Bind(slow_s);
                    masm.MovRegImm64(kJITArg0Reg, reinterpret_cast<uint64_t>(&callee_bc));
                    masm.MovMemToReg(kJITArg1Reg, X86Reg::RBP, inline_reg_disp(obj_r));
                    masm.MovRegImm32(kJITArg2Reg, packed);
                    masm.MovRegReg(kJITArg3Reg, X86Reg::RAX);
                    masm.SubRspImm32(40);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_StaNamed));
                    masm.CallReg(X86Reg::R10);
                    masm.AddRspImm32(40);
                    masm.TestRegReg(X86Reg::RAX, X86Reg::RAX);
                    masm.Jcc(Condition::Equal, deopt_lbl);
                    masm.Bind(done_s);
                    break;
                }
                case Opcode::Jump: {
                    int32_t off = static_cast<int32_t>(
                        static_cast<uint32_t>(ccode[ipc]) |
                        (static_cast<uint32_t>(ccode[ipc + 1]) << 8) |
                        (static_cast<uint32_t>(ccode[ipc + 2]) << 16) |
                        (static_cast<uint32_t>(ccode[ipc + 3]) << 24));
                    ipc += 4;
                    masm.Jmp(inl_labels[ipc + off]);
                    break;
                }
                case Opcode::JumpIfFalse:
                case Opcode::JumpIfTrue: {
                    int32_t off = static_cast<int32_t>(
                        static_cast<uint32_t>(ccode[ipc]) |
                        (static_cast<uint32_t>(ccode[ipc + 1]) << 8) |
                        (static_cast<uint32_t>(ccode[ipc + 2]) << 16) |
                        (static_cast<uint32_t>(ccode[ipc + 3]) << 24));
                    ipc += 4;
                    JITLabel& taken = (iop == Opcode::JumpIfFalse) ? inl_labels[ipc + off] : inl_labels[ipc];
                    JITLabel& fall = (iop == Opcode::JumpIfFalse) ? inl_labels[ipc] : inl_labels[ipc + off];
                    JITLabel is_truthy, is_falsy;
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::True().RawBits());
                    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jcc(Condition::Equal, is_truthy);
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::False().RawBits());
                    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jcc(Condition::Equal, is_falsy);
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::Undefined().RawBits());
                    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jcc(Condition::Equal, is_falsy);
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::Null().RawBits());
                    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jcc(Condition::Equal, is_falsy);
                    {
                        JITLabel not_smi_tb;
                        masm.TestSmiAndBranchIfNot(X86Reg::RAX, not_smi_tb);
                        masm.MovRegImm64(X86Reg::RCX, TaggedValue::FromSmi(0).RawBits());
                        masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                        masm.Jcc(Condition::Equal, is_falsy);
                        masm.Jmp(is_truthy);
                        masm.Bind(not_smi_tb);
                    }
                    masm.MovRegReg(X86Reg::R8, X86Reg::RAX);
                    masm.ShrRegImm8(X86Reg::R8, 48);
                    masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                    masm.Jcc(Condition::NotEqual, deopt_lbl);
                    masm.MovRegReg(X86Reg::RDX, X86Reg::RAX);
                    masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                    masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                    masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RDX, kTypeOffset);
                    masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::String));
                    masm.Jcc(Condition::Equal, deopt_lbl);
                    masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSBigInt));
                    masm.Jcc(Condition::Equal, deopt_lbl);
                    masm.Bind(is_truthy);
                    masm.Jmp(fall);
                    masm.Bind(is_falsy);
                    masm.Jmp(taken);
                    break;
                }
                case Opcode::Return:
                    masm.Jmp(inl_exit);
                    break;
                default:
                    masm.Jmp(deopt_lbl);
                    break;
            }
        }
        masm.Bind(inl_exit);
        if (inline_cur_ctx_env) {
            masm.MovRegToMem(X86Reg::RBP, kCallTempOffset2, X86Reg::RAX);
            masm.SubRspImm32(40);
            masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_CurrentEnv));
            masm.CallReg(X86Reg::R10);
            masm.AddRspImm32(40);
            masm.MovRegReg(X86Reg::R13, X86Reg::RAX);
            masm.MovMemToReg(X86Reg::RAX, X86Reg::RBP, kCallTempOffset2);
        }
    };

    size_t pc = start_pc;

    while (pc < end_pc) {
        const size_t op_pc = pc;
        if (is_jump_target[pc]) {
            flush_all_xmm();
            clear_bb_obj();
        }
        masm.Bind(labels[pc]);
        Opcode op = static_cast<Opcode>(code[pc++]);
        if (!is_xmm_aware_op(op)) {
            flush_all_xmm();
        }
        if (!is_obj_cache_preserving_op(op)) {
            clear_bb_obj();
        }
        JITLabel* cur_deopt_ptr = &deopt_bailout_label;
        if (is_osr) {
            OSRDeoptStub st;
            st.op_pc = op_pc;
            st.keep_acc = (op == Opcode::StaNamed || op == Opcode::StaKeyed || op == Opcode::StaCurrentContextSlot);
            st.acc_in_xmm0 = (op == Opcode::LdaNamed || op == Opcode::LdaKeyed) ? false : acc_in_xmm0;
            for (int i = 0; i < 4; ++i) st.xmm_owner[i] = xmm_owner[2 + i];
            osr_deopt_stubs.push_back(st);
            cur_deopt_ptr = &osr_deopt_stubs.back().label;
        }
        JITLabel& cur_deopt = *cur_deopt_ptr;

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
                bb_obj[reg].valid = false;
                if (acc_in_xmm0) {
                    uint8_t k = alloc_xmm_for_reg(reg);
                    masm.Movsd(k, 0);
                } else {
                    invalidate_reg_xmm(reg);
                    masm.MovRegToMem(reg_base, reg_disp(reg), X86Reg::RAX);
                }
                break;
            }
            case Opcode::Ldar: {
                uint8_t reg = code[pc++];
                if (reg_xmm[reg] >= 2) {
                    uint8_t k = static_cast<uint8_t>(reg_xmm[reg]);
                    xmm_last_use[k] = ++xmm_use_clock;
                    masm.Movsd(0, k);
                    acc_in_xmm0 = true;
                } else {
                    acc_in_xmm0 = false;
                    masm.MovMemToReg(X86Reg::RAX, reg_base, reg_disp(reg));
                }
                break;
            }
            case Opcode::Mov: {
                uint8_t src = code[pc++];
                uint8_t dst = code[pc++];
                bb_obj[dst].valid = false;
                masm.MovMemToReg(X86Reg::RAX, reg_base, reg_disp(src));
                masm.MovRegToMem(reg_base, reg_disp(dst), X86Reg::RAX);
                break;
            }
            case Opcode::LdaThis:
                masm.MovMemToReg(X86Reg::RAX, X86Reg::RBP, kThisSlotOffset);
                break;
            case Opcode::CreateObject:
            case Opcode::CreateEmptyArrayLiteral: {
                const bool is_arr = (op == Opcode::CreateEmptyArrayLiteral);
                const uint32_t alloc_size = static_cast<uint32_t>(is_arr ? sizeof(JSArray) : sizeof(JSObject));
                JITLabel slow_alloc, alloc_done;
                if (void* fa_ptr = Aether_JIT_GetFastAllocState()) {
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(fa_ptr));
                    masm.MovMemToReg(X86Reg::RCX, X86Reg::R10, 0); // cursor
                    masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                    masm.Jcc(Condition::Equal, slow_alloc);
                    masm.LeaMemToReg(X86Reg::RDX, X86Reg::RCX, static_cast<int32_t>(alloc_size)); // next
                    masm.MovMemToReg(X86Reg::R8, X86Reg::R10, 8); // limit
                    masm.CmpRegReg(X86Reg::RDX, X86Reg::R8);
                    masm.Jcc(Condition::Above, slow_alloc);
                    // mov r8d, [r10 + 80] (young_count); cmp r8d, [r10 + 84] (young_cap)
                    masm.Emit8(0x45); masm.Emit8(0x8B); masm.Emit8(0x42); masm.Emit8(80);
                    masm.Emit8(0x45); masm.Emit8(0x3B); masm.Emit8(0x42); masm.Emit8(84);
                    masm.Jcc(Condition::AboveOrEqual, slow_alloc);
                    // Commit cursor
                    masm.MovRegToMem(X86Reg::R10, 0, X86Reg::RDX);
                    // Write vptr, root_shape, meta_packed, prototype_, in_object_slots_[0..1], extra_bits_
                    masm.MovMemToReg(X86Reg::R9, X86Reg::R10, is_arr ? 24 : 16);
                    masm.MovRegToMem(X86Reg::RCX, 0, X86Reg::R9);
                    masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 48);
                    masm.MovRegToMem(X86Reg::RCX, 8, X86Reg::R9);
                    masm.MovMemToReg(X86Reg::R9, X86Reg::R10, is_arr ? 40 : 32);
                    masm.MovRegToMem(X86Reg::RCX, 16, X86Reg::R9);
                    masm.MovMemToReg(X86Reg::R9, X86Reg::R10, is_arr ? 64 : 56);
                    masm.MovRegToMem(X86Reg::RCX, 24, X86Reg::R9);
                    masm.MovRegImm64(X86Reg::R9, TaggedValue::Empty().RawBits());
                    masm.MovRegToMem(X86Reg::RCX, 32, X86Reg::R9);
                    masm.MovRegToMem(X86Reg::RCX, 40, X86Reg::R9);
                    masm.XorRegReg(X86Reg::R9, X86Reg::R9);
                    masm.MovRegToMem(X86Reg::RCX, 48, X86Reg::R9);
                    if (is_arr) {
                        masm.MovRegToMem(X86Reg::RCX, 56, X86Reg::R9); // elements_ = nullptr
                    }
                    // Set ImmixBlock::object_starts bit: block = rcx & ~0x7FFF, bit_idx = (rcx & 0x7FFF) >> 3
                    masm.MovRegImm64(X86Reg::RDX, ~static_cast<uint64_t>(kImmixBlockSize - 1));
                    masm.MovRegReg(X86Reg::R9, X86Reg::RCX);
                    masm.AndRegReg(X86Reg::R9, X86Reg::RDX);
                    // add r9, 256 (offsetof(ImmixBlock, object_starts))
                    masm.Emit8(0x49); masm.Emit8(0x81); masm.Emit8(0xC1);
                    masm.Emit32(static_cast<uint32_t>(offsetof(ImmixBlock, object_starts)));
                    masm.MovRegReg(X86Reg::R11, X86Reg::RCX);
                    masm.AndRegImm32(X86Reg::R11, static_cast<uint32_t>(kImmixBlockSize - 1));
                    masm.ShrRegImm8(X86Reg::R11, 3);
                    // bts qword ptr [r9], r11
                    masm.Emit8(0x4D); masm.Emit8(0x0F); masm.Emit8(0xAB); masm.Emit8(0x19);
                    // fast_young_buf_[young_count++] = rcx
                    masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 72);
                    masm.MovRegReg32(X86Reg::R11, X86Reg::R8);
                    masm.ShlRegImm8(X86Reg::R11, 3);
                    masm.AddRegReg(X86Reg::R9, X86Reg::R11);
                    masm.MovRegToMem(X86Reg::R9, 0, X86Reg::RCX);
                    masm.AddRegImm32(X86Reg::R8, 1);
                    // mov dword ptr [r10 + 80], r8d
                    masm.Emit8(0x45); masm.Emit8(0x89); masm.Emit8(0x42); masm.Emit8(80);
                    // Tag as HeapObject in RAX
                    masm.MovRegImm64(X86Reg::RAX, TaggedValue::kTagHeapObject);
                    masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jmp(alloc_done);
                }
                masm.Bind(slow_alloc);
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(is_arr ? &Aether_JIT_CreateEmptyArray : &Aether_JIT_CreateObject));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                masm.Bind(alloc_done);
                break;
            }
            case Opcode::LdaNamed: {
                uint8_t obj_reg = code[pc++];
                uint16_t name_idx = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8)); pc += 2;
                uint16_t slot_id = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8)); pc += 2;
                const uint32_t packed = static_cast<uint32_t>(name_idx) | (static_cast<uint32_t>(slot_id) << 16);
                FeedbackSlot* fb_ptr = const_cast<BytecodeArray&>(bytecode).GetFeedbackVector().GetSlotPtr(slot_id);
                flush_reg_xmm(obj_reg);
                acc_in_xmm0 = false;
                bool is_length_key = false;
                if (name_idx < bytecode.Constants().size()) {
                    TaggedValue nv = bytecode.Constants()[name_idx];
                    if (nv.IsHeapObject() && nv.AsHeapObject()->IsString()) {
                        is_length_key = (static_cast<JSString*>(nv.AsHeapObject())->View() == "length");
                    }
                }

                // Specialized monomorphic own-slot fast path (eliminates state/is_proto/in_object/slot reloads; falls back to C++ Aether_JIT_LdaNamed on miss).
                const FeedbackSlot fb_snap = *fb_ptr;
                constexpr bool can_spec_deopt = false;
                if (!is_length_key && fb_snap.state == FeedbackSlot::State::Monomorphic &&
                    fb_snap.is_proto_load == 0 && fb_snap.cached_shape != nullptr && fb_snap.cached_slot < 64) {
                    const uint64_t expected_shape = reinterpret_cast<uint64_t>(fb_snap.cached_shape);
                    const bool in_obj = fb_snap.cached_in_object;
                    const uint32_t slot_idx = fb_snap.cached_slot;
                    const uint32_t ool_idx = in_obj ? 0 : (slot_idx - Shape::kDefaultInObjectProperties);
                    BBObjCacheEntry& ce = bb_obj[obj_reg];
                    const bool bb_hit = false;
                    if (in_obj || slot_idx >= Shape::kDefaultInObjectProperties) {
                        JITLabel spec_miss, spec_done;
                        JITLabel& miss_tgt = spec_miss;
                        if (!bb_hit) {
                            masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(obj_reg));
                            masm.MovRegReg(X86Reg::R8, X86Reg::RCX);
                            masm.ShrRegImm8(X86Reg::R8, 48);
                            masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                            masm.Jcc(Condition::NotEqual, miss_tgt);
                            masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                            masm.AndRegReg(X86Reg::RCX, X86Reg::R8);
                            masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
                            masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSObject));
                            masm.Jcc(Condition::NotEqual, miss_tgt);
                            masm.MovRegImm64(X86Reg::R9, reinterpret_cast<uint64_t>(fb_ptr));
                            masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbShapeOff);
                            masm.MovRegImm64(X86Reg::R10, expected_shape);
                            masm.CmpRegReg(X86Reg::R8, X86Reg::R10);
                            masm.Jcc(Condition::NotEqual, miss_tgt);
                            masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kShapeOffset);
                            masm.CmpRegReg(X86Reg::RDX, X86Reg::R10);
                            masm.Jcc(Condition::NotEqual, miss_tgt);
                            masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kExtraBitsOffset);
                            if (in_obj) {
                                JITLabel ex_ok, ex_obj_data;
                                masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                                masm.Jcc(Condition::Equal, ex_ok);
                                masm.MovRegReg(X86Reg::R8, X86Reg::RDX);
                                masm.AndRegImm32(X86Reg::R8, 1);
                                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                                masm.Jcc(Condition::Equal, ex_obj_data);
                                masm.Jmp(ex_ok);
                                masm.Bind(ex_obj_data);
                                masm.MovMemToReg(X86Reg::R8, X86Reg::RDX, kExtraAccessorsOff);
                                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                                masm.Jcc(Condition::NotEqual, miss_tgt);
                                masm.MovMemToReg(X86Reg::R8, X86Reg::RDX, kExtraDeletedOff);
                                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                                masm.Jcc(Condition::NotEqual, miss_tgt);
                                masm.Bind(ex_ok);
                            } else {
                                JITLabel ool_ready, ool_from_extra;
                                masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                                masm.Jcc(Condition::Equal, miss_tgt);
                                masm.MovRegReg(X86Reg::R8, X86Reg::RDX);
                                masm.AndRegImm32(X86Reg::R8, 1);
                                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                                masm.Jcc(Condition::Equal, ool_from_extra);
                                masm.MovRegImm64(X86Reg::R8, ~1ULL);
                                masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                                masm.Jmp(ool_ready);
                                masm.Bind(ool_from_extra);
                                // Clean ObjectExtraData* (e.g. Math, Array, Object, JSON): verify no accessors/deletes, load out_of_line_slots!
                                masm.MovMemToReg(X86Reg::R8, X86Reg::RDX, kExtraAccessorsOff);
                                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                                masm.Jcc(Condition::NotEqual, miss_tgt);
                                masm.MovMemToReg(X86Reg::R8, X86Reg::RDX, kExtraDeletedOff);
                                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                                masm.Jcc(Condition::NotEqual, miss_tgt);
                                masm.MovMemToReg(X86Reg::RDX, X86Reg::RDX, kExtraOolOff);
                                masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                                masm.Jcc(Condition::Equal, miss_tgt);
                                masm.Bind(ool_ready);
                                masm.MovMemToReg(X86Reg::R11, X86Reg::RDX, static_cast<int32_t>(sizeof(HeapObject)));
                                masm.AndRegImm32(X86Reg::R11, 0x7FFFFFFF);
                                masm.CmpRegImm32(X86Reg::R11, static_cast<int32_t>(ool_idx));
                                masm.Jcc(Condition::BelowOrEqual, miss_tgt);
                            }
                            if (can_spec_deopt) {
                                ce.shape = fb_snap.cached_shape;
                                ce.fb_slot = fb_ptr;
                                ce.valid = true;
                                ce.writable = false;
                                ce.checked_ool = !in_obj;
                                ce.checked_ool_len = in_obj ? 0 : (ool_idx + 1);
                            }
                        } else {
                            masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(obj_reg));
                            masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                            masm.AndRegReg(X86Reg::RCX, X86Reg::R8);
                            if (!in_obj) {
                                masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kExtraBitsOffset);
                                if (!ce.checked_ool) {
                                    masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                                    masm.Jcc(Condition::Equal, cur_deopt);
                                    masm.MovRegReg(X86Reg::R8, X86Reg::RDX);
                                    masm.AndRegImm32(X86Reg::R8, 1);
                                    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                                    masm.Jcc(Condition::Equal, cur_deopt);
                                }
                                masm.MovRegImm64(X86Reg::R8, ~1ULL);
                                masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                                if (!ce.checked_ool || ool_idx >= ce.checked_ool_len) {
                                    masm.MovMemToReg(X86Reg::R11, X86Reg::RDX, static_cast<int32_t>(sizeof(HeapObject)));
                                    masm.AndRegImm32(X86Reg::R11, 0x7FFFFFFF);
                                    masm.CmpRegImm32(X86Reg::R11, static_cast<int32_t>(ool_idx));
                                    masm.Jcc(Condition::BelowOrEqual, cur_deopt);
                                    ce.checked_ool = true;
                                    ce.checked_ool_len = ool_idx + 1;
                                }
                            }
                        }
                        if (in_obj) {
                            masm.MovMemToReg(X86Reg::RAX, X86Reg::RCX, kInObjOffset + static_cast<int32_t>(slot_idx * 8));
                        } else {
                            masm.MovMemToReg(X86Reg::RAX, X86Reg::RDX, static_cast<int32_t>(FixedArray::kHeaderSize + ool_idx * 8));
                        }
                        masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                        masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                        masm.Jcc(Condition::Equal, miss_tgt);
                        if (!can_spec_deopt) {
                            masm.Jmp(spec_done);
                            masm.Bind(spec_miss);
                            masm.MovRegImm64(kJITArg0Reg, kSelfBytecodeAddr);
                            masm.MovMemToReg(kJITArg1Reg, reg_base, reg_disp(obj_reg));
                            masm.MovRegImm32(kJITArg2Reg, packed);
                            {
                                bool saved_xmm = emit_cold_save_xmm();
                                if (!saved_xmm) masm.SubRspImm32(40);
                                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_LdaNamed));
                                masm.CallReg(X86Reg::R10);
                                if (saved_xmm) emit_cold_restore_xmm(true);
                                else masm.AddRspImm32(40);
                            }
                            masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                            masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                            masm.Jcc(Condition::Equal, cur_deopt);
                            masm.Bind(spec_done);
                        }
                        break;
                    }
                }
                if (!is_length_key) {
                    clear_bb_obj();
                }

                // Inline monomorphic own-slot IC fast path (zero C++ call for hot property reads!)
                JITLabel slow_load, load_done;
                masm.MovMemToReg(X86Reg::RAX, reg_base, reg_disp(obj_reg));
                masm.MovRegReg(X86Reg::RCX, X86Reg::RAX);
                masm.ShrRegImm8(X86Reg::RCX, 48);
                masm.CmpRegImm32(X86Reg::RCX, 0x7FFA);
                masm.Jcc(Condition::NotEqual, slow_load);
                masm.MovRegReg(X86Reg::RCX, X86Reg::RAX);
                masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                masm.AndRegReg(X86Reg::RCX, X86Reg::R8); // RCX = HeapObject*
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
                if (is_length_key) {
                    JITLabel not_array_len, arr_len_zero;
                    masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSArray));
                    masm.Jcc(Condition::NotEqual, not_array_len);
                    masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kArrElemsOffset);
                    masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                    masm.Jcc(Condition::Equal, arr_len_zero);
                    masm.MovMemToReg(X86Reg::RAX, X86Reg::RDX, static_cast<int32_t>(sizeof(HeapObject)));
                    masm.AndRegImm32(X86Reg::RAX, 0x7FFFFFFF);
                    masm.MovRegImm64(X86Reg::RDX, TaggedValue::kTagSmi);
                    masm.OrRegReg(X86Reg::RAX, X86Reg::RDX);
                    masm.Jmp(load_done);
                    masm.Bind(arr_len_zero);
                    masm.MovRegImm64(X86Reg::RAX, TaggedValue::FromSmi(0).RawBits());
                    masm.Jmp(load_done);
                    masm.Bind(not_array_len);
                }
                JITLabel type_ok_for_ic;
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSObject));
                masm.Jcc(Condition::Equal, type_ok_for_ic);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSArray));
                masm.Jcc(Condition::NotEqual, slow_load);
                masm.Bind(type_ok_for_ic);
                // Check extra_bits == 0 or (extra_bits & 1) == 1 (no accessors/deleted!)
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kExtraBitsOffset);
                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                JITLabel extra_ok;
                masm.Jcc(Condition::Equal, extra_ok);
                masm.AndRegImm32(X86Reg::R8, 1);
                masm.CmpRegImm32(X86Reg::R8, 1);
                masm.Jcc(Condition::NotEqual, slow_load);
                masm.Bind(extra_ok);
                // Check FeedbackSlot state == Monomorphic && shape match (own OR 1-hop proto load!)
                masm.MovRegImm64(X86Reg::R9, reinterpret_cast<uint64_t>(fb_ptr));
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFbStateOff);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(FeedbackSlot::State::Monomorphic));
                masm.Jcc(Condition::NotEqual, slow_load);
                masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbShapeOff);
                masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kShapeOffset);
                masm.CmpRegReg(X86Reg::R8, X86Reg::RDX);
                masm.Jcc(Condition::NotEqual, slow_load);
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFbIsProtoOff);
                masm.CmpRegImm32(X86Reg::R8, 0);
                JITLabel holder_ready;
                masm.Jcc(Condition::Equal, holder_ready);
                // 1-hop prototype load: RCX = obj->prototype_, check proto != null, proto->shape == target_shape, no accessors/deleted
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RCX, kProtoOffset);
                masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, slow_load);
                masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbTargetShapeOff);
                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                masm.Jcc(Condition::Equal, slow_load);
                masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kShapeOffset);
                masm.CmpRegReg(X86Reg::R8, X86Reg::RDX);
                masm.Jcc(Condition::NotEqual, slow_load);
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kExtraBitsOffset);
                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                masm.Jcc(Condition::Equal, holder_ready);
                masm.AndRegImm32(X86Reg::R8, 1);
                masm.CmpRegImm32(X86Reg::R8, 1);
                masm.Jcc(Condition::NotEqual, slow_load);
                masm.Bind(holder_ready);
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFbInObjOff);
                masm.CmpRegImm32(X86Reg::R8, 1);
                JITLabel ool_load;
                masm.Jcc(Condition::NotEqual, ool_load);
                // Direct in-object slot load (slot 0 or 1)!
                masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbSlotOff);
                masm.AndRegImm32(X86Reg::R8, 1);
                JITLabel slot1;
                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                masm.Jcc(Condition::NotEqual, slot1);
                masm.MovMemToReg(X86Reg::RAX, X86Reg::RCX, kInObjOffset);
                masm.Jmp(load_done);
                masm.Bind(slot1);
                masm.MovMemToReg(X86Reg::RAX, X86Reg::RCX, kInObjOffset + 8);
                masm.Jmp(load_done);

                // Direct out-of-line FixedArray* slot load (slot >= 2, zero C++ call!)
                masm.Bind(ool_load);
                masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kExtraBitsOffset);
                masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                masm.Jcc(Condition::Equal, slow_load);
                // Bit 0 == 1 means direct tagged FixedArray*
                masm.MovRegReg(X86Reg::R8, X86Reg::RDX);
                masm.AndRegImm32(X86Reg::R8, 1);
                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                masm.Jcc(Condition::Equal, slow_load);
                masm.MovRegImm64(X86Reg::R8, ~1ULL);
                masm.AndRegReg(X86Reg::RDX, X86Reg::R8); // RDX = FixedArray*
                // Check ool_idx < ool->Length()
                masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbSlotOff);
                masm.MovRegReg32(X86Reg::R8, X86Reg::R8); // zero-extend uint32 cached_slot (adjacent bool cached_in_object!)
                masm.SubRegImm32(X86Reg::R8, static_cast<int32_t>(Shape::kDefaultInObjectProperties));
                masm.CmpRegImm32(X86Reg::R8, 0);
                masm.Jcc(Condition::Less, slow_load);
                masm.MovMemToReg(X86Reg::R11, X86Reg::RDX, static_cast<int32_t>(sizeof(HeapObject))); // uint32 length_ at offset 24
                masm.AndRegImm32(X86Reg::R11, 0x7FFFFFFF);
                masm.CmpRegReg32(X86Reg::R8, X86Reg::R11);
                masm.Jcc(Condition::AboveOrEqual, slow_load);
                // RAX = *(TaggedValue*)((char*)RDX + kHeaderSize + R8 * 8)
                masm.ShlRegImm8(X86Reg::R8, 3);
                masm.AddRegReg(X86Reg::RDX, X86Reg::R8);
                masm.MovMemToReg(X86Reg::RAX, X86Reg::RDX, static_cast<int32_t>(FixedArray::kHeaderSize));
                masm.Jmp(load_done);

                masm.Bind(slow_load);
                masm.MovRegImm64(kJITArg0Reg, kSelfBytecodeAddr);
                masm.MovMemToReg(kJITArg1Reg, reg_base, reg_disp(obj_reg));
                masm.MovRegImm32(kJITArg2Reg, packed);
                {
                    bool saved_xmm = emit_cold_save_xmm();
                    if (!saved_xmm) masm.SubRspImm32(40);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_LdaNamed));
                    masm.CallReg(X86Reg::R10);
                    if (saved_xmm) emit_cold_restore_xmm(true);
                    else masm.AddRspImm32(40);
                }
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, cur_deopt);
                masm.Bind(load_done);
                // Guard empty slot on fast path
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, cur_deopt);
                break;
            }
            case Opcode::StaNamed: {
                uint8_t obj_reg = code[pc++];
                uint16_t name_idx = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8)); pc += 2;
                uint16_t slot_id = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8)); pc += 2;
                const uint32_t packed = static_cast<uint32_t>(name_idx) | (static_cast<uint32_t>(slot_id) << 16);
                FeedbackSlot* fb_ptr = const_cast<BytecodeArray&>(bytecode).GetFeedbackVector().GetSlotPtr(slot_id);

                // Inline monomorphic in-object StaNamed IC (young, extensible, non-frozen JSObject -> zero C++ call, zero write barrier!)
                flush_reg_xmm(obj_reg);
                const bool acc_known_non_heap = acc_in_xmm0;
                materialize_acc();
                const FeedbackSlot fb_store_snap = *fb_ptr;
                constexpr bool can_store_spec_deopt = false;
                if (fb_store_snap.state == FeedbackSlot::State::Monomorphic &&
                    fb_store_snap.cached_shape != nullptr && fb_store_snap.target_shape == nullptr &&
                    fb_store_snap.cached_slot < 64) {
                    const uint64_t expected_shape = reinterpret_cast<uint64_t>(fb_store_snap.cached_shape);
                    const bool in_obj = fb_store_snap.cached_in_object;
                    const uint32_t slot_idx = fb_store_snap.cached_slot;
                    const uint32_t ool_idx = in_obj ? 0 : (slot_idx - Shape::kDefaultInObjectProperties);
                    BBObjCacheEntry& ce = bb_obj[obj_reg];
                    const bool bb_hit = false;
                    if (in_obj || slot_idx >= Shape::kDefaultInObjectProperties) {
                        JITLabel s_miss, s_done, s_deopt_save_acc;
                        JITLabel& miss_tgt = s_miss;
                        if (!bb_hit) {
                            masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(obj_reg));
                            masm.MovRegReg(X86Reg::R8, X86Reg::RCX);
                            masm.ShrRegImm8(X86Reg::R8, 48);
                            masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                            masm.Jcc(Condition::NotEqual, miss_tgt);
                            masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                            masm.AndRegReg(X86Reg::RCX, X86Reg::R8);
                            masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
                            masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSObject));
                            masm.Jcc(Condition::NotEqual, miss_tgt);
                            masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kGCMetaOffset);
                            constexpr uint32_t kFrozExtMask = HeapObject::kFrozenBit | HeapObject::kExtensibleBit;
                            masm.AndRegImm32(X86Reg::R8, kFrozExtMask);
                            masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObject::kExtensibleBit));
                            masm.Jcc(Condition::NotEqual, miss_tgt);
                            masm.MovRegImm64(X86Reg::R9, reinterpret_cast<uint64_t>(fb_ptr));
                            masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbShapeOff);
                            masm.MovRegImm64(X86Reg::R10, expected_shape);
                            masm.CmpRegReg(X86Reg::R8, X86Reg::R10);
                            masm.Jcc(Condition::NotEqual, miss_tgt);
                            masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kShapeOffset);
                            masm.CmpRegReg(X86Reg::RDX, X86Reg::R10);
                            masm.Jcc(Condition::NotEqual, miss_tgt);
                            if constexpr (can_store_spec_deopt) {
                                ce.shape = fb_store_snap.cached_shape;
                                ce.fb_slot = fb_ptr;
                                ce.valid = true;
                                ce.writable = true;
                                ce.checked_ool = false;
                                ce.checked_ool_len = 0;
                            }
                        } else {
                            masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(obj_reg));
                            masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                            masm.AndRegReg(X86Reg::RCX, X86Reg::R8);
                            if (!ce.writable) {
                                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kGCMetaOffset);
                                constexpr uint32_t kFrozExtMask = HeapObject::kFrozenBit | HeapObject::kExtensibleBit;
                                masm.AndRegImm32(X86Reg::R8, kFrozExtMask);
                                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObject::kExtensibleBit));
                                masm.Jcc(Condition::NotEqual, miss_tgt);
                                ce.writable = true;
                            }
                        }
                        if (!acc_known_non_heap) {
                            masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kGCMetaOffset);
                            masm.AndRegImm32(X86Reg::R8, static_cast<uint32_t>(HeapObject::kOldGenBit));
                            JITLabel wb_ok;
                            masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                            masm.Jcc(Condition::Equal, wb_ok);
                            masm.MovRegReg(X86Reg::R8, X86Reg::RAX);
                            masm.ShrRegImm8(X86Reg::R8, 48);
                            masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                            masm.Jcc(Condition::Equal, miss_tgt);
                            masm.Bind(wb_ok);
                        }
                        if (in_obj) {
                            masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kExtraBitsOffset);
                            JITLabel ex_ok;
                            masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                            masm.Jcc(Condition::Equal, ex_ok);
                            masm.AndRegImm32(X86Reg::R8, 1);
                            masm.CmpRegImm32(X86Reg::R8, 1);
                            masm.Jcc(Condition::NotEqual, miss_tgt);
                            masm.Bind(ex_ok);
                            masm.MovRegToMem(X86Reg::RCX, kInObjOffset + static_cast<int32_t>(slot_idx * 8), X86Reg::RAX);
                        } else {
                            masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kExtraBitsOffset);
                            if (!bb_hit || !ce.checked_ool) {
                                masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                                masm.Jcc(Condition::Equal, miss_tgt);
                                masm.MovRegReg(X86Reg::R8, X86Reg::RDX);
                                masm.AndRegImm32(X86Reg::R8, 1);
                                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                                masm.Jcc(Condition::Equal, miss_tgt);
                            }
                            masm.MovRegImm64(X86Reg::R8, ~1ULL);
                            masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                            if (!bb_hit || !ce.checked_ool || ool_idx >= ce.checked_ool_len) {
                                masm.MovMemToReg(X86Reg::R11, X86Reg::RDX, static_cast<int32_t>(sizeof(HeapObject)));
                                masm.AndRegImm32(X86Reg::R11, 0x7FFFFFFF);
                                masm.CmpRegImm32(X86Reg::R11, static_cast<int32_t>(ool_idx));
                                masm.Jcc(Condition::BelowOrEqual, miss_tgt);
                                if (can_store_spec_deopt) {
                                    ce.checked_ool = true;
                                    ce.checked_ool_len = ool_idx + 1;
                                }
                            }
                            masm.MovRegToMem(X86Reg::RDX, static_cast<int32_t>(FixedArray::kHeaderSize + ool_idx * 8), X86Reg::RAX);
                        }
                        if constexpr (!can_store_spec_deopt) {
                            masm.Jmp(s_done);
                            masm.Bind(s_miss);
                            if (is_osr) masm.MovRegToMem(X86Reg::R15, 0, X86Reg::RAX);
                            masm.MovRegReg(kJITArg3Reg, X86Reg::RAX);
                            masm.MovRegImm64(kJITArg0Reg, kSelfBytecodeAddr);
                            masm.MovMemToReg(kJITArg1Reg, reg_base, reg_disp(obj_reg));
                            masm.MovRegImm32(kJITArg2Reg, packed);
                            {
                                bool saved_xmm = emit_cold_save_xmm();
                                if (!saved_xmm) masm.SubRspImm32(40);
                                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_StaNamed));
                                masm.CallReg(X86Reg::R10);
                                if (saved_xmm) emit_cold_restore_xmm(true);
                                else masm.AddRspImm32(40);
                            }
                            masm.TestRegReg(X86Reg::RAX, X86Reg::RAX);
                            masm.Jcc(Condition::Equal, cur_deopt);
                            masm.Bind(s_done);
                        } else {
                            masm.Jmp(s_done);
                            masm.Bind(s_deopt_save_acc);
                            if (is_osr) masm.MovRegToMem(X86Reg::R15, 0, X86Reg::RAX);
                            masm.Jmp(cur_deopt);
                            masm.Bind(s_done);
                        }
                        has_side_effect_in_fn = true;
                        break;
                    }
                }
                if (fb_store_snap.target_shape != nullptr || fb_store_snap.state != FeedbackSlot::State::Monomorphic) {
                    clear_bb_obj();
                }
                has_side_effect_in_fn = true;
                JITLabel slow_store, store_done;
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(obj_reg));
                masm.MovRegReg(X86Reg::R8, X86Reg::RCX);
                masm.ShrRegImm8(X86Reg::R8, 48);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                masm.Jcc(Condition::NotEqual, slow_store);
                masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                masm.AndRegReg(X86Reg::RCX, X86Reg::R8); // RCX = HeapObject*
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSObject));
                masm.Jcc(Condition::NotEqual, slow_store);
                // Check !IsFrozen() && IsExtensible() (wait: allow old objects too for non-HeapObject overwrites!)
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kGCMetaOffset);
                constexpr uint32_t kFrozenExtMask = HeapObject::kFrozenBit | HeapObject::kExtensibleBit;
                masm.AndRegImm32(X86Reg::R8, kFrozenExtMask);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObject::kExtensibleBit));
                masm.Jcc(Condition::NotEqual, slow_store);
                // Check FeedbackSlot state == Monomorphic && shape match
                masm.MovRegImm64(X86Reg::R9, reinterpret_cast<uint64_t>(fb_ptr));
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFbStateOff);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(FeedbackSlot::State::Monomorphic));
                masm.Jcc(Condition::NotEqual, slow_store);
                masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbShapeOff);
                masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kShapeOffset);
                masm.CmpRegReg(X86Reg::R8, X86Reg::RDX);
                masm.Jcc(Condition::NotEqual, slow_store);
                // Distinguish overwrite (target_shape == nullptr) vs young in-object transition (target_shape != nullptr)
                masm.MovMemToReg(X86Reg::RDX, X86Reg::R9, kFbTargetShapeOff);
                masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                JITLabel check_ow_extra, do_inobj_write, do_ool_ow_write;
                masm.Jcc(Condition::Equal, check_ow_extra);
                // Transition: require !IsOld(), then validate proto chain (depth 0/1/2) via ProtoCleanEntry + epoch!
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kGCMetaOffset);
                masm.AndRegImm32(X86Reg::R8, static_cast<uint32_t>(HeapObject::kOldGenBit));
                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                masm.Jcc(Condition::NotEqual, slow_store);
                // Require extra_bits_ == 0 (for in-object) OR tagged FixedArray* (bit 0 == 1, for OOL).
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kExtraBitsOffset);
                JITLabel trans_extra_ok;
                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                masm.Jcc(Condition::Equal, trans_extra_ok);
                masm.AndRegImm32(X86Reg::R8, 1);
                masm.CmpRegImm32(X86Reg::R8, 1);
                masm.Jcc(Condition::NotEqual, slow_store);
                masm.Bind(trans_extra_ok);

                // Validate prototype chain (depth 0 ok immediately; depth 1/2 checked against ProtoCleanEntry + g_proto_attr_epoch).
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kProtoOffset);
                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                JITLabel trans_proto_ok, grand_shape_done;
                masm.Jcc(Condition::Equal, trans_proto_ok);
                {
                    const size_t pt_idx = (reinterpret_cast<uintptr_t>(fb_ptr) >> 5) & 511U;
                    const uint64_t entry_addr = reinterpret_cast<uint64_t>(
                        static_cast<uint8_t*>(Aether_JIT_GetProtoCleanTable()) + pt_idx * 40);
                    const uint64_t epoch_addr = reinterpret_cast<uint64_t>(Aether_JIT_GetProtoAttrEpochPtr());
                    auto cmp_r11_entry = [&](uint8_t disp) {
                        // cmp r11, qword ptr [r10 + disp]
                        masm.Emit8(0x4D); masm.Emit8(0x3B); masm.Emit8(0x5A); masm.Emit8(disp);
                    };
                    masm.MovRegImm64(X86Reg::R10, entry_addr);
                    masm.MovMemToReg(X86Reg::R11, X86Reg::R10, 0);
                    masm.CmpRegReg(X86Reg::R11, X86Reg::R9); // entry.slot == fb_ptr
                    masm.Jcc(Condition::NotEqual, slow_store);
                    masm.MovMemToReg(X86Reg::R11, X86Reg::RCX, kShapeOffset);
                    cmp_r11_entry(8); // entry.obj_shape == obj->shape
                    masm.Jcc(Condition::NotEqual, slow_store);
                    masm.MovMemToReg(X86Reg::R11, X86Reg::R8, kShapeOffset);
                    cmp_r11_entry(16); // entry.p1_shape == proto->shape
                    masm.Jcc(Condition::NotEqual, slow_store);
                    masm.MovMemToReg(X86Reg::R11, X86Reg::R8, kProtoOffset);
                    masm.TestRegReg(X86Reg::R11, X86Reg::R11);
                    masm.Jcc(Condition::Equal, grand_shape_done);
                    masm.MovMemToReg(X86Reg::R11, X86Reg::R11, kShapeOffset);
                    masm.Bind(grand_shape_done);
                    cmp_r11_entry(24); // entry.p2_shape == grand->shape (or 0)
                    masm.Jcc(Condition::NotEqual, slow_store);
                    masm.MovRegImm64(X86Reg::R11, epoch_addr);
                    masm.MovMemToReg(X86Reg::R11, X86Reg::R11, 0);
                    cmp_r11_entry(32); // entry.epoch == g_proto_attr_epoch
                    masm.Jcc(Condition::NotEqual, slow_store);
                }
                masm.Bind(trans_proto_ok);
                // Dispatch in-object vs already-allocated OOL transition!
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFbInObjOff);
                masm.CmpRegImm32(X86Reg::R8, 1);
                JITLabel do_ool_trans_write;
                masm.Jcc(Condition::NotEqual, do_ool_trans_write);
                masm.MovRegToMem(X86Reg::RCX, kShapeOffset, X86Reg::RDX);
                masm.Jmp(do_inobj_write);

                masm.Bind(do_ool_trans_write);
                // Inline OOL transition write; if extra_bits_ == 0 and ool_idx < 4, allocate FixedArray(cap=4) from FastAllocState LAB!
                masm.MovMemToReg(X86Reg::R10, X86Reg::RCX, kExtraBitsOffset);
                masm.TestRegReg(X86Reg::R10, X86Reg::R10);
                JITLabel has_ool_array;
                masm.Jcc(Condition::NotEqual, has_ool_array);
                if (void* fa_ptr = Aether_JIT_GetFastAllocState()) {
                    masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbSlotOff);
                    masm.SubRegImm32(X86Reg::R8, static_cast<int32_t>(Shape::kDefaultInObjectProperties));
                    masm.CmpRegImm32(X86Reg::R8, 4);
                    masm.Jcc(Condition::AboveOrEqual, slow_store);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(fa_ptr));
                    masm.MovMemToReg(X86Reg::R11, X86Reg::R10, 0); // cursor
                    masm.TestRegReg(X86Reg::R11, X86Reg::R11);
                    masm.Jcc(Condition::Equal, slow_store);
                    masm.LeaMemToReg(X86Reg::R9, X86Reg::R11, static_cast<int32_t>(FixedArray::ComputeAllocationSize(4)));
                    masm.MovMemToReg(X86Reg::RDX, X86Reg::R10, 8); // limit (target_shape reloaded from fb_ptr below)
                    masm.CmpRegReg(X86Reg::R9, X86Reg::RDX);
                    masm.Jcc(Condition::Above, slow_store);
                    // mov edx, [r10 + 80] (young_count); cmp edx, [r10 + 84] (young_cap)
                    masm.Emit8(0x41); masm.Emit8(0x8B); masm.Emit8(0x52); masm.Emit8(80);
                    masm.Emit8(0x41); masm.Emit8(0x3B); masm.Emit8(0x52); masm.Emit8(84);
                    masm.Jcc(Condition::AboveOrEqual, slow_store);
                    // Commit cursor
                    masm.MovRegToMem(X86Reg::R10, 0, X86Reg::R9);
                    // Push R11 into fast_young_buf_[edx++]
                    masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 72);
                    masm.MovRegReg32(X86Reg::RDX, X86Reg::RDX);
                    masm.Emit8(0x52); // push rdx
                    masm.ShlRegImm8(X86Reg::RDX, 3);
                    masm.AddRegReg(X86Reg::R9, X86Reg::RDX);
                    masm.MovRegToMem(X86Reg::R9, 0, X86Reg::R11);
                    masm.Emit8(0x5A); // pop rdx
                    masm.AddRegImm32(X86Reg::RDX, 1);
                    // mov dword ptr [r10 + 80], edx
                    masm.Emit8(0x41); masm.Emit8(0x89); masm.Emit8(0x52); masm.Emit8(80);
                    // Initialize FixedArray header (64 bytes, cap=4, len=ool_idx+1)
                    masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 88);
                    masm.MovRegToMem(X86Reg::R11, 0, X86Reg::R9);
                    masm.XorRegReg(X86Reg::R9, X86Reg::R9);
                    masm.MovRegToMem(X86Reg::R11, 8, X86Reg::R9);
                    masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 96);
                    masm.MovRegToMem(X86Reg::R11, 16, X86Reg::R9);
                    masm.MovRegImm64(X86Reg::R9, 4ULL << 32);
                    masm.MovRegReg32(X86Reg::RDX, X86Reg::R8);
                    masm.AddRegImm32(X86Reg::RDX, 1);
                    masm.OrRegReg(X86Reg::R9, X86Reg::RDX);
                    masm.MovRegToMem(X86Reg::R11, static_cast<int32_t>(sizeof(HeapObject)), X86Reg::R9);
                    // Fill 4 slots with Empty, then write RAX at elements_[ool_idx]
                    masm.MovRegImm64(X86Reg::R9, TaggedValue::Empty().RawBits());
                    masm.MovRegToMem(X86Reg::R11, static_cast<int32_t>(FixedArray::kHeaderSize), X86Reg::R9);
                    masm.MovRegToMem(X86Reg::R11, static_cast<int32_t>(FixedArray::kHeaderSize + 8), X86Reg::R9);
                    masm.MovRegToMem(X86Reg::R11, static_cast<int32_t>(FixedArray::kHeaderSize + 16), X86Reg::R9);
                    masm.MovRegToMem(X86Reg::R11, static_cast<int32_t>(FixedArray::kHeaderSize + 24), X86Reg::R9);
                    masm.MovRegReg32(X86Reg::RDX, X86Reg::R8);
                    masm.ShlRegImm8(X86Reg::RDX, 3);
                    masm.AddRegReg(X86Reg::RDX, X86Reg::R11);
                    masm.MovRegToMem(X86Reg::RDX, static_cast<int32_t>(FixedArray::kHeaderSize), X86Reg::RAX);
                    // Set ImmixBlock::object_starts bit for R11
                    masm.MovRegImm64(X86Reg::RDX, ~static_cast<uint64_t>(kImmixBlockSize - 1));
                    masm.MovRegReg(X86Reg::R9, X86Reg::R11);
                    masm.AndRegReg(X86Reg::R9, X86Reg::RDX);
                    masm.Emit8(0x49); masm.Emit8(0x81); masm.Emit8(0xC1);
                    masm.Emit32(static_cast<uint32_t>(offsetof(ImmixBlock, object_starts)));
                    masm.MovRegReg(X86Reg::R8, X86Reg::R11);
                    masm.AndRegImm32(X86Reg::R8, static_cast<uint32_t>(kImmixBlockSize - 1));
                    masm.ShrRegImm8(X86Reg::R8, 3);
                    // bts qword ptr [r9], r8  (4D 0F AB 01)
                    masm.Emit8(0x4D); masm.Emit8(0x0F); masm.Emit8(0xAB); masm.Emit8(0x01);
                    // Store tagged FixedArray* (R11 | 1) in obj->extra_bits_ and publish target_shape last
                    masm.MovRegImm64(X86Reg::R8, 1);
                    masm.OrRegReg(X86Reg::R11, X86Reg::R8);
                    masm.MovRegToMem(X86Reg::RCX, kExtraBitsOffset, X86Reg::R11);
                    masm.MovRegImm64(X86Reg::R9, reinterpret_cast<uint64_t>(fb_ptr));
                    masm.MovMemToReg(X86Reg::RDX, X86Reg::R9, kFbTargetShapeOff);
                    masm.MovRegToMem(X86Reg::RCX, kShapeOffset, X86Reg::RDX);
                    masm.Jmp(store_done);
                } else {
                    masm.Jmp(slow_store);
                }
                masm.Bind(has_ool_array);
                masm.MovRegImm64(X86Reg::R8, ~1ULL);
                masm.AndRegReg(X86Reg::R10, X86Reg::R8); // R10 = FixedArray*
                masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbSlotOff);
                masm.SubRegImm32(X86Reg::R8, static_cast<int32_t>(Shape::kDefaultInObjectProperties));
                masm.CmpRegImm32(X86Reg::R8, 0);
                masm.Jcc(Condition::Less, slow_store);
                // Load [length_ | capacity_] into R11; check ool_idx < capacity_
                masm.MovMemToReg(X86Reg::R11, X86Reg::R10, static_cast<int32_t>(sizeof(HeapObject)));
                masm.MovRegReg(X86Reg::R9, X86Reg::R11);
                masm.ShrRegImm8(X86Reg::R9, 32); // R9d = capacity_
                masm.CmpRegReg32(X86Reg::R8, X86Reg::R9);
                masm.Jcc(Condition::AboveOrEqual, slow_store);
                // Update length_ if needed_len = ool_idx + 1 > length_
                masm.AddRegImm32(X86Reg::R8, 1); // R8d = needed_len
                masm.CmpRegReg32(X86Reg::R8, X86Reg::R11);
                JITLabel ool_len_ok;
                masm.Jcc(Condition::BelowOrEqual, ool_len_ok);
                // mov dword ptr [r10 + 24], r8d
                masm.Emit8(0x45); masm.Emit8(0x89); masm.Emit8(0x42); masm.Emit8(static_cast<uint8_t>(sizeof(HeapObject)));
                masm.Bind(ool_len_ok);
                masm.SubRegImm32(X86Reg::R8, 1); // R8d = ool_idx
                masm.ShlRegImm8(X86Reg::R8, 3);
                masm.AddRegReg(X86Reg::R8, X86Reg::R10);
                masm.MovRegToMem(X86Reg::R8, static_cast<int32_t>(FixedArray::kHeaderSize), X86Reg::RAX);
                masm.MovRegToMem(X86Reg::RCX, kShapeOffset, X86Reg::RDX); // publish shape last
                masm.Jmp(store_done);

                // Overwrite: reject ObjectExtraData (bit 0 == 0 && non-zero), and if old require !val.IsHeapObject()
                masm.Bind(check_ow_extra);
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kGCMetaOffset);
                masm.AndRegImm32(X86Reg::R8, static_cast<uint32_t>(HeapObject::kOldGenBit));
                JITLabel ow_wb_ok;
                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                masm.Jcc(Condition::Equal, ow_wb_ok);
                masm.MovRegReg(X86Reg::R8, X86Reg::RAX);
                masm.ShrRegImm8(X86Reg::R8, 48);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                masm.Jcc(Condition::Equal, slow_store); // old->young barrier handled in C++
                masm.Bind(ow_wb_ok);
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kExtraBitsOffset);
                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                JITLabel ow_extra_ok;
                masm.Jcc(Condition::Equal, ow_extra_ok);
                masm.AndRegImm32(X86Reg::R8, 1);
                masm.CmpRegImm32(X86Reg::R8, 1);
                masm.Jcc(Condition::NotEqual, slow_store);
                masm.Bind(ow_extra_ok);
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFbInObjOff);
                masm.CmpRegImm32(X86Reg::R8, 1);
                masm.Jcc(Condition::NotEqual, do_ool_ow_write);

                masm.Bind(do_inobj_write);
                masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbSlotOff);
                masm.AndRegImm32(X86Reg::R8, 1);
                JITLabel write_slot1;
                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                masm.Jcc(Condition::NotEqual, write_slot1);
                masm.MovRegToMem(X86Reg::RCX, kInObjOffset, X86Reg::RAX);
                masm.Jmp(store_done);
                masm.Bind(write_slot1);
                masm.MovRegToMem(X86Reg::RCX, kInObjOffset + 8, X86Reg::RAX);
                masm.Jmp(store_done);

                // Direct out-of-line FixedArray* overwrite (slot >= 2; zero C++ call, barrier already checked!)
                masm.Bind(do_ool_ow_write);
                masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kExtraBitsOffset);
                masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                masm.Jcc(Condition::Equal, slow_store);
                masm.MovRegImm64(X86Reg::R8, ~1ULL);
                masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbSlotOff);
                masm.SubRegImm32(X86Reg::R8, static_cast<int32_t>(Shape::kDefaultInObjectProperties));
                masm.CmpRegImm32(X86Reg::R8, 0);
                masm.Jcc(Condition::Less, slow_store);
                masm.MovMemToReg(X86Reg::R11, X86Reg::RDX, static_cast<int32_t>(sizeof(HeapObject)));
                masm.AndRegImm32(X86Reg::R11, 0x7FFFFFFF);
                masm.CmpRegReg32(X86Reg::R8, X86Reg::R11);
                masm.Jcc(Condition::AboveOrEqual, slow_store);
                masm.ShlRegImm8(X86Reg::R8, 3);
                masm.AddRegReg(X86Reg::RDX, X86Reg::R8);
                masm.MovRegToMem(X86Reg::RDX, static_cast<int32_t>(FixedArray::kHeaderSize), X86Reg::RAX);
                masm.Jmp(store_done);

                masm.Bind(slow_store);
                if (is_osr) masm.MovRegToMem(X86Reg::R15, 0, X86Reg::RAX);
                masm.MovRegReg(kJITArg3Reg, X86Reg::RAX);
                masm.MovRegImm64(kJITArg0Reg, kSelfBytecodeAddr);
                masm.MovMemToReg(kJITArg1Reg, reg_base, reg_disp(obj_reg));
                masm.MovRegImm32(kJITArg2Reg, packed);
                {
                    bool saved_xmm = emit_cold_save_xmm();
                    if (!saved_xmm) masm.SubRspImm32(40);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_StaNamed));
                    masm.CallReg(X86Reg::R10);
                    if (saved_xmm) emit_cold_restore_xmm(true);
                    else masm.AddRspImm32(40);
                }
                masm.TestRegReg(X86Reg::RAX, X86Reg::RAX);
                masm.Jcc(Condition::Equal, cur_deopt);
                masm.Bind(store_done);
                break;
            }
            case Opcode::LdaKeyed: {
                uint8_t obj_reg = code[pc++];
                uint8_t key_reg = code[pc++];
                pc += 2; // slot
                flush_reg_xmm(obj_reg);
                flush_reg_xmm(key_reg);
                acc_in_xmm0 = false;
                // Fast path: JSArray[Smi] direct bounds-checked element load
                JITLabel slow_keyed, keyed_done;
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(obj_reg));
                masm.MovRegReg(X86Reg::R8, X86Reg::RCX);
                masm.ShrRegImm8(X86Reg::R8, 48);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                masm.Jcc(Condition::NotEqual, slow_keyed);
                masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                masm.AndRegReg(X86Reg::RCX, X86Reg::R8); // RCX = HeapObject*
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSArray));
                masm.Jcc(Condition::NotEqual, slow_keyed);
                masm.MovMemToReg(X86Reg::RDX, reg_base, reg_disp(key_reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RDX, slow_keyed);
                masm.Movsxd(X86Reg::RDX, X86Reg::RDX);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::Less, slow_keyed);
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RCX, kArrElemsOffset); // FixedArray*
                masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, slow_keyed);
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, static_cast<int32_t>(sizeof(HeapObject))); // uint32 length_
                masm.AndRegImm32(X86Reg::R8, 0x7FFFFFFF);
                masm.CmpRegReg32(X86Reg::RDX, X86Reg::R8);
                masm.Jcc(Condition::AboveOrEqual, slow_keyed);
                masm.ShlRegImm8(X86Reg::RDX, 3);
                masm.AddRegReg(X86Reg::RCX, X86Reg::RDX);
                masm.MovMemToReg(X86Reg::RAX, X86Reg::RCX, static_cast<int32_t>(FixedArray::kHeaderSize));
                // Check for sparse hole sentinel (Empty)
                masm.MovRegImm64(X86Reg::R8, TaggedValue::Empty().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::R8);
                masm.Jcc(Condition::Equal, slow_keyed);
                masm.Jmp(keyed_done);

                masm.Bind(slow_keyed);
                masm.MovMemToReg(kJITArg0Reg, reg_base, reg_disp(obj_reg));
                masm.MovMemToReg(kJITArg1Reg, reg_base, reg_disp(key_reg));
                {
                    bool saved_xmm = emit_cold_save_xmm();
                    if (!saved_xmm) masm.SubRspImm32(40);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_LdaKeyed));
                    masm.CallReg(X86Reg::R10);
                    if (saved_xmm) emit_cold_restore_xmm(true);
                    else masm.AddRspImm32(40);
                }
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, cur_deopt);
                masm.Bind(keyed_done);
                break;
            }
            case Opcode::StaKeyed: {
                uint8_t obj_reg = code[pc++];
                uint8_t key_reg = code[pc++];
                pc += 2; // slot
                flush_reg_xmm(obj_reg);
                flush_reg_xmm(key_reg);
                const bool val_in_xmm0 = acc_in_xmm0;
                // Fast path: non-frozen, extra-data-free JSArray[Smi] direct overwrite (no sparse holes).
                JITLabel slow_sk, sk_done;
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(obj_reg));
                masm.MovRegReg(X86Reg::R8, X86Reg::RCX);
                masm.ShrRegImm8(X86Reg::R8, 48);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                masm.Jcc(Condition::NotEqual, slow_sk);
                masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                masm.AndRegReg(X86Reg::RCX, X86Reg::R8); // RCX = HeapObject*
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSArray));
                masm.Jcc(Condition::NotEqual, slow_sk);
                // Require !IsFrozen()
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kGCMetaOffset);
                masm.AndRegImm32(X86Reg::R8, static_cast<uint32_t>(HeapObject::kFrozenBit));
                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                masm.Jcc(Condition::NotEqual, slow_sk);
                // Require !GetExtraData() (extra_bits_ == 0 || (extra_bits_ & 1) != 0)
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kExtraBitsOffset);
                {
                    JITLabel ex_ok;
                    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                    masm.Jcc(Condition::Equal, ex_ok);
                    masm.AndRegImm32(X86Reg::R8, 1);
                    masm.CmpRegImm32(X86Reg::R8, 1);
                    masm.Jcc(Condition::NotEqual, slow_sk);
                    masm.Bind(ex_ok);
                }
                // Require non-negative Smi index
                masm.MovMemToReg(X86Reg::RDX, reg_base, reg_disp(key_reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RDX, slow_sk);
                masm.Movsxd(X86Reg::RDX, X86Reg::RDX);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::Less, slow_sk);
                // Load FixedArray* elements_ and bounds check
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RCX, kArrElemsOffset);
                masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, slow_sk);
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, static_cast<int32_t>(sizeof(HeapObject))); // uint32 length_
                masm.AndRegImm32(X86Reg::R8, 0x7FFFFFFF);
                masm.CmpRegReg32(X86Reg::RDX, X86Reg::R8);
                masm.Jcc(Condition::AboveOrEqual, slow_sk);
                // Write barrier: if !val_in_xmm0 and elems is old and val is HeapObject, take slow path.
                if (!val_in_xmm0) {
                    JITLabel wb_ok;
                    masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kGCMetaOffset);
                    masm.AndRegImm32(X86Reg::R8, static_cast<uint32_t>(HeapObject::kOldGenBit));
                    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                    masm.Jcc(Condition::Equal, wb_ok);
                    masm.MovRegReg(X86Reg::R8, X86Reg::RAX);
                    masm.ShrRegImm8(X86Reg::R8, 48);
                    masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                    masm.Jcc(Condition::Equal, slow_sk);
                    masm.Bind(wb_ok);
                }
                // Compute element slot address and skip sparse holes (Empty)
                masm.ShlRegImm8(X86Reg::RDX, 3);
                masm.AddRegReg(X86Reg::RCX, X86Reg::RDX);
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, static_cast<int32_t>(FixedArray::kHeaderSize));
                masm.MovRegImm64(X86Reg::R9, TaggedValue::Empty().RawBits());
                masm.CmpRegReg(X86Reg::R8, X86Reg::R9);
                masm.Jcc(Condition::Equal, slow_sk);
                if (val_in_xmm0) {
                    masm.MovsdXmmToMem(X86Reg::RCX, static_cast<int32_t>(FixedArray::kHeaderSize), 0);
                } else {
                    masm.MovRegToMem(X86Reg::RCX, static_cast<int32_t>(FixedArray::kHeaderSize), X86Reg::RAX);
                }
                masm.Jmp(sk_done);

                masm.Bind(slow_sk);
                if (val_in_xmm0) {
                    masm.MovsdXmmToMem(X86Reg::RBP, kCallTempOffset, 0);
                    masm.MovMemToReg(kJITArg2Reg, X86Reg::RBP, kCallTempOffset);
                } else {
                    masm.MovRegToMem(X86Reg::RBP, kCallTempOffset, X86Reg::RAX);
                    if (is_osr) masm.MovRegToMem(X86Reg::R15, 0, X86Reg::RAX);
                    masm.MovRegReg(kJITArg2Reg, X86Reg::RAX);
                }
                masm.MovMemToReg(kJITArg0Reg, reg_base, reg_disp(obj_reg));
                masm.MovMemToReg(kJITArg1Reg, reg_base, reg_disp(key_reg));
                {
                    bool saved_xmm = emit_cold_save_xmm();
                    if (!saved_xmm) masm.SubRspImm32(40);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_StaKeyed));
                    masm.CallReg(X86Reg::R10);
                    if (saved_xmm) emit_cold_restore_xmm(true);
                    else masm.AddRspImm32(40);
                }
                if (val_in_xmm0) {
                    masm.MovsdMemToXmm(0, X86Reg::RBP, kCallTempOffset);
                }
                masm.TestRegReg(X86Reg::RAX, X86Reg::RAX);
                masm.Jcc(Condition::Equal, cur_deopt);
                if (!val_in_xmm0) {
                    masm.MovMemToReg(X86Reg::RAX, X86Reg::RBP, kCallTempOffset);
                }
                masm.Bind(sk_done);
                break;
            }
            case Opcode::Construct: {
                uint8_t ctor_reg = code[pc++];
                uint8_t args_start = code[pc++];
                uint8_t arg_count = code[pc++];
                pc += 2; // slot
                const int32_t args_base_disp = -(56 + (static_cast<int32_t>(total_regs) + 1) * 8) - static_cast<int32_t>(arg_count * 8);
                for (uint8_t i = 0; i < arg_count; ++i) {
                    masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(static_cast<uint8_t>(args_start + i)));
                    masm.MovRegToMem(X86Reg::RBP, args_base_disp + static_cast<int32_t>(i * 8), X86Reg::RCX);
                }

                JITLabel slow_ctor, ctor_done;
                BytecodeArray::CallICEntry call_ic;
                void* fa_ptr = Aether_JIT_GetFastAllocState();
                if (fa_ptr && bytecode.LookupCallIC(static_cast<uint32_t>(op_pc), call_ic) &&
                    call_ic.is_construct && call_ic.callee_bc && call_ic.callee_bc != &bytecode) {
                    bool callee_uses_ctx = false, callee_uses_this = false;
                    ScanBytecodeTraits(*call_ic.callee_bc, callee_uses_ctx, callee_uses_this);
                    uint32_t inl_max_slot = 0;
                    const bool do_inline = !callee_uses_ctx &&
                        CanInlineSmallCallee(*call_ic.callee_bc, /*allow_this=*/true, inl_max_slot);
                    if (!callee_uses_ctx) {
                        masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(ctor_reg));
                        masm.MovRegReg(X86Reg::R8, X86Reg::RCX);
                        masm.ShrRegImm8(X86Reg::R8, 48);
                        masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                        masm.Jcc(Condition::NotEqual, slow_ctor);
                        masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                        masm.AndRegReg(X86Reg::RCX, X86Reg::R8);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
                        masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSFunction));
                        masm.Jcc(Condition::NotEqual, slow_ctor);
                        masm.MovMemToReg(X86Reg::R9, X86Reg::RCX, kFnDataOffset);
                        masm.TestRegReg(X86Reg::R9, X86Reg::R9);
                        masm.Jcc(Condition::Equal, slow_ctor);
                        masm.MovMemToReg(X86Reg::RDX, X86Reg::R9, kFnDataBcOffset);
                        masm.MovRegImm64(X86Reg::R8, reinterpret_cast<uint64_t>(call_ic.callee_bc));
                        masm.CmpRegReg(X86Reg::RDX, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, slow_ctor);
                        masm.MovMemToReg(X86Reg::RCX, X86Reg::RDX, kBcUniqueIdOffset);
                        masm.MovRegImm64(X86Reg::R8, call_ic.callee_bc_id);
                        masm.CmpRegReg(X86Reg::RCX, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, slow_ctor);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFnDataIsGenOffset);
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, slow_ctor);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFnDataIsAsyncOffset);
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, slow_ctor);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFnDataIsArrowOffset);
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, slow_ctor);
                        masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFnDataInstFieldsOffset);
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, slow_ctor);
                        // Resolve target tier2_raw_ (fallback tier1_raw_)
                        JITLabel have_ctor_exec;
                        masm.MovMemToReg(X86Reg::R10, X86Reg::RDX, kBcTier2RawOffset);
                        masm.TestRegReg(X86Reg::R10, X86Reg::R10);
                        masm.Jcc(Condition::NotEqual, have_ctor_exec);
                        masm.MovMemToReg(X86Reg::R10, X86Reg::RDX, kBcTier1RawOffset);
                        masm.TestRegReg(X86Reg::R10, X86Reg::R10);
                        masm.Jcc(Condition::Equal, slow_ctor);
                        masm.Bind(have_ctor_exec);
                        masm.MovMemToReg(X86Reg::R10, X86Reg::R10, 0); // ExecutableMemory::address_
                        masm.TestRegReg(X86Reg::R10, X86Reg::R10);
                        masm.Jcc(Condition::Equal, slow_ctor);
                        // Check ctor_prototype is a JSObject
                        masm.MovMemToReg(X86Reg::R11, X86Reg::R9, kFnDataCtorProtoOffset);
                        masm.MovRegReg(X86Reg::R8, X86Reg::R11);
                        masm.ShrRegImm8(X86Reg::R8, 48);
                        masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                        masm.Jcc(Condition::NotEqual, slow_ctor);
                        masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                        masm.AndRegReg(X86Reg::R11, X86Reg::R8);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R11, kTypeOffset);
                        masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSObject));
                        masm.Jcc(Condition::NotEqual, slow_ctor);
                        // Save target code pointer and inline LAB bump-alloc JSObject(root_shape, target_proto=R11)
                        masm.MovRegToMem(X86Reg::RBP, kCallTempOffset2, X86Reg::R10);
                        masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(fa_ptr));
                        masm.MovMemToReg(X86Reg::RCX, X86Reg::R10, 0); // cursor
                        masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                        masm.Jcc(Condition::Equal, slow_ctor);
                        masm.LeaMemToReg(X86Reg::RDX, X86Reg::RCX, static_cast<int32_t>(sizeof(JSObject)));
                        masm.MovMemToReg(X86Reg::R8, X86Reg::R10, 8); // limit
                        masm.CmpRegReg(X86Reg::RDX, X86Reg::R8);
                        masm.Jcc(Condition::Above, slow_ctor);
                        // mov r8d, [r10 + 80] (young_count); cmp r8d, [r10 + 84] (young_cap)
                        masm.Emit8(0x45); masm.Emit8(0x8B); masm.Emit8(0x42); masm.Emit8(80);
                        masm.Emit8(0x45); masm.Emit8(0x3B); masm.Emit8(0x42); masm.Emit8(84);
                        masm.Jcc(Condition::AboveOrEqual, slow_ctor);
                        masm.MovRegToMem(X86Reg::R10, 0, X86Reg::RDX); // commit cursor
                        masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 16);
                        masm.MovRegToMem(X86Reg::RCX, 0, X86Reg::R9);
                        masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 48);
                        masm.MovRegToMem(X86Reg::RCX, 8, X86Reg::R9);
                        masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 32);
                        masm.MovRegToMem(X86Reg::RCX, 16, X86Reg::R9);
                        masm.MovRegToMem(X86Reg::RCX, 24, X86Reg::R11); // prototype_ = ctor_prototype
                        masm.MovRegImm64(X86Reg::R9, TaggedValue::Empty().RawBits());
                        masm.MovRegToMem(X86Reg::RCX, 32, X86Reg::R9);
                        masm.MovRegToMem(X86Reg::RCX, 40, X86Reg::R9);
                        masm.XorRegReg(X86Reg::R9, X86Reg::R9);
                        masm.MovRegToMem(X86Reg::RCX, 48, X86Reg::R9);
                        // Set ImmixBlock::object_starts bit
                        masm.MovRegImm64(X86Reg::RDX, ~static_cast<uint64_t>(kImmixBlockSize - 1));
                        masm.MovRegReg(X86Reg::R9, X86Reg::RCX);
                        masm.AndRegReg(X86Reg::R9, X86Reg::RDX);
                        masm.Emit8(0x49); masm.Emit8(0x81); masm.Emit8(0xC1);
                        masm.Emit32(static_cast<uint32_t>(offsetof(ImmixBlock, object_starts)));
                        masm.MovRegReg(X86Reg::R11, X86Reg::RCX);
                        masm.AndRegImm32(X86Reg::R11, static_cast<uint32_t>(kImmixBlockSize - 1));
                        masm.ShrRegImm8(X86Reg::R11, 3);
                        masm.Emit8(0x4D); masm.Emit8(0x0F); masm.Emit8(0xAB); masm.Emit8(0x19);
                        // Push RCX to fast_young_buf_[young_count++]
                        masm.MovMemToReg(X86Reg::R9, X86Reg::R10, 72);
                        masm.MovRegReg32(X86Reg::R11, X86Reg::R8);
                        masm.ShlRegImm8(X86Reg::R11, 3);
                        masm.AddRegReg(X86Reg::R9, X86Reg::R11);
                        masm.MovRegToMem(X86Reg::R9, 0, X86Reg::RCX);
                        masm.AddRegImm32(X86Reg::R8, 1);
                        masm.Emit8(0x45); masm.Emit8(0x89); masm.Emit8(0x42); masm.Emit8(80);
                        // instance_val = RCX | kTagHeapObject; save & invoke (or inline) constructor directly
                        masm.MovRegImm64(X86Reg::RAX, TaggedValue::kTagHeapObject);
                        masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                        masm.MovRegToMem(X86Reg::RBP, kCallTempOffset, X86Reg::RAX);
                        if (do_inline) {
                            emit_inlined_callee(*call_ic.callee_bc, args_start, arg_count, /*has_this=*/true, kCallTempOffset, cur_deopt);
                        } else {
                            masm.MovMemToReg(X86Reg::R10, X86Reg::RBP, kCallTempOffset2);
                            masm.LeaMemToReg(kJITArg0Reg, X86Reg::RBP, args_base_disp);
                            masm.MovRegImm32(kJITArg1Reg, static_cast<uint32_t>(arg_count));
                            masm.MovRegReg(kJITArg2Reg, X86Reg::RAX);
                            masm.SubRspImm32(40);
                            masm.CallReg(X86Reg::R10);
                            masm.AddRspImm32(40);
                            masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                            masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                            masm.Jcc(Condition::Equal, cur_deopt);
                        }
                        // If constructor returned a JSObject (not Undefined/primitive/String/Symbol/BigInt), keep RAX; else return instance_val.
                        JITLabel ctor_use_inst;
                        masm.MovRegReg(X86Reg::R8, X86Reg::RAX);
                        masm.ShrRegImm8(X86Reg::R8, 48);
                        masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                        masm.Jcc(Condition::NotEqual, ctor_use_inst);
                        masm.MovRegReg(X86Reg::RDX, X86Reg::RAX);
                        masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                        masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RDX, kTypeOffset);
                        masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::String));
                        masm.Jcc(Condition::Equal, ctor_use_inst);
                        masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::Symbol));
                        masm.Jcc(Condition::Equal, ctor_use_inst);
                        masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSBigInt));
                        masm.Jcc(Condition::Equal, ctor_use_inst);
                        masm.Jmp(ctor_done);
                        masm.Bind(ctor_use_inst);
                        masm.MovMemToReg(X86Reg::RAX, X86Reg::RBP, kCallTempOffset);
                        masm.Jmp(ctor_done);
                    }
                }

                masm.Bind(slow_ctor);
                masm.MovMemToReg(kJITArg0Reg, reg_base, reg_disp(ctor_reg));
                masm.LeaMemToReg(kJITArg1Reg, X86Reg::RBP, args_base_disp);
                masm.MovRegImm32(kJITArg2Reg, static_cast<uint32_t>(arg_count));
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_Construct));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                if (inline_cur_ctx_env) {
                    masm.MovRegToMem(X86Reg::RBP, args_base_disp, X86Reg::RAX);
                    masm.SubRspImm32(40);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_CurrentEnv));
                    masm.CallReg(X86Reg::R10);
                    masm.AddRspImm32(40);
                    masm.MovRegReg(X86Reg::R13, X86Reg::RAX);
                    masm.MovMemToReg(X86Reg::RAX, X86Reg::RBP, args_base_disp);
                }
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, cur_deopt);
                masm.Bind(ctor_done);
                break;
            }
            case Opcode::CallMethod: {
                uint8_t callee_reg = code[pc++];
                uint8_t this_reg = code[pc++];
                uint8_t args_start = code[pc++];
                uint8_t arg_count = code[pc++];
                pc += 2; // slot
                // Ultra-fast unboxed SSE2 Math.sqrt(xmm_k) -> xmm0 (3 instructions, zero boxing/NaN checks!)
                if (arg_count == 1 && reg_xmm[args_start] >= 2) {
                    if (const uint64_t* sqrt_slot = Aether_JIT_GetMathSqrtSlot()) {
                        uint8_t arg_xmm = static_cast<uint8_t>(reg_xmm[args_start]);
                        xmm_last_use[arg_xmm] = ++xmm_use_clock;
                        masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(sqrt_slot));
                        masm.MovMemToReg(X86Reg::R10, X86Reg::R10, 0);
                        masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(callee_reg));
                        masm.CmpRegReg(X86Reg::RCX, X86Reg::R10);
                        masm.Jcc(Condition::NotEqual, cur_deopt);
                        masm.Sqrtsd(0, arg_xmm);
                        acc_in_xmm0 = true;
                        break;
                    }
                }
                flush_all_xmm();
                clear_bb_obj();
                has_side_effect_in_fn = true;
                JITLabel cm_done;
                if (arg_count == 1) {
                    if (const uint64_t* sqrt_slot = Aether_JIT_GetMathSqrtSlot()) {
                        JITLabel not_sqrt;
                        masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(sqrt_slot));
                        masm.MovMemToReg(X86Reg::R10, X86Reg::R10, 0);
                        masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(callee_reg));
                        masm.CmpRegReg(X86Reg::RCX, X86Reg::R10);
                        masm.Jcc(Condition::NotEqual, not_sqrt);
                        masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(args_start));
                        EmitLoadAsDouble(masm, 0, X86Reg::RCX, not_sqrt);
                        masm.Sqrtsd(0, 0);
                        EmitBoxDouble(masm);
                        masm.Jmp(cm_done);
                        masm.Bind(not_sqrt);
                    }
                    if (const uint64_t* push_slot = Aether_JIT_GetArrayPushSlot()) {
                        JITLabel not_push;
                        masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(push_slot));
                        masm.MovMemToReg(X86Reg::R10, X86Reg::R10, 0);
                        masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(callee_reg));
                        masm.CmpRegReg(X86Reg::RCX, X86Reg::R10);
                        masm.Jcc(Condition::NotEqual, not_push);
                        // Receiver must be a young, extensible, non-frozen JSArray with extra_bits == 0
                        masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(this_reg));
                        masm.MovRegReg(X86Reg::R8, X86Reg::RCX);
                        masm.ShrRegImm8(X86Reg::R8, 48);
                        masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                        masm.Jcc(Condition::NotEqual, not_push);
                        masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                        masm.AndRegReg(X86Reg::RCX, X86Reg::R8);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
                        masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSArray));
                        masm.Jcc(Condition::NotEqual, not_push);
                        masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kGCMetaOffset);
                        constexpr uint32_t kPushMetaMask = HeapObject::kOldGenBit | HeapObject::kFrozenBit | HeapObject::kExtensibleBit;
                        masm.AndRegImm32(X86Reg::R8, kPushMetaMask);
                        masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObject::kExtensibleBit));
                        masm.Jcc(Condition::NotEqual, not_push);
                        masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kExtraBitsOffset);
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, not_push);
                        // Load elements_ FixedArray* and verify !IsOld() && length_ < capacity_
                        masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kArrElemsOffset);
                        masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                        masm.Jcc(Condition::Equal, not_push);
                        masm.MovMemToReg(X86Reg::R8, X86Reg::RDX, kGCMetaOffset);
                        masm.AndRegImm32(X86Reg::R8, static_cast<uint32_t>(HeapObject::kOldGenBit));
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, not_push);
                        masm.MovMemToReg(X86Reg::R11, X86Reg::RDX, static_cast<int32_t>(sizeof(HeapObject)));
                        masm.MovRegReg32(X86Reg::R8, X86Reg::R11); // R8d = length_
                        masm.ShrRegImm8(X86Reg::R11, 32);          // R11d = capacity_
                        masm.CmpRegReg32(X86Reg::R8, X86Reg::R11);
                        masm.Jcc(Condition::AboveOrEqual, not_push);
                        masm.CmpRegImm32(X86Reg::R8, 0x7FFFFFFF);
                        masm.Jcc(Condition::AboveOrEqual, not_push);
                        // Store arg0 at elements_[length_], increment length_, return Smi(new_len)
                        masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(args_start));
                        masm.MovRegReg32(X86Reg::R9, X86Reg::R8);
                        masm.ShlRegImm8(X86Reg::R9, 3);
                        masm.AddRegReg(X86Reg::R9, X86Reg::RDX);
                        masm.MovRegToMem(X86Reg::R9, static_cast<int32_t>(FixedArray::kHeaderSize), X86Reg::RCX);
                        masm.AddRegImm32(X86Reg::R8, 1);
                        // mov dword ptr [rdx + 24], r8d
                        masm.Emit8(0x44); masm.Emit8(0x89); masm.Emit8(0x42); masm.Emit8(static_cast<uint8_t>(sizeof(HeapObject)));
                        masm.MovRegReg32(X86Reg::RAX, X86Reg::R8);
                        masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                        masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                        masm.Jmp(cm_done);
                        masm.Bind(not_push);
                    }
                }
                const int32_t args_base_disp = -(56 + (static_cast<int32_t>(total_regs) + 1) * 8) - static_cast<int32_t>(arg_count * 8);
                for (uint8_t i = 0; i < arg_count; ++i) {
                    masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(static_cast<uint8_t>(args_start + i)));
                    masm.MovRegToMem(X86Reg::RBP, args_base_disp + static_cast<int32_t>(i * 8), X86Reg::RCX);
                }
                // Direct native monomorphic CallMethodIC (zero C++ trampoline!)
                JITLabel slow_cm;
                BytecodeArray::CallICEntry call_ic;
                if (bytecode.LookupCallIC(static_cast<uint32_t>(op_pc), call_ic) &&
                    !call_ic.is_construct && call_ic.callee_bc && call_ic.callee_bc != &bytecode) {
                    bool callee_uses_ctx = false, callee_uses_this = false;
                    ScanBytecodeTraits(*call_ic.callee_bc, callee_uses_ctx, callee_uses_this);
                    uint32_t inl_max_slot = 0;
                    const bool do_inline = !callee_uses_ctx &&
                        CanInlineSmallCallee(*call_ic.callee_bc, /*allow_this=*/true, inl_max_slot);
                    if (!callee_uses_ctx) {
                        masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(callee_reg));
                        masm.MovRegReg(X86Reg::R8, X86Reg::RCX);
                        masm.ShrRegImm8(X86Reg::R8, 48);
                        masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                        masm.Jcc(Condition::NotEqual, slow_cm);
                        masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                        masm.AndRegReg(X86Reg::RCX, X86Reg::R8);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
                        masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSFunction));
                        masm.Jcc(Condition::NotEqual, slow_cm);
                        masm.MovMemToReg(X86Reg::R9, X86Reg::RCX, kFnDataOffset);
                        masm.TestRegReg(X86Reg::R9, X86Reg::R9);
                        masm.Jcc(Condition::Equal, slow_cm);
                        masm.MovMemToReg(X86Reg::RDX, X86Reg::R9, kFnDataBcOffset);
                        masm.MovRegImm64(X86Reg::R8, reinterpret_cast<uint64_t>(call_ic.callee_bc));
                        masm.CmpRegReg(X86Reg::RDX, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, slow_cm);
                        masm.MovMemToReg(X86Reg::RCX, X86Reg::RDX, kBcUniqueIdOffset);
                        masm.MovRegImm64(X86Reg::R8, call_ic.callee_bc_id);
                        masm.CmpRegReg(X86Reg::RCX, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, slow_cm);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFnDataIsGenOffset);
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, slow_cm);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFnDataIsAsyncOffset);
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, slow_cm);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFnDataIsArrowOffset);
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, slow_cm);
                        // Verify receiver is JSObject or JSArray
                        masm.MovMemToReg(X86Reg::R11, reg_base, reg_disp(this_reg));
                        masm.MovRegReg(X86Reg::R8, X86Reg::R11);
                        masm.ShrRegImm8(X86Reg::R8, 48);
                        masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                        masm.Jcc(Condition::NotEqual, slow_cm);
                        masm.MovRegReg(X86Reg::RCX, X86Reg::R11);
                        masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                        masm.AndRegReg(X86Reg::RCX, X86Reg::R8);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
                        JITLabel cm_recv_ok;
                        masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSObject));
                        masm.Jcc(Condition::Equal, cm_recv_ok);
                        masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSArray));
                        masm.Jcc(Condition::NotEqual, slow_cm);
                        masm.Bind(cm_recv_ok);
                        if (do_inline) {
                            masm.MovRegToMem(X86Reg::RBP, kCallTempOffset, X86Reg::R11);
                            emit_inlined_callee(*call_ic.callee_bc, args_start, arg_count, /*has_this=*/true, kCallTempOffset, cur_deopt);
                            masm.Jmp(cm_done);
                        } else {
                            // Resolve target tier2_raw_ (fallback tier1_raw_)
                            JITLabel have_cm_exec;
                            masm.MovMemToReg(X86Reg::R10, X86Reg::RDX, kBcTier2RawOffset);
                            masm.TestRegReg(X86Reg::R10, X86Reg::R10);
                            masm.Jcc(Condition::NotEqual, have_cm_exec);
                            masm.MovMemToReg(X86Reg::R10, X86Reg::RDX, kBcTier1RawOffset);
                            masm.TestRegReg(X86Reg::R10, X86Reg::R10);
                            masm.Jcc(Condition::Equal, slow_cm);
                            masm.Bind(have_cm_exec);
                            masm.MovMemToReg(X86Reg::R10, X86Reg::R10, 0);
                            masm.TestRegReg(X86Reg::R10, X86Reg::R10);
                            masm.Jcc(Condition::Equal, slow_cm);
                            masm.LeaMemToReg(kJITArg0Reg, X86Reg::RBP, args_base_disp);
                            masm.MovRegImm32(kJITArg1Reg, static_cast<uint32_t>(arg_count));
                            masm.MovRegReg(kJITArg2Reg, X86Reg::R11);
                            masm.SubRspImm32(40);
                            masm.CallReg(X86Reg::R10);
                            masm.AddRspImm32(40);
                            masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                            masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                            masm.Jcc(Condition::Equal, cur_deopt);
                            masm.Jmp(cm_done);
                        }
                    }
                }
                masm.Bind(slow_cm);
                masm.MovMemToReg(kJITArg0Reg, reg_base, reg_disp(callee_reg));
                masm.MovMemToReg(kJITArg1Reg, reg_base, reg_disp(this_reg));
                masm.LeaMemToReg(kJITArg2Reg, X86Reg::RBP, args_base_disp);
                masm.MovRegImm32(kJITArg3Reg, static_cast<uint32_t>(arg_count));
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_CallMethod));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, cur_deopt);
                masm.Bind(cm_done);
                break;
            }
            case Opcode::LdaCurrentContextSlot: {
                uint16_t slot = code[pc] | (code[pc + 1] << 8);
                pc += 2;
                JITLabel slow_ctx, ctx_done;
                if (inline_cur_ctx_env) {
                    masm.TestRegReg(X86Reg::R13, X86Reg::R13);
                    masm.Jcc(Condition::Equal, slow_ctx);
                    masm.MovMemToReg(X86Reg::RCX, X86Reg::R13, kEnvSlotsOffset);
                } else {
                    // Direct GC-rooted TLS load: zero C++ call even in LoopOSR or allocating functions!
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(Aether_JIT_CurrentEnvPtr()));
                    masm.MovMemToReg(X86Reg::R10, X86Reg::R10, 0);
                    masm.TestRegReg(X86Reg::R10, X86Reg::R10);
                    masm.Jcc(Condition::Equal, slow_ctx);
                    masm.MovMemToReg(X86Reg::RCX, X86Reg::R10, kEnvSlotsOffset);
                }
                masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, slow_ctx);
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, static_cast<int32_t>(sizeof(HeapObject)));
                masm.AndRegImm32(X86Reg::R8, 0x7FFFFFFF);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(slot));
                masm.Jcc(Condition::BelowOrEqual, slow_ctx);
                masm.MovMemToReg(X86Reg::RAX, X86Reg::RCX, static_cast<int32_t>(FixedArray::kHeaderSize + slot * 8));
                masm.Jmp(ctx_done);
                masm.Bind(slow_ctx);
                masm.MovRegImm32(kJITArg0Reg, static_cast<uint32_t>(slot));
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_LdaCurrentContextSlot));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                masm.Bind(ctx_done);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, cur_deopt);
                break;
            }
            case Opcode::StaCurrentContextSlot: {
                uint16_t slot = code[pc] | (code[pc + 1] << 8);
                pc += 2;
                JITLabel slow_sctx, sctx_done;
                // Preserve value (RAX) in slow path if needed; inline store for young env OR non-HeapObject value.
                if (inline_cur_ctx_env) {
                    masm.TestRegReg(X86Reg::R13, X86Reg::R13);
                    masm.Jcc(Condition::Equal, slow_sctx);
                    masm.MovRegReg(X86Reg::R10, X86Reg::R13);
                } else {
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(Aether_JIT_CurrentEnvPtr()));
                    masm.MovMemToReg(X86Reg::R10, X86Reg::R10, 0);
                    masm.TestRegReg(X86Reg::R10, X86Reg::R10);
                    masm.Jcc(Condition::Equal, slow_sctx);
                }
                // Check write barrier: if env is old AND val is HeapObject, call C++ SetSlot
                masm.MovMemToReg(X86Reg::R8, X86Reg::R10, kGCMetaOffset);
                masm.AndRegImm32(X86Reg::R8, static_cast<uint32_t>(HeapObject::kOldGenBit));
                JITLabel sctx_wb_ok;
                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                masm.Jcc(Condition::Equal, sctx_wb_ok);
                masm.MovRegReg(X86Reg::R8, X86Reg::RAX);
                masm.ShrRegImm8(X86Reg::R8, 48);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                masm.Jcc(Condition::Equal, slow_sctx);
                masm.Bind(sctx_wb_ok);
                masm.MovMemToReg(X86Reg::RCX, X86Reg::R10, kEnvSlotsOffset);
                masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, slow_sctx);
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, static_cast<int32_t>(sizeof(HeapObject)));
                masm.AndRegImm32(X86Reg::R8, 0x7FFFFFFF);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(slot));
                masm.Jcc(Condition::BelowOrEqual, slow_sctx);
                masm.MovRegToMem(X86Reg::RCX, static_cast<int32_t>(FixedArray::kHeaderSize + slot * 8), X86Reg::RAX);
                masm.Jmp(sctx_done);
                masm.Bind(slow_sctx);
                masm.MovRegReg(X86Reg::RBX, X86Reg::RAX);
                masm.MovRegImm32(kJITArg0Reg, static_cast<uint32_t>(slot));
                masm.MovRegReg(kJITArg1Reg, X86Reg::RAX);
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_StaCurrentContextSlot));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                masm.TestRegReg(X86Reg::RAX, X86Reg::RAX);
                masm.Jcc(Condition::Equal, cur_deopt);
                masm.MovRegReg(X86Reg::RAX, X86Reg::RBX);
                masm.Bind(sctx_done);
                break;
            }
            case Opcode::LdaContextSlot: {
                uint8_t depth = code[pc++];
                uint16_t slot = code[pc] | (code[pc + 1] << 8);
                pc += 2;
                masm.MovRegImm32(kJITArg0Reg, static_cast<uint32_t>(depth));
                masm.MovRegImm32(kJITArg1Reg, static_cast<uint32_t>(slot));
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_LdaContextSlot));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, cur_deopt);
                break;
            }
            case Opcode::LdaGlobal: {
                uint16_t idx = code[pc] | (code[pc + 1] << 8);
                pc += 2;
                acc_in_xmm0 = false;
                const TaggedValue* cell_ptr = &bytecode.Constants()[idx];
                const void* g_slot_ptr = Aether_JIT_GetGlobalObjectSlot();
                const void* cur_realm_ptr = Aether_JIT_GetCurrentRealmPtr();
                JITLabel slow_g, g_done;
                if (g_slot_ptr && cur_realm_ptr) {
                    const size_t ic_idx = (reinterpret_cast<uintptr_t>(cell_ptr) >> 4) & 255U;
                    const uint64_t entry_addr = reinterpret_cast<uint64_t>(
                        static_cast<uint8_t*>(Aether_JIT_GetGlobalICTable()) + ic_idx * 32);
                    masm.MovRegImm64(X86Reg::R9, entry_addr);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::R9, 0); // name_cell
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(cell_ptr));
                    masm.CmpRegReg(X86Reg::R8, X86Reg::R10);
                    masm.Jcc(Condition::NotEqual, slow_g);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::R9, 24); // realm_ptr
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(cur_realm_ptr));
                    masm.CmpRegReg(X86Reg::R8, X86Reg::R10);
                    masm.Jcc(Condition::NotEqual, slow_g);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(g_slot_ptr));
                    masm.MovMemToReg(X86Reg::RCX, X86Reg::R10, 0); // Realm::global_object_
                    masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                    masm.Jcc(Condition::Equal, slow_g);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::R9, 8); // g_shape
                    masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kShapeOffset);
                    masm.CmpRegReg(X86Reg::R8, X86Reg::RDX);
                    masm.Jcc(Condition::NotEqual, slow_g);
                    // Load extra_bits_ and verify no accessors/deleted
                    masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kExtraBitsOffset);
                    JITLabel g_ex_ready, g_ex_objdata, g_read_slot;
                    masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                    masm.Jcc(Condition::Equal, g_ex_ready);
                    masm.MovRegReg(X86Reg::R8, X86Reg::RDX);
                    masm.AndRegImm32(X86Reg::R8, 1);
                    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                    masm.Jcc(Condition::Equal, g_ex_objdata);
                    masm.MovRegImm64(X86Reg::R8, ~1ULL);
                    masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                    masm.Jmp(g_ex_ready);
                    masm.Bind(g_ex_objdata);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::RDX, kExtraAccessorsOff);
                    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                    masm.Jcc(Condition::NotEqual, slow_g);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::RDX, kExtraDeletedOff);
                    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                    masm.Jcc(Condition::NotEqual, slow_g);
                    masm.MovMemToReg(X86Reg::RDX, X86Reg::RDX, kExtraOolOff);
                    masm.Bind(g_ex_ready);
                    masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, 20); // in_obj
                    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                    JITLabel g_ool;
                    masm.Jcc(Condition::Equal, g_ool);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::R9, 16);
                    masm.AndRegImm32(X86Reg::R8, 1);
                    JITLabel g_slot1;
                    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                    masm.Jcc(Condition::NotEqual, g_slot1);
                    masm.MovMemToReg(X86Reg::RAX, X86Reg::RCX, kInObjOffset);
                    masm.Jmp(g_read_slot);
                    masm.Bind(g_slot1);
                    masm.MovMemToReg(X86Reg::RAX, X86Reg::RCX, kInObjOffset + 8);
                    masm.Jmp(g_read_slot);
                    masm.Bind(g_ool);
                    masm.TestRegReg(X86Reg::RDX, X86Reg::RDX);
                    masm.Jcc(Condition::Equal, slow_g);
                    masm.MovMemToReg(X86Reg::R8, X86Reg::R9, 16);
                    masm.MovRegReg32(X86Reg::R8, X86Reg::R8);
                    masm.SubRegImm32(X86Reg::R8, static_cast<int32_t>(Shape::kDefaultInObjectProperties));
                    masm.CmpRegImm32(X86Reg::R8, 0);
                    masm.Jcc(Condition::Less, slow_g);
                    masm.MovMemToReg(X86Reg::R11, X86Reg::RDX, static_cast<int32_t>(sizeof(HeapObject)));
                    masm.AndRegImm32(X86Reg::R11, 0x7FFFFFFF);
                    masm.CmpRegReg32(X86Reg::R8, X86Reg::R11);
                    masm.Jcc(Condition::AboveOrEqual, slow_g);
                    masm.ShlRegImm8(X86Reg::R8, 3);
                    masm.AddRegReg(X86Reg::RDX, X86Reg::R8);
                    masm.MovMemToReg(X86Reg::RAX, X86Reg::RDX, static_cast<int32_t>(FixedArray::kHeaderSize));
                    masm.Bind(g_read_slot);
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jcc(Condition::Equal, slow_g);
                    masm.Jmp(g_done);
                }
                masm.Bind(slow_g);
                masm.MovRegImm64(kJITArg0Reg, reinterpret_cast<uint64_t>(cell_ptr));
                {
                    bool saved_xmm = emit_cold_save_xmm();
                    if (!saved_xmm) masm.SubRspImm32(40);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_LdaGlobal));
                    masm.CallReg(X86Reg::R10);
                    if (saved_xmm) emit_cold_restore_xmm(true);
                    else masm.AddRspImm32(40);
                }
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, cur_deopt);
                masm.Bind(g_done);
                break;
            }
            case Opcode::Call: {
                uint8_t callee_reg = code[pc++];
                uint8_t args_start = code[pc++];
                uint8_t arg_count = code[pc++];
                pc += 2; // slot

                // Stage args in ascending order at [rbp - frame_args_base + i*8]
                // (frame_args_base is below all virtual regs; caller RSP stays 16B aligned).
                const int32_t args_base_disp = -(56 + (static_cast<int32_t>(total_regs) + 1) * 8) - static_cast<int32_t>(arg_count * 8);
                for (uint8_t i = 0; i < arg_count; ++i) {
                    masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(static_cast<uint8_t>(args_start + i)));
                    masm.MovRegToMem(X86Reg::RBP, args_base_disp + static_cast<int32_t>(i * 8), X86Reg::RCX);
                }
                masm.MovMemToReg(X86Reg::RAX, reg_base, reg_disp(callee_reg));

                // Fast path: direct native self-recursion check (GC-relocation safe; skipped if LdaThis is used!)
                JITLabel slow_call, call_done;
                if (!is_osr && !uses_lda_this) {
                masm.MovRegReg(X86Reg::RCX, X86Reg::RAX);
                masm.ShrRegImm8(X86Reg::RCX, 48);
                masm.CmpRegImm32(X86Reg::RCX, 0x7FFA);
                masm.Jcc(Condition::NotEqual, slow_call);
                masm.MovRegReg(X86Reg::RCX, X86Reg::RAX);
                masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                masm.AndRegReg(X86Reg::RCX, X86Reg::R8);
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSFunction));
                masm.Jcc(Condition::NotEqual, slow_call);
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RCX, kFnDataOffset);
                masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, slow_call);
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RCX, kFnDataBcOffset);
                masm.MovRegImm64(X86Reg::R8, kSelfBytecodeAddr);
                masm.CmpRegReg(X86Reg::RCX, X86Reg::R8);
                masm.Jcc(Condition::NotEqual, slow_call);

                // Direct native call to self_entry_label (zero C++ trampoline!)
                masm.LeaMemToReg(kJITArg0Reg, X86Reg::RBP, args_base_disp);
                masm.MovRegImm32(kJITArg1Reg, static_cast<uint32_t>(arg_count));
                masm.SubRspImm32(40);
                masm.CallLabel(self_entry_label);
                masm.AddRspImm32(40);
                masm.Jmp(call_done);
                }

                // Direct native monomorphic CallIC (zero C++ trampoline!)
                BytecodeArray::CallICEntry call_ic;
                if (bytecode.LookupCallIC(static_cast<uint32_t>(op_pc), call_ic) &&
                    !call_ic.is_construct && call_ic.callee_bc &&
                    call_ic.callee_bc != &bytecode) {
                    bool callee_uses_ctx = false, callee_uses_this = false;
                    ScanBytecodeTraits(*call_ic.callee_bc, callee_uses_ctx, callee_uses_this);
                    if (!callee_uses_ctx && !callee_uses_this) {
                        masm.Bind(slow_call);
                        JITLabel real_slow_call;
                        masm.MovRegReg(X86Reg::RCX, X86Reg::RAX);
                        masm.ShrRegImm8(X86Reg::RCX, 48);
                        masm.CmpRegImm32(X86Reg::RCX, 0x7FFA);
                        masm.Jcc(Condition::NotEqual, real_slow_call);
                        masm.MovRegReg(X86Reg::RCX, X86Reg::RAX);
                        masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                        masm.AndRegReg(X86Reg::RCX, X86Reg::R8);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
                        masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSFunction));
                        masm.Jcc(Condition::NotEqual, real_slow_call);
                        masm.MovMemToReg(X86Reg::R9, X86Reg::RCX, kFnDataOffset);
                        masm.TestRegReg(X86Reg::R9, X86Reg::R9);
                        masm.Jcc(Condition::Equal, real_slow_call);
                        masm.MovMemToReg(X86Reg::RDX, X86Reg::R9, kFnDataBcOffset);
                        masm.MovRegImm64(X86Reg::R8, reinterpret_cast<uint64_t>(call_ic.callee_bc));
                        masm.CmpRegReg(X86Reg::RDX, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, real_slow_call);
                        masm.MovMemToReg(X86Reg::RCX, X86Reg::RDX, kBcUniqueIdOffset);
                        masm.MovRegImm64(X86Reg::R8, call_ic.callee_bc_id);
                        masm.CmpRegReg(X86Reg::RCX, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, real_slow_call);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFnDataIsGenOffset);
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, real_slow_call);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFnDataIsAsyncOffset);
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, real_slow_call);
                        masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFnDataIsArrowOffset);
                        masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                        masm.Jcc(Condition::NotEqual, real_slow_call);
                        JITLabel have_call_exec;
                        masm.MovMemToReg(X86Reg::R10, X86Reg::RDX, kBcTier2RawOffset);
                        masm.TestRegReg(X86Reg::R10, X86Reg::R10);
                        masm.Jcc(Condition::NotEqual, have_call_exec);
                        masm.MovMemToReg(X86Reg::R10, X86Reg::RDX, kBcTier1RawOffset);
                        masm.TestRegReg(X86Reg::R10, X86Reg::R10);
                        masm.Jcc(Condition::Equal, real_slow_call);
                        masm.Bind(have_call_exec);
                        masm.MovMemToReg(X86Reg::R10, X86Reg::R10, 0);
                        masm.TestRegReg(X86Reg::R10, X86Reg::R10);
                        masm.Jcc(Condition::Equal, real_slow_call);
                        masm.LeaMemToReg(kJITArg0Reg, X86Reg::RBP, args_base_disp);
                        masm.MovRegImm32(kJITArg1Reg, static_cast<uint32_t>(arg_count));
                        masm.XorRegReg(kJITArg2Reg, kJITArg2Reg);
                        masm.SubRspImm32(40);
                        masm.CallReg(X86Reg::R10);
                        masm.AddRspImm32(40);
                        if (inline_cur_ctx_env) {
                            masm.MovRegToMem(X86Reg::RBP, args_base_disp, X86Reg::RAX);
                            masm.SubRspImm32(40);
                            masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_CurrentEnv));
                            masm.CallReg(X86Reg::R10);
                            masm.AddRspImm32(40);
                            masm.MovRegReg(X86Reg::R13, X86Reg::RAX);
                            masm.MovMemToReg(X86Reg::RAX, X86Reg::RBP, args_base_disp);
                        }
                        masm.Jmp(call_done);
                        masm.Bind(real_slow_call);
                    } else {
                        masm.Bind(slow_call);
                    }
                } else {
                    masm.Bind(slow_call);
                }

                // General fallback: C++ Aether_JIT_Call trampoline
                masm.MovRegReg(kJITArg0Reg, X86Reg::RAX);
                masm.LeaMemToReg(kJITArg1Reg, X86Reg::RBP, args_base_disp);
                masm.MovRegImm32(kJITArg2Reg, static_cast<uint32_t>(arg_count));
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_Call));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                if (inline_cur_ctx_env) {
                    // Refresh R13 in case slow_call triggered a moving GC
                    masm.MovRegToMem(X86Reg::RBP, args_base_disp, X86Reg::RAX);
                    masm.SubRspImm32(40);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_CurrentEnv));
                    masm.CallReg(X86Reg::R10);
                    masm.AddRspImm32(40);
                    masm.MovRegReg(X86Reg::R13, X86Reg::RAX);
                    masm.MovMemToReg(X86Reg::RAX, X86Reg::RBP, args_base_disp);
                }

                masm.Bind(call_done);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, cur_deopt);
                break;
            }
            case Opcode::Add: {
                uint8_t reg = code[pc++];
                uint16_t fb_slot = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8));
                pc += 2; // slot
                const bool wrap_i32 = next_is_or_zero(pc);
                if (wrap_i32) {
                    flush_all_xmm();
                    pc += 5;
                } else if (acc_in_xmm0 || reg_xmm[reg] >= 2 || fb_is_fp_only(fb_slot)) {
                    if (!acc_in_xmm0) {
                        EmitLoadAsDouble(masm, 0, X86Reg::RAX, cur_deopt);
                    }
                    if (reg_xmm[reg] >= 2) {
                        uint8_t rx = static_cast<uint8_t>(reg_xmm[reg]);
                        xmm_last_use[rx] = ++xmm_use_clock;
                        masm.Addsd(0, rx);
                    } else {
                        masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                        EmitLoadAsDouble(masm, 1, X86Reg::RCX, cur_deopt);
                        masm.Addsd(0, 1);
                    }
                    acc_in_xmm0 = true;
                    break;
                }
                JITLabel not_both_smi, done_add;
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, not_both_smi);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, not_both_smi);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.Movsxd(X86Reg::R8, X86Reg::RCX);
                masm.AddRegReg32(X86Reg::RDX, X86Reg::R8);
                if (!wrap_i32) {
                    masm.Jcc(Condition::Overflow, cur_deopt);
                }
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jmp(done_add);
                masm.Bind(not_both_smi);
                if (wrap_i32) masm.Jmp(cur_deopt);
                {
                    JITLabel try_double_add;
                    // If either operand is a JSString, handle via Aether_JIT_AddString without deopting to interpreter!
                    JITLabel check_rhs_str, call_str_add;
                    masm.MovRegReg(X86Reg::RDX, X86Reg::RAX);
                    masm.ShrRegImm8(X86Reg::RDX, 48);
                    masm.CmpRegImm32(X86Reg::RDX, 0x7FFA);
                    masm.Jcc(Condition::NotEqual, check_rhs_str);
                    masm.MovRegReg(X86Reg::RDX, X86Reg::RAX);
                    masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                    masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                    masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RDX, kTypeOffset);
                    masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::String));
                    masm.Jcc(Condition::Equal, call_str_add);
                    masm.Bind(check_rhs_str);
                    masm.MovRegReg(X86Reg::RDX, X86Reg::RCX);
                    masm.ShrRegImm8(X86Reg::RDX, 48);
                    masm.CmpRegImm32(X86Reg::RDX, 0x7FFA);
                    masm.Jcc(Condition::NotEqual, try_double_add);
                    masm.MovRegReg(X86Reg::RDX, X86Reg::RCX);
                    masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                    masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                    masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RDX, kTypeOffset);
                    masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::String));
                    masm.Jcc(Condition::NotEqual, try_double_add);
                    masm.Bind(call_str_add);
                    if (is_osr) masm.MovRegToMem(X86Reg::R15, 0, X86Reg::RAX);
                    masm.MovRegReg(kJITArg1Reg, X86Reg::RCX);
                    masm.MovRegReg(kJITArg0Reg, X86Reg::RAX);
                    masm.SubRspImm32(40);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_AddString));
                    masm.CallReg(X86Reg::R10);
                    masm.AddRspImm32(40);
                    if (inline_cur_ctx_env) {
                        masm.MovRegReg(X86Reg::RBX, X86Reg::RAX);
                        masm.SubRspImm32(40);
                        masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_CurrentEnv));
                        masm.CallReg(X86Reg::R10);
                        masm.AddRspImm32(40);
                        masm.MovRegReg(X86Reg::R13, X86Reg::RAX);
                        masm.MovRegReg(X86Reg::RAX, X86Reg::RBX);
                    }
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                    JITLabel str_add_ok;
                    masm.Jcc(Condition::NotEqual, str_add_ok);
                    if (is_osr) masm.MovMemToReg(X86Reg::RAX, X86Reg::R15, 0);
                    masm.Jmp(cur_deopt);
                    masm.Bind(str_add_ok);
                    masm.Jmp(done_add);
                    masm.Bind(try_double_add);
                }
                EmitLoadAsDouble(masm, 0, X86Reg::RAX, cur_deopt);
                EmitLoadAsDouble(masm, 1, X86Reg::RCX, cur_deopt);
                masm.Addsd(0, 1);
                EmitBoxDouble(masm);
                masm.Bind(done_add);
                break;
            }
            case Opcode::Sub: {
                uint8_t reg = code[pc++];
                uint16_t fb_slot = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8));
                pc += 2;
                const bool wrap_i32 = next_is_or_zero(pc);
                if (wrap_i32) {
                    flush_all_xmm();
                    pc += 5;
                } else if (acc_in_xmm0 || reg_xmm[reg] >= 2 || fb_is_fp_only(fb_slot)) {
                    if (!acc_in_xmm0) {
                        EmitLoadAsDouble(masm, 0, X86Reg::RAX, cur_deopt);
                    }
                    if (reg_xmm[reg] >= 2) {
                        uint8_t rx = static_cast<uint8_t>(reg_xmm[reg]);
                        xmm_last_use[rx] = ++xmm_use_clock;
                        masm.Subsd(0, rx);
                    } else {
                        masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                        EmitLoadAsDouble(masm, 1, X86Reg::RCX, cur_deopt);
                        masm.Subsd(0, 1);
                    }
                    acc_in_xmm0 = true;
                    break;
                }
                JITLabel not_both_smi, done_sub;
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, not_both_smi);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, not_both_smi);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.Movsxd(X86Reg::R8, X86Reg::RCX);
                masm.SubRegReg32(X86Reg::RDX, X86Reg::R8);
                if (!wrap_i32) {
                    masm.Jcc(Condition::Overflow, cur_deopt);
                }
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jmp(done_sub);
                masm.Bind(not_both_smi);
                if (wrap_i32) masm.Jmp(cur_deopt);
                EmitLoadAsDouble(masm, 0, X86Reg::RAX, cur_deopt);
                EmitLoadAsDouble(masm, 1, X86Reg::RCX, cur_deopt);
                masm.Subsd(0, 1);
                EmitBoxDouble(masm);
                masm.Bind(done_sub);
                break;
            }
            case Opcode::Mul: {
                uint8_t reg = code[pc++];
                uint16_t fb_slot = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8));
                pc += 2;
                if (acc_in_xmm0 || reg_xmm[reg] >= 2 || fb_is_fp_only(fb_slot)) {
                    if (!acc_in_xmm0) {
                        EmitLoadAsDouble(masm, 0, X86Reg::RAX, cur_deopt);
                    }
                    if (reg_xmm[reg] >= 2) {
                        uint8_t rx = static_cast<uint8_t>(reg_xmm[reg]);
                        xmm_last_use[rx] = ++xmm_use_clock;
                        masm.Mulsd(0, rx);
                    } else {
                        masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                        EmitLoadAsDouble(masm, 1, X86Reg::RCX, cur_deopt);
                        masm.Mulsd(0, 1);
                    }
                    acc_in_xmm0 = true;
                    break;
                }
                JITLabel not_both_smi, done_mul;
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, not_both_smi);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, not_both_smi);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.Movsxd(X86Reg::R8, X86Reg::RCX);
                masm.ImulRegReg32(X86Reg::RDX, X86Reg::R8);
                masm.Jcc(Condition::Overflow, not_both_smi);
                // In ECMAScript, 0 * negative produces -0.0, which cannot be represented as Smi
                masm.CmpRegImm32(X86Reg::RDX, 0);
                JITLabel not_zero_prod;
                masm.Jcc(Condition::NotEqual, not_zero_prod);
                masm.MovRegReg32(X86Reg::R8, X86Reg::RAX);
                masm.OrRegReg32(X86Reg::R8, X86Reg::RCX);
                masm.CmpRegImm32(X86Reg::R8, 0);
                masm.Jcc(Condition::Less, not_both_smi);
                masm.Bind(not_zero_prod);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jmp(done_mul);
                masm.Bind(not_both_smi);
                EmitLoadAsDouble(masm, 0, X86Reg::RAX, cur_deopt);
                EmitLoadAsDouble(masm, 1, X86Reg::RCX, cur_deopt);
                masm.Mulsd(0, 1);
                EmitBoxDouble(masm);
                masm.Bind(done_mul);
                break;
            }
            case Opcode::Div: {
                uint8_t reg = code[pc++];
                uint16_t fb_slot = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8));
                pc += 2;
                if (acc_in_xmm0 || reg_xmm[reg] >= 2 || fb_is_fp_only(fb_slot)) {
                    if (!acc_in_xmm0) {
                        EmitLoadAsDouble(masm, 0, X86Reg::RAX, cur_deopt);
                    }
                    if (reg_xmm[reg] >= 2) {
                        uint8_t rx = static_cast<uint8_t>(reg_xmm[reg]);
                        xmm_last_use[rx] = ++xmm_use_clock;
                        masm.Divsd(0, rx);
                    } else {
                        masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                        EmitLoadAsDouble(masm, 1, X86Reg::RCX, cur_deopt);
                        masm.Divsd(0, 1);
                    }
                    acc_in_xmm0 = true;
                    break;
                }
                JITLabel not_both_smi, done_div;
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, not_both_smi);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, not_both_smi);
                masm.Movsxd(X86Reg::RDX, X86Reg::RCX);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::Equal, not_both_smi);
                masm.Movsxd(X86Reg::R8, X86Reg::RAX);
                // In ECMAScript, 0 / negative produces -0.0, which cannot be represented as Smi
                masm.CmpRegImm32(X86Reg::R8, 0);
                JITLabel not_zero_div;
                masm.Jcc(Condition::NotEqual, not_zero_div);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::Less, not_both_smi);
                masm.Bind(not_zero_div);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(0x80000000));
                JITLabel not_min;
                masm.Jcc(Condition::NotEqual, not_min);
                masm.CmpRegImm32(X86Reg::RDX, -1);
                masm.Jcc(Condition::Equal, not_both_smi);
                masm.Bind(not_min);
                masm.MovRegReg(X86Reg::R9, X86Reg::RAX); // preserve original lhs in case remainder != 0
                masm.MovRegReg(X86Reg::RAX, X86Reg::R8);
                masm.Cdq();
                masm.IdivReg32(X86Reg::RCX);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                JITLabel exact_div;
                masm.Jcc(Condition::Equal, exact_div);
                masm.MovRegReg(X86Reg::RAX, X86Reg::R9);
                masm.Jmp(not_both_smi);
                masm.Bind(exact_div);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RAX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jmp(done_div);
                masm.Bind(not_both_smi);
                EmitLoadAsDouble(masm, 0, X86Reg::RAX, cur_deopt);
                EmitLoadAsDouble(masm, 1, X86Reg::RCX, cur_deopt);
                masm.Divsd(0, 1);
                EmitBoxDouble(masm);
                masm.Bind(done_div);
                break;
            }
            case Opcode::Mod: {
                uint8_t reg = code[pc++];
                pc += 2;
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, cur_deopt);
                masm.Movsxd(X86Reg::RDX, X86Reg::RCX);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::Equal, cur_deopt);
                masm.Movsxd(X86Reg::RAX, X86Reg::RAX);
                // x86 idiv faults for INT32_MIN % -1.  Deopt so the
                // interpreter can produce ECMAScript's numeric result.
                masm.CmpRegImm32(X86Reg::RDX, -1);
                JITLabel safe_mod;
                masm.Jcc(Condition::NotEqual, safe_mod);
                masm.CmpRegImm32(X86Reg::RAX, static_cast<int32_t>(0x80000000));
                masm.Jcc(Condition::Equal, cur_deopt);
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
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, cur_deopt);
                masm.AndRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::BitwiseOr: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, cur_deopt);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::BitwiseXor: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, cur_deopt);
                masm.XorRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::ShiftLeft: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, cur_deopt);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.ShlRegCl(X86Reg::RDX);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::ShiftRight: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, cur_deopt);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.SarRegCl(X86Reg::RDX);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::ShiftRightUnsigned: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, cur_deopt);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.ShrRegCl(X86Reg::RDX);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::Less, cur_deopt);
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
                if (wrap_i32) pc += 5;
                JITLabel not_smi_add_smi, done_add_smi;
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, not_smi_add_smi);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.AddRegImm32(X86Reg::RDX, imm);
                if (!wrap_i32) {
                    masm.Jcc(Condition::Overflow, cur_deopt);
                }
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jmp(done_add_smi);
                masm.Bind(not_smi_add_smi);
                if (wrap_i32) masm.Jmp(cur_deopt);
                {
                    JITLabel try_double_add_smi;
                    masm.MovRegReg(X86Reg::RDX, X86Reg::RAX);
                    masm.ShrRegImm8(X86Reg::RDX, 48);
                    masm.CmpRegImm32(X86Reg::RDX, 0x7FFA);
                    masm.Jcc(Condition::NotEqual, try_double_add_smi);
                    masm.MovRegReg(X86Reg::RDX, X86Reg::RAX);
                    masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                    masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                    masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RDX, kTypeOffset);
                    masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::String));
                    masm.Jcc(Condition::NotEqual, try_double_add_smi);
                    if (is_osr) masm.MovRegToMem(X86Reg::R15, 0, X86Reg::RAX);
                    masm.MovRegReg(kJITArg0Reg, X86Reg::RAX);
                    masm.MovRegImm64(kJITArg1Reg, TaggedValue::FromSmi(imm).RawBits());
                    masm.SubRspImm32(40);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_AddString));
                    masm.CallReg(X86Reg::R10);
                    masm.AddRspImm32(40);
                    if (inline_cur_ctx_env) {
                        masm.MovRegReg(X86Reg::RBX, X86Reg::RAX);
                        masm.SubRspImm32(40);
                        masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_CurrentEnv));
                        masm.CallReg(X86Reg::R10);
                        masm.AddRspImm32(40);
                        masm.MovRegReg(X86Reg::R13, X86Reg::RAX);
                        masm.MovRegReg(X86Reg::RAX, X86Reg::RBX);
                    }
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jcc(Condition::Equal, cur_deopt);
                    masm.Jmp(done_add_smi);
                    masm.Bind(try_double_add_smi);
                }
                EmitLoadAsDouble(masm, 0, X86Reg::RAX, cur_deopt);
                masm.MovRegImm32(X86Reg::R8, static_cast<uint32_t>(imm));
                masm.Cvtsi2sd(1, X86Reg::R8);
                masm.Addsd(0, 1);
                EmitBoxDouble(masm);
                masm.Bind(done_add_smi);
                break;
            }
            case Opcode::SubSmi: {
                int32_t imm = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                pc += 2;
                const bool wrap_i32 = next_is_or_zero(pc);
                if (wrap_i32) pc += 5;
                JITLabel not_smi_sub_smi, done_sub_smi;
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, not_smi_sub_smi);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.SubRegImm32(X86Reg::RDX, imm);
                if (!wrap_i32) {
                    masm.Jcc(Condition::Overflow, cur_deopt);
                }
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jmp(done_sub_smi);
                masm.Bind(not_smi_sub_smi);
                if (wrap_i32) masm.Jmp(cur_deopt);
                EmitLoadAsDouble(masm, 0, X86Reg::RAX, cur_deopt);
                masm.MovRegImm32(X86Reg::R8, static_cast<uint32_t>(imm));
                masm.Cvtsi2sd(1, X86Reg::R8);
                masm.Subsd(0, 1);
                EmitBoxDouble(masm);
                masm.Bind(done_sub_smi);
                break;
            }
            case Opcode::MulSmi: {
                int32_t imm = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                pc += 2;
                JITLabel not_smi_mul, done_mul_smi;
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, not_smi_mul);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.MovRegImm32(X86Reg::R8, imm);
                masm.ImulRegReg32(X86Reg::RDX, X86Reg::R8);
                masm.Jcc(Condition::Overflow, not_smi_mul);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                JITLabel not_zero_prod_smi;
                masm.Jcc(Condition::NotEqual, not_zero_prod_smi);
                masm.MovRegReg32(X86Reg::R8, X86Reg::RAX);
                masm.OrRegImm32(X86Reg::R8, imm);
                masm.CmpRegImm32(X86Reg::R8, 0);
                masm.Jcc(Condition::Less, not_smi_mul);
                masm.Bind(not_zero_prod_smi);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jmp(done_mul_smi);
                masm.Bind(not_smi_mul);
                EmitLoadAsDouble(masm, 0, X86Reg::RAX, cur_deopt);
                masm.MovRegImm32(X86Reg::R8, static_cast<uint32_t>(imm));
                masm.Cvtsi2sd(1, X86Reg::R8);
                masm.Mulsd(0, 1);
                EmitBoxDouble(masm);
                masm.Bind(done_mul_smi);
                break;
            }
            case Opcode::DivSmi: {
                int32_t imm = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                pc += 2;
                JITLabel not_smi_div_smi, done_div_smi;
                if (imm != 0) {
                    masm.TestSmiAndBranchIfNot(X86Reg::RAX, not_smi_div_smi);
                    masm.Movsxd(X86Reg::RAX, X86Reg::RAX);
                    masm.CmpRegImm32(X86Reg::RAX, 0);
                    JITLabel not_zero_div_smi;
                    masm.Jcc(Condition::NotEqual, not_zero_div_smi);
                    if (imm < 0) {
                        masm.MovRegImm64(X86Reg::RAX, TaggedValue::FromSmi(0).RawBits());
                        masm.Jmp(not_smi_div_smi);
                    }
                    masm.Bind(not_zero_div_smi);
                    masm.CmpRegImm32(X86Reg::RAX, static_cast<int32_t>(0x80000000));
                    JITLabel not_min_smi;
                    masm.Jcc(Condition::NotEqual, not_min_smi);
                    if (imm == -1) {
                        masm.MovRegImm64(X86Reg::RAX, TaggedValue::FromSmi(static_cast<int32_t>(0x80000000)).RawBits());
                        masm.Jmp(not_smi_div_smi);
                    }
                    masm.Bind(not_min_smi);
                    masm.MovRegReg(X86Reg::R8, X86Reg::RAX);
                    masm.Cdq();
                    masm.MovRegImm32(X86Reg::RCX, imm);
                    masm.IdivReg32(X86Reg::RCX);
                    masm.CmpRegImm32(X86Reg::RDX, 0);
                    JITLabel div_smi_exact;
                    masm.Jcc(Condition::Equal, div_smi_exact);
                    masm.MovRegReg32(X86Reg::RAX, X86Reg::R8);
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                    masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jmp(not_smi_div_smi);
                    masm.Bind(div_smi_exact);
                    masm.MovRegReg32(X86Reg::RAX, X86Reg::RAX);
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                    masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jmp(done_div_smi);
                }
                masm.Bind(not_smi_div_smi);
                EmitLoadAsDouble(masm, 0, X86Reg::RAX, cur_deopt);
                masm.MovRegImm32(X86Reg::R8, static_cast<uint32_t>(imm));
                masm.Cvtsi2sd(1, X86Reg::R8);
                masm.Divsd(0, 1);
                EmitBoxDouble(masm);
                masm.Bind(done_div_smi);
                break;
            }
            case Opcode::ModSmi: {
                int32_t imm = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                pc += 2;
                if (imm == 0) {
                    masm.Jmp(cur_deopt);
                    break;
                }
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.Movsxd(X86Reg::RAX, X86Reg::RAX);
                if (imm == -1) {
                    masm.CmpRegImm32(X86Reg::RAX, static_cast<int32_t>(0x80000000));
                    masm.Jcc(Condition::Equal, cur_deopt);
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
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.AndRegImm32(X86Reg::RAX, imm);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::BitwiseOrSmi: {
                int32_t imm = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.OrRegImm32(X86Reg::RAX, imm);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::BitwiseXorSmi: {
                int32_t imm = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.XorRegImm32(X86Reg::RAX, imm);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::ShiftLeftSmi: {
                uint8_t imm = code[pc++];
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.ShlRegImm8(X86Reg::RDX, static_cast<uint8_t>(imm & 0x1F));
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::ShiftRightSmi: {
                uint8_t imm = code[pc++];
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.SarRegImm8(X86Reg::RDX, static_cast<uint8_t>(imm & 0x1F));
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::ShiftRightUnsignedSmi: {
                uint8_t imm = code[pc++];
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.ShrRegImm8(X86Reg::RDX, static_cast<uint8_t>(imm & 0x1F));
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::Less, cur_deopt);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::TestLessThan: {
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, cur_deopt);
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
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, cur_deopt);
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
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, cur_deopt);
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
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, cur_deopt);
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
            case Opcode::TestNotEqual: {
                const bool is_not_eq = (op == Opcode::TestNotEqual);
                uint8_t reg = code[pc++];
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.TestSmiAndBranchIfNot(X86Reg::RCX, cur_deopt);
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                JITLabel is_true, done;
                masm.Jcc(is_not_eq ? Condition::NotEqual : Condition::Equal, is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::False().RawBits());
                masm.Jmp(done);
                masm.Bind(is_true);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::True().RawBits());
                masm.Bind(done);
                break;
            }
            case Opcode::TestStrictEqual:
            case Opcode::TestStrictNotEqual: {
                const bool is_not_eq = (op == Opcode::TestStrictNotEqual);
                uint8_t reg = code[pc++];
                JITLabel not_same, res_eq, res_ne, done, eq_check_ho, ne_check_both_ho;
                masm.MovMemToReg(X86Reg::RCX, reg_base, reg_disp(reg));
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::NotEqual, not_same);
                // Equal bits: true for Smi/Bool/Undefined/Null or non-String/non-BigInt HeapObject (avoid NaN/double!)
                masm.MovRegReg(X86Reg::R8, X86Reg::RAX);
                masm.ShrRegImm8(X86Reg::R8, 48);
                masm.CmpRegImm32(X86Reg::R8, 0x7FF9); // Smi
                masm.Jcc(Condition::Equal, res_eq);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFA); // HeapObject
                masm.Jcc(Condition::Equal, eq_check_ho);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFB); // Bool
                masm.Jcc(Condition::Equal, res_eq);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFC); // Undefined
                masm.Jcc(Condition::Equal, res_eq);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFD); // Null
                masm.Jcc(Condition::Equal, res_eq);
                masm.Jmp(cur_deopt);
                masm.Bind(eq_check_ho);
                masm.MovRegReg(X86Reg::RDX, X86Reg::RAX);
                masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RDX, kTypeOffset);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::String));
                masm.Jcc(Condition::Equal, cur_deopt);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSBigInt));
                masm.Jcc(Condition::Equal, cur_deopt);
                masm.Jmp(res_eq);

                // Different bits: false if either is Null/Undefined/Bool, or both Smi, or both non-String/non-BigInt HeapObject
                masm.Bind(not_same);
                masm.MovRegReg(X86Reg::R8, X86Reg::RAX);
                masm.ShrRegImm8(X86Reg::R8, 48);
                masm.MovRegReg(X86Reg::R9, X86Reg::RCX);
                masm.ShrRegImm8(X86Reg::R9, 48);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFB);
                masm.Jcc(Condition::Equal, res_ne);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFC);
                masm.Jcc(Condition::Equal, res_ne);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFD);
                masm.Jcc(Condition::Equal, res_ne);
                masm.CmpRegImm32(X86Reg::R9, 0x7FFB);
                masm.Jcc(Condition::Equal, res_ne);
                masm.CmpRegImm32(X86Reg::R9, 0x7FFC);
                masm.Jcc(Condition::Equal, res_ne);
                masm.CmpRegImm32(X86Reg::R9, 0x7FFD);
                masm.Jcc(Condition::Equal, res_ne);
                masm.CmpRegImm32(X86Reg::R8, 0x7FF9);
                JITLabel not_both_smi_eq;
                masm.Jcc(Condition::NotEqual, not_both_smi_eq);
                masm.CmpRegImm32(X86Reg::R9, 0x7FF9);
                masm.Jcc(Condition::Equal, res_ne);
                masm.Bind(not_both_smi_eq);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                masm.Jcc(Condition::NotEqual, cur_deopt);
                masm.CmpRegImm32(X86Reg::R9, 0x7FFA);
                masm.Jcc(Condition::Equal, ne_check_both_ho);
                masm.Jmp(cur_deopt);
                masm.Bind(ne_check_both_ho);
                masm.MovRegImm64(X86Reg::R10, TaggedValue::kPayloadMask);
                masm.MovRegReg(X86Reg::RDX, X86Reg::RAX);
                masm.AndRegReg(X86Reg::RDX, X86Reg::R10);
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RDX, kTypeOffset);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::String));
                masm.Jcc(Condition::Equal, cur_deopt);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSBigInt));
                masm.Jcc(Condition::Equal, cur_deopt);
                masm.MovRegReg(X86Reg::RDX, X86Reg::RCX);
                masm.AndRegReg(X86Reg::RDX, X86Reg::R10);
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RDX, kTypeOffset);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::String));
                masm.Jcc(Condition::Equal, cur_deopt);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSBigInt));
                masm.Jcc(Condition::Equal, cur_deopt);
                masm.Jmp(res_ne);

                masm.Bind(res_eq);
                masm.MovRegImm64(X86Reg::RAX, (is_not_eq ? TaggedValue::False() : TaggedValue::True()).RawBits());
                masm.Jmp(done);
                masm.Bind(res_ne);
                masm.MovRegImm64(X86Reg::RAX, (is_not_eq ? TaggedValue::True() : TaggedValue::False()).RawBits());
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
                if (!is_osr && offset < 0) {
                    JITLabel no_osr;
                    // sub dword ptr [rbp + kOSRCounterOffset], 1
                    masm.Emit8(0x83); masm.Emit8(0xAD);
                    masm.Emit32(static_cast<uint32_t>(kOSRCounterOffset));
                    masm.Emit8(1);
                    masm.Jcc(Condition::Greater, no_osr);
                    masm.MovRegImm32(X86Reg::R10, 0x7FFFFFFF);
                    masm.MovRegToMem(X86Reg::RBP, kOSRCounterOffset, X86Reg::R10);
                    masm.Emit8(0x50); // push rax (aligns RSP to 16 bytes)
                    masm.SubRspImm32(32);
                    masm.MovRegImm64(kJITArg0Reg, kSelfBytecodeAddr);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_TryPromoteTier2));
                    masm.CallReg(X86Reg::R10);
                    masm.AddRspImm32(32);
                    masm.Emit8(0x58); // pop rax
                    masm.Bind(no_osr);
                }
                masm.Jmp(labels[target_pc]);
                break;
            }
            case Opcode::JumpIfTrue: {
                int32_t offset = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                size_t target_pc = pc + offset;
                JITLabel tb_slow, tb_taken, tb_fall;
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::True().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, tb_taken);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::False().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, tb_fall);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Undefined().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, tb_fall);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Null().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, tb_fall);
                // Any HeapObject other than String/BigInt is always truthy in ECMAScript
                masm.MovRegReg(X86Reg::R8, X86Reg::RAX);
                masm.ShrRegImm8(X86Reg::R8, 48);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                JITLabel jt_not_ho;
                masm.Jcc(Condition::NotEqual, jt_not_ho);
                masm.MovRegReg(X86Reg::RDX, X86Reg::RAX);
                masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RDX, kTypeOffset);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::String));
                masm.Jcc(Condition::Equal, tb_slow);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSBigInt));
                masm.Jcc(Condition::Equal, tb_slow);
                masm.Jmp(tb_taken);
                masm.Bind(jt_not_ho);
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, tb_slow);
                masm.MovRegReg32(X86Reg::RCX, X86Reg::RAX);
                masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                masm.Jcc(Condition::NotEqual, tb_taken);
                masm.Jmp(tb_fall);
                masm.Bind(tb_slow);
                masm.MovRegReg(X86Reg::RBX, X86Reg::RAX);
                masm.MovRegReg(kJITArg0Reg, X86Reg::RAX);
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_ToBoolean));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                masm.MovRegReg(X86Reg::RCX, X86Reg::RAX);
                masm.MovRegReg(X86Reg::RAX, X86Reg::RBX);
                masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, tb_fall);
                masm.Bind(tb_taken);
                masm.Jmp(labels[target_pc]);
                masm.Bind(tb_fall);
                break;
            }
            case Opcode::JumpIfFalse: {
                int32_t offset = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                size_t target_pc = pc + offset;
                JITLabel tb_slow, tb_taken, tb_fall;
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::True().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, tb_fall);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::False().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, tb_taken);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Undefined().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, tb_taken);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Null().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, tb_taken);
                // Any HeapObject other than String/BigInt is always truthy in ECMAScript
                masm.MovRegReg(X86Reg::R8, X86Reg::RAX);
                masm.ShrRegImm8(X86Reg::R8, 48);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                JITLabel jf_not_ho;
                masm.Jcc(Condition::NotEqual, jf_not_ho);
                masm.MovRegReg(X86Reg::RDX, X86Reg::RAX);
                masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RDX, kTypeOffset);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::String));
                masm.Jcc(Condition::Equal, tb_slow);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSBigInt));
                masm.Jcc(Condition::Equal, tb_slow);
                masm.Jmp(tb_fall);
                masm.Bind(jf_not_ho);
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, tb_slow);
                masm.MovRegReg32(X86Reg::RCX, X86Reg::RAX);
                masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, tb_taken);
                masm.Jmp(tb_fall);
                masm.Bind(tb_slow);
                masm.MovRegReg(X86Reg::RBX, X86Reg::RAX);
                masm.MovRegReg(kJITArg0Reg, X86Reg::RAX);
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_ToBoolean));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                masm.MovRegReg(X86Reg::RCX, X86Reg::RAX);
                masm.MovRegReg(X86Reg::RAX, X86Reg::RBX);
                masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
                masm.Jcc(Condition::NotEqual, tb_fall);
                masm.Bind(tb_taken);
                masm.Jmp(labels[target_pc]);
                masm.Bind(tb_fall);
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
                JITLabel not_slow, was_truthy, was_falsy, done;
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::True().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, was_truthy);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::False().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, was_falsy);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Undefined().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, was_falsy);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Null().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, was_falsy);
                // Any HeapObject other than String/BigInt is always truthy in ECMAScript
                masm.MovRegReg(X86Reg::R8, X86Reg::RAX);
                masm.ShrRegImm8(X86Reg::R8, 48);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                masm.Jcc(Condition::NotEqual, not_slow);
                masm.MovRegReg(X86Reg::RDX, X86Reg::RAX);
                masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                masm.AndRegReg(X86Reg::RDX, X86Reg::R8);
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RDX, kTypeOffset);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::String));
                masm.Jcc(Condition::Equal, not_slow);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSBigInt));
                masm.Jcc(Condition::Equal, not_slow);
                masm.Jmp(was_truthy);
                masm.Bind(not_slow);
                masm.MovRegReg(kJITArg0Reg, X86Reg::RAX);
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_ToBoolean));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                masm.TestRegReg(X86Reg::RAX, X86Reg::RAX);
                masm.Jcc(Condition::NotEqual, was_truthy);
                masm.Bind(was_falsy);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::True().RawBits());
                masm.Jmp(done);
                masm.Bind(was_truthy);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::False().RawBits());
                masm.Bind(done);
                break;
            }
            case Opcode::Negate: {
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::Equal, cur_deopt);
                masm.NegReg32(X86Reg::RDX);
                masm.Jcc(Condition::Overflow, cur_deopt);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::BitwiseNot: {
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.NotReg32(X86Reg::RDX);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::ToNumber:
            case Opcode::ToNumeric: {
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                break;
            }
            case Opcode::Inc: {
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.MovRegImm32(X86Reg::R8, 1);
                masm.AddRegReg32(X86Reg::RDX, X86Reg::R8);
                masm.Jcc(Condition::Overflow, cur_deopt);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RDX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                break;
            }
            case Opcode::Dec: {
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, cur_deopt);
                masm.Movsxd(X86Reg::RDX, X86Reg::RAX);
                masm.MovRegImm32(X86Reg::R8, 1);
                masm.SubRegReg32(X86Reg::RDX, X86Reg::R8);
                masm.Jcc(Condition::Overflow, cur_deopt);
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

    if (is_osr) {
        flush_all_xmm();
        masm.Bind(labels[end_pc]);
        masm.MovRegToMem(X86Reg::R15, 0, X86Reg::RAX);
        masm.MovRegImm32(X86Reg::RAX, 1);
        masm.Epilogue();

        JITLabel osr_deopt_write_acc, osr_deopt_keep_acc;
        for (auto& stub : osr_deopt_stubs) {
            if (stub.label.unresolved_branches.empty()) continue;
            masm.Bind(stub.label);
            for (int i = 0; i < 4; ++i) {
                if (stub.xmm_owner[i] >= 0) {
                    emit_box_xmm_to_reg(X86Reg::R10, static_cast<uint8_t>(2 + i));
                    masm.MovRegToMem(reg_base, reg_disp(static_cast<uint8_t>(stub.xmm_owner[i])), X86Reg::R10);
                }
            }
            if (stub.acc_in_xmm0 && !stub.keep_acc) {
                emit_box_xmm_to_reg(X86Reg::RAX, 0);
            }
            masm.MovMemToReg(X86Reg::R10, X86Reg::RBP, kDeoptPcPtrOffset);
            masm.MovRegImm32(X86Reg::R11, static_cast<uint32_t>(stub.op_pc));
            // mov dword ptr [r10], r11d
            masm.Emit8(0x45); masm.Emit8(0x89); masm.Emit8(0x1A);
            masm.Jmp(stub.keep_acc ? osr_deopt_keep_acc : osr_deopt_write_acc);
        }
        masm.Bind(osr_deopt_write_acc);
        masm.MovRegToMem(X86Reg::R15, 0, X86Reg::RAX);
        masm.Bind(osr_deopt_keep_acc);
        masm.XorRegReg32(X86Reg::RAX, X86Reg::RAX);
        masm.Epilogue();
        return std::make_unique<ExecutableMemory>(masm.Code());
    }

    masm.Epilogue();

    // Deoptimization Bailout Stub
    masm.Bind(deopt_bailout_label);
    masm.MovRegImm64(X86Reg::RAX, TaggedValue::Empty().RawBits());
    masm.Epilogue();

    return std::make_unique<ExecutableMemory>(masm.Code());
}

std::unique_ptr<ExecutableMemory> BaselineJIT::Compile(const BytecodeArray& bytecode) {
    return CompileBaselineImpl(bytecode, 0, bytecode.Code().size(), false);
}

std::unique_ptr<ExecutableMemory> BaselineJIT::CompileLoopOSR(const BytecodeArray& bytecode, size_t start_pc, size_t end_pc) {
    return CompileBaselineImpl(bytecode, start_pc, end_pc, true);
}

} // namespace aether
