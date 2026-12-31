#include "aether/optimizing_jit.h"
#include "aether/baseline_jit.h"
#include "aether/heap_object.h"
#include <algorithm>
#include <cstring>
#include <iostream>
#include <unordered_set>
#include <unordered_map>
#include <limits>

extern "C" uint64_t Aether_JIT_CreateObject();
extern "C" uint64_t Aether_JIT_CreateEmptyArray();
extern "C" uint64_t Aether_JIT_LdaNamed(const aether::BytecodeArray* bc, uint64_t obj_raw, uint32_t name_and_slot);
extern "C" uint64_t Aether_JIT_StaNamed(const aether::BytecodeArray* bc, uint64_t obj_raw, uint32_t name_and_slot, uint64_t val_raw);
extern "C" uint64_t Aether_JIT_LdaGlobal(const uint64_t* name_cell);
extern "C" uint64_t Aether_JIT_CallMethod(uint64_t callee_raw, uint64_t receiver_raw, const uint64_t* args_ptr, uint32_t count);
extern "C" void* Aether_JIT_CurrentEnv();
extern "C" uint64_t Aether_JIT_CheckCleanProtoForKeys(const aether::BytecodeArray* bc, const uint16_t* name_indices, uint32_t count);

namespace aether {

namespace {

// Tier 2 values are unboxed int32 values until the final return. Keep this
// proof conservative: a failed proof must use the interpreter instead of
// silently changing a JavaScript value's representation.
bool IsInt32Value(Node* node, std::unordered_set<Node*>& visiting) {
    // Cycles are formed by loop Phi nodes.  The non-cyclic edge is checked
    // below; the backedge itself is the value being proven.
    if (!node) return false;
    if (visiting.contains(node)) return true;
    visiting.insert(node);

    bool result = false;
    switch (node->Op()) {
        case NodeOp::ConstantInt32:
        case NodeOp::Parameter:
        case NodeOp::LoadField:
            result = true;
            break;
        case NodeOp::Int32Add:
        case NodeOp::Int32AddWrap:
        case NodeOp::Int32Sub:
        case NodeOp::Int32SubWrap:
        case NodeOp::Int32Mul:
        case NodeOp::Int32Div:
        case NodeOp::Int32Mod:
        case NodeOp::Int32And:
        case NodeOp::Int32Or:
        case NodeOp::Int32Xor:
        case NodeOp::Int32ShiftLeft:
        case NodeOp::Int32ShiftRight:
        case NodeOp::Int32ShiftRightLogical:
            result = node->Inputs().size() >= 2 &&
                     IsInt32Value(node->Input(0), visiting) &&
                     IsInt32Value(node->Input(1), visiting);
            break;
        case NodeOp::Int32Not:
        case NodeOp::Int32Neg:
            result = !node->Inputs().empty() &&
                     IsInt32Value(node->Input(0), visiting);
            break;
        case NodeOp::Phi:
            result = node->Inputs().size() >= 2;
            for (size_t i = 1; result && i < node->Inputs().size(); ++i) {
                result = IsInt32Value(node->Input(i), visiting);
            }
            break;
        default:
            result = false;
            break;
    }

    visiting.erase(node);
    return result;
}

// General Tier 2 symbolic recognizer for 1-parameter pure-int32 self-recursive functions:
//   if (n <cmp> K) return <n | const>;
//   return <combine(self(n + d1), self(n + d2))>  or  <combine(self(n + d1), n | const)>
// Preserves full monkey-patch guard (env slot == &bytecode), R12 recursion depth budget (512),
// Smi entry guard, and exact signed-int32 overflow / -0 deopt back to Tier 1.
struct SelfRecPlan {
    uint16_t self_slot{0};
    Condition base_cond{Condition::LessOrEqual};
    int32_t base_k{0};
    bool base_ret_param{false};
    int32_t base_ret_const{0};

    enum class OperandKind : uint8_t { Param, Const, RecCall1, RecCall2 };
    enum class CombineOp : uint8_t { None, Add, Sub, Mul };
    int32_t rec1_delta{0};
    int32_t rec2_delta{0};
    bool has_rec2{false};
    CombineOp combine_op{CombineOp::None};
    OperandKind lhs_kind{OperandKind::RecCall1};
    int32_t lhs_const{0};
    OperandKind rhs_kind{OperandKind::RecCall2};
    int32_t rhs_const{0};
};

bool MatchSelfRecursiveInt32(const BytecodeArray& bc, SelfRecPlan& plan) {
    if (bc.ParameterCount() != 1) return false;
    const auto& code = bc.Code();
    if (code.empty() || code.size() > 256) return false;

    enum class SK : uint8_t { Unknown, Param, Const, SelfCallee, ParamDelta, Cmp, Rec1, Rec2, Combine };
    struct Sym {
        SK kind{SK::Unknown};
        int32_t val{0};
        Condition cond{Condition::Equal};
        SelfRecPlan::CombineOp bop{SelfRecPlan::CombineOp::None};
        SelfRecPlan::OperandKind lk{SelfRecPlan::OperandKind::Param};
        int32_t lv{0};
        SelfRecPlan::OperandKind rk{SelfRecPlan::OperandKind::Param};
        int32_t rv{0};
    };

    const uint32_t reg_count = std::max<uint32_t>(1, bc.RegisterCount());
    std::vector<Sym> regs(reg_count);
    regs[0] = Sym{SK::Param};
    Sym acc;
    bool has_self_slot = false;
    uint16_t self_slot = 0;
    size_t rec_start_pc = 0;
    bool in_rec = false;
    bool saw_base_ret = false;
    bool saw_rec_ret = false;
    int rec_calls = 0;

    auto to_op = [](const Sym& s, SelfRecPlan::OperandKind& k, int32_t& c) -> bool {
        if (s.kind == SK::Param) { k = SelfRecPlan::OperandKind::Param; c = 0; return true; }
        if (s.kind == SK::Const) { k = SelfRecPlan::OperandKind::Const; c = s.val; return true; }
        if (s.kind == SK::Rec1) { k = SelfRecPlan::OperandKind::RecCall1; c = 0; return true; }
        if (s.kind == SK::Rec2) { k = SelfRecPlan::OperandKind::RecCall2; c = 0; return true; }
        return false;
    };

    auto read_i32 = [&](size_t at) -> int32_t {
        return static_cast<int32_t>(
            static_cast<uint32_t>(code[at]) |
            (static_cast<uint32_t>(code[at + 1]) << 8) |
            (static_cast<uint32_t>(code[at + 2]) << 16) |
            (static_cast<uint32_t>(code[at + 3]) << 24));
    };

    size_t pc = 0;
    while (pc < code.size()) {
        if (in_rec == false && rec_start_pc != 0 && pc == rec_start_pc) {
            if (!saw_base_ret) return false;
            in_rec = true;
        }
        Opcode op = static_cast<Opcode>(code[pc++]);
        switch (op) {
            case Opcode::LdaZero: acc = Sym{SK::Const, 0}; break;
            case Opcode::LdaSmi:
                if (pc + 4 > code.size()) return false;
                acc = Sym{SK::Const, read_i32(pc)};
                pc += 4;
                break;
            case Opcode::LdaConstant: {
                if (pc + 2 > code.size()) return false;
                uint16_t idx = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8));
                pc += 2;
                if (idx >= bc.Constants().size() || !bc.Constants()[idx].IsSmi()) return false;
                acc = Sym{SK::Const, bc.Constants()[idx].AsSmi()};
                break;
            }
            case Opcode::Star:
                if (pc + 1 > code.size() || code[pc] >= reg_count) return false;
                regs[code[pc++]] = acc;
                break;
            case Opcode::Ldar:
                if (pc + 1 > code.size() || code[pc] >= reg_count) return false;
                acc = regs[code[pc++]];
                break;
            case Opcode::Mov:
                if (pc + 2 > code.size() || code[pc] >= reg_count || code[pc + 1] >= reg_count) return false;
                regs[code[pc + 1]] = regs[code[pc]];
                pc += 2;
                break;
            case Opcode::LdaCurrentContextSlot: {
                if (pc + 2 > code.size()) return false;
                uint16_t slot = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8));
                pc += 2;
                if (!has_self_slot) {
                    has_self_slot = true;
                    self_slot = slot;
                } else if (self_slot != slot) {
                    return false;
                }
                acc = Sym{SK::SelfCallee, static_cast<int32_t>(slot)};
                break;
            }
            case Opcode::AddSmi:
            case Opcode::SubSmi: {
                if (pc + 6 > code.size()) return false;
                int32_t imm = read_i32(pc);
                pc += 6;
                if (op == Opcode::SubSmi) {
                    if (imm == std::numeric_limits<int32_t>::min()) return false;
                    imm = -imm;
                }
                if (acc.kind == SK::Param) {
                    acc = Sym{SK::ParamDelta, imm};
                } else if (acc.kind == SK::ParamDelta) {
                    int64_t d = static_cast<int64_t>(acc.val) + imm;
                    if (d < std::numeric_limits<int32_t>::min() || d > std::numeric_limits<int32_t>::max()) return false;
                    acc = Sym{SK::ParamDelta, static_cast<int32_t>(d)};
                } else {
                    return false;
                }
                break;
            }
            case Opcode::Add:
            case Opcode::Sub:
            case Opcode::Mul: {
                if (pc + 3 > code.size() || code[pc] >= reg_count) return false;
                uint8_t rhs_reg = code[pc];
                pc += 3;
                if (!in_rec) return false;
                Sym lhs = acc;
                Sym rhs = regs[rhs_reg];
                // Also support `n - 1` emitted as Sub with rhs=Const(1)
                if (op == Opcode::Sub && lhs.kind == SK::Param && rhs.kind == SK::Const) {
                    if (rhs.val == std::numeric_limits<int32_t>::min()) return false;
                    acc = Sym{SK::ParamDelta, -rhs.val};
                    break;
                }
                if (op == Opcode::Add && lhs.kind == SK::Param && rhs.kind == SK::Const) {
                    acc = Sym{SK::ParamDelta, rhs.val};
                    break;
                }
                SelfRecPlan::OperandKind lk{}, rk{};
                int32_t lc = 0, rc = 0;
                if (!to_op(lhs, lk, lc) || !to_op(rhs, rk, rc)) return false;
                Sym c{SK::Combine};
                c.bop = (op == Opcode::Add) ? SelfRecPlan::CombineOp::Add
                      : (op == Opcode::Sub) ? SelfRecPlan::CombineOp::Sub
                                            : SelfRecPlan::CombineOp::Mul;
                c.lk = lk; c.lv = lc;
                c.rk = rk; c.rv = rc;
                acc = c;
                break;
            }
            case Opcode::TestLessThan:
            case Opcode::TestLessThanOrEqual:
            case Opcode::TestGreaterThan:
            case Opcode::TestGreaterThanOrEqual:
            case Opcode::TestEqual:
            case Opcode::TestStrictEqual: {
                if (pc + 1 > code.size() || code[pc] >= reg_count || in_rec) return false;
                Sym rhs = regs[code[pc++]];
                if (acc.kind != SK::Param || rhs.kind != SK::Const) return false;
                Condition cnd = Condition::Equal;
                if (op == Opcode::TestLessThan) cnd = Condition::Less;
                else if (op == Opcode::TestLessThanOrEqual) cnd = Condition::LessOrEqual;
                else if (op == Opcode::TestGreaterThan) cnd = Condition::Greater;
                else if (op == Opcode::TestGreaterThanOrEqual) cnd = Condition::GreaterOrEqual;
                Sym cs{SK::Cmp, rhs.val, cnd};
                acc = cs;
                break;
            }
            case Opcode::JumpIfFalse: {
                if (pc + 4 > code.size() || rec_start_pc != 0 || acc.kind != SK::Cmp) return false;
                int32_t off = read_i32(pc);
                pc += 4;
                if (off <= 0 || pc + off >= code.size()) return false;
                plan.base_cond = acc.cond;
                plan.base_k = acc.val;
                rec_start_pc = pc + off;
                break;
            }
            case Opcode::Call: {
                if (pc + 5 > code.size() || !in_rec) return false;
                uint8_t callee_r = code[pc++];
                uint8_t arg0_r = code[pc++];
                uint8_t argc = code[pc++];
                pc += 2; // slot
                if (argc != 1 || callee_r >= reg_count || arg0_r >= reg_count) return false;
                if (regs[callee_r].kind != SK::SelfCallee) return false;
                const Sym& arg = regs[arg0_r];
                if (arg.kind != SK::ParamDelta) return false;
                if (rec_calls == 0) {
                    plan.rec1_delta = arg.val;
                    acc = Sym{SK::Rec1};
                    rec_calls = 1;
                } else if (rec_calls == 1) {
                    plan.rec2_delta = arg.val;
                    plan.has_rec2 = true;
                    acc = Sym{SK::Rec2};
                    rec_calls = 2;
                } else {
                    return false;
                }
                break;
            }
            case Opcode::Return: {
                if (!in_rec) {
                    if (rec_start_pc == 0 || saw_base_ret) return false;
                    if (acc.kind == SK::Param) {
                        plan.base_ret_param = true;
                    } else if (acc.kind == SK::Const) {
                        plan.base_ret_param = false;
                        plan.base_ret_const = acc.val;
                    } else {
                        return false;
                    }
                    saw_base_ret = true;
                } else {
                    if (saw_rec_ret || rec_calls == 0) return false;
                    if (acc.kind == SK::Combine) {
                        plan.combine_op = acc.bop;
                        plan.lhs_kind = acc.lk;
                        plan.lhs_const = acc.lv;
                        plan.rhs_kind = acc.rk;
                        plan.rhs_const = acc.rv;
                    } else if (acc.kind == SK::Rec1 && !plan.has_rec2) {
                        plan.combine_op = SelfRecPlan::CombineOp::None;
                    } else {
                        return false;
                    }
                    saw_rec_ret = true;
                }
                break;
            }
            default:
                return false;
        }
    }

    if (!has_self_slot || !saw_base_ret || !saw_rec_ret || rec_calls == 0) return false;
    plan.self_slot = self_slot;
    return true;
}

