#include "aether/optimizing_jit.h"
#include "aether/baseline_jit.h"
#include "aether/heap_object.h"
#include <iostream>
#include <unordered_set>
#include <unordered_map>
#include <limits>

extern "C" uint64_t Aether_JIT_CreateObject();
extern "C" uint64_t Aether_JIT_LdaNamed(const aether::BytecodeArray* bc, uint64_t obj_raw, uint32_t name_and_slot);
extern "C" uint64_t Aether_JIT_StaNamed(const aether::BytecodeArray* bc, uint64_t obj_raw, uint32_t name_and_slot, uint64_t val_raw);
extern "C" void* Aether_JIT_CurrentEnv();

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

} // namespace

bool OptimizingJIT::CanCompile(const BytecodeArray& bytecode) {
    SelfRecPlan rec_plan;
    if (MatchSelfRecursiveInt32(bytecode, rec_plan)) {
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
                    }
                }
            }
            // Pre-header guard: skip loop body entirely if initial condition is false.
            emit_cond_branch(cond_val, cmp_cond, /*invert=*/true, loop_exit_label);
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