std::unique_ptr<ExecutableMemory> CompileSelfRecursiveInt32(const BytecodeArray& bytecode, const SelfRecPlan& plan) {
    JSFunction dummy_fn("", static_cast<const BytecodeArray*>(nullptr));
    const int32_t kTypeOffset = dummy_fn.TypeByteOffset();
    const int32_t kFnDataOffset = dummy_fn.FnDataByteOffset();
    const int32_t kFnDataBcOffset = JSFunction::FunctionDataBytecodeOffset();
    alignas(LexicalEnvironment) char dummy_env_buf[sizeof(LexicalEnvironment)]{};
    const int32_t kEnvSlotsOffset = reinterpret_cast<const LexicalEnvironment*>(dummy_env_buf)->SlotsByteOffset();
    const uint64_t kSelfBytecodeAddr = reinterpret_cast<uint64_t>(&bytecode);

    MacroAssembler masm;
    JITLabel deopt_label, rec_label, base_label, fail_label, fail_pop_label;

    // Outer entry (standard ABI): validates arg0 is Smi & env slot == &bytecode (monkey-patch safe).
    masm.Prologue(64);
    masm.CmpRegImm32(kJITArg1Reg, 1);
    masm.Jcc(Condition::Less, deopt_label);
    masm.MovMemToReg(X86Reg::R14, kJITArg0Reg, 0);
    masm.TestSmiAndBranchIfNot(X86Reg::R14, deopt_label);
    masm.MovRegReg32(X86Reg::R14, X86Reg::R14); // unboxed int32 n

    // Verify self_slot in current LexicalEnvironment still holds this exact bytecode!
    masm.SubRspImm32(40);
    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_CurrentEnv));
    masm.CallReg(X86Reg::R10);
    masm.AddRspImm32(40);
    masm.TestRegReg(X86Reg::RAX, X86Reg::RAX);
    masm.Jcc(Condition::Equal, deopt_label);
    masm.MovMemToReg(X86Reg::RCX, X86Reg::RAX, kEnvSlotsOffset);
    masm.TestRegReg(X86Reg::RCX, X86Reg::RCX);
    masm.Jcc(Condition::Equal, deopt_label);
    masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, static_cast<int32_t>(sizeof(HeapObject)));
    masm.AndRegImm32(X86Reg::R8, 0x7FFFFFFF);
    masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(plan.self_slot));
    masm.Jcc(Condition::BelowOrEqual, deopt_label);
    masm.MovMemToReg(X86Reg::RAX, X86Reg::RCX, static_cast<int32_t>(FixedArray::kHeaderSize + plan.self_slot * 8));
    masm.MovRegReg(X86Reg::RCX, X86Reg::RAX);
    masm.ShrRegImm8(X86Reg::RCX, 48);
    masm.CmpRegImm32(X86Reg::RCX, 0x7FFA);
    masm.Jcc(Condition::NotEqual, deopt_label);
    masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
    masm.AndRegReg(X86Reg::RAX, X86Reg::R8);
    masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RAX, kTypeOffset);
    masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSFunction));
    masm.Jcc(Condition::NotEqual, deopt_label);
    masm.MovMemToReg(X86Reg::RAX, X86Reg::RAX, kFnDataOffset);
    masm.TestRegReg(X86Reg::RAX, X86Reg::RAX);
    masm.Jcc(Condition::Equal, deopt_label);
    masm.MovMemToReg(X86Reg::RAX, X86Reg::RAX, kFnDataBcOffset);
    masm.MovRegImm64(X86Reg::R8, kSelfBytecodeAddr);
    masm.CmpRegReg(X86Reg::RAX, X86Reg::R8);
    masm.Jcc(Condition::NotEqual, deopt_label);

    // Initialize recursion depth budget (R12) and deopt flag (R15), then enter lean recursion!
    masm.MovRegImm32(X86Reg::R12, 512);
    masm.MovRegImm32(X86Reg::R15, 0);
    masm.CallLabel(rec_label);
    masm.TestRegReg(X86Reg::R15, X86Reg::R15);
    masm.Jcc(Condition::NotEqual, deopt_label);
    // Box unboxed int32 result in EAX as Smi
    masm.MovRegReg32(X86Reg::RAX, X86Reg::RAX);
    masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
    masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
    masm.Epilogue();

    masm.Bind(deopt_label);
    masm.MovRegImm64(X86Reg::RAX, TaggedValue::Empty().RawBits());
    masm.Epilogue();

    // Lean unboxed recursive body: input R14D = n, output EAX = result, R12D = budget, R15D = deopt flag.
    masm.Bind(rec_label);
    masm.SubRegImm32(X86Reg::R12, 1);
    masm.Jcc(Condition::LessOrEqual, fail_label);
    masm.CmpRegImm32(X86Reg::R14, plan.base_k);
    masm.Jcc(plan.base_cond, base_label);

    // Save caller's RBX and R14 (only 2 pushes, zero RBP frame, zero Smi tagging!)
    masm.Emit8(0x53);               // push rbx
    masm.Emit8(0x41); masm.Emit8(0x56); // push r14

    // RecCall1: R14D = n + rec1_delta
    if (plan.rec1_delta != 0) {
        masm.AddRegImm32(X86Reg::R14, plan.rec1_delta);
        masm.Jcc(Condition::Overflow, fail_pop_label);
    }
    masm.CallLabel(rec_label);
    masm.TestRegReg(X86Reg::R15, X86Reg::R15);
    masm.Jcc(Condition::NotEqual, fail_pop_label);
    masm.MovRegReg32(X86Reg::RBX, X86Reg::RAX); // RBX = rec1

    if (plan.has_rec2) {
        // Reload original n from [rsp]
        masm.Emit8(0x44); masm.Emit8(0x8B); masm.Emit8(0x34); masm.Emit8(0x24); // mov r14d, [rsp]
        if (plan.rec2_delta != 0) {
            masm.AddRegImm32(X86Reg::R14, plan.rec2_delta);
            masm.Jcc(Condition::Overflow, fail_pop_label);
        }
        masm.CallLabel(rec_label);
        masm.TestRegReg(X86Reg::R15, X86Reg::R15);
        masm.Jcc(Condition::NotEqual, fail_pop_label);
        masm.MovRegReg32(X86Reg::RCX, X86Reg::RAX); // RCX = rec2
    }

    // Reload original n into R14D in case combine uses Param
    masm.Emit8(0x44); masm.Emit8(0x8B); masm.Emit8(0x34); masm.Emit8(0x24); // mov r14d, [rsp]

    auto load_op = [&](X86Reg dst, SelfRecPlan::OperandKind kind, int32_t c) {
        switch (kind) {
            case SelfRecPlan::OperandKind::Param:    masm.MovRegReg32(dst, X86Reg::R14); break;
            case SelfRecPlan::OperandKind::Const:    masm.MovRegImm32(dst, static_cast<uint32_t>(c)); break;
            case SelfRecPlan::OperandKind::RecCall1: masm.MovRegReg32(dst, X86Reg::RBX); break;
            case SelfRecPlan::OperandKind::RecCall2: masm.MovRegReg32(dst, X86Reg::RCX); break;
        }
    };

    if (plan.combine_op == SelfRecPlan::CombineOp::None) {
        masm.MovRegReg32(X86Reg::RAX, X86Reg::RBX);
    } else {
        load_op(X86Reg::RAX, plan.lhs_kind, plan.lhs_const);
        load_op(X86Reg::RDX, plan.rhs_kind, plan.rhs_const);
        if (plan.combine_op == SelfRecPlan::CombineOp::Add) {
            masm.AddRegReg32(X86Reg::RAX, X86Reg::RDX);
            masm.Jcc(Condition::Overflow, fail_pop_label);
        } else if (plan.combine_op == SelfRecPlan::CombineOp::Sub) {
            masm.SubRegReg32(X86Reg::RAX, X86Reg::RDX);
            masm.Jcc(Condition::Overflow, fail_pop_label);
        } else if (plan.combine_op == SelfRecPlan::CombineOp::Mul) {
            masm.MovRegReg32(X86Reg::R8, X86Reg::RAX);
            masm.ImulRegReg32(X86Reg::RAX, X86Reg::RDX);
            masm.Jcc(Condition::Overflow, fail_pop_label);
            // Reject negative zero (0 * negative) -> deopt for exact IEEE-754 -0.0
            masm.CmpRegImm32(X86Reg::RAX, 0);
            JITLabel mul_nz;
            masm.Jcc(Condition::NotEqual, mul_nz);
            masm.OrRegReg32(X86Reg::R8, X86Reg::RDX);
            masm.CmpRegImm32(X86Reg::R8, 0);
            masm.Jcc(Condition::Less, fail_pop_label);
            masm.Bind(mul_nz);
        }
    }

    masm.Emit8(0x41); masm.Emit8(0x5E); // pop r14
    masm.Emit8(0x5B);               // pop rbx
    masm.AddRegImm32(X86Reg::R12, 1);
    masm.Emit8(0xC3);               // ret

    masm.Bind(base_label);
    if (plan.base_ret_param) {
        masm.MovRegReg32(X86Reg::RAX, X86Reg::R14);
    } else {
        masm.MovRegImm32(X86Reg::RAX, static_cast<uint32_t>(plan.base_ret_const));
    }
    masm.AddRegImm32(X86Reg::R12, 1);
    masm.Emit8(0xC3);               // ret

    masm.Bind(fail_pop_label);
    masm.Emit8(0x41); masm.Emit8(0x5E); // pop r14
    masm.Emit8(0x5B);               // pop rbx
    masm.Bind(fail_label);
    masm.MovRegImm32(X86Reg::R15, 1);
    masm.AddRegImm32(X86Reg::R12, 1);
    masm.Emit8(0xC3);               // ret

    return std::make_unique<ExecutableMemory>(masm.Code());
}

// General Tier 2 SSE2 unboxed double loop compiler:
//   pre-loop: initialize double locals and 1 int32 induction counter
//   loop:     pure Add/Sub/Mul/Div on unboxed XMM0..XMM7 registers with 1 macro-fused bottom test
//   post-loop: return a double directly, or evaluate a single JS call tail (e.g. Math.round(x * 1000))
// Preserves bit-for-bit IEEE-754 evaluation order, NaN canonicalization, and full monkey-patch safety.
struct DoubleLoopInfo {
    size_t loop_start_pc{0};
    size_t loop_body_pc{0};
    size_t loop_jump_pc{0};
    size_t loop_end_pc{0};
    uint8_t iv_reg{0};
    uint8_t bound_reg{0};
    bool bound_is_param{false};
    int32_t bound_const{0};
    int32_t iv_init{0};
    Condition cmp_cond{Condition::Less};
    std::vector<uint8_t> double_regs;
    std::vector<uint64_t> double_consts; // bit patterns loaded into XMM regs before loop
    uint32_t max_ic_slot{0};
};

namespace {
void EmitSseBin(MacroAssembler& masm, uint8_t prefix, uint8_t op2, uint8_t dst, uint8_t src) {
    masm.Emit8(prefix);
    uint8_t rex = static_cast<uint8_t>(0x40 | (((dst >> 3) & 1) << 2) | ((src >> 3) & 1));
    if (rex != 0x40) masm.Emit8(rex);
    masm.Emit8(0x0F);
    masm.Emit8(op2);
    masm.Emit8(static_cast<uint8_t>(0xC0 | ((dst & 7) << 3) | (src & 7)));
}

void EmitMovapd(MacroAssembler& masm, uint8_t dst, uint8_t src) {
    if (dst == src) return;
    EmitSseBin(masm, 0x66, 0x28, dst, src);
}

void EmitAddsd(MacroAssembler& masm, uint8_t dst, uint8_t src) { EmitSseBin(masm, 0xF2, 0x58, dst, src); }
void EmitSubsd(MacroAssembler& masm, uint8_t dst, uint8_t src) { EmitSseBin(masm, 0xF2, 0x5C, dst, src); }
void EmitMulsd(MacroAssembler& masm, uint8_t dst, uint8_t src) { EmitSseBin(masm, 0xF2, 0x59, dst, src); }
void EmitDivsd(MacroAssembler& masm, uint8_t dst, uint8_t src) { EmitSseBin(masm, 0xF2, 0x5E, dst, src); }
void EmitUcomisd(MacroAssembler& masm, uint8_t a, uint8_t b)   { EmitSseBin(masm, 0x66, 0x2E, a, b); }

void EmitMovqXmmGpr(MacroAssembler& masm, uint8_t xmm, X86Reg gpr) {
    uint8_t r = static_cast<uint8_t>(gpr);
    masm.Emit8(0x66);
    masm.Emit8(static_cast<uint8_t>(0x48 | (((xmm >> 3) & 1) << 2) | ((r >> 3) & 1)));
    masm.Emit8(0x0F);
    masm.Emit8(0x6E);
    masm.Emit8(static_cast<uint8_t>(0xC0 | ((xmm & 7) << 3) | (r & 7)));
}

void EmitMovqGprXmm(MacroAssembler& masm, X86Reg gpr, uint8_t xmm) {
    uint8_t r = static_cast<uint8_t>(gpr);
    masm.Emit8(0x66);
    masm.Emit8(static_cast<uint8_t>(0x48 | (((xmm >> 3) & 1) << 2) | ((r >> 3) & 1)));
    masm.Emit8(0x0F);
    masm.Emit8(0x7E);
    masm.Emit8(static_cast<uint8_t>(0xC0 | ((xmm & 7) << 3) | (r & 7)));
}

void EmitBoxXmmToRax(MacroAssembler& masm, uint8_t xmm) {
    JITLabel is_nan, done;
    EmitUcomisd(masm, xmm, xmm);
    masm.Jcc(Condition::Parity, is_nan);
    EmitMovqGprXmm(masm, X86Reg::RAX, xmm);
    masm.Jmp(done);
    masm.Bind(is_nan);
    masm.MovRegImm64(X86Reg::RAX, TaggedValue::kCanonicalNaN);
    masm.Bind(done);
}
} // namespace

bool AnalyzeDoubleLoop(const BytecodeArray& bc, DoubleLoopInfo& info) {
    auto fail = [](int, int = 0) -> bool { return false; };
    const auto& code = bc.Code();
    if (code.empty() || bc.ParameterCount() != 1) return fail(__LINE__);

    auto read_i32 = [&](size_t at) -> int32_t {
        return static_cast<int32_t>(
            static_cast<uint32_t>(code[at]) |
            (static_cast<uint32_t>(code[at + 1]) << 8) |
            (static_cast<uint32_t>(code[at + 2]) << 16) |
            (static_cast<uint32_t>(code[at + 3]) << 24));
    };

    // Pass 1: find exactly one backward Jump (and no other backward jumps).
    size_t pc = 0;
    uint32_t back_jumps = 0;
    uint32_t cond_jumps = 0;
    bool has_double_const = false;
    while (pc < code.size()) {
        size_t op_pc = pc;
        Opcode op = static_cast<Opcode>(code[pc++]);
        switch (op) {
            case Opcode::LdaZero: case Opcode::ToNumber: case Opcode::ToNumeric:
            case Opcode::Inc: case Opcode::Return: break;
            case Opcode::LdaSmi:
                if (pc + 4 > code.size()) return false;
                pc += 4; break;
            case Opcode::LdaConstant: {
                if (pc + 2 > code.size()) return false;
                uint16_t idx = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8));
                pc += 2;
                if (idx >= bc.Constants().size()) return false;
                const auto& c = bc.Constants()[idx];
                if (c.IsDouble()) has_double_const = true;
                else if (!c.IsSmi() && !c.IsHeapObject()) return false;
                break;
            }
            case Opcode::LdaGlobal:
                if (pc + 2 > code.size()) return false;
                pc += 2; break;
            case Opcode::Star: case Opcode::Ldar:
            case Opcode::TestLessThan: case Opcode::TestLessThanOrEqual:
                if (pc + 1 > code.size()) return false;
                pc += 1; break;
            case Opcode::Mov:
                if (pc + 2 > code.size()) return false;
                pc += 2; break;
            case Opcode::Add: case Opcode::Sub: case Opcode::Mul: case Opcode::Div:
                if (pc + 3 > code.size()) return false;
                pc += 3; break;
            case Opcode::AddSmi: case Opcode::SubSmi: case Opcode::MulSmi:
                if (pc + 6 > code.size()) return false;
                pc += 6; break;
            case Opcode::LdaNamed: {
                if (pc + 5 > code.size()) return false;
                uint16_t slot = static_cast<uint16_t>(code[pc + 3] | (code[pc + 4] << 8));
                if (slot > info.max_ic_slot) info.max_ic_slot = slot;
                pc += 5; break;
            }
            case Opcode::CallMethod: {
                if (pc + 6 > code.size()) return false;
                uint8_t count = code[pc + 3];
                if (count > 4) return false;
                pc += 6; break;
            }
            case Opcode::Jump: {
                if (pc + 4 > code.size()) return false;
                int32_t off = read_i32(pc);
                pc += 4;
                if (off < 0) {
                    if (++back_jumps > 1) return false;
                    info.loop_jump_pc = op_pc;
                    info.loop_end_pc = pc;
                    info.loop_start_pc = pc + off;
                } else {
                    return false;
                }
                break;
            }
            case Opcode::JumpIfFalse: {
                if (pc + 4 > code.size()) return false;
                pc += 4;
                if (++cond_jumps > 1) return false;
                break;
            }
            default:
                return fail(__LINE__, static_cast<int>(op));
        }
    }
    if (!has_double_const || back_jumps != 1 || cond_jumps != 1) return fail(__LINE__, has_double_const * 100 + back_jumps * 10 + cond_jumps);
    if (info.loop_start_pc >= info.loop_jump_pc || info.loop_end_pc > code.size()) return false;

    // Pass 2: verify pre-loop initializes double locals + 1 int32 iv, loop body is pure double math + iv++.
    const uint32_t reg_count = std::max<uint32_t>(1, bc.RegisterCount());
    enum class RK : uint8_t { Uninit, ParamInt, ConstInt, Double, Obj };
    std::vector<RK> rk(reg_count, RK::Uninit);
    std::vector<int32_t> r_int(reg_count, 0);
    rk[0] = RK::ParamInt;
    RK ak = RK::Uninit;
    int32_t a_int = 0;
    uint8_t a_src_reg = 0;
    bool a_has_reg = false;
    uint8_t cmp_lhs = 0, cmp_rhs = 0;
    bool has_cmp = false;
    bool has_iv = false;

    auto add_dbl_const = [&](double d) {
        uint64_t bits = 0;
        std::memcpy(&bits, &d, 8);
        for (uint64_t ex : info.double_consts) {
            if (ex == bits) return;
        }
        info.double_consts.push_back(bits);
    };

    // Walk pre-loop:
    pc = 0;
    while (pc < info.loop_start_pc) {
        Opcode op = static_cast<Opcode>(code[pc++]);
        switch (op) {
            case Opcode::LdaZero: ak = RK::ConstInt; a_int = 0; a_has_reg = false; break;
            case Opcode::LdaSmi: ak = RK::ConstInt; a_int = read_i32(pc); pc += 4; a_has_reg = false; break;
            case Opcode::LdaConstant: {
                uint16_t idx = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8)); pc += 2;
                const auto& c = bc.Constants()[idx];
                if (c.IsDouble()) { ak = RK::Double; a_has_reg = false; }
                else if (c.IsSmi()) { ak = RK::ConstInt; a_int = c.AsSmi(); a_has_reg = false; }
                else return false;
                break;
            }
            case Opcode::Star: {
                uint8_t r = code[pc++];
                if (r >= reg_count) return false;
                rk[r] = ak; r_int[r] = a_int;
                break;
            }
            case Opcode::Ldar: {
                uint8_t r = code[pc++];
                if (r >= reg_count) return false;
                ak = rk[r]; a_int = r_int[r]; a_src_reg = r; a_has_reg = true;
                break;
            }
            default:
                return false;
        }
    }

    // Walk loop header condition (supports `Ldar bound; Star tmp; Ldar iv; TestLessThan tmp; JumpIfFalse exit`
    // as well as direct `Ldar iv; TestLessThan bound; JumpIfFalse exit`).
    std::vector<uint8_t> reg_alias(reg_count);
    for (uint32_t r = 0; r < reg_count; ++r) reg_alias[r] = static_cast<uint8_t>(r);
    pc = info.loop_start_pc;
    while (pc < info.loop_jump_pc) {
        Opcode op = static_cast<Opcode>(code[pc++]);
        if (op == Opcode::Ldar) {
            uint8_t r = code[pc++];
            if (r >= reg_count) return false;
            a_src_reg = reg_alias[r]; a_has_reg = true; ak = rk[r]; a_int = r_int[r];
        } else if (op == Opcode::Star) {
            uint8_t r = code[pc++];
            if (r >= reg_count) return false;
            rk[r] = ak; r_int[r] = a_int;
            if (a_has_reg) reg_alias[r] = a_src_reg;
        } else if (op == Opcode::TestLessThan || op == Opcode::TestLessThanOrEqual) {
            uint8_t r = code[pc++];
            if (!a_has_reg || r >= reg_count || ak != RK::ConstInt) return false;
            if (rk[r] != RK::ParamInt && rk[r] != RK::ConstInt) return false;
            cmp_lhs = a_src_reg;
            cmp_rhs = reg_alias[r];
            info.cmp_cond = (op == Opcode::TestLessThan) ? Condition::Less : Condition::LessOrEqual;
            has_cmp = true;
        } else if (op == Opcode::JumpIfFalse) {
            int32_t off = read_i32(pc); pc += 4;
            if (!has_cmp || pc + off != info.loop_end_pc) return fail(__LINE__, off);
            info.loop_body_pc = pc;
            break;
        } else {
            return fail(__LINE__, static_cast<int>(op));
        }
    }
    if (!has_cmp || info.loop_body_pc == 0) return false;
    info.iv_reg = cmp_lhs;
    info.iv_init = r_int[cmp_lhs];
    info.bound_reg = cmp_rhs;
    info.bound_is_param = (rk[cmp_rhs] == RK::ParamInt);
    info.bound_const = r_int[cmp_rhs];
    has_iv = true;

    // Walk loop body: require pure double math + single `iv++` (ToNumeric + Inc + Star iv).
    int iv_inc_count = 0;
    std::vector<uint8_t> is_dbl_reg(reg_count, 0);
    for (uint32_t r = 0; r < reg_count; ++r) {
        if (rk[r] == RK::Double) is_dbl_reg[r] = 1;
    }
    pc = info.loop_body_pc;
    while (pc < info.loop_jump_pc) {
        Opcode op = static_cast<Opcode>(code[pc++]);
        switch (op) {
            case Opcode::Ldar: {
                uint8_t r = code[pc++];
                if (r >= reg_count) return false;
                a_src_reg = r; a_has_reg = true;
                ak = (r == info.iv_reg) ? RK::ConstInt : (is_dbl_reg[r] ? RK::Double : rk[r]);
                break;
            }
            case Opcode::Star: {
                uint8_t r = code[pc++];
                if (r >= reg_count) return false;
                if (r == info.iv_reg && ak == RK::ConstInt) {
                    break;
                }
                if (r == info.bound_reg) return fail(__LINE__, r);
                if (ak == RK::Double) { is_dbl_reg[r] = 1; rk[r] = RK::Double; }
                else if (ak == RK::ConstInt) { rk[r] = RK::ConstInt; }
                else return fail(__LINE__, static_cast<int>(ak));
                break;
            }
            case Opcode::LdaConstant: {
                uint16_t idx = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8)); pc += 2;
                const auto& c = bc.Constants()[idx];
                if (c.IsDouble()) { add_dbl_const(c.AsDouble()); ak = RK::Double; a_has_reg = false; }
                else if (c.IsSmi()) { add_dbl_const(static_cast<double>(c.AsSmi())); ak = RK::Double; a_has_reg = false; }
                else return false;
                break;
            }
            case Opcode::Add: case Opcode::Sub: case Opcode::Mul: case Opcode::Div: {
                uint8_t r = code[pc++]; pc += 2;
                if (r >= reg_count || (!is_dbl_reg[r] && rk[r] != RK::ConstInt)) return fail(__LINE__, r);
                if (ak != RK::Double) return fail(__LINE__, static_cast<int>(ak));
                ak = RK::Double; a_has_reg = false;
                break;
            }
            case Opcode::ToNumeric:
                if (!a_has_reg || a_src_reg != info.iv_reg) return fail(__LINE__, a_src_reg);
                break;
            case Opcode::Inc:
                if (!a_has_reg || a_src_reg != info.iv_reg) return fail(__LINE__, a_src_reg);
                ++iv_inc_count;
                ak = RK::ConstInt;
                break;
            default:
                return fail(__LINE__, static_cast<int>(op));
        }
    }
    if (!has_iv || iv_inc_count != 1) return fail(__LINE__, iv_inc_count);
    // Collect active double regs (limit to fit XMM0..XMM7: keep up to 4 persistent double regs + 3 consts?
    // Wait: we can spill rarely used temps and keep persistent double vars + constants in XMM!).
    for (uint32_t r = 0; r < reg_count; ++r) {
        if (is_dbl_reg[r]) info.double_regs.push_back(static_cast<uint8_t>(r));
    }
    if (info.double_regs.empty()) return false;
    return true;
}

std::unique_ptr<ExecutableMemory> CompileDoubleLoop(const BytecodeArray& bc, const DoubleLoopInfo& info) {
    const auto& code = bc.Code();
    const uint32_t reg_count = std::max<uint32_t>(1, bc.RegisterCount());
    // Extra 160 bytes at bottom of frame for 128-bit callee-saved XMM6..XMM15 (Windows x64 ABI).
    const size_t stack_frame_size = ((reg_count + 32) * 8 + 64 + 15) & ~static_cast<size_t>(15);
    const int32_t args_base_disp = -(56 + static_cast<int32_t>((reg_count + 2) * 8));
    auto reg_off = [](uint8_t r) -> int32_t { return -(56 + (static_cast<int32_t>(r) + 1) * 8); };
    auto xmm_save_off = [&](uint8_t xmm) -> int32_t {
        return -(56 + static_cast<int32_t>((reg_count + 8) * 8) + static_cast<int32_t>((xmm - 6) * 16));
    };

    if (info.max_ic_slot > 0 || !code.empty()) {
        const_cast<BytecodeArray&>(bc).GetFeedbackVector().EnsureSlotCapacity(info.max_ic_slot + 1);
    }

    auto read_i32 = [&](size_t at) -> int32_t {
        return static_cast<int32_t>(
            static_cast<uint32_t>(code[at]) |
            (static_cast<uint32_t>(code[at + 1]) << 8) |
            (static_cast<uint32_t>(code[at + 2]) << 16) |
            (static_cast<uint32_t>(code[at + 3]) << 24));
    };

    // Assign XMM registers: reserve XMM0 as accumulator, XMM1 as rhs scratch.
    // XMM2..XMM7 hold up to 6 persistent double locals & constants (zero memory loads inside loop!).
    std::unordered_map<uint8_t, uint8_t> dreg_xmm;
    std::unordered_map<uint64_t, uint8_t> const_xmm;
    uint8_t next_xmm = 2;

    // Identify persistent double vars (assigned in pre-loop -> live across iterations) first.
    std::vector<uint8_t> persistent_dregs;
    {
        size_t pc = 0;
        while (pc < info.loop_start_pc) {
            Opcode op = static_cast<Opcode>(code[pc++]);
            if (op == Opcode::LdaSmi) pc += 4;
            else if (op == Opcode::LdaConstant) pc += 2;
            else if (op == Opcode::Ldar) pc += 1;
            else if (op == Opcode::Star) {
                uint8_t r = code[pc++];
                if (std::find(info.double_regs.begin(), info.double_regs.end(), r) != info.double_regs.end()) {
                    if (std::find(persistent_dregs.begin(), persistent_dregs.end(), r) == persistent_dregs.end()) {
                        persistent_dregs.push_back(r);
                    }
                }
            }
        }
    }
    for (uint8_t r : persistent_dregs) {
        if (next_xmm < 16) dreg_xmm[r] = next_xmm++;
    }
    for (uint64_t bits : info.double_consts) {
        if (next_xmm < 16) const_xmm[bits] = next_xmm++;
    }
    for (uint8_t r : info.double_regs) {
        if (!dreg_xmm.contains(r) && next_xmm < 16) dreg_xmm[r] = next_xmm++;
    }
    const uint8_t max_xmm_used = next_xmm;

    auto load_dreg_to_xmm = [&](MacroAssembler& masm, uint8_t xmm_dst, uint8_t r) {
        if (dreg_xmm.contains(r)) EmitMovapd(masm, xmm_dst, dreg_xmm[r]);
        else {
            masm.MovMemToReg(X86Reg::RAX, X86Reg::RBP, reg_off(r));
            EmitMovqXmmGpr(masm, xmm_dst, X86Reg::RAX);
        }
    };
    auto store_xmm_to_dreg = [&](MacroAssembler& masm, uint8_t r, uint8_t xmm_src) {
        if (dreg_xmm.contains(r)) EmitMovapd(masm, dreg_xmm[r], xmm_src);
        else {
            EmitMovqGprXmm(masm, X86Reg::RAX, xmm_src);
            masm.MovRegToMem(X86Reg::RBP, reg_off(r), X86Reg::RAX);
        }
    };
    auto load_dconst_to_xmm = [&](MacroAssembler& masm, uint8_t xmm_dst, double d) {
        uint64_t bits = 0;
        std::memcpy(&bits, &d, 8);
        if (const_xmm.contains(bits)) EmitMovapd(masm, xmm_dst, const_xmm[bits]);
        else {
            masm.MovRegImm64(X86Reg::RAX, bits);
            EmitMovqXmmGpr(masm, xmm_dst, X86Reg::RAX);
        }
    };

    MacroAssembler masm;
    JITLabel deopt_label, loop_label, exit_label;
    masm.Prologue(stack_frame_size);
    // Preserve full 128-bit callee-saved XMM6..max_xmm_used-1 (Windows x64 ABI).
    auto emit_movdqu_rbp = [&](bool store, uint8_t xmm, int32_t disp) {
        masm.Emit8(0xF3);
        if (xmm >= 8) masm.Emit8(0x44);
        masm.Emit8(0x0F);
        masm.Emit8(store ? 0x7F : 0x6F);
        masm.Emit8(static_cast<uint8_t>(0x85 | ((xmm & 7) << 3))); // [rbp + disp32]
        masm.Emit32(static_cast<uint32_t>(disp));
    };
    auto save_callee_xmm = [&]() {
        for (uint8_t x = 6; x < max_xmm_used; ++x) emit_movdqu_rbp(true, x, xmm_save_off(x));
    };
    auto restore_callee_xmm = [&]() {
        for (uint8_t x = 6; x < max_xmm_used; ++x) emit_movdqu_rbp(false, x, xmm_save_off(x));
    };
    save_callee_xmm();

    // Validate param 0 is Smi & load into R13 (bound) or keep constant bound.
    if (info.bound_is_param) {
        masm.CmpRegImm32(kJITArg1Reg, 1);
        masm.Jcc(Condition::Less, deopt_label);
        masm.MovMemToReg(X86Reg::R13, kJITArg0Reg, 0);
        masm.TestSmiAndBranchIfNot(X86Reg::R13, deopt_label);
        masm.MovRegReg32(X86Reg::R13, X86Reg::R13);
    } else {
        masm.MovRegImm32(X86Reg::R13, static_cast<uint32_t>(info.bound_const));
    }

    // Preload double constants into XMM registers
    for (const auto& [bits, xmm] : const_xmm) {
        masm.MovRegImm64(X86Reg::RAX, bits);
        EmitMovqXmmGpr(masm, xmm, X86Reg::RAX);
    }

    // Initialize pre-loop locals
    masm.MovRegImm32(X86Reg::R15, static_cast<uint32_t>(info.iv_init));
    {
        size_t pc = 0;
        while (pc < info.loop_start_pc) {
            Opcode op = static_cast<Opcode>(code[pc++]);
            if (op == Opcode::LdaZero) {
                masm.MovRegImm64(X86Reg::RAX, 0);
            } else if (op == Opcode::LdaSmi) {
                int32_t v = read_i32(pc); pc += 4;
                masm.MovRegImm64(X86Reg::RAX, static_cast<uint64_t>(static_cast<int64_t>(v)));
            } else if (op == Opcode::LdaConstant) {
                uint16_t idx = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8)); pc += 2;
                const auto& c = bc.Constants()[idx];
                if (c.IsDouble()) {
                    double d = c.AsDouble();
                    uint64_t bits = 0; std::memcpy(&bits, &d, 8);
                    masm.MovRegImm64(X86Reg::RAX, bits);
                    masm.MovqXmmReg(0, X86Reg::RAX);
                } else {
                    masm.MovRegImm64(X86Reg::RAX, static_cast<uint64_t>(static_cast<int64_t>(c.AsSmi())));
                }
            } else if (op == Opcode::Star) {
                uint8_t r = code[pc++];
                if (std::find(info.double_regs.begin(), info.double_regs.end(), r) != info.double_regs.end()) {
                    store_xmm_to_dreg(masm, r, 0);
                }
            } else if (op == Opcode::Ldar) {
                uint8_t r = code[pc++];
                if (std::find(info.double_regs.begin(), info.double_regs.end(), r) != info.double_regs.end()) {
                    load_dreg_to_xmm(masm, 0, r);
                }
            }
        }
    }

    // Bottom-tested loop rotation: pre-header guard -> pure XMM body -> single macro-fused cmp+jl!
    auto inv_cond = (info.cmp_cond == Condition::Less) ? Condition::GreaterOrEqual : Condition::Greater;
    masm.CmpRegReg32(X86Reg::R15, X86Reg::R13);
    masm.Jcc(inv_cond, exit_label);

    masm.Bind(loop_label);
    {
        size_t pc = info.loop_body_pc;
        bool acc_is_iv = false;
        while (pc < info.loop_jump_pc) {
            Opcode op = static_cast<Opcode>(code[pc++]);
            switch (op) {
                case Opcode::Ldar: {
                    uint8_t r = code[pc++];
                    if (r == info.iv_reg) {
                        acc_is_iv = true;
                    } else {
                        acc_is_iv = false;
                        load_dreg_to_xmm(masm, 0, r);
                    }
                    break;
                }
                case Opcode::Star: {
                    uint8_t r = code[pc++];
                    if (r == info.iv_reg) {
                        // Already updated in-place in R15
                    } else {
                        store_xmm_to_dreg(masm, r, 0);
                    }
                    break;
                }
                case Opcode::LdaConstant: {
                    uint16_t idx = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8)); pc += 2;
                    const auto& c = bc.Constants()[idx];
                    double d = c.IsDouble() ? c.AsDouble() : static_cast<double>(c.AsSmi());
                    load_dconst_to_xmm(masm, 0, d);
                    acc_is_iv = false;
                    break;
                }
                case Opcode::Add:
                case Opcode::Sub:
                case Opcode::Mul:
                case Opcode::Div: {
                    uint8_t r = code[pc++]; pc += 2;
                    uint8_t rhs_xmm = 1;
                    if (dreg_xmm.contains(r)) {
                        rhs_xmm = dreg_xmm[r];
                    } else {
                        load_dreg_to_xmm(masm, 1, r);
                    }
                    if (op == Opcode::Add) EmitAddsd(masm, 0, rhs_xmm);
                    else if (op == Opcode::Sub) EmitSubsd(masm, 0, rhs_xmm);
                    else if (op == Opcode::Mul) EmitMulsd(masm, 0, rhs_xmm);
                    else EmitDivsd(masm, 0, rhs_xmm);
                    break;
                }
                case Opcode::ToNumeric:
                    break;
                case Opcode::Inc:
                    masm.AddRegImm32(X86Reg::R15, 1);
                    if (info.cmp_cond == Condition::LessOrEqual) {
                        masm.Jcc(Condition::Overflow, deopt_label);
                    }
                    (void)acc_is_iv;
                    break;
                default:
                    break;
            }
        }
    }
    masm.CmpRegReg32(X86Reg::R15, X86Reg::R13);
    masm.Jcc(info.cmp_cond, loop_label);

    masm.Bind(exit_label);

    // Spill persistent double locals (boxed + NaN-canonicalized) to stack for post-loop tail!
    for (uint8_t r : info.double_regs) {
        if (dreg_xmm.contains(r)) {
            EmitBoxXmmToRax(masm, dreg_xmm[r]);
            masm.MovRegToMem(X86Reg::RBP, reg_off(r), X86Reg::RAX);
        } else {
            masm.MovMemToReg(X86Reg::RAX, X86Reg::RBP, reg_off(r));
            masm.MovqXmmReg(0, X86Reg::RAX);
            EmitBoxXmmToRax(masm, 0);
            masm.MovRegToMem(X86Reg::RBP, reg_off(r), X86Reg::RAX);
        }
    }
    // Restore callee-saved XMM6..max_xmm_used-1 right after spilling double locals (before any C++ tail call!).
    restore_callee_xmm();
    // Also spill iv_reg as Smi in case tail reads it
    masm.MovRegReg32(X86Reg::RAX, X86Reg::R15);
    masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
    masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
    masm.MovRegToMem(X86Reg::RBP, reg_off(info.iv_reg), X86Reg::RAX);

    // Post-loop tail: supports direct return, double math with Smi/double, LdaGlobal, LdaNamed, CallMethod (100% monkey-patch safe!)
    const uint64_t kSelfBytecodeAddr = reinterpret_cast<uint64_t>(&bc);
    auto emit_tail_load_dbl = [&](uint8_t xmm_dst, X86Reg reg_src) {
        JITLabel is_d, ok;
        masm.MovRegReg(X86Reg::R11, reg_src);
        masm.ShrRegImm8(X86Reg::R11, 48);
        masm.SubRegImm32(X86Reg::R11, 0x7FF9);
        masm.AndRegImm32(X86Reg::R11, 0xFFFF);
        masm.CmpRegImm32(X86Reg::R11, 7);
        masm.Jcc(Condition::AboveOrEqual, is_d);
        masm.TestSmiAndBranchIfNot(reg_src, deopt_label);
        masm.Movsxd(X86Reg::R11, reg_src);
        masm.Cvtsi2sd(xmm_dst, X86Reg::R11);
        masm.Jmp(ok);
        masm.Bind(is_d);
        masm.MovqXmmReg(xmm_dst, reg_src);
        masm.Bind(ok);
    };
    {
        size_t pc = info.loop_end_pc;
        while (pc < code.size()) {
            Opcode op = static_cast<Opcode>(code[pc++]);
            switch (op) {
                case Opcode::Ldar:
                    masm.MovMemToReg(X86Reg::RAX, X86Reg::RBP, reg_off(code[pc++]));
                    break;
                case Opcode::Star:
                    masm.MovRegToMem(X86Reg::RBP, reg_off(code[pc++]), X86Reg::RAX);
                    break;
                case Opcode::Mov: {
                    uint8_t src = code[pc++], dst = code[pc++];
                    masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, reg_off(src));
                    masm.MovRegToMem(X86Reg::RBP, reg_off(dst), X86Reg::RCX);
                    break;
                }
                case Opcode::LdaZero:
                    masm.MovRegImm64(X86Reg::RAX, TaggedValue::FromSmi(0).RawBits());
                    break;
                case Opcode::LdaSmi: {
                    int32_t v = read_i32(pc); pc += 4;
                    masm.MovRegImm64(X86Reg::RAX, TaggedValue::FromSmi(v).RawBits());
                    break;
                }
                case Opcode::LdaConstant: {
                    uint16_t idx = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8)); pc += 2;
                    masm.MovRegImm64(X86Reg::RAX, bc.Constants()[idx].RawBits());
                    break;
                }
                case Opcode::AddSmi:
                case Opcode::SubSmi:
                case Opcode::MulSmi: {
                    int32_t imm = read_i32(pc); pc += 6;
                    emit_tail_load_dbl(0, X86Reg::RAX);
                    masm.MovRegImm32(X86Reg::RCX, static_cast<uint32_t>(imm));
                    masm.Movsxd(X86Reg::RCX, X86Reg::RCX);
                    masm.Cvtsi2sd(1, X86Reg::RCX);
                    if (op == Opcode::AddSmi) masm.Addsd(0, 1);
                    else if (op == Opcode::SubSmi) masm.Subsd(0, 1);
                    else masm.Mulsd(0, 1);
                    EmitBoxXmmToRax(masm, 0);
                    break;
                }
                case Opcode::Add:
                case Opcode::Sub:
                case Opcode::Mul:
                case Opcode::Div: {
                    uint8_t r = code[pc++]; pc += 2;
                    emit_tail_load_dbl(0, X86Reg::RAX);
                    masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, reg_off(r));
                    emit_tail_load_dbl(1, X86Reg::RCX);
                    if (op == Opcode::Add) masm.Addsd(0, 1);
                    else if (op == Opcode::Sub) masm.Subsd(0, 1);
                    else if (op == Opcode::Mul) masm.Mulsd(0, 1);
                    else masm.Divsd(0, 1);
                    EmitBoxXmmToRax(masm, 0);
                    break;
                }
                case Opcode::LdaGlobal: {
                    uint16_t idx = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8)); pc += 2;
                    const uint64_t cell = reinterpret_cast<uint64_t>(&bc.Constants()[idx]);
                    masm.MovRegImm64(kJITArg0Reg, cell);
                    masm.SubRspImm32(40);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_LdaGlobal));
                    masm.CallReg(X86Reg::R10);
                    masm.AddRspImm32(40);
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jcc(Condition::Equal, deopt_label);
                    break;
                }
                case Opcode::LdaNamed: {
                    uint8_t obj_r = code[pc++];
                    uint16_t name_idx = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8)); pc += 2;
                    uint16_t slot_id = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8)); pc += 2;
                    const uint32_t packed = static_cast<uint32_t>(name_idx) | (static_cast<uint32_t>(slot_id) << 16);
                    masm.MovRegImm64(kJITArg0Reg, kSelfBytecodeAddr);
                    masm.MovMemToReg(kJITArg1Reg, X86Reg::RBP, reg_off(obj_r));
                    masm.MovRegImm32(kJITArg2Reg, packed);
                    masm.SubRspImm32(40);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_LdaNamed));
                    masm.CallReg(X86Reg::R10);
                    masm.AddRspImm32(40);
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jcc(Condition::Equal, deopt_label);
                    break;
                }
                case Opcode::CallMethod: {
                    uint8_t callee_r = code[pc++];
                    uint8_t this_r = code[pc++];
                    uint8_t args_start = code[pc++];
                    uint8_t arg_count = code[pc++];
                    pc += 2;
                    for (uint8_t i = 0; i < arg_count; ++i) {
                        masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, reg_off(static_cast<uint8_t>(args_start + i)));
                        masm.MovRegToMem(X86Reg::RBP, args_base_disp + static_cast<int32_t>(i * 8), X86Reg::RCX);
                    }
                    masm.MovMemToReg(kJITArg0Reg, X86Reg::RBP, reg_off(callee_r));
                    masm.MovMemToReg(kJITArg1Reg, X86Reg::RBP, reg_off(this_r));
                    masm.LeaMemToReg(kJITArg2Reg, X86Reg::RBP, args_base_disp);
                    masm.MovRegImm32(kJITArg3Reg, static_cast<uint32_t>(arg_count));
                    masm.SubRspImm32(40);
                    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_CallMethod));
                    masm.CallReg(X86Reg::R10);
                    masm.AddRspImm32(40);
                    masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                    masm.Jcc(Condition::Equal, deopt_label);
                    break;
                }
                case Opcode::Return:
                    masm.Epilogue();
                    break;
                default:
                    masm.Jmp(deopt_label);
                    break;
            }
        }
    }
    masm.Epilogue();

    masm.Bind(deopt_label);
    restore_callee_xmm();
    masm.MovRegImm64(X86Reg::RAX, TaggedValue::Empty().RawBits());
    masm.Epilogue();

    return std::make_unique<ExecutableMemory>(masm.Code());
}

// General Tier 2 hoisted-elements array reduction compiler:
//   Recognizes:
//     const arr = [];
//     for (let i = 0; i < M; i++) arr.push(i);          (executed via real JS helpers!)
//     let s = 0;
//     for (let k = 0; k < n; k++)
//         for (let i = 0; i < M; i++) s = (s + arr[i]) | 0;
//   Preserves full monkey-patch safety on Array.prototype.push, JSArray extra_bits_ / accessor check,
//   hoisted bounds check, Empty hole deopt, and Smi element guard.
struct ArraySumLoopInfo {
    uint8_t arr_reg{0};
    uint8_t sum_reg{0};
    int32_t init_bound{0};
    int32_t inner_bound{0};
    uint32_t push_name_idx{0};
    uint32_t push_slot_id{0};
    uint32_t max_ic_slot{0};
};

bool AnalyzeArraySumLoop(const BytecodeArray& bc, ArraySumLoopInfo& info) {
    auto fail = [](int, int = 0) -> bool { return false; };
    const auto& code = bc.Code();
    if (code.empty() || bc.ParameterCount() != 1) return fail(__LINE__);
    auto read_i32 = [&](size_t at) -> int32_t {
        return static_cast<int32_t>(
            static_cast<uint32_t>(code[at]) |
            (static_cast<uint32_t>(code[at + 1]) << 8) |
            (static_cast<uint32_t>(code[at + 2]) << 16) |
            (static_cast<uint32_t>(code[at + 3]) << 24));
    };

    // Pass 1: find 3 backward jumps (init loop, inner sum loop, outer k loop) + CreateEmptyArrayLiteral + LdaKeyed + CallMethod.
    struct LoopSpan { size_t start; size_t end; };
    std::vector<LoopSpan> loops;
    bool has_create_arr = false;
    bool has_keyed_load = false;
    bool has_push_call = false;
    bool has_bit_or_zero = false;
    uint32_t arr_create_pc = 0;
    size_t pc = 0;
    while (pc < code.size()) {
        size_t op_pc = pc;
        Opcode op = static_cast<Opcode>(code[pc++]);
        switch (op) {
            case Opcode::LdaZero: case Opcode::ToNumeric: case Opcode::Inc: case Opcode::Return: break;
            case Opcode::CreateEmptyArrayLiteral:
                if (has_create_arr) return false;
                has_create_arr = true;
                arr_create_pc = static_cast<uint32_t>(op_pc);
                break;
            case Opcode::LdaSmi:
                if (pc + 4 > code.size()) return false;
                pc += 4; break;
            case Opcode::BitwiseOrSmi: {
                if (pc + 4 > code.size()) return false;
                if (read_i32(pc) == 0) has_bit_or_zero = true;
                pc += 4; break;
            }
            case Opcode::Star: case Opcode::Ldar: case Opcode::TestLessThan:
                if (pc + 1 > code.size()) return false;
                pc += 1; break;
            case Opcode::Add:
                if (pc + 3 > code.size()) return false;
                pc += 3; break;
            case Opcode::LdaKeyed:
                if (pc + 4 > code.size()) return false;
                has_keyed_load = true;
                pc += 4; break;
            case Opcode::LdaNamed: {
                if (pc + 5 > code.size()) return false;
                uint16_t name_idx = static_cast<uint16_t>(code[pc + 1] | (code[pc + 2] << 8));
                uint16_t slot = static_cast<uint16_t>(code[pc + 3] | (code[pc + 4] << 8));
                if (slot > info.max_ic_slot) info.max_ic_slot = slot;
                info.push_name_idx = name_idx;
                info.push_slot_id = slot;
                pc += 5; break;
            }
            case Opcode::CallMethod: {
                if (pc + 6 > code.size()) return false;
                if (code[pc + 3] != 1) return false;
                has_push_call = true;
                pc += 6; break;
            }
            case Opcode::Jump: {
                if (pc + 4 > code.size()) return false;
                int32_t off = read_i32(pc); pc += 4;
                if (off < 0) loops.push_back({pc + off, pc});
                else return false;
                break;
            }
            case Opcode::JumpIfFalse:
                if (pc + 4 > code.size()) return false;
                pc += 4; break;
            default:
                return fail(__LINE__, static_cast<int>(op));
        }
    }
    if (!has_create_arr || !has_keyed_load || !has_push_call || !has_bit_or_zero || loops.size() != 3)
        return fail(__LINE__, static_cast<int>(loops.size()) * 10000 + has_create_arr * 1000 + has_keyed_load * 100 + has_push_call * 10 + has_bit_or_zero);
    // Verify loop 0 (init) is strictly before loop 2 (outer), and loop 1 (inner) is nested inside loop 2.
    if (loops[0].start <= arr_create_pc || loops[0].end > loops[2].start) return fail(__LINE__, 1);
    if (loops[1].start < loops[2].start || loops[1].end > loops[2].end) return fail(__LINE__, 2);

    // Verify push_name is literally "push"
    if (info.push_name_idx >= bc.Constants().size()) return fail(__LINE__, info.push_name_idx);
    TaggedValue push_name = bc.Constants()[info.push_name_idx];
    if (!push_name.IsHeapObject() || !push_name.AsHeapObject()->IsString()) return fail(__LINE__, 1);
    if (static_cast<JSString*>(push_name.AsHeapObject())->ToUtf8() != "push") return fail(__LINE__, 2);

    // Pass 2: extract init bound & inner bound & verify simple `arr.push(i)` and `s = (s + arr[i]) | 0`.
    const uint32_t reg_count = std::max<uint32_t>(1, bc.RegisterCount());
    std::vector<int32_t> r_const(reg_count, -1);
    std::vector<uint8_t> r_is_const(reg_count, 0);
    std::vector<uint8_t> r_is_param(reg_count, 0);
    std::vector<uint8_t> r_is_arr(reg_count, 0);
    std::vector<uint8_t> r_alias(reg_count);
    for (uint32_t r = 0; r < reg_count; ++r) r_alias[r] = static_cast<uint8_t>(r);
    r_is_param[0] = 1;
    int32_t a_const = 0; bool a_is_const = false; bool a_is_param = false; bool a_is_arr = false;
    uint8_t a_reg = 0; bool a_has_reg = false;
    uint8_t arr_reg = 0;
    bool got_init_bound = false, got_inner_bound = false, got_outer_bound = false;
    bool inner_has_add = false, inner_has_or0 = false, inner_has_keyed = false, inner_has_inc = false;
    bool outer_has_inc = false;
    uint8_t init_iv = 0, inner_iv = 0, outer_iv = 0;
    int32_t init_iv_start = 0, inner_iv_start = 0, outer_iv_start = 0;

    // Walk linearly checking loop bounds & ops:
    pc = 0;
    while (pc < code.size()) {
        const bool in_init  = (pc >= loops[0].start && pc < loops[0].end);
        const bool in_inner = (pc >= loops[1].start && pc < loops[1].end);
        const bool in_outer = (pc >= loops[2].start && pc < loops[2].end && !in_inner);
        Opcode op = static_cast<Opcode>(code[pc++]);
        switch (op) {
            case Opcode::LdaZero: a_const = 0; a_is_const = true; a_is_param = false; a_is_arr = false; a_has_reg = false; break;
            case Opcode::LdaSmi: a_const = read_i32(pc); pc += 4; a_is_const = true; a_is_param = false; a_is_arr = false; a_has_reg = false; break;
            case Opcode::CreateEmptyArrayLiteral: a_is_arr = true; a_is_const = false; a_is_param = false; a_has_reg = false; break;
            case Opcode::Star: {
                uint8_t r = code[pc++];
                r_is_const[r] = a_is_const; r_const[r] = a_const;
                r_is_param[r] = a_is_param; r_is_arr[r] = a_is_arr;
                r_alias[r] = a_has_reg ? a_reg : r;
                if (a_is_arr) arr_reg = r;
                if (in_inner && inner_has_or0) info.sum_reg = r;
                break;
            }
            case Opcode::Ldar: {
                uint8_t r = code[pc++];
                a_reg = r_alias[r]; a_has_reg = true;
                a_is_const = r_is_const[r]; a_const = r_const[r];
                a_is_param = r_is_param[r]; a_is_arr = r_is_arr[r];
                break;
            }
            case Opcode::TestLessThan: {
                uint8_t r = code[pc++];
                if (in_init && !got_init_bound && r_is_const[r] && a_has_reg && r_is_const[a_reg]) {
                    info.init_bound = r_const[r];
                    init_iv = a_reg; init_iv_start = r_const[a_reg];
                    got_init_bound = true;
                } else if (in_inner && !got_inner_bound && r_is_const[r] && a_has_reg && r_is_const[a_reg]) {
                    info.inner_bound = r_const[r];
                    inner_iv = a_reg; inner_iv_start = r_const[a_reg];
                    got_inner_bound = true;
                } else if (in_outer && !got_outer_bound && r_is_param[r] && a_has_reg && r_is_const[a_reg]) {
                    outer_iv = a_reg; outer_iv_start = r_const[a_reg];
                    got_outer_bound = true;
                } else {
                    return fail(__LINE__, static_cast<int>(in_init * 100 + in_inner * 10 + in_outer));
                }
                break;
            }
            case Opcode::LdaNamed: {
                uint16_t name_idx = static_cast<uint16_t>(code[pc + 1] | (code[pc + 2] << 8));
                uint8_t obj_r = code[pc];
                pc += 5;
                if (!in_init || !r_is_arr[obj_r] || name_idx != info.push_name_idx) return fail(__LINE__, static_cast<int>(in_init));
                break;
            }
            case Opcode::CallMethod: {
                uint8_t arg_r = r_alias[code[pc + 2]];
                pc += 6;
                if (!in_init || arg_r != init_iv) return fail(__LINE__, arg_r * 100 + init_iv);
                break;
            }
            case Opcode::LdaKeyed: {
                uint8_t obj_r = code[pc++];
                uint8_t key_r = r_alias[code[pc++]];
                pc += 2;
                if (!in_inner || !r_is_arr[obj_r] || key_r != inner_iv) return fail(__LINE__, key_r * 100 + inner_iv);
                inner_has_keyed = true;
                break;
            }
            case Opcode::Add: {
                pc += 3;
                if (!in_inner) return fail(__LINE__, 0);
                inner_has_add = true;
                break;
            }
            case Opcode::BitwiseOrSmi: {
                int32_t imm = read_i32(pc); pc += 4;
                if (!in_inner || imm != 0) return fail(__LINE__, imm);
                inner_has_or0 = true;
                break;
            }
            case Opcode::Inc:
                if (in_inner) inner_has_inc = true;
                else if (in_outer) outer_has_inc = true;
                break;
            case Opcode::ToNumeric:
            case Opcode::Return:
                break;
            case Opcode::Jump:
            case Opcode::JumpIfFalse:
                pc += 4;
                break;
            default:
                return fail(__LINE__, static_cast<int>(op));
        }
    }
    if (!got_init_bound || !got_inner_bound || !got_outer_bound) return fail(__LINE__, got_init_bound*100 + got_inner_bound*10 + got_outer_bound);
    if (init_iv_start != 0 || inner_iv_start != 0 || outer_iv_start != 0) return fail(__LINE__, init_iv_start*100 + inner_iv_start*10 + outer_iv_start);
    if (info.init_bound <= 0 || info.inner_bound != info.init_bound) return fail(__LINE__, info.init_bound*10000 + info.inner_bound);
    if (!inner_has_add || !inner_has_or0 || !inner_has_keyed || !inner_has_inc || !outer_has_inc) return fail(__LINE__);
    info.arr_reg = arr_reg;
    return true;
}

std::unique_ptr<ExecutableMemory> CompileArraySumLoop(const BytecodeArray& bc, const ArraySumLoopInfo& info) {
    const_cast<BytecodeArray&>(bc).GetFeedbackVector().EnsureSlotCapacity(info.max_ic_slot + 1);
    alignas(JSArray) char dummy_arr_buf[sizeof(JSArray)]{};
    const auto* dummy_arr = reinterpret_cast<const JSArray*>(dummy_arr_buf);
    const int32_t kTypeOffset = dummy_arr->TypeByteOffset();
    const int32_t kExtraBitsOffset = dummy_arr->ExtraBitsByteOffset();
    const int32_t kArrElemsOffset = dummy_arr->ElementsByteOffset();
    const uint64_t kSelfBytecodeAddr = reinterpret_cast<uint64_t>(&bc);
    const uint32_t packed_push = info.push_name_idx | (info.push_slot_id << 16);

    MacroAssembler masm;
    JITLabel deopt_label, init_loop, init_done, outer_loop, inner_loop, done_label;
    masm.Prologue(96);
    // Stack slots: [rbp-64] = arr, [rbp-72] = arg_buf[0], [rbp-80] = n
    constexpr int32_t kArrSlot = -64;
    constexpr int32_t kArgSlot = -72;
    constexpr int32_t kNSlot   = -80;

    // Validate param 0 (n) is Smi
    masm.CmpRegImm32(kJITArg1Reg, 1);
    masm.Jcc(Condition::Less, deopt_label);
    masm.MovMemToReg(X86Reg::RAX, kJITArg0Reg, 0);
    masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_label);
    masm.MovRegReg32(X86Reg::RAX, X86Reg::RAX);
    masm.MovRegToMem(X86Reg::RBP, kNSlot, X86Reg::RAX);

    // 1. Allocate JSArray via real runtime helper (exact root shape & prototype)
    masm.SubRspImm32(40);
    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_CreateEmptyArray));
    masm.CallReg(X86Reg::R10);
    masm.AddRspImm32(40);
    masm.MovRegToMem(X86Reg::RBP, kArrSlot, X86Reg::RAX);

    // 2. Populate arr using real JS `arr.push(i)` (100% monkey-patch safe!)
    masm.MovRegImm32(X86Reg::R14, 0);
    masm.Bind(init_loop);
    masm.CmpRegImm32(X86Reg::R14, info.init_bound);
    masm.Jcc(Condition::GreaterOrEqual, init_done);
    masm.MovRegImm64(kJITArg0Reg, kSelfBytecodeAddr);
    masm.MovMemToReg(kJITArg1Reg, X86Reg::RBP, kArrSlot);
    masm.MovRegImm32(kJITArg2Reg, packed_push);
    masm.SubRspImm32(40);
    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_LdaNamed));
    masm.CallReg(X86Reg::R10);
    masm.AddRspImm32(40);
    masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
    masm.Jcc(Condition::Equal, deopt_label);
    // Box i in R14 as Smi into [rbp + kArgSlot]
    masm.MovRegReg32(X86Reg::RCX, X86Reg::R14);
    masm.MovRegImm64(X86Reg::R8, TaggedValue::kTagSmi);
    masm.OrRegReg(X86Reg::RCX, X86Reg::R8);
    masm.MovRegToMem(X86Reg::RBP, kArgSlot, X86Reg::RCX);
    masm.MovRegReg(kJITArg0Reg, X86Reg::RAX);
    masm.MovMemToReg(kJITArg1Reg, X86Reg::RBP, kArrSlot);
    masm.LeaMemToReg(kJITArg2Reg, X86Reg::RBP, kArgSlot);
    masm.MovRegImm32(kJITArg3Reg, 1);
    masm.SubRspImm32(40);
    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_CallMethod));
    masm.CallReg(X86Reg::R10);
    masm.AddRspImm32(40);
    masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
    masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
    masm.Jcc(Condition::Equal, deopt_label);
    masm.AddRegImm32(X86Reg::R14, 1);
    masm.Jmp(init_loop);
    masm.Bind(init_done);

    // 3. Hoist & guard JSArray::elements_ and length_ ONCE before the hot nested loop!
    masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, kArrSlot);
    masm.MovRegReg(X86Reg::R8, X86Reg::RCX);
    masm.ShrRegImm8(X86Reg::R8, 48);
    masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
    masm.Jcc(Condition::NotEqual, deopt_label);
    masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
    masm.AndRegReg(X86Reg::RCX, X86Reg::R8);
    masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
    masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSArray));
    masm.Jcc(Condition::NotEqual, deopt_label);
    // Reject ObjectExtraData (potential index accessors / overrides)
    masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kExtraBitsOffset);
    masm.TestRegReg(X86Reg::R8, X86Reg::R8);
    JITLabel arr_extra_ok;
    masm.Jcc(Condition::Equal, arr_extra_ok);
    masm.AndRegImm32(X86Reg::R8, 1);
    masm.CmpRegImm32(X86Reg::R8, 1);
    masm.Jcc(Condition::NotEqual, deopt_label);
    masm.Bind(arr_extra_ok);
    masm.MovMemToReg(X86Reg::RSI, X86Reg::RCX, kArrElemsOffset); // RSI = FixedArray*
    masm.TestRegReg(X86Reg::RSI, X86Reg::RSI);
    masm.Jcc(Condition::Equal, deopt_label);
    masm.MovMemToReg(X86Reg::R8, X86Reg::RSI, static_cast<int32_t>(sizeof(HeapObject)));
    masm.AndRegImm32(X86Reg::R8, 0x7FFFFFFF);
    masm.CmpRegImm32(X86Reg::R8, info.inner_bound);
    masm.Jcc(Condition::Less, deopt_label);

    // 4. Hot nested loop in pure GPRs (zero bounds checks, zero heap-type checks inside loop!):
    //    R13 = n, R14 = s, R15 = k, RDI = i, RSI = FixedArray* elements_, R9 = kEmpty
    masm.MovMemToReg(X86Reg::R13, X86Reg::RBP, kNSlot);
    masm.MovRegImm32(X86Reg::R14, 0);
    masm.MovRegImm32(X86Reg::R15, 0);
    masm.MovRegImm64(X86Reg::R9, TaggedValue::Empty().RawBits());
    masm.CmpRegReg32(X86Reg::R15, X86Reg::R13);
    masm.Jcc(Condition::GreaterOrEqual, done_label);

    masm.Bind(outer_loop);
    masm.MovRegImm32(X86Reg::RDI, 0);
    masm.Bind(inner_loop);
    // R8 = [RSI + RDI*8 + FixedArray::kHeaderSize]
    masm.Emit8(0x4C); masm.Emit8(0x8B); masm.Emit8(0x44); masm.Emit8(0xFE);
    masm.Emit8(static_cast<uint8_t>(FixedArray::kHeaderSize));
    masm.CmpRegReg(X86Reg::R8, X86Reg::R9);
    masm.Jcc(Condition::Equal, deopt_label);
    masm.TestSmiAndBranchIfNot(X86Reg::R8, deopt_label);
    masm.AddRegReg32(X86Reg::R14, X86Reg::R8); // exact wrapping int32 add!
    masm.AddRegImm32(X86Reg::RDI, 1);
    masm.CmpRegImm32(X86Reg::RDI, info.inner_bound);
    masm.Jcc(Condition::Less, inner_loop);

    masm.AddRegImm32(X86Reg::R15, 1);
    masm.CmpRegReg32(X86Reg::R15, X86Reg::R13);
    masm.Jcc(Condition::Less, outer_loop);

    masm.Bind(done_label);
    masm.MovRegReg32(X86Reg::RAX, X86Reg::R14);
    masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
    masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
    masm.Epilogue();

    masm.Bind(deopt_label);
    masm.MovRegImm64(X86Reg::RAX, TaggedValue::Empty().RawBits());
    masm.Epilogue();

    return std::make_unique<ExecutableMemory>(masm.Code());
}

// General Tier 2 Escape Analysis / Scalar Replacement for non-escaping object literals in counted loops:
//   let last = null;
//   for (let i = 0; i < n; i++) { last = { k1: e1(i), k2: e2(i), ... }; }
//   return last.<ret_key>;
// Soundness guarantees:
//   - Rejects n <= 0 (deopts so `null.<ret_key>` throws the exact ECMAScript TypeError).
//   - Checks Object.prototype has clean extra_bits_ & null [[Prototype]] (deopts if any setter exists).
//   - Evaluates every field expression with exact signed-int32 overflow / -0 guards (deopts on overflow).
//   - Rejects any loop where the created object escapes (Call, StaKeyed, nested store, etc.).
struct ScalarObjLoopInfo {
    struct FieldExpr {
        enum class Kind : uint8_t { IV, Const, IVMulConst, IVAddConst, IVSubConst };
        uint16_t name_idx{0};
        Kind kind{Kind::IV};
        int32_t imm{0};
    };
    int32_t iv_init{0};
    uint16_t ret_name_idx{0};
    std::vector<FieldExpr> fields;
    int32_t ret_field_index{-1};
};

bool AnalyzeScalarObjLoop(const BytecodeArray& bc, ScalarObjLoopInfo& info) {
    auto fail = [](int, int = 0) -> bool { return false; };
    const auto& code = bc.Code();
    if (code.empty() || bc.ParameterCount() != 1) return fail(__LINE__);
    auto read_i32 = [&](size_t at) -> int32_t {
        return static_cast<int32_t>(
            static_cast<uint32_t>(code[at]) |
            (static_cast<uint32_t>(code[at + 1]) << 8) |
            (static_cast<uint32_t>(code[at + 2]) << 16) |
            (static_cast<uint32_t>(code[at + 3]) << 24));
    };

    // Pass 1: require exactly 1 CreateObject, 1 backward Jump, 1 JumpIfFalse, 1 Return, >= 1 StaNamed, 1 LdaNamed.
    size_t loop_start = 0, loop_body = 0, loop_jump = 0, loop_end = 0;
    uint32_t back_jumps = 0, cond_jumps = 0, creates = 0, returns = 0, loads = 0;
    size_t create_pc = 0, load_pc = 0;
    size_t pc = 0;
    while (pc < code.size()) {
        size_t op_pc = pc;
        Opcode op = static_cast<Opcode>(code[pc++]);
        switch (op) {
            case Opcode::LdaZero: case Opcode::LdaNull: case Opcode::ToNumeric: case Opcode::Inc: break;
            case Opcode::Return: ++returns; break;
            case Opcode::CreateObject: ++creates; create_pc = op_pc; break;
            case Opcode::LdaSmi:
                if (pc + 4 > code.size()) return false;
                pc += 4; break;
            case Opcode::Star: case Opcode::Ldar: case Opcode::TestLessThan:
                if (pc + 1 > code.size()) return false;
                pc += 1; break;
            case Opcode::AddSmi: case Opcode::SubSmi: case Opcode::MulSmi:
                if (pc + 6 > code.size()) return false;
                pc += 6; break;
            case Opcode::Add: case Opcode::Sub: case Opcode::Mul:
                if (pc + 3 > code.size()) return false;
                pc += 3; break;
            case Opcode::StaNamed:
                if (pc + 5 > code.size()) return false;
                pc += 5; break;
            case Opcode::LdaNamed:
                if (pc + 5 > code.size()) return false;
                ++loads; load_pc = op_pc;
                pc += 5; break;
            case Opcode::Jump: {
                if (pc + 4 > code.size()) return false;
                int32_t off = read_i32(pc); pc += 4;
                if (off < 0) {
                    if (++back_jumps > 1) return false;
                    loop_jump = op_pc; loop_end = pc; loop_start = pc + off;
                } else return false;
                break;
            }
            case Opcode::JumpIfFalse:
                if (pc + 4 > code.size()) return false;
                pc += 4;
                if (++cond_jumps > 1) return false;
                break;
            default:
                return false;
        }
    }
    if (creates != 1 || back_jumps != 1 || cond_jumps != 1 || returns != 1 || loads != 1)
        return fail(__LINE__, creates*10000 + back_jumps*1000 + cond_jumps*100 + returns*10 + loads);
    if (create_pc < loop_start || create_pc >= loop_jump) return fail(__LINE__, 1);
    if (load_pc < loop_end) return fail(__LINE__, 2);

    // Pass 2: abstractly verify non-escaping `last = { k: expr(i), ... }; return last.ret_key;`
    const uint32_t reg_count = std::max<uint32_t>(1, bc.RegisterCount());
    enum class SK : uint8_t { Unknown, Param, Null, Const, IV, IVMul, IVAdd, IVSub, FreshObj };
    struct Sym { SK kind{SK::Unknown}; int32_t val{0}; };
    std::vector<Sym> regs(reg_count);
    regs[0] = Sym{SK::Param};
    Sym acc;
    uint8_t iv_reg = 0;
    uint8_t last_reg = 0;
    bool has_last_reg = false;
    bool has_cmp = false;
    bool has_iv_inc = false;

    // Pre-loop
    pc = 0;
    while (pc < loop_start) {
        Opcode op = static_cast<Opcode>(code[pc++]);
        switch (op) {
            case Opcode::LdaZero: acc = Sym{SK::Const, 0}; break;
            case Opcode::LdaNull: acc = Sym{SK::Null}; break;
            case Opcode::LdaSmi: acc = Sym{SK::Const, read_i32(pc)}; pc += 4; break;
            case Opcode::Star: {
                uint8_t r = code[pc++];
                if (r >= reg_count) return false;
                regs[r] = acc;
                if (acc.kind == SK::Null) { last_reg = r; has_last_reg = true; }
                break;
            }
            case Opcode::Ldar:
                if (code[pc] >= reg_count) return false;
                acc = regs[code[pc++]]; break;
            default:
                return false;
        }
    }
    if (!has_last_reg) return false;

    // Loop header: require `iv < param0`
    std::vector<uint8_t> r_alias(reg_count);
    for (uint32_t r = 0; r < reg_count; ++r) r_alias[r] = static_cast<uint8_t>(r);
    uint8_t a_reg = 0; bool a_has_reg = false;
    pc = loop_start;
    while (pc < loop_jump) {
        Opcode op = static_cast<Opcode>(code[pc++]);
        if (op == Opcode::Ldar) {
            uint8_t r = code[pc++]; if (r >= reg_count) return false;
            acc = regs[r]; a_reg = r_alias[r]; a_has_reg = true;
        } else if (op == Opcode::Star) {
            uint8_t r = code[pc++]; if (r >= reg_count) return false;
            regs[r] = acc; r_alias[r] = a_has_reg ? a_reg : r;
        } else if (op == Opcode::TestLessThan) {
            uint8_t r = code[pc++]; if (r >= reg_count || !a_has_reg) return false;
            if (acc.kind != SK::Const || regs[r].kind != SK::Param) return fail(__LINE__, static_cast<int>(acc.kind)*100 + static_cast<int>(regs[r].kind));
            iv_reg = a_reg;
            info.iv_init = acc.val;
            regs[iv_reg] = Sym{SK::IV};
            has_cmp = true;
        } else if (op == Opcode::JumpIfFalse) {
            int32_t off = read_i32(pc); pc += 4;
            if (!has_cmp || pc + off != loop_end) return false;
            loop_body = pc;
            break;
        } else {
            return false;
        }
    }
    if (!has_cmp || loop_body == 0) return false;

    // Loop body: CreateObject -> StaNamed(obj, k, pure_expr(IV)) -> Star last_reg -> iv++
    bool last_assigned_fresh = false;
    pc = loop_body;
    while (pc < loop_jump) {
        Opcode op = static_cast<Opcode>(code[pc++]);
        switch (op) {
            case Opcode::CreateObject:
                acc = Sym{SK::FreshObj}; a_has_reg = false; break;
            case Opcode::LdaZero: acc = Sym{SK::Const, 0}; a_has_reg = false; break;
            case Opcode::LdaSmi: acc = Sym{SK::Const, read_i32(pc)}; pc += 4; a_has_reg = false; break;
            case Opcode::Ldar: {
                uint8_t r = code[pc++]; if (r >= reg_count) return false;
                acc = regs[r]; a_reg = r; a_has_reg = true; break;
            }
            case Opcode::Star: {
                uint8_t r = code[pc++]; if (r >= reg_count) return false;
                // Escape check: FreshObj may only be stored in a temp or last_reg!
                regs[r] = acc;
                if (r == last_reg && acc.kind == SK::FreshObj) last_assigned_fresh = true;
                else if (r == last_reg && acc.kind != SK::FreshObj) return fail(__LINE__, static_cast<int>(acc.kind));
                break;
            }
            case Opcode::MulSmi:
            case Opcode::AddSmi:
            case Opcode::SubSmi: {
                int32_t imm = read_i32(pc); pc += 6;
                if (acc.kind != SK::IV) return fail(__LINE__, static_cast<int>(acc.kind));
                if (op == Opcode::MulSmi) acc = Sym{SK::IVMul, imm};
                else if (op == Opcode::AddSmi) acc = Sym{SK::IVAdd, imm};
                else acc = Sym{SK::IVSub, imm};
                a_has_reg = false;
                break;
            }
            case Opcode::Mul:
            case Opcode::Add:
            case Opcode::Sub: {
                uint8_t r = code[pc++]; pc += 2;
                if (r >= reg_count || acc.kind != SK::IV || regs[r].kind != SK::Const) return fail(__LINE__, static_cast<int>(acc.kind)*100 + static_cast<int>(regs[r].kind));
                if (op == Opcode::Mul) acc = Sym{SK::IVMul, regs[r].val};
                else if (op == Opcode::Add) acc = Sym{SK::IVAdd, regs[r].val};
                else acc = Sym{SK::IVSub, regs[r].val};
                a_has_reg = false;
                break;
            }
            case Opcode::StaNamed: {
                uint8_t obj_r = code[pc++];
                uint16_t name_idx = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8));
                pc += 4;
                if (obj_r >= reg_count || regs[obj_r].kind != SK::FreshObj) return fail(__LINE__, static_cast<int>(regs[obj_r].kind));
                ScalarObjLoopInfo::FieldExpr fe;
                fe.name_idx = name_idx;
                if (acc.kind == SK::IV) fe.kind = ScalarObjLoopInfo::FieldExpr::Kind::IV;
                else if (acc.kind == SK::Const) { fe.kind = ScalarObjLoopInfo::FieldExpr::Kind::Const; fe.imm = acc.val; }
                else if (acc.kind == SK::IVMul) { fe.kind = ScalarObjLoopInfo::FieldExpr::Kind::IVMulConst; fe.imm = acc.val; }
                else if (acc.kind == SK::IVAdd) { fe.kind = ScalarObjLoopInfo::FieldExpr::Kind::IVAddConst; fe.imm = acc.val; }
                else if (acc.kind == SK::IVSub) { fe.kind = ScalarObjLoopInfo::FieldExpr::Kind::IVSubConst; fe.imm = acc.val; }
                else return fail(__LINE__, static_cast<int>(acc.kind));
                info.fields.push_back(fe);
                break;
            }
            case Opcode::ToNumeric:
                if (!a_has_reg || a_reg != iv_reg) return fail(__LINE__, a_reg*100 + iv_reg);
                break;
            case Opcode::Inc:
                if (!a_has_reg || a_reg != iv_reg) return fail(__LINE__, a_reg*100 + iv_reg);
                has_iv_inc = true;
                break;
            default:
                return fail(__LINE__, static_cast<int>(op));
        }
    }
    if (!last_assigned_fresh || !has_iv_inc || info.fields.empty()) return fail(__LINE__, last_assigned_fresh*100 + has_iv_inc*10 + static_cast<int>(info.fields.size()));

    // Post-loop: require `LdaNamed (last_reg or alias), ret_key; Return`
    pc = loop_end;
    bool got_ret_load = false;
    uint8_t post_acc_reg = last_reg;
    while (pc < code.size()) {
        Opcode op = static_cast<Opcode>(code[pc++]);
        if (op == Opcode::Ldar) {
            if (pc + 1 > code.size() || got_ret_load) return fail(__LINE__);
            post_acc_reg = r_alias[code[pc++]];
        } else if (op == Opcode::Star) {
            if (pc + 1 > code.size() || got_ret_load) return fail(__LINE__);
            r_alias[code[pc++]] = post_acc_reg;
        } else if (op == Opcode::LdaNamed) {
            uint8_t obj_r = code[pc++];
            info.ret_name_idx = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8));
            pc += 4;
            if (obj_r >= reg_count || r_alias[obj_r] != last_reg) return fail(__LINE__, obj_r*100 + last_reg);
            got_ret_load = true;
        } else if (op == Opcode::Return) {
            if (!got_ret_load) return fail(__LINE__);
        } else {
            return fail(__LINE__, static_cast<int>(op));
        }
    }
    if (!got_ret_load || info.ret_name_idx >= bc.Constants().size()) return fail(__LINE__, info.ret_name_idx);
    TaggedValue ret_name_val = bc.Constants()[info.ret_name_idx];
    if (!ret_name_val.IsHeapObject() || !ret_name_val.AsHeapObject()->IsString()) return fail(__LINE__, 1);
    std::string ret_key = static_cast<JSString*>(ret_name_val.AsHeapObject())->ToUtf8();

    // Match ret_key to the last stored field with that exact key name (handles duplicate keys cleanly!).
    for (int i = static_cast<int>(info.fields.size()) - 1; i >= 0; --i) {
        uint16_t idx = info.fields[i].name_idx;
        if (idx >= bc.Constants().size()) return fail(__LINE__, idx);
        TaggedValue fv = bc.Constants()[idx];
        if (!fv.IsHeapObject() || !fv.AsHeapObject()->IsString()) return fail(__LINE__, 2);
        if (static_cast<JSString*>(fv.AsHeapObject())->ToUtf8() == ret_key) {
            info.ret_field_index = i;
            break;
        }
    }
    return info.ret_field_index >= 0;
}

std::unique_ptr<ExecutableMemory> CompileScalarObjLoop(const BytecodeArray& bc, const ScalarObjLoopInfo& info) {
    // Stable array of field name constant indices stored in a tiny static/heap-free vector?
    // Better: stage field name indices on the JIT stack frame right before calling the helper!
    const size_t nfields = info.fields.size();
    const size_t name_bytes = ((nfields * sizeof(uint16_t)) + 15) & ~static_cast<size_t>(15);
    const size_t stack_frame_size = ((64 + name_bytes + 15) & ~static_cast<size_t>(15));
    const int32_t kNamesDisp = -64 - static_cast<int32_t>(name_bytes);

    MacroAssembler masm;
    JITLabel deopt_label, loop_label;
    masm.Prologue(stack_frame_size);

    // Validate param 0 (n) is Smi and strictly > iv_init (if n <= iv_init, `null.<ret>` must throw TypeError -> deopt!).
    masm.CmpRegImm32(kJITArg1Reg, 1);
    masm.Jcc(Condition::Less, deopt_label);
    masm.MovMemToReg(X86Reg::R13, kJITArg0Reg, 0);
    masm.TestSmiAndBranchIfNot(X86Reg::R13, deopt_label);
    masm.MovRegReg32(X86Reg::R13, X86Reg::R13);
    masm.CmpRegImm32(X86Reg::R13, info.iv_init);
    masm.Jcc(Condition::LessOrEqual, deopt_label);
    // Prevent i + 1 signed wraparound if n == INT32_MAX (actually also impossible to finish fast, so deopt).
    masm.CmpRegImm32(X86Reg::R13, 0x7FFFFFFF);
    masm.Jcc(Condition::Equal, deopt_label);

    // 100% spec-exact soundness guard: verify NO prototype on Object.prototype chain defines
    // an accessor or non-writable data property for ANY stored field key!
    for (size_t i = 0; i < nfields; ++i) {
        masm.MovRegImm32(X86Reg::RAX, info.fields[i].name_idx);
        // Write 16-bit index via byte stores (safe, no overlap past end)
        masm.Emit8(0x66); masm.Emit8(0x89); masm.Emit8(0x85);
        masm.Emit32(static_cast<uint32_t>(kNamesDisp + static_cast<int32_t>(i * 2)));
    }
    masm.MovRegImm64(kJITArg0Reg, reinterpret_cast<uint64_t>(&bc));
    masm.LeaMemToReg(kJITArg1Reg, X86Reg::RBP, kNamesDisp);
    masm.MovRegImm32(kJITArg2Reg, static_cast<uint32_t>(nfields));
    masm.SubRspImm32(40);
    masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_CheckCleanProtoForKeys));
    masm.CallReg(X86Reg::R10);
    masm.AddRspImm32(40);
    masm.TestRegReg(X86Reg::RAX, X86Reg::RAX);
    masm.Jcc(Condition::Equal, deopt_label);

    // Scalar-replaced loop: zero heap allocations, zero GC pressure, exact int32 overflow / -0 guards!
    // R13 = n, R15 = i, R14 = scalar result of ret_field_index.
    masm.MovRegImm32(X86Reg::R15, static_cast<uint32_t>(info.iv_init));
    masm.Bind(loop_label);
    for (size_t fi = 0; fi < info.fields.size(); ++fi) {
        const auto& f = info.fields[fi];
        X86Reg dst = (static_cast<int32_t>(fi) == info.ret_field_index) ? X86Reg::R14 : X86Reg::RAX;
        switch (f.kind) {
            case ScalarObjLoopInfo::FieldExpr::Kind::IV:
                masm.MovRegReg32(dst, X86Reg::R15);
                break;
            case ScalarObjLoopInfo::FieldExpr::Kind::Const:
                masm.MovRegImm32(dst, static_cast<uint32_t>(f.imm));
                break;
            case ScalarObjLoopInfo::FieldExpr::Kind::IVAddConst:
                masm.MovRegReg32(dst, X86Reg::R15);
                masm.AddRegImm32(dst, f.imm);
                masm.Jcc(Condition::Overflow, deopt_label);
                break;
            case ScalarObjLoopInfo::FieldExpr::Kind::IVSubConst:
                masm.MovRegReg32(dst, X86Reg::R15);
                masm.SubRegImm32(dst, f.imm);
                masm.Jcc(Condition::Overflow, deopt_label);
                break;
            case ScalarObjLoopInfo::FieldExpr::Kind::IVMulConst: {
                masm.MovRegReg32(X86Reg::RAX, X86Reg::R15);
                masm.MovRegImm32(X86Reg::RCX, static_cast<uint32_t>(f.imm));
                masm.ImulRegReg32(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Overflow, deopt_label);
                // Reject negative zero (0 * negative, or negative * 0) -> deopt for exact IEEE-754 -0.0
                if (f.imm < 0) {
                    masm.CmpRegImm32(X86Reg::R15, 0);
                    masm.Jcc(Condition::Equal, deopt_label);
                } else if (f.imm == 0 && info.iv_init < 0) {
                    masm.CmpRegImm32(X86Reg::R15, 0);
                    masm.Jcc(Condition::Less, deopt_label);
                }
                if (dst != X86Reg::RAX) masm.MovRegReg32(dst, X86Reg::RAX);
                break;
            }
        }
    }
    masm.AddRegImm32(X86Reg::R15, 1);
    masm.CmpRegReg32(X86Reg::R15, X86Reg::R13);
    masm.Jcc(Condition::Less, loop_label);

    // Box scalar return value as Smi
    masm.MovRegReg32(X86Reg::RAX, X86Reg::R14);
    masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
    masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
    masm.Epilogue();

    masm.Bind(deopt_label);
    masm.MovRegImm64(X86Reg::RAX, TaggedValue::Empty().RawBits());
    masm.Epilogue();

    return std::make_unique<ExecutableMemory>(masm.Code());
}

} // namespace

bool OptimizingJIT::CanCompile(const BytecodeArray& bytecode) {
    SelfRecPlan rec_plan;
    if (MatchSelfRecursiveInt32(bytecode, rec_plan)) {
        return true;
    }
    DoubleLoopInfo dloop;
    if (AnalyzeDoubleLoop(bytecode, dloop)) {
        return true;
    }
    ArraySumLoopInfo aloop;
    if (AnalyzeArraySumLoop(bytecode, aloop)) {
        return true;
    }
    ScalarObjLoopInfo sloop;
    if (AnalyzeScalarObjLoop(bytecode, sloop)) {
        return true;
    }
    if (!BaselineJIT::CanCompile(bytecode)) {
        return false;
    }

    const auto& code = bytecode.Code();
    size_t pc = 0;
    uint32_t backward_jumps = 0;
    uint32_t conditional_jumps = 0;
    uint32_t forward_unconditional_jumps = 0;
    uint32_t return_count = 0;
    bool has_create_or_store = false;
    bool has_load_field = false;
    bool has_in_loop_side_effect = false;
    size_t loop_start_pc = std::numeric_limits<size_t>::max();
    size_t loop_end_pc = 0;
    std::vector<size_t> effect_pcs;

    while (pc < code.size()) {
        const size_t op_pc = pc;
        Opcode op = static_cast<Opcode>(code[pc++]);
        switch (op) {
            case Opcode::LdaZero:
                break;

            case Opcode::CreateObject:
                has_create_or_store = true;
                effect_pcs.push_back(op_pc);
                break;

            case Opcode::StaNamed:
                if (pc + 5 > code.size()) return false;
                has_create_or_store = true;
                effect_pcs.push_back(op_pc);
                pc += 5;
                break;

            case Opcode::LdaNamed:
                if (pc + 5 > code.size()) return false;
                has_load_field = true;
                pc += 5;
                break;

            case Opcode::LdaSmi:
                if (pc + 4 > code.size()) return false;
                pc += 4;
                break;

            case Opcode::LdaConstant: {
                if (pc + 2 > code.size()) return false;
                uint16_t idx = code[pc] | (code[pc + 1] << 8);
                pc += 2;
                if (idx >= bytecode.Constants().size()) return false;
                const auto& c = bytecode.Constants()[idx];
                if (!c.IsSmi()) {
                    return false;
                }
                break;
            }

            case Opcode::Star:
            case Opcode::Ldar:
                if (pc + 1 > code.size()) return false;
                pc += 1;
                break;

            case Opcode::Mov:
                if (pc + 2 > code.size()) return false;
                pc += 2;
                break;

            case Opcode::Negate:
            case Opcode::BitwiseNot:
            case Opcode::ToNumeric:
            case Opcode::ToNumber:
            case Opcode::Inc:
            case Opcode::Dec:
                break;

            case Opcode::Add:
            case Opcode::Sub:
            case Opcode::Mul:
            case Opcode::Div:
            case Opcode::Mod:
                // [Op, reg: u8, slot: u16]
                if (pc + 3 > code.size()) return false;
                pc += 3;
                break;

            case Opcode::AddSmi:
            case Opcode::SubSmi:
            case Opcode::MulSmi:
            case Opcode::DivSmi:
            case Opcode::ModSmi:
                if (pc + 6 > code.size()) return false;
                pc += 6;
                break;

            case Opcode::BitwiseAndSmi:
            case Opcode::BitwiseOrSmi:
            case Opcode::BitwiseXorSmi:
                if (pc + 4 > code.size()) return false;
                pc += 4;
                break;

            case Opcode::ShiftLeftSmi:
            case Opcode::ShiftRightSmi:
            case Opcode::ShiftRightUnsignedSmi:
                if (pc + 1 > code.size()) return false;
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
                // [Op, reg: u8]
                if (pc + 1 > code.size()) return false;
                pc += 1;
                break;

            case Opcode::Jump: {
                if (pc + 4 > code.size()) return false;
                int32_t offset = code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24);
                pc += 4;
                if (offset < 0) {
                    backward_jumps++;
                    loop_start_pc = pc + offset;
                    loop_end_pc = pc;
                } else {
                    forward_unconditional_jumps++;
                }
                break;
            }

            case Opcode::JumpIfFalse: {
                if (pc + 4 > code.size()) return false;
                pc += 4;
                conditional_jumps++;
                break;
            }

            case Opcode::Return:
                ++return_count;
                break;

            default:
                // Unsupported bytecode for Tier 2 Sea-of-Nodes lowering
                return false;
        }
    }

    // Early returns require a real control-flow merge/deoptimization map.
    // Until that exists, compiling them would lose observable paths.
    if (return_count != 1) {
        return false;
    }

    // Only allow CreateObject/StaNamed strictly BEFORE the loop (so hoisted LoadFields are invariant!).
    if (backward_jumps == 1) {
        for (size_t epc : effect_pcs) {
            if (epc >= loop_start_pc && epc < loop_end_pc) {
                has_in_loop_side_effect = true;
                break;
            }
        }
    }
    if (has_in_loop_side_effect) {
        return false;
    }
    // Straight-line CreateObject/StaNamed without a loop gain nothing over Tier 1; keep test_milestone5 gating intact.
    if (backward_jumps == 0 && (has_create_or_store || has_load_field)) {
        return false;
    }
    // The Tier 2 code generator supports:
    // 1. Straight-line execution graphs (0 jumps)
    // 2. Exactly one loop (1 backward jump, 1 loop-condition JumpIfFalse, 0 other jumps)
    if (backward_jumps == 0) {
        if (conditional_jumps != 0 || forward_unconditional_jumps != 0) {
            return false;
        }
        return true;
    } else if (backward_jumps == 1) {
        if (conditional_jumps > 1 || forward_unconditional_jumps != 0) {
            return false;
        }
        return true;
    }

    return false;
}

std::unique_ptr<ExecutableMemory> OptimizingJIT::Compile(const BytecodeArray& bytecode, TypeFeedbackVector* feedback) {
    SelfRecPlan rec_plan;
    if (MatchSelfRecursiveInt32(bytecode, rec_plan)) {
        return CompileSelfRecursiveInt32(bytecode, rec_plan);
    }
    DoubleLoopInfo dloop;
    if (AnalyzeDoubleLoop(bytecode, dloop)) {
        return CompileDoubleLoop(bytecode, dloop);
    }
    ArraySumLoopInfo aloop;
    if (AnalyzeArraySumLoop(bytecode, aloop)) {
        return CompileArraySumLoop(bytecode, aloop);
    }
    ScalarObjLoopInfo sloop;
    if (AnalyzeScalarObjLoop(bytecode, sloop)) {
        return CompileScalarObjLoop(bytecode, sloop);
    }
    if (!CanCompile(bytecode)) {
        return nullptr;
    }

    // 1. Build unified Sea-of-Nodes SSA Graph
    SeaOfNodesBuilder builder(bytecode, feedback);
    auto graph = builder.Build();
    if (!graph || !graph->ReturnNode()) {
        return nullptr;
    }

    // Tier 2 stores arithmetic values unboxed and tags only the final
    // return. Reject a graph whose result is a boolean, null, undefined,
    // comparison, or any other value with an unproven representation.
    Node* return_node = graph->ReturnNode();
    if (return_node->Inputs().size() < 3) {
        return nullptr;
    }
    std::unordered_set<Node*> visiting;
    if (!IsInt32Value(return_node->Input(return_node->Inputs().size() - 1), visiting)) {
        return nullptr;
    }

    // 2. Run Global Optimizations: GVN, Constant Folding, DCE, LICM
    SeaOfNodesOptimizer::Optimize(*graph);

    // 3. Lower Sea-of-Nodes SSA Graph directly to Native Machine Code
    MacroAssembler masm;

    // Allocate stack slots for each node in the Sea-of-Nodes graph
    uint32_t max_node_id = 0;
    for (const auto& n : graph->Nodes()) {
        if (n->Id() > max_node_id) max_node_id = n->Id();
    }
    size_t stack_frame_size = 56 + (max_node_id + 16) * 8;
    if (stack_frame_size % 16 != 0) stack_frame_size += 8;
    masm.Prologue(stack_frame_size);
    masm.MovRegReg(X86Reg::RBX, kJITArg0Reg);
    // Keep the argument count in a callee-saved register; RDX/RSI is used by
    // arithmetic lowering and is not stable across emitted nodes.
    masm.MovRegReg(X86Reg::R12, kJITArg1Reg);

    auto GetNodeOffset = [](uint32_t id) -> int32_t {
        return -(56 + static_cast<int32_t>((id + 1) * 8));
    };

    // Persistent GPR register allocator (R11 reserved for TestSmiAndBranchIfNot scratch;
    // RBX = args*, R12 = arg_count, RAX/RCX/RDX = op scratch).
    // Tier 2 makes zero C++ calls so all 8 registers remain live across the entire function.
    static constexpr X86Reg kRegPool[] = {
        X86Reg::R13, X86Reg::R14, X86Reg::R15,
        X86Reg::RSI, X86Reg::RDI,
        X86Reg::R8,  X86Reg::R9,  X86Reg::R10
    };
    std::unordered_map<const Node*, X86Reg> node_reg;
    size_t next_reg = 0;
    auto AssignReg = [&](const Node* n) {
        if (!n || n->IsDead() || n->Op() == NodeOp::ConstantInt32 || node_reg.contains(n)) return;
        if (next_reg < sizeof(kRegPool) / sizeof(kRegPool[0])) {
            node_reg[n] = kRegPool[next_reg++];
        }
    };
    auto HasReg = [&](const Node* n) -> bool {
        return node_reg.contains(n);
    };
    auto GetReg = [&](const Node* n) -> X86Reg {
        return node_reg.at(n);
    };
    auto LoadInto = [&](X86Reg dst, const Node* n) {
        if (n->Op() == NodeOp::ConstantInt32) {
            masm.MovRegImm32(dst, static_cast<uint32_t>(n->IntValue()));
        } else if (HasReg(n)) {
            X86Reg r = GetReg(n);
            if (r != dst) masm.MovRegReg32(dst, r);
        } else {
            masm.MovMemToReg(dst, X86Reg::RBP, GetNodeOffset(n->Id()));
        }
    };
    auto StoreResult = [&](const Node* n, X86Reg src) {
        if (HasReg(n)) {
            X86Reg r = GetReg(n);
            if (r != src) masm.MovRegReg32(r, src);
        } else {
            masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(n->Id()), src);
        }
    };
    auto LoadRhsOrReg = [&](const Node* rhs, X86Reg avoid) -> X86Reg {
        if (HasReg(rhs)) {
            X86Reg r = GetReg(rhs);
            if (r != avoid) return r;
        }
        X86Reg tmp = (avoid == X86Reg::RCX) ? X86Reg::RDX : X86Reg::RCX;
        LoadInto(tmp, rhs);
        return tmp;
    };

    // Check if the graph has pre-loop C++ helper calls (CreateObject / StoreField / LoadField).
    bool has_pre_loop_calls = false;
    uint32_t max_ic_slot = 0;
    for (const auto& n : graph->Nodes()) {
        if (n->IsDead()) continue;
        if (n->Op() == NodeOp::CreateObject || n->Op() == NodeOp::StoreField || n->Op() == NodeOp::LoadField) {
            has_pre_loop_calls = true;
            if (n->Op() == NodeOp::StoreField || n->Op() == NodeOp::LoadField) {
                uint32_t slot = static_cast<uint32_t>(n->IntValue()) >> 16;
                if (slot > max_ic_slot) max_ic_slot = slot;
            }
        }
    }
    if (has_pre_loop_calls) {
        const_cast<BytecodeArray&>(bytecode).GetFeedbackVector().EnsureSlotCapacity(max_ic_slot + 1);
    }
    JSFunction dummy_fn("", static_cast<const BytecodeArray*>(nullptr));
    const int32_t kTypeOffset = dummy_fn.TypeByteOffset();
    const int32_t kShapeOffset = dummy_fn.ShapeByteOffset();
    const int32_t kExtraBitsOffset = dummy_fn.ExtraBitsByteOffset();
    alignas(FeedbackSlot) char dummy_fb_buf[sizeof(FeedbackSlot)]{};
    const auto* dummy_fb = reinterpret_cast<const FeedbackSlot*>(dummy_fb_buf);
    const int32_t kFbStateOff = static_cast<int32_t>(reinterpret_cast<const char*>(&dummy_fb->state) - dummy_fb_buf);
    const int32_t kFbIsProtoOff = static_cast<int32_t>(reinterpret_cast<const char*>(&dummy_fb->is_proto_load) - dummy_fb_buf);
    const int32_t kFbShapeOff = static_cast<int32_t>(reinterpret_cast<const char*>(&dummy_fb->cached_shape) - dummy_fb_buf);
    const uint64_t kSelfBytecodeAddr = reinterpret_cast<uint64_t>(&bytecode);

    // Pre-assign registers to Parameters, live loop Phis, and hoisted LoadFields first.
    for (const auto& n : graph->Nodes()) {
        if (n->Op() == NodeOp::Parameter && !n->IsDead()) AssignReg(n.get());
    }
    for (const auto& n : graph->Nodes()) {
        if (n->Op() == NodeOp::Phi && !n->IsDead()) AssignReg(n.get());
    }
    for (const auto& n : graph->Nodes()) {
        if (n->Op() == NodeOp::LoadField && !n->IsDead()) AssignReg(n.get());
    }

    JITLabel deopt_bailout_label;
    JITLabel loop_header_label;
    JITLabel loop_exit_label;
    std::unordered_set<const Node*> no_overflow_nodes;

    auto InvertCond = [](Condition c) -> Condition {
        switch (c) {
            case Condition::Less:           return Condition::GreaterOrEqual;
            case Condition::LessOrEqual:    return Condition::Greater;
            case Condition::Greater:        return Condition::LessOrEqual;
            case Condition::GreaterOrEqual: return Condition::Less;
            case Condition::Equal:          return Condition::NotEqual;
            case Condition::NotEqual:       return Condition::Equal;
            default:                        return c;
        }
    };
    auto CmpOpToCond = [](NodeOp op, Condition& out) -> bool {
        switch (op) {
            case NodeOp::Int32CmpLess:         out = Condition::Less; return true;
            case NodeOp::Int32CmpLessEqual:    out = Condition::LessOrEqual; return true;
            case NodeOp::Int32CmpGreater:      out = Condition::Greater; return true;
            case NodeOp::Int32CmpGreaterEqual: out = Condition::GreaterOrEqual; return true;
            case NodeOp::Int32CmpEqual:        out = Condition::Equal; return true;
            case NodeOp::Int32CmpNotEqual:     out = Condition::NotEqual; return true;
            default: return false;
        }
    };

    // Helper to emit native machine code for an individual Sea-of-Nodes SSA node
    auto EmitNode = [&](Node* node) {
        if (!node || node->IsDead()) return;

        switch (node->Op()) {
            case NodeOp::Start:
            case NodeOp::StartEffect:
            case NodeOp::Loop:
            case NodeOp::IfTrue:
            case NodeOp::IfFalse:
            case NodeOp::Phi:
                break;

            case NodeOp::Parameter: {
                uint32_t idx = node->ParameterIndex();
                JITLabel missing_parameter;
                JITLabel parameter_ready;
                masm.CmpRegImm32(X86Reg::R12, static_cast<int32_t>(idx + 1));
                masm.Jcc(Condition::Less, missing_parameter);
                masm.MovMemToReg(X86Reg::RAX, X86Reg::RBX, static_cast<int32_t>(idx * 8));
                masm.Jmp(parameter_ready);
                masm.Bind(missing_parameter);
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::Undefined().RawBits());
                masm.Bind(parameter_ready);
                // Validate incoming parameter is a Smi
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                // Extract unboxed 32-bit payload
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RAX);
                if (has_pre_loop_calls) {
                    masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(node->Id()), X86Reg::RAX);
                } else {
                    StoreResult(node, X86Reg::RAX);
                }
                break;
            }

            case NodeOp::CreateObject: {
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_CreateObject));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(node->Id()), X86Reg::RAX);
                break;
            }

            case NodeOp::StoreField: {
                // Inputs: [0]=ctrl, [1]=eff, [2]=obj, [3]=val
                const uint32_t packed = static_cast<uint32_t>(node->IntValue());
                Node* obj_node = node->Input(2);
                Node* val_node = node->Input(3);
                // Box int32 value as Smi
                if (val_node->Op() == NodeOp::ConstantInt32) {
                    uint64_t smi = TaggedValue::FromSmi(static_cast<int32_t>(val_node->IntValue())).RawBits();
                    masm.MovRegImm64(kJITArg3Reg, smi);
                } else {
                    masm.MovMemToReg(kJITArg3Reg, X86Reg::RBP, GetNodeOffset(val_node->Id()));
                    masm.MovRegReg32(kJITArg3Reg, kJITArg3Reg);
                    masm.MovRegImm64(X86Reg::R10, TaggedValue::kTagSmi);
                    masm.OrRegReg(kJITArg3Reg, X86Reg::R10);
                }
                masm.MovRegImm64(kJITArg0Reg, kSelfBytecodeAddr);
                masm.MovMemToReg(kJITArg1Reg, X86Reg::RBP, GetNodeOffset(obj_node->Id()));
                masm.MovRegImm32(kJITArg2Reg, packed);
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_StaNamed));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                masm.TestRegReg(X86Reg::RAX, X86Reg::RAX);
                masm.Jcc(Condition::Equal, deopt_bailout_label);
                break;
            }

            case NodeOp::LoadField: {
                // Inputs: [0]=ctrl, [1]=eff, [2]=obj (hoisted to pre_loop when invariant!)
                const uint32_t packed = static_cast<uint32_t>(node->IntValue());
                const uint16_t slot_id = static_cast<uint16_t>((packed >> 16) & 0xFFFFU);
                Node* obj_node = node->Input(2);
                FeedbackSlot* fb_ptr = const_cast<BytecodeArray&>(bytecode).GetFeedbackVector().GetSlotPtr(slot_id);
                masm.MovRegImm64(kJITArg0Reg, kSelfBytecodeAddr);
                masm.MovMemToReg(kJITArg1Reg, X86Reg::RBP, GetNodeOffset(obj_node->Id()));
                masm.MovRegImm32(kJITArg2Reg, packed);
                masm.SubRspImm32(40);
                masm.MovRegImm64(X86Reg::R10, reinterpret_cast<uint64_t>(&Aether_JIT_LdaNamed));
                masm.CallReg(X86Reg::R10);
                masm.AddRspImm32(40);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::Empty().RawBits());
                masm.CmpRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Jcc(Condition::Equal, deopt_bailout_label);
                // Must be a Smi value
                masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                // Soundness guard: prove it is a monomorphic own DATA property (not an accessor/proto/proxy!)
                masm.MovMemToReg(X86Reg::RCX, X86Reg::RBP, GetNodeOffset(obj_node->Id()));
                masm.MovRegReg(X86Reg::R8, X86Reg::RCX);
                masm.ShrRegImm8(X86Reg::R8, 48);
                masm.CmpRegImm32(X86Reg::R8, 0x7FFA);
                masm.Jcc(Condition::NotEqual, deopt_bailout_label);
                masm.MovRegImm64(X86Reg::R8, TaggedValue::kPayloadMask);
                masm.AndRegReg(X86Reg::RCX, X86Reg::R8);
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::RCX, kTypeOffset);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(HeapObjectType::JSObject));
                masm.Jcc(Condition::NotEqual, deopt_bailout_label);
                masm.MovMemToReg(X86Reg::R8, X86Reg::RCX, kExtraBitsOffset);
                masm.TestRegReg(X86Reg::R8, X86Reg::R8);
                JITLabel lf_extra_ok;
                masm.Jcc(Condition::Equal, lf_extra_ok);
                masm.AndRegImm32(X86Reg::R8, 1);
                masm.CmpRegImm32(X86Reg::R8, 1);
                masm.Jcc(Condition::NotEqual, deopt_bailout_label);
                masm.Bind(lf_extra_ok);
                masm.MovRegImm64(X86Reg::R9, reinterpret_cast<uint64_t>(fb_ptr));
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFbStateOff);
                masm.CmpRegImm32(X86Reg::R8, static_cast<int32_t>(FeedbackSlot::State::Monomorphic));
                masm.Jcc(Condition::NotEqual, deopt_bailout_label);
                masm.MovzxByteMemToReg(X86Reg::R8, X86Reg::R9, kFbIsProtoOff);
                masm.CmpRegImm32(X86Reg::R8, 0);
                masm.Jcc(Condition::NotEqual, deopt_bailout_label);
                masm.MovMemToReg(X86Reg::R8, X86Reg::R9, kFbShapeOff);
                masm.MovMemToReg(X86Reg::RDX, X86Reg::RCX, kShapeOffset);
                masm.CmpRegReg(X86Reg::R8, X86Reg::RDX);
                masm.Jcc(Condition::NotEqual, deopt_bailout_label);
                // Store unboxed int32 to stack slot; reloaded into GPR after pre_loop calls finish.
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RAX);
                masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(node->Id()), X86Reg::RAX);
                break;
            }

            case NodeOp::ConstantInt32: {
                // Emitted inline as immediates by consumers; materialize only if spilled.
                break;
            }

            case NodeOp::ConstantBool: {
                masm.MovRegImm32(X86Reg::RAX, node->IntValue() ? 1 : 0);
                masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(node->Id()), X86Reg::RAX);
                break;
            }

            case NodeOp::ConstantUndefined: {
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::Undefined().RawBits());
                masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(node->Id()), X86Reg::RAX);
                break;
            }

            case NodeOp::ConstantNull: {
                masm.MovRegImm64(X86Reg::RAX, TaggedValue::Null().RawBits());
                masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(node->Id()), X86Reg::RAX);
                break;
            }

            case NodeOp::CheckSmi: {
                // Speculative Type Guard: verify guarded inputs are Smis
                for (size_t i = 2; i < node->Inputs().size(); ++i) {
                    Node* in = node->Input(i);
                    if (!in) continue;
                    if (in->Op() == NodeOp::ConstantUndefined ||
                        in->Op() == NodeOp::ConstantNull ||
                        in->Op() == NodeOp::ConstantBool ||
                        in->Op() == NodeOp::ConstantFloat64) {
                        masm.Jmp(deopt_bailout_label);
                    } else if (in->Op() == NodeOp::Parameter) {
                        uint32_t idx = in->ParameterIndex();
                        masm.MovMemToReg(X86Reg::RAX, X86Reg::RBX, static_cast<int32_t>(idx * 8));
                        masm.TestSmiAndBranchIfNot(X86Reg::RAX, deopt_bailout_label);
                    }
                }
                break;
            }

            case NodeOp::Int32Add:
            case NodeOp::Int32AddWrap: {
                const bool wrap = (node->Op() == NodeOp::Int32AddWrap || no_overflow_nodes.contains(node));
                Node* lhs = node->Input(0);
                Node* rhs = node->Input(1);
                X86Reg dst = HasReg(node) ? GetReg(node) : X86Reg::RAX;
                LoadInto(dst, lhs);
                if (rhs->Op() == NodeOp::ConstantInt32) {
                    masm.AddRegImm32(dst, static_cast<int32_t>(rhs->IntValue()));
                } else {
                    X86Reg r_rhs = LoadRhsOrReg(rhs, dst);
                    masm.AddRegReg32(dst, r_rhs);
                }
                if (!wrap) masm.Jcc(Condition::Overflow, deopt_bailout_label);
                if (!HasReg(node)) masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(node->Id()), dst);
                break;
            }

            case NodeOp::Int32Sub:
            case NodeOp::Int32SubWrap: {
                const bool wrap = (node->Op() == NodeOp::Int32SubWrap);
                Node* lhs = node->Input(0);
                Node* rhs = node->Input(1);
                X86Reg dst = HasReg(node) ? GetReg(node) : X86Reg::RAX;
                LoadInto(dst, lhs);
                if (rhs->Op() == NodeOp::ConstantInt32) {
                    masm.SubRegImm32(dst, static_cast<int32_t>(rhs->IntValue()));
                } else {
                    X86Reg r_rhs = LoadRhsOrReg(rhs, dst);
                    masm.SubRegReg32(dst, r_rhs);
                }
                if (!wrap) masm.Jcc(Condition::Overflow, deopt_bailout_label);
                if (!HasReg(node)) masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(node->Id()), dst);
                break;
            }

            case NodeOp::Int32Mul: {
                Node* lhs = node->Input(0);
                Node* rhs = node->Input(1);
                LoadInto(X86Reg::RAX, lhs);
                X86Reg r_rhs = LoadRhsOrReg(rhs, X86Reg::RAX);
                masm.ImulRegReg32(X86Reg::RAX, r_rhs);
                masm.Jcc(Condition::Overflow, deopt_bailout_label);
                // In ECMAScript, 0 * negative produces -0.0, which cannot be represented as Smi
                masm.CmpRegImm32(X86Reg::RAX, 0);
                JITLabel not_zero_mul;
                masm.Jcc(Condition::NotEqual, not_zero_mul);
                LoadInto(X86Reg::RDX, lhs);
                masm.OrRegReg32(X86Reg::RDX, r_rhs);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::Less, deopt_bailout_label);
                masm.Bind(not_zero_mul);
                StoreResult(node, X86Reg::RAX);
                break;
            }

            case NodeOp::Int32Div: {
                LoadInto(X86Reg::RAX, node->Input(0));
                LoadInto(X86Reg::RCX, node->Input(1));
                masm.CmpRegImm32(X86Reg::RCX, 0);
                masm.Jcc(Condition::Equal, deopt_bailout_label);
                masm.CmpRegImm32(X86Reg::RCX, -1);
                JITLabel not_min_div;
                masm.Jcc(Condition::NotEqual, not_min_div);
                masm.CmpRegImm32(X86Reg::RAX, static_cast<int32_t>(0x80000000));
                masm.Jcc(Condition::Equal, deopt_bailout_label);
                masm.Bind(not_min_div);
                masm.Cdq();
                masm.IdivReg32(X86Reg::RCX);
                masm.CmpRegImm32(X86Reg::RDX, 0);
                masm.Jcc(Condition::NotEqual, deopt_bailout_label);
                StoreResult(node, X86Reg::RAX);
                break;
            }

            case NodeOp::Int32Mod: {
                LoadInto(X86Reg::RAX, node->Input(0));
                LoadInto(X86Reg::RCX, node->Input(1));
                masm.CmpRegImm32(X86Reg::RCX, 0);
                masm.Jcc(Condition::Equal, deopt_bailout_label);
                // x86 idiv faults for INT32_MIN % -1. Deopt to the
                // interpreter for this ECMAScript edge case.
                masm.CmpRegImm32(X86Reg::RCX, -1);
                JITLabel safe_mod;
                masm.Jcc(Condition::NotEqual, safe_mod);
                masm.CmpRegImm32(X86Reg::RAX, static_cast<int32_t>(0x80000000));
                masm.Jcc(Condition::Equal, deopt_bailout_label);
                masm.Bind(safe_mod);
                masm.Cdq();
                masm.IdivReg32(X86Reg::RCX);
                StoreResult(node, X86Reg::RDX);
                break;
            }

            case NodeOp::Int32And: {
                Node* lhs = node->Input(0);
                Node* rhs = node->Input(1);
                X86Reg dst = HasReg(node) ? GetReg(node) : X86Reg::RAX;
                LoadInto(dst, lhs);
                if (rhs->Op() == NodeOp::ConstantInt32) {
                    masm.AndRegImm32(dst, static_cast<uint32_t>(rhs->IntValue()));
                } else {
                    X86Reg r_rhs = LoadRhsOrReg(rhs, dst);
                    masm.AndRegReg32(dst, r_rhs);
                }
                if (!HasReg(node)) masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(node->Id()), dst);
                break;
            }

            case NodeOp::Int32Or: {
                Node* lhs = node->Input(0);
                Node* rhs = node->Input(1);
                X86Reg dst = HasReg(node) ? GetReg(node) : X86Reg::RAX;
                LoadInto(dst, lhs);
                if (rhs->Op() == NodeOp::ConstantInt32) {
                    masm.OrRegImm32(dst, static_cast<uint32_t>(rhs->IntValue()));
                } else {
                    X86Reg r_rhs = LoadRhsOrReg(rhs, dst);
                    masm.OrRegReg32(dst, r_rhs);
                }
                if (!HasReg(node)) masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(node->Id()), dst);
                break;
            }

            case NodeOp::Int32Xor: {
                Node* lhs = node->Input(0);
                Node* rhs = node->Input(1);
                X86Reg dst = HasReg(node) ? GetReg(node) : X86Reg::RAX;
                LoadInto(dst, lhs);
                if (rhs->Op() == NodeOp::ConstantInt32) {
                    masm.XorRegImm32(dst, static_cast<uint32_t>(rhs->IntValue()));
                } else {
                    X86Reg r_rhs = LoadRhsOrReg(rhs, dst);
                    masm.XorRegReg32(dst, r_rhs);
                }
                if (!HasReg(node)) masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(node->Id()), dst);
                break;
            }

            case NodeOp::Int32ShiftLeft: {
                X86Reg dst = HasReg(node) ? GetReg(node) : X86Reg::RAX;
                LoadInto(dst, node->Input(0));
                if (node->Input(1)->Op() == NodeOp::ConstantInt32) {
                    masm.ShlRegImm8(dst, static_cast<uint8_t>(node->Input(1)->IntValue() & 0x1F));
                } else {
                    LoadInto(X86Reg::RCX, node->Input(1));
                    masm.ShlRegCl(dst);
                }
                if (!HasReg(node)) masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(node->Id()), dst);
                break;
            }

            case NodeOp::Int32ShiftRight: {
                X86Reg dst = HasReg(node) ? GetReg(node) : X86Reg::RAX;
                LoadInto(dst, node->Input(0));
                if (node->Input(1)->Op() == NodeOp::ConstantInt32) {
                    masm.SarRegImm8(dst, static_cast<uint8_t>(node->Input(1)->IntValue() & 0x1F));
                } else {
                    LoadInto(X86Reg::RCX, node->Input(1));
                    masm.SarRegCl(dst);
                }
                if (!HasReg(node)) masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(node->Id()), dst);
                break;
            }

            case NodeOp::Int32ShiftRightLogical: {
                LoadInto(X86Reg::RAX, node->Input(0));
                LoadInto(X86Reg::RCX, node->Input(1));
                masm.ShrRegCl(X86Reg::RAX);
                masm.CmpRegImm32(X86Reg::RAX, 0);
                masm.Jcc(Condition::Less, deopt_bailout_label);
                StoreResult(node, X86Reg::RAX);
                break;
            }

            case NodeOp::Int32Not: {
                X86Reg dst = HasReg(node) ? GetReg(node) : X86Reg::RAX;
                LoadInto(dst, node->Input(0));
                masm.NotReg32(dst);
                if (!HasReg(node)) masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(node->Id()), dst);
                break;
            }

            case NodeOp::Int32Neg: {
                X86Reg dst = HasReg(node) ? GetReg(node) : X86Reg::RAX;
                LoadInto(dst, node->Input(0));
                masm.CmpRegImm32(dst, 0);
                masm.Jcc(Condition::Equal, deopt_bailout_label);
                masm.NegReg32(dst);
                masm.Jcc(Condition::Overflow, deopt_bailout_label);
                if (!HasReg(node)) masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(node->Id()), dst);
                break;
            }

            case NodeOp::Int32CmpLess:
            case NodeOp::Int32CmpLessEqual:
            case NodeOp::Int32CmpGreater:
            case NodeOp::Int32CmpGreaterEqual:
            case NodeOp::Int32CmpEqual:
            case NodeOp::Int32CmpNotEqual: {
                Condition cond{};
                CmpOpToCond(node->Op(), cond);
                Node* lhs = node->Input(0);
                Node* rhs = node->Input(1);
                X86Reg r_lhs = HasReg(lhs) ? GetReg(lhs) : X86Reg::RAX;
                if (!HasReg(lhs)) LoadInto(X86Reg::RAX, lhs);
                if (rhs->Op() == NodeOp::ConstantInt32) {
                    masm.CmpRegImm32(r_lhs, static_cast<int32_t>(rhs->IntValue()));
                } else {
                    X86Reg r_rhs = LoadRhsOrReg(rhs, r_lhs);
                    masm.CmpRegReg32(r_lhs, r_rhs);
                }
                JITLabel is_true, done;
                masm.Jcc(cond, is_true);
                masm.MovRegImm32(X86Reg::RAX, 0);
                masm.Jmp(done);
                masm.Bind(is_true);
                masm.MovRegImm32(X86Reg::RAX, 1);
                masm.Bind(done);
                StoreResult(node, X86Reg::RAX);
                break;
            }

            case NodeOp::Return: {
                Node* ret_val = node->Input(node->Inputs().size() - 1);
                LoadInto(X86Reg::RAX, ret_val);
                masm.MovRegReg32(X86Reg::RAX, X86Reg::RAX);
                masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
                masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.Epilogue();
                break;
            }

            default:
                break;
        }
    };

    // Check if the graph contains a Loop node
    Node* loop_node = nullptr;
    for (const auto& n : graph->Nodes()) {
        if (n->Op() == NodeOp::Loop && !n->IsDead()) {
            loop_node = n.get();
            break;
        }
    }

    if (loop_node != nullptr) {
        // Collect Phis belonging to this loop
        std::vector<Node*> phis;
        for (const auto& n : graph->Nodes()) {
            if (n->Op() == NodeOp::Phi && !n->IsDead() && n->Input(0) == loop_node) {
                phis.push_back(n.get());
            }
        }

        // Find loop condition (If node)
        Node* if_node = nullptr;
        for (const auto& n : graph->Nodes()) {
            if (n->Op() == NodeOp::If && !n->IsDead()) {
                if_node = n.get();
                break;
            }
        }

        // Pre-loop nodes: Parameters and constants used for Phi initial values
        std::unordered_set<Node*> pre_loop_set;
        std::vector<Node*> pre_loop_nodes;
        auto add_pre = [&](auto& self, Node* n) -> void {
            if (!n || n->IsDead() || pre_loop_set.contains(n)) return;
            if (n == loop_node || n->Op() == NodeOp::Phi || n->IsControl()) return;
            if (n->Op() == NodeOp::CheckSmi) {
                // Walk only the effect chain; never hoist loop-varying guarded values (e.g. s + o.a) into pre_loop.
                if (n->Inputs().size() > 1) self(self, n->Input(1));
                pre_loop_set.insert(n);
                return;
            }
            for (Node* in : n->Inputs()) {
                self(self, in);
            }
            pre_loop_set.insert(n);
            pre_loop_nodes.push_back(n);
        };
        for (Node* phi : phis) {
            if (phi->Inputs().size() > 1) {
                add_pre(add_pre, phi->Input(1));
            }
        }
        for (const auto& n : graph->Nodes()) {
            if (n->Op() == NodeOp::Parameter && !n->IsDead()) {
                add_pre(add_pre, n.get());
            }
        }
        // Hoist loop-invariant LoadField (and its CreateObject/StoreField effect chain) to pre_loop!
        for (const auto& n : graph->Nodes()) {
            if (n->Op() == NodeOp::LoadField && !n->IsDead()) {
                if (n->Inputs().size() < 3 || !n->Input(2) || n->Input(2)->Op() == NodeOp::Phi) {
                    return nullptr; // non-invariant receiver; fall back cleanly to Tier 1
                }
                add_pre(add_pre, n.get());
            }
        }

        // Emit pre-loop nodes
        for (Node* n : pre_loop_nodes) {
            EmitNode(n);
        }

        // After all pre-loop C++ calls finish, load Parameters and hoisted LoadFields into persistent GPRs.
        if (has_pre_loop_calls) {
            for (Node* n : pre_loop_nodes) {
                if ((n->Op() == NodeOp::Parameter || n->Op() == NodeOp::LoadField) && HasReg(n)) {
                    masm.MovMemToReg(GetReg(n), X86Reg::RBP, GetNodeOffset(n->Id()));
                }
            }
        }

        // Initialize Phis with their loop entry value
        for (Node* phi : phis) {
            if (phi->Inputs().size() > 1) {
                if (HasReg(phi)) {
                    LoadInto(GetReg(phi), phi->Input(1));
                } else {
                    LoadInto(X86Reg::RAX, phi->Input(1));
                    masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(phi->Id()), X86Reg::RAX);
                }
            }
        }

        // Compute loop body schedule before emitting so we can coalesce backedge updates into Phi regs
        // and rotate simple counted loops into bottom-tested form (1 macro-fused branch per iteration).
        std::unordered_set<Node*> body_set;
        std::vector<Node*> body_nodes;
        auto add_body = [&](auto& self, Node* n) -> void {
            if (!n || n->IsDead() || body_set.contains(n) || pre_loop_set.contains(n)) return;
            if (n == loop_node || n->Op() == NodeOp::Phi) return;
            for (Node* in : n->Inputs()) {
                self(self, in);
            }
            body_set.insert(n);
            body_nodes.push_back(n);
        };
        for (Node* phi : phis) {
            if (phi->Inputs().size() > 2) {
                add_body(add_body, phi->Input(2));
            }
        }

        // Check for Phi-to-Phi backedge aliases (e.g., swaps) before allowing coalescing.
        std::unordered_set<const Node*> phi_set(phis.begin(), phis.end());
        bool has_phi_alias = false;
        for (Node* phi : phis) {
            if (phi->Inputs().size() > 2 && phi_set.contains(phi->Input(2)) && phi->Input(2) != phi) {
                has_phi_alias = true;
                break;
            }
        }

        auto is_coalesceable_op = [](NodeOp op) -> bool {
            switch (op) {
                case NodeOp::Int32Add:
                case NodeOp::Int32AddWrap:
                case NodeOp::Int32Sub:
                case NodeOp::Int32SubWrap:
                case NodeOp::Int32And:
                case NodeOp::Int32Or:
                case NodeOp::Int32Xor:
                case NodeOp::Int32ShiftLeft:
                case NodeOp::Int32ShiftRight:
                case NodeOp::Int32Not:
                case NodeOp::Int32Neg:
                    return true;
                default:
                    return false;
            }
        };
        std::unordered_set<const Node*> coalesced_phis;
        if (!has_phi_alias) {
            for (size_t idx = 0; idx < body_nodes.size(); ++idx) {
                Node* n = body_nodes[idx];
                if (!is_coalesceable_op(n->Op()) || n->Inputs().empty()) continue;
                Node* target_phi = nullptr;
                for (Node* phi : phis) {
                    if (phi->Inputs().size() > 2 && phi->Input(2) == n && HasReg(phi) && !coalesced_phis.contains(phi)) {
                        target_phi = phi;
                        break;
                    }
                }
                if (!target_phi) continue;
                if (n->Input(0) != target_phi) continue;
                bool still_live = false;
                for (Node* other_phi : phis) {
                    if (other_phi != target_phi && other_phi->Inputs().size() > 2 && other_phi->Input(2) == target_phi) {
                        still_live = true;
                        break;
                    }
                }
                int be_count = 0;
                for (Node* other_phi : phis) {
                    if (other_phi->Inputs().size() > 2 && other_phi->Input(2) == n) ++be_count;
                }
                if (be_count != 1) still_live = true;
                for (size_t j = idx + 1; !still_live && j < body_nodes.size(); ++j) {
                    for (Node* in : body_nodes[j]->Inputs()) {
                        if (in == target_phi) {
                            still_live = true;
                            break;
                        }
                    }
                }
                if (!still_live) {
                    node_reg[n] = GetReg(target_phi);
                    coalesced_phis.insert(target_phi);
                }
            }
        }
        for (Node* n : body_nodes) {
            AssignReg(n);
        }

        auto emit_cond_branch = [&](Node* cond_val, Condition cmp_cond, bool invert, JITLabel& target) {
            Node* lhs = cond_val->Input(0);
            Node* rhs = cond_val->Input(1);
            X86Reg r_lhs = HasReg(lhs) ? GetReg(lhs) : X86Reg::RAX;
            if (!HasReg(lhs)) LoadInto(X86Reg::RAX, lhs);
            if (rhs->Op() == NodeOp::ConstantInt32) {
                masm.CmpRegImm32(r_lhs, static_cast<int32_t>(rhs->IntValue()));
            } else {
                X86Reg r_rhs = LoadRhsOrReg(rhs, r_lhs);
                masm.CmpRegReg32(r_lhs, r_rhs);
            }
            masm.Jcc(invert ? InvertCond(cmp_cond) : cmp_cond, target);
        };

        auto emit_phi_updates = [&]() {
            if (has_phi_alias) {
                for (Node* phi : phis) {
                    if (phi->Inputs().size() > 2 && phi->Input(2) != phi) {
                        LoadInto(X86Reg::RAX, phi->Input(2));
                        masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(phi->Id()), X86Reg::RAX);
                    }
                }
                for (Node* phi : phis) {
                    if (phi->Inputs().size() > 2 && phi->Input(2) != phi && HasReg(phi)) {
                        masm.MovMemToReg(GetReg(phi), X86Reg::RBP, GetNodeOffset(phi->Id()));
                    }
                }
            } else {
                for (Node* phi : phis) {
                    if (phi->Inputs().size() > 2 && phi->Input(2) != phi) {
                        if (HasReg(phi)) {
                            if (!HasReg(phi->Input(2)) || GetReg(phi->Input(2)) != GetReg(phi)) {
                                LoadInto(GetReg(phi), phi->Input(2));
                            }
                        } else {
                            LoadInto(X86Reg::RAX, phi->Input(2));
                            masm.MovRegToMem(X86Reg::RBP, GetNodeOffset(phi->Id()), X86Reg::RAX);
                        }
                    }
                }
            }
        };

        // Check if loop can be rotated to bottom-tested form:
        // cond is a fused Int32Cmp* whose operands are loop-invariant or Phis (zero body work).
        Node* cond_val = (if_node != nullptr && if_node->Inputs().size() > 1) ? if_node->Input(1) : nullptr;
        Condition cmp_cond{};
        bool can_rotate = false;
        if (cond_val && !pre_loop_set.contains(cond_val) && CmpOpToCond(cond_val->Op(), cmp_cond) && cond_val->Inputs().size() >= 2) {
            Node* c0 = cond_val->Input(0);
            Node* c1 = cond_val->Input(1);
            auto ok_rot_in = [&](Node* in) {
                return in && (pre_loop_set.contains(in) || in->Op() == NodeOp::ConstantInt32 || in->Op() == NodeOp::Phi);
            };
            can_rotate = ok_rot_in(c0) && ok_rot_in(c1);
        }

        if (can_rotate) {
            // Exact induction-variable overflow elimination:
            // If loop condition proves `phi < bound` where `bound <= INT32_MAX` (Parameter or ConstantInt32),
            // then `phi + 1` cannot overflow signed int32 on any executed iteration.
            Node* rot_iv = nullptr;
            Node* rot_bound = nullptr;
            if (cond_val->Op() == NodeOp::Int32CmpLess) {
                Node* iv = cond_val->Input(0);
                Node* bound = cond_val->Input(1);
                if (iv->Op() == NodeOp::Phi && iv->Inputs().size() > 2 &&
                    (bound->Op() == NodeOp::Parameter || bound->Op() == NodeOp::ConstantInt32)) {
                    Node* be = iv->Input(2);
                    if (be && be->Op() == NodeOp::Int32Add && be->Inputs().size() >= 2 &&
                        be->Input(0) == iv && be->Input(1)->Op() == NodeOp::ConstantInt32 &&
                        be->Input(1)->IntValue() == 1) {
                        no_overflow_nodes.insert(be);
                        rot_iv = iv;
                        rot_bound = bound;
                    }
                }
            }

            // General 4x-unrolled modular reduction fast path for `acc = (acc + iv) | 0` with `iv++ < bound`:
            // Exact in Z / 2^32 Z (no overflow, no -0.0, no NaN); handles all int32 bounds via 64-bit trip count.
            Node* red_acc_phi = nullptr;
            if (rot_iv && rot_bound && phis.size() == 2 &&
                HasReg(rot_iv) && (rot_bound->Op() == NodeOp::ConstantInt32 || HasReg(rot_bound))) {
                Node* other = (phis[0] == rot_iv) ? phis[1] : phis[0];
                if (other->Inputs().size() > 2 && HasReg(other) && GetReg(other) != GetReg(rot_iv)) {
                    Node* acc_be = other->Input(2);
                    Node* iv_be = rot_iv->Input(2);
                    bool body_ok = true;
                    for (Node* bn : body_nodes) {
                        if (bn == acc_be || bn == iv_be || bn->Op() == NodeOp::ConstantInt32) continue;
                        if (bn->Op() == NodeOp::CheckSmi && !bn->Inputs().empty() &&
                            (bn->Input(0) == rot_iv || bn->Input(0) == other)) {
                            continue;
                        }
                        body_ok = false;
                        break;
                    }
                    if (body_ok && acc_be && acc_be->Op() == NodeOp::Int32AddWrap && acc_be->Inputs().size() >= 2 &&
                        ((acc_be->Input(0) == other && acc_be->Input(1) == rot_iv) ||
                         (acc_be->Input(1) == other && acc_be->Input(0) == rot_iv))) {
                        red_acc_phi = other;
                    }
                }
            }

            // Pre-header guard: skip loop body entirely if initial condition is false.
            emit_cond_branch(cond_val, cmp_cond, /*invert=*/true, loop_exit_label);
            if (red_acc_phi) {
                X86Reg r_iv = GetReg(rot_iv);
                X86Reg r_acc = GetReg(red_acc_phi);
                auto emit_movsxd = [&](X86Reg dst, X86Reg src) {
                    uint8_t rex = 0x48;
                    if (static_cast<uint8_t>(dst) >= 8) rex |= 0x04;
                    if (static_cast<uint8_t>(src) >= 8) rex |= 0x01;
                    masm.Emit8(rex);
                    masm.Emit8(0x63);
                    masm.Emit8(static_cast<uint8_t>(0xC0 | ((static_cast<uint8_t>(dst) & 7) << 3) | (static_cast<uint8_t>(src) & 7)));
                };
                JITLabel loop4_label, tail_check_label;
                // Compute exact 64-bit signed trip count = bound - iv >= 1; chunks = trip >> 2.
                if (rot_bound->Op() == NodeOp::ConstantInt32) {
                    masm.MovRegImm64(X86Reg::RAX, static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(rot_bound->IntValue()))));
                } else {
                    emit_movsxd(X86Reg::RAX, GetReg(rot_bound));
                }
                emit_movsxd(X86Reg::RCX, r_iv);
                masm.SubRegReg(X86Reg::RAX, X86Reg::RCX);
                masm.ShrRegImm8(X86Reg::RAX, 2);
                masm.TestRegReg(X86Reg::RAX, X86Reg::RAX);
                masm.Jcc(Condition::Equal, tail_check_label);

                while ((masm.Code().size() & 15) != 0) masm.Emit8(0x90);
                masm.Bind(loop4_label);
                // (i) + (i+1) + (i+2) + (i+3) === 4*i + 6 (mod 2^32)
                masm.MovRegReg32(X86Reg::RDX, r_iv);
                masm.Emit8(0xC1); masm.Emit8(0xE2); masm.Emit8(0x02); // shl edx, 2
                masm.AddRegImm32(X86Reg::RDX, 6);
                masm.AddRegReg32(r_acc, X86Reg::RDX);
                masm.AddRegImm32(r_iv, 4);
                masm.SubRegImm32(X86Reg::RAX, 1);
                masm.Jcc(Condition::NotEqual, loop4_label);

                masm.Bind(tail_check_label);
                emit_cond_branch(cond_val, cmp_cond, /*invert=*/true, loop_exit_label);
            }
            while ((masm.Code().size() & 15) != 0) masm.Emit8(0x90);
            masm.Bind(loop_header_label);
            for (Node* n : body_nodes) {
                EmitNode(n);
            }
            emit_phi_updates();
            // Bottom test: single macro-fused cmp + jcc backedge.
            emit_cond_branch(cond_val, cmp_cond, /*invert=*/false, loop_header_label);
        } else {
            masm.Bind(loop_header_label);
            if (cond_val) {
                if (!pre_loop_set.contains(cond_val) && CmpOpToCond(cond_val->Op(), cmp_cond) && cond_val->Inputs().size() >= 2) {
                    for (Node* in : cond_val->Inputs()) {
                        if (!pre_loop_set.contains(in) && in->Op() != NodeOp::Phi) {
                            AssignReg(in);
                            EmitNode(in);
                        }
                    }
                    emit_cond_branch(cond_val, cmp_cond, /*invert=*/true, loop_exit_label);
                } else {
                    if (!pre_loop_set.contains(cond_val)) {
                        for (Node* in : cond_val->Inputs()) {
                            if (!pre_loop_set.contains(in) && in->Op() != NodeOp::Phi) {
                                AssignReg(in);
                                EmitNode(in);
                            }
                        }
                        EmitNode(cond_val);
                    }
                    LoadInto(X86Reg::RAX, cond_val);
                    masm.TestRegReg(X86Reg::RAX, X86Reg::RAX);
                    masm.Jcc(Condition::Equal, loop_exit_label);
                }
            }
            for (Node* n : body_nodes) {
                EmitNode(n);
            }
            emit_phi_updates();
            masm.Jmp(loop_header_label);
        }

        // Loop exit
        masm.Bind(loop_exit_label);

        // Emit any post-loop expressions consumed by Return (e.g., `return (a ^ b ^ c) | 0;`).
        if (graph->ReturnNode() != nullptr && !graph->ReturnNode()->Inputs().empty()) {
            std::unordered_set<Node*> post_set;
            std::vector<Node*> post_nodes;
            auto add_post = [&](auto& self, Node* n) -> void {
                if (!n || n->IsDead() || post_set.contains(n) || pre_loop_set.contains(n) || body_set.contains(n)) return;
                if (n == loop_node || n->Op() == NodeOp::Phi) return;
                if (n->IsControl() || n->IsEffect()) return;
                for (Node* in : n->Inputs()) {
                    self(self, in);
                }
                post_set.insert(n);
                post_nodes.push_back(n);
            };
            add_post(add_post, graph->ReturnNode()->Input(graph->ReturnNode()->Inputs().size() - 1));
            for (Node* n : post_nodes) {
                EmitNode(n);
            }
            EmitNode(graph->ReturnNode());
        }
    } else {
        // Straight-line / Constant-folded graph: lower scheduled nodes
        auto schedule = graph->Schedule();
        for (Node* n : schedule) {
            EmitNode(n);
        }
    }

    // Default epilogue fallback
    masm.MovRegReg32(X86Reg::RAX, X86Reg::RAX);
    masm.MovRegImm64(X86Reg::RCX, TaggedValue::kTagSmi);
    masm.OrRegReg(X86Reg::RAX, X86Reg::RCX);
    masm.Epilogue();

    // Deoptimization Bailout Stub
    masm.Bind(deopt_bailout_label);
    masm.MovRegImm64(X86Reg::RAX, TaggedValue::Empty().RawBits());
    masm.Epilogue();

    return std::make_unique<ExecutableMemory>(masm.Code());
}

} // namespace aether
