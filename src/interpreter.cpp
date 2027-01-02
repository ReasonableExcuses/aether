#include "aether/interpreter.h"
#include "aether/baseline_jit.h"
#include "aether/optimizing_jit.h"
#include "aether/background_compiler.h"
#include "aether/runtime.h"
#include "aether/typed_array.h"
#include "aether/options.h"
#include <cmath>
#include <stdexcept>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

extern "C" std::atomic<uint64_t> g_proto_attr_epoch;
extern "C" void Aether_BumpProtoAttrEpoch() noexcept;

extern "C" uint32_t Aether_GetActiveJITCallDepth() noexcept;

namespace aether {

namespace {
thread_local LexicalEnvironment* g_jit_current_env = nullptr;
thread_local uint64_t g_jit_current_this = 0;
thread_local uint32_t g_active_jit_call_depth = 0;

struct ActiveJITCallGuard {
    ActiveJITCallGuard() noexcept { ++g_active_jit_call_depth; }
    ~ActiveJITCallGuard() noexcept { --g_active_jit_call_depth; }
};
} // namespace

extern "C" uint32_t Aether_GetActiveJITCallDepth() noexcept {
    return aether::g_active_jit_call_depth;
}

namespace {

struct ProtoCleanEntry {
    const void* slot{nullptr};      // offset 0
    const void* obj_shape{nullptr}; // offset 8
    const void* p1_shape{nullptr};  // offset 16
    const void* p2_shape{nullptr};  // offset 24
    uint64_t epoch{0};              // offset 32
};
thread_local ProtoCleanEntry g_proto_clean_table[512];

struct GlobalICEntry {
    const uint64_t* name_cell{nullptr}; // offset 0
    const void* g_shape{nullptr};       // offset 8
    uint32_t slot{0};                   // offset 16
    uint8_t in_obj{0};                  // offset 20
    uint8_t pad[3]{0, 0, 0};            // offset 21
    const void* realm_ptr{nullptr};     // offset 24
};
thread_local GlobalICEntry g_global_ic_table[256];
} // namespace

extern "C" void* Aether_JIT_GetGlobalICTable() {
    return g_global_ic_table;
}

extern "C" void Aether_JIT_ClearGlobalICTable() noexcept {
    std::memset(g_global_ic_table, 0, sizeof(g_global_ic_table));
}

extern "C" const void* Aether_JIT_GetGlobalObjectSlot() {
    Realm* realm = Realm::Current();
    return realm ? realm->GetGlobalObjectSlot() : nullptr;
}

extern "C" const void* Aether_JIT_GetCurrentRealmPtr() {
    return Realm::Current();
}

extern "C" void* Aether_JIT_GetProtoCleanTable() {
    return g_proto_clean_table;
}

extern "C" const void* Aether_JIT_GetProtoAttrEpochPtr() {
    return &g_proto_attr_epoch;
}

extern "C" const uint64_t* Aether_JIT_GetMathSqrtSlot() {
    Realm* realm = Realm::Current();
    return realm ? realm->GetMathSqrtTaggedSlot() : nullptr;
}

extern "C" const uint64_t* Aether_JIT_GetArrayPushSlot() {
    Realm* realm = Realm::Current();
    return realm ? realm->GetArrayPushTaggedSlot() : nullptr;
}

extern "C" void* Aether_JIT_GetFastAllocState() {
    if (IsolateHeap* h = IsolateHeap::Current()) {
        return &h->GetFastAllocState();
    }
    return nullptr;
}

extern "C" void* Aether_JIT_CurrentEnv() {
    return g_jit_current_env;
}

extern "C" void* Aether_JIT_CurrentEnvPtr() {
    return &g_jit_current_env;
}

extern "C" uint64_t Aether_JIT_CurrentThis() {
    return g_jit_current_this;
}

Shape* Interpreter::GetRootShape() {
    if (Realm* realm = Realm::Current()) {
        if (Shape* rs = realm->GetRootShape()) {
            return rs;
        }
    }
    if (!root_shape_) {
        root_shape_ = std::make_unique<Shape>(0, nullptr, "", TaggedValue::Null());
    }
    return root_shape_.get();
}

extern "C" uint64_t Aether_JIT_TryPromoteTier2(const BytecodeArray* bc) {
    if (!bc || Options::Get().interpreter_only || Options::Get().always_baseline) return 0;
    if (bc->GetTier2SharedCode()) return 1;
    if (!OptimizingJIT::CanCompile(*bc)) return 0;
    if (BackgroundCompiler::IsEnabled() && BackgroundCompiler::Current()) {
        if (bc->TryBeginTier2Compilation()) {
            Interpreter* interp = Interpreter::Current();
            auto fb_snap = interp ? interp->GetFeedbackVector().Snapshot() : nullptr;
            BackgroundCompiler::Current()->Enqueue(*bc, fb_snap.get());
        }
        return 0;
    }
    Interpreter* interp = Interpreter::Current();
    auto opt_code = OptimizingJIT::Compile(*bc, interp ? &interp->GetFeedbackVector() : nullptr);
    if (!opt_code) return 0;
    bc->SetTier2Code(std::move(opt_code));
    return 1;
}

extern "C" uint64_t Aether_JIT_CheckCleanProtoForKeys(const BytecodeArray* bc, const uint16_t* name_indices, uint32_t count) {
    Realm* realm = Realm::Current();
    if (!bc || !realm) return 0;
    JSObject* proto = realm->GetObjectPrototype();
    while (proto) {
        for (uint32_t i = 0; i < count; ++i) {
            uint16_t idx = name_indices[i];
            if (idx >= bc->Constants().size()) return 0;
            TaggedValue nv = bc->Constants()[idx];
            if (!nv.IsHeapObject() || !nv.AsHeapObject()->IsString()) return 0;
            std::string fallback;
            std::string_view key = GetStringViewOrUtf8(static_cast<JSString*>(nv.AsHeapObject()), fallback);
            if (proto->HasAccessor(key)) return 0;
            if (proto->HasOwnProperty(key) &&
                (proto->IsFrozen() || !(proto->GetOwnPropertyAttributes(key) & PropertyAttributes::Writable))) {
                return 0;
            }
        }
        proto = proto->GetPrototype();
    }
    return 1;
}

extern "C" uint64_t Aether_JIT_LdaCurrentContextSlot(uint32_t slot) {
    if (!g_jit_current_env || slot >= g_jit_current_env->SlotCount()) return TaggedValue::Empty().RawBits();
    return g_jit_current_env->GetSlot(slot).RawBits();
}

extern "C" uint64_t Aether_JIT_StaCurrentContextSlot(uint32_t slot, uint64_t val_raw) {
    if (!g_jit_current_env || slot >= g_jit_current_env->SlotCount()) return 0;
    g_jit_current_env->SetSlot(slot, TaggedValue(val_raw));
    return 1;
}

extern "C" uint64_t Aether_JIT_LdaContextSlot(uint32_t depth, uint32_t slot) {
    LexicalEnvironment* env = g_jit_current_env;
    while (env && depth > 0) {
        env = env->Outer();
        --depth;
    }
    if (!env || slot >= env->SlotCount()) return TaggedValue::Empty().RawBits();
    return env->GetSlot(slot).RawBits();
}

extern "C" uint64_t Aether_JIT_LdaGlobal(const uint64_t* name_cell) {
    Realm* realm = Realm::Current();
    if (!name_cell || !realm || !realm->GetGlobalObject()) {
        return TaggedValue::Empty().RawBits();
    }
    TaggedValue name_val(*name_cell);
    if (!name_val.IsHeapObject() || !name_val.AsHeapObject()->IsString()) return TaggedValue::Empty().RawBits();
    std::string fallback;
    std::string_view name = GetStringViewOrUtf8(static_cast<JSString*>(name_val.AsHeapObject()), fallback);
    auto* g = realm->GetGlobalObject();
    Shape* gs = g->GetShape();
    if (gs && !g->HasAnyAccessorsOrDeleted()) {
        if (const PropertyDescriptor* desc = gs->LookupProperty(name)) {
            TaggedValue v = g->GetFastSlot(desc->slot_index, desc->is_in_object);
            if (!v.IsEmpty()) {
                const size_t ic_idx = (reinterpret_cast<uintptr_t>(name_cell) >> 4) & 255U;
                g_global_ic_table[ic_idx] = GlobalICEntry{
                    name_cell, gs, desc->slot_index, static_cast<uint8_t>(desc->is_in_object ? 1 : 0), {0, 0, 0}, realm
                };
                return v.RawBits();
            }
        }
    }
    if (g->HasNamedProperty(name)) {
        return g->GetNamedProperty(name).RawBits();
    }
    return TaggedValue::Empty().RawBits();
}

extern "C" uint64_t Aether_JIT_Call(uint64_t callee_raw, const uint64_t* args_ptr, uint32_t count) {
    Interpreter* interp = Interpreter::Current();
    if (!interp) return TaggedValue::Empty().RawBits();
    TaggedValue callee(callee_raw);
    if (!callee.IsHeapObject()) return TaggedValue::Empty().RawBits();
    auto* ho = callee.AsHeapObject();
    if (!ho->IsUserFunction()) return TaggedValue::Empty().RawBits();
    auto* fn = static_cast<JSFunction*>(ho);
    const BytecodeArray* bc = fn->GetBytecode();
    if (!bc) return TaggedValue::Empty().RawBits();
    // Fast path: direct Tier 2 / Tier 1 native invoke with caller's stack args (zero mutex / refcount / vector malloc / Execute() frame).
    if (!Options::Get().interpreter_only && count <= 16 && !fn->IsArrow() && !fn->IsAsync() && !fn->IsGenerator()) {
        const auto* call_args = count ? reinterpret_cast<const TaggedValue*>(args_ptr) : nullptr;
        uint64_t eff_this = (!bc->IsStrict() && Realm::Current() && Realm::Current()->GetGlobalObject())
            ? TaggedValue::FromHeapObject(Realm::Current()->GetGlobalObject()).RawBits()
            : TaggedValue::Undefined().RawBits();
        auto invoke_code = [&](const ExecutableMemory* code_obj) -> TaggedValue {
            ActiveJITCallGuard jit_guard;
            LexicalEnvironment* prev_env = g_jit_current_env;
            uint64_t prev_this = g_jit_current_this;
            if (fn->GetEnvironment()) g_jit_current_env = fn->GetEnvironment();
            g_jit_current_this = eff_this;
            TaggedValue ret = BaselineJIT::InvokeWithThis(*code_obj, call_args, count, eff_this);
            g_jit_current_env = prev_env;
            g_jit_current_this = prev_this;
            return ret;
        };
        if (const ExecutableMemory* t2 = bc->GetTier2RawCode()) {
            TaggedValue ret = invoke_code(t2);
            if (!ret.IsEmpty() && !interp->HasPendingException()) return ret.RawBits();
            if (interp->HasPendingException()) return TaggedValue::Empty().RawBits();
        }
        if (const ExecutableMemory* t1 = bc->GetTier1RawCode()) {
            TaggedValue ret = invoke_code(t1);
            if (!ret.IsEmpty() && !interp->HasPendingException()) return ret.RawBits();
            if (interp->HasPendingException()) return TaggedValue::Empty().RawBits();
        }
    }
    std::vector<TaggedValue> args;
    args.reserve(count);
    for (uint32_t i = 0; i < count; ++i) args.emplace_back(args_ptr[i]);
    TaggedValue res = interp->Execute(*bc, args, TaggedValue::Undefined(), fn->GetEnvironment());
    if (interp->HasPendingException()) return TaggedValue::Empty().RawBits();
    return res.RawBits();
}

extern "C" uint64_t Aether_JIT_Construct(uint64_t ctor_raw, const uint64_t* args_ptr, uint32_t count) {
    Interpreter* interp = Interpreter::Current();
    if (!interp) return TaggedValue::Empty().RawBits();
    TaggedValue ctor_val(ctor_raw);
    if (!ctor_val.IsHeapObject() || !ctor_val.AsHeapObject()->IsUserFunction()) return TaggedValue::Empty().RawBits();
    auto* ctor_fn = static_cast<JSFunction*>(ctor_val.AsHeapObject());
    const BytecodeArray* ctor_bc = ctor_fn->GetBytecode();
    if (!ctor_bc || ctor_fn->IsArrow() || ctor_fn->IsAsync() || ctor_fn->IsGenerator() || ctor_fn->HasInstanceFields()) {
        return TaggedValue::Empty().RawBits();
    }
    if (count > 16) return TaggedValue::Empty().RawBits();
    JSObject* proto = ctor_fn->GetOrCreateConstructorPrototype();
    JSObject* target_proto = proto;
    if (!target_proto) {
        if (Realm* realm = Realm::Current()) target_proto = realm->GetObjectPrototype();
    }
    IsolateHeap* heap_ptr = IsolateHeap::Current();
    Shape* root_shape = interp->GetRootShape();
    JSObject* instance = heap_ptr ? heap_ptr->TryFastAllocJSObject(root_shape, target_proto) : nullptr;
    if (AETHER_UNLIKELY(!instance)) {
        instance = AllocateRuntime<JSObject>(root_shape);
        if (target_proto != nullptr) {
            instance->SetInitialPrototype(target_proto);
        }
        if (heap_ptr) {
            if (Realm* realm = Realm::Current()) {
                heap_ptr->RefillFastAlloc(root_shape, realm->GetObjectPrototype(), realm->GetArrayPrototype());
            }
        }
    }
    TaggedValue instance_val = TaggedValue::FromHeapObject(instance);
    if (!Options::Get().interpreter_only) {
        const auto* call_args = count ? reinterpret_cast<const TaggedValue*>(args_ptr) : nullptr;
        auto invoke_ctor = [&](const ExecutableMemory* code_obj) -> TaggedValue {
            ActiveJITCallGuard jit_guard;
            LexicalEnvironment* prev_env = g_jit_current_env;
            uint64_t prev_this = g_jit_current_this;
            if (ctor_fn->GetEnvironment()) g_jit_current_env = ctor_fn->GetEnvironment();
            g_jit_current_this = instance_val.RawBits();
            TaggedValue ret = BaselineJIT::InvokeWithThis(*code_obj, call_args, count, instance_val.RawBits());
            g_jit_current_env = prev_env;
            g_jit_current_this = prev_this;
            return ret;
        };
        if (const ExecutableMemory* t2 = ctor_bc->GetTier2RawCode()) {
            TaggedValue ret = invoke_ctor(t2);
            if (!ret.IsEmpty() && !interp->HasPendingException()) {
                return (ret.IsHeapObject() && ret.AsHeapObject()->IsJSObject()) ? ret.RawBits() : instance_val.RawBits();
            }
            if (interp->HasPendingException()) return TaggedValue::Empty().RawBits();
        }
        if (const ExecutableMemory* t1 = ctor_bc->GetTier1RawCode()) {
            TaggedValue ret = invoke_ctor(t1);
            if (!ret.IsEmpty() && !interp->HasPendingException()) {
                return (ret.IsHeapObject() && ret.AsHeapObject()->IsJSObject()) ? ret.RawBits() : instance_val.RawBits();
            }
            if (interp->HasPendingException()) return TaggedValue::Empty().RawBits();
        }
    }
    std::vector<TaggedValue> args;
    args.reserve(count);
    for (uint32_t i = 0; i < count; ++i) args.emplace_back(args_ptr[i]);
    TaggedValue ret = interp->Execute(*ctor_bc, args, instance_val, ctor_fn->GetEnvironment());
    if (interp->HasPendingException()) return TaggedValue::Empty().RawBits();
    return (ret.IsHeapObject() && ret.AsHeapObject()->IsJSObject()) ? ret.RawBits() : instance_val.RawBits();
}

extern "C" uint64_t Aether_JIT_AddString(uint64_t lhs_raw, uint64_t rhs_raw) {
    TaggedValue lval(lhs_raw);
    TaggedValue rval(rhs_raw);
    const bool l_str = lval.IsHeapObject() && lval.AsHeapObject()->IsString();
    const bool r_str = rval.IsHeapObject() && rval.AsHeapObject()->IsString();
    if (!l_str && !r_str) return TaggedValue::Empty().RawBits();
    if (l_str && r_str) {
        JSString* s1 = static_cast<JSString*>(lval.AsHeapObject());
        JSString* s2 = static_cast<JSString*>(rval.AsHeapObject());
        const uint64_t total = static_cast<uint64_t>(s1->Length()) + s2->Length();
        if (AETHER_UNLIKELY(total > kMaxStringLength)) {
            return TaggedValue::Empty().RawBits();
        }
        if (total > 14 && s1->Length() > 0 && s2->Length() > 0) {
            if (IsolateHeap* h = IsolateHeap::Current()) {
                if (JSString* cons = h->TryFastAllocJSStringCons(s1, s2)) {
                    return TaggedValue::FromHeapObject(cons).RawBits();
                }
                if (Realm* realm = Realm::Current()) {
                    h->RefillFastAlloc(realm->GetRootShape(), realm->GetObjectPrototype(), realm->GetArrayPrototype());
                    if (JSString* cons = h->TryFastAllocJSStringCons(s1, s2)) {
                        return TaggedValue::FromHeapObject(cons).RawBits();
                    }
                }
            }
        }
        return TaggedValue::FromHeapObject(JSString::Concat(s1, s2)).RawBits();
    }
    if (l_str && rval.IsSmi()) {
        JSString* s1 = static_cast<JSString*>(lval.AsHeapObject());
        if (s1->IsLatin1() && s1->Kind() == StringKind::FlatLatin1 && s1->Length() <= 48) {
            char num_buf[16];
            int32_t v = rval.AsSmi();
            uint32_t uv = (v < 0) ? (0U - static_cast<uint32_t>(v)) : static_cast<uint32_t>(v);
            char* p = num_buf + sizeof(num_buf);
            do { *--p = static_cast<char>('0' + (uv % 10)); uv /= 10; } while (uv != 0);
            if (v < 0) *--p = '-';
            uint32_t nlen = static_cast<uint32_t>((num_buf + sizeof(num_buf)) - p);
            uint32_t l1 = static_cast<uint32_t>(s1->Length());
            std::string_view lv = s1->View();
            if (lv.size() == l1) {
                bool all_ascii = true;
                char out_buf[64];
                for (uint32_t i = 0; i < l1; ++i) {
                    if (static_cast<unsigned char>(lv[i]) >= 0x80) { all_ascii = false; break; }
                    out_buf[i] = lv[i];
                }
                if (all_ascii) {
                    std::memcpy(out_buf + l1, p, nlen);
                    const uint32_t total_len = l1 + nlen;
                    if (IsolateHeap* h = IsolateHeap::Current()) {
                        if (JSString* fast_s = h->TryFastAllocJSStringAscii(out_buf, total_len)) {
                            return TaggedValue::FromHeapObject(fast_s).RawBits();
                        }
                        if (Realm* realm = Realm::Current()) {
                            h->RefillFastAlloc(realm->GetRootShape(), realm->GetObjectPrototype(), realm->GetArrayPrototype());
                            if (JSString* fast_s = h->TryFastAllocJSStringAscii(out_buf, total_len)) {
                                return TaggedValue::FromHeapObject(fast_s).RawBits();
                            }
                        }
                    }
                    return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(std::string_view(out_buf, total_len))).RawBits();
                }
            }
        }
        if (AETHER_UNLIKELY(static_cast<uint64_t>(s1->Length()) + 16 > kMaxStringLength)) return TaggedValue::Empty().RawBits();
        char num_buf[16];
        int32_t v = rval.AsSmi();
        uint32_t uv = (v < 0) ? (0U - static_cast<uint32_t>(v)) : static_cast<uint32_t>(v);
        char* p = num_buf + sizeof(num_buf);
        do { *--p = static_cast<char>('0' + (uv % 10)); uv /= 10; } while (uv != 0);
        if (v < 0) *--p = '-';
        JSString* s2 = AllocateRuntime<JSString>(std::string_view(p, static_cast<size_t>((num_buf + sizeof(num_buf)) - p)));
        return TaggedValue::FromHeapObject(JSString::Concat(s1, s2)).RawBits();
    }
    return TaggedValue::Empty().RawBits();
}

extern "C" uint64_t Aether_JIT_CallMethod(uint64_t callee_raw, uint64_t receiver_raw, const uint64_t* args_ptr, uint32_t count) {
    Interpreter* interp = Interpreter::Current();
    if (!interp) return TaggedValue::Empty().RawBits();
    TaggedValue callee(callee_raw);
    TaggedValue receiver(receiver_raw);
    if (!callee.IsHeapObject() || !callee.AsHeapObject()->IsFunction()) return TaggedValue::Empty().RawBits();
    // Fast path: canonical Array.prototype.push / Math.sqrt (zero vector malloc / CallFunction / HandleScope).
    if (AETHER_LIKELY(count == 1)) {
        if (Realm* realm = Realm::Current()) {
            HeapObject* callee_ho = callee.AsHeapObject();
            if (callee_ho == realm->GetMathSqrtFunction()) {
                TaggedValue a0(args_ptr[0]);
                if (AETHER_LIKELY(a0.IsNumber())) {
                    return TaggedValue::FromDouble(std::sqrt(a0.AsNumber())).RawBits();
                }
            } else if (receiver.IsHeapObject() && receiver.AsHeapObject()->IsArray() &&
                       callee_ho == realm->GetArrayPushFunction()) {
                auto* arr = static_cast<JSArray*>(receiver.AsHeapObject());
                if (AETHER_LIKELY(!arr->IsFrozen() && arr->IsExtensible() && !arr->GetExtraData() && arr->Length() < kMaxArrayLength)) {
                    arr->Push(TaggedValue(args_ptr[0]));
                    uint64_t new_len = arr->Length();
                    return (new_len <= 0x7FFFFFFFU)
                        ? TaggedValue::FromSmi(static_cast<int32_t>(new_len)).RawBits()
                        : TaggedValue::FromDouble(static_cast<double>(new_len)).RawBits();
                }
            }
        }
    }
    // Fast path: direct Tier 2 / Tier 1 native invoke for user methods (zero mutex / refcount / vector malloc / Execute() frame).
    if (!Options::Get().interpreter_only && count <= 16 && callee.AsHeapObject()->IsUserFunction() &&
        receiver.IsHeapObject() && receiver.AsHeapObject()->IsJSObject()) {
        auto* fn = static_cast<JSFunction*>(callee.AsHeapObject());
        const BytecodeArray* bc = fn->GetBytecode();
        if (bc && !fn->IsArrow() && !fn->IsAsync() && !fn->IsGenerator()) {
            const auto* call_args = count ? reinterpret_cast<const TaggedValue*>(args_ptr) : nullptr;
            auto invoke_method = [&](const ExecutableMemory* code_obj) -> TaggedValue {
                ActiveJITCallGuard jit_guard;
                LexicalEnvironment* prev_env = g_jit_current_env;
                uint64_t prev_this = g_jit_current_this;
                if (fn->GetEnvironment()) g_jit_current_env = fn->GetEnvironment();
                g_jit_current_this = receiver.RawBits();
                TaggedValue ret = BaselineJIT::InvokeWithThis(*code_obj, call_args, count, receiver.RawBits());
                g_jit_current_env = prev_env;
                g_jit_current_this = prev_this;
                return ret;
            };
            if (const ExecutableMemory* t2 = bc->GetTier2RawCode()) {
                TaggedValue ret = invoke_method(t2);
                if (!ret.IsEmpty() && !interp->HasPendingException()) return ret.RawBits();
                if (interp->HasPendingException()) return TaggedValue::Empty().RawBits();
            }
            if (const ExecutableMemory* t1 = bc->GetTier1RawCode()) {
                TaggedValue ret = invoke_method(t1);
                if (!ret.IsEmpty() && !interp->HasPendingException()) return ret.RawBits();
                if (interp->HasPendingException()) return TaggedValue::Empty().RawBits();
            }
        }
    }
    std::vector<TaggedValue> args;
    args.reserve(count);
    for (uint32_t i = 0; i < count; ++i) args.emplace_back(args_ptr[i]);
    TaggedValue res = CallFunction(callee, receiver, args);
    if (interp->HasPendingException()) return TaggedValue::Empty().RawBits();
    return res.RawBits();
}

extern "C" uint64_t Aether_JIT_CreateObject() {
    Interpreter* interp = Interpreter::Current();
    Realm* realm = Realm::Current();
    Shape* root = interp ? interp->GetRootShape() : (realm ? realm->GetRootShape() : nullptr);
    JSObject* obj_proto = realm ? realm->GetObjectPrototype() : nullptr;
    auto* obj = AllocateRuntime<JSObject>(root);
    if (obj_proto) {
        obj->SetInitialPrototype(obj_proto);
    }
    if (IsolateHeap* h = IsolateHeap::Current(); h && realm) {
        h->RefillFastAlloc(root, obj_proto, realm->GetArrayPrototype());
    }
    return TaggedValue::FromHeapObject(obj).RawBits();
}

extern "C" uint64_t Aether_JIT_CreateEmptyArray() {
    Interpreter* interp = Interpreter::Current();
    Realm* realm = Realm::Current();
    Shape* root = interp ? interp->GetRootShape() : (realm ? realm->GetRootShape() : nullptr);
    JSObject* arr_proto = realm ? realm->GetArrayPrototype() : nullptr;
    auto* arr = AllocateRuntime<JSArray>(root, 0);
    if (arr_proto) {
        arr->SetInitialPrototype(arr_proto);
    }
    if (IsolateHeap* h = IsolateHeap::Current(); h && realm) {
        h->RefillFastAlloc(root, realm->GetObjectPrototype(), arr_proto);
    }
    return TaggedValue::FromHeapObject(arr).RawBits();
}

extern "C" uint64_t Aether_JIT_LdaNamed(const BytecodeArray* bc, uint64_t obj_raw, uint32_t name_and_slot) {
    Interpreter* interp = Interpreter::Current();
    if (!interp || !bc) return TaggedValue::Empty().RawBits();
    const uint16_t name_idx = static_cast<uint16_t>(name_and_slot & 0xFFFFU);
    const uint16_t slot_id = static_cast<uint16_t>((name_and_slot >> 16) & 0xFFFFU);
    TaggedValue obj_val(obj_raw);
    TaggedValue name_val = bc->Constants()[name_idx];
    if (!name_val.IsHeapObject() || !name_val.AsHeapObject()->IsString()) return TaggedValue::Empty().RawBits();
    std::string fallback;
    std::string_view prop_key = GetStringViewOrUtf8(static_cast<JSString*>(name_val.AsHeapObject()), fallback);
    if (!obj_val.IsHeapObject()) return TaggedValue::Empty().RawBits();
    HeapObject* ho = obj_val.AsHeapObject();
    if (ho->IsArray() && prop_key == "length") {
        size_t len = static_cast<JSArray*>(ho)->Length();
        return (len <= 0x7FFFFFFFULL ? TaggedValue::FromSmi(static_cast<int32_t>(len))
                                     : TaggedValue::FromDouble(static_cast<double>(len))).RawBits();
    }
    if (!ho->IsJSObject() || ho->IsProxy()) return TaggedValue::Empty().RawBits();
    auto* js_obj = static_cast<JSObject*>(ho);
    FeedbackSlot& ic_slot = const_cast<BytecodeArray*>(bc)->GetFeedbackVector().GetSlotFast(slot_id);
    Shape* obj_shape = js_obj->GetShape();
    if (obj_shape && ic_slot.state == FeedbackSlot::State::Monomorphic &&
        ic_slot.cached_shape == obj_shape && !js_obj->HasAnyAccessorsOrDeleted()) {
        if (!ic_slot.is_proto_load) {
            TaggedValue v = js_obj->GetFastSlot(ic_slot.cached_slot, ic_slot.cached_in_object);
            if (!v.IsEmpty()) return v.RawBits();
        } else if (ic_slot.target_shape) {
            JSObject* proto = js_obj->GetPrototype();
            if (proto && proto->GetShape() == ic_slot.target_shape && !proto->HasAnyAccessorsOrDeleted()) {
                TaggedValue v = proto->GetFastSlot(ic_slot.cached_slot, ic_slot.cached_in_object);
                if (!v.IsEmpty()) return v.RawBits();
            }
        }
    }
    TaggedValue res = js_obj->GetNamedPropertyWithReceiver(prop_key, obj_val);
    if (interp->HasPendingException()) return TaggedValue::Empty().RawBits();
    if (obj_shape && !js_obj->IsFunction() && !js_obj->HasAnyAccessorsOrDeleted()) {
        if (const PropertyDescriptor* desc = obj_shape->LookupProperty(prop_key)) {
            if (!js_obj->GetFastSlot(desc->slot_index, desc->is_in_object).IsEmpty()) {
                ic_slot.RecordLoadIC(obj_shape, desc->slot_index, desc->is_in_object, nullptr);
            }
        } else if (JSObject* proto = js_obj->GetPrototype()) {
            if (!proto->IsProxy() && !proto->HasAnyAccessorsOrDeleted()) {
                if (Shape* pshape = proto->GetShape()) {
                    if (const PropertyDescriptor* pdesc = pshape->LookupProperty(prop_key)) {
                        if (!proto->GetFastSlot(pdesc->slot_index, pdesc->is_in_object).IsEmpty()) {
                            ic_slot.RecordLoadIC(obj_shape, pdesc->slot_index, pdesc->is_in_object, pshape);
                        }
                    }
                }
            }
        }
    }
    return res.RawBits();
}

extern "C" uint64_t Aether_JIT_StaNamed(const BytecodeArray* bc, uint64_t obj_raw, uint32_t name_and_slot, uint64_t val_raw) {
    Interpreter* interp = Interpreter::Current();
    if (!interp || !bc) return 0;
    const uint16_t name_idx = static_cast<uint16_t>(name_and_slot & 0xFFFFU);
    const uint16_t slot_id = static_cast<uint16_t>((name_and_slot >> 16) & 0xFFFFU);
    TaggedValue obj_val(obj_raw);
    TaggedValue val(val_raw);
    if (!obj_val.IsHeapObject() || !obj_val.AsHeapObject()->IsJSObject() || obj_val.AsHeapObject()->IsProxy()) return 0;
    auto* js_obj = static_cast<JSObject*>(obj_val.AsHeapObject());
    FeedbackSlot& ic_slot = const_cast<BytecodeArray*>(bc)->GetFeedbackVector().GetSlotFast(slot_id);
    Shape* obj_shape = js_obj->GetShape();
    auto is_clean_proto_for_transition = [&](JSObject* proto) -> bool {
        if (!proto) return true;
        if (proto->AccessorCount() != 0) return false;
        JSObject* grand = proto->GetPrototype();
        if (grand && (grand->GetPrototype() != nullptr || grand->AccessorCount() != 0)) return false;
        Shape* p1s = proto->GetShape();
        Shape* p2s = grand ? grand->GetShape() : nullptr;
        const uint64_t cur_epoch = g_proto_attr_epoch.load(std::memory_order_acquire);
        const size_t idx = (reinterpret_cast<uintptr_t>(&ic_slot) >> 5) & 511U;
        ProtoCleanEntry& entry = g_proto_clean_table[idx];
        if (entry.slot == &ic_slot && entry.obj_shape == obj_shape &&
            entry.p1_shape == p1s && entry.p2_shape == p2s && entry.epoch == cur_epoch) {
            return true;
        }
        // Verify neither prototype defines a non-writable property for this key.
        if (grand && bc->Constants().size() > name_idx) {
            TaggedValue nv = bc->Constants()[name_idx];
            if (!nv.IsHeapObject() || !nv.AsHeapObject()->IsString()) return false;
            std::string fb;
            std::string_view k = GetStringViewOrUtf8(static_cast<JSString*>(nv.AsHeapObject()), fb);
            if (p1s && proto->HasOwnProperty(k) &&
                (proto->IsFrozen() || !(proto->GetOwnPropertyAttributes(k) & PropertyAttributes::Writable))) {
                return false;
            }
            if (p2s && grand->HasOwnProperty(k) &&
                (grand->IsFrozen() || !(grand->GetOwnPropertyAttributes(k) & PropertyAttributes::Writable))) {
                return false;
            }
        }
        entry.slot = &ic_slot;
        entry.obj_shape = obj_shape;
        entry.p1_shape = p1s;
        entry.p2_shape = p2s;
        entry.epoch = cur_epoch;
        return true;
    };
    if (ic_slot.state == FeedbackSlot::State::Monomorphic && ic_slot.cached_shape == obj_shape &&
        !js_obj->IsFrozen() && js_obj->IsExtensible()) {
        if (!ic_slot.target_shape) {
            js_obj->SetFastSlot(ic_slot.cached_slot, ic_slot.cached_in_object, val);
            return 1;
        }
        const bool clean_proto = is_clean_proto_for_transition(js_obj->GetPrototype());
        if (!js_obj->IsArray() && !js_obj->IsFunction() && clean_proto && !js_obj->GetExtraData()) {
            if (ic_slot.cached_in_object) {
                js_obj->SetFastSlot(ic_slot.cached_slot, true, val);
                js_obj->SetShape(ic_slot.target_shape);
                return 1;
            }
            const uint32_t ool_idx = ic_slot.cached_slot - Shape::kDefaultInObjectProperties;
            const uint32_t needed_len = ool_idx + 1;
            FixedArray* ool = js_obj->GetOutOfLineSlots();
            if (ool && needed_len <= ool->Capacity()) {
                if (needed_len > ool->Length()) ool->SetLength(needed_len);
                ool->Set(ool_idx, val);
                if (AETHER_UNLIKELY(js_obj->IsOld() && val.IsHeapObject())) RecordWriteBarrier(js_obj, val);
                js_obj->SetShape(ic_slot.target_shape);
                return 1;
            }
            if (!ool && ool_idx < 4 && !js_obj->IsOld()) {
                if (IsolateHeap* h = IsolateHeap::Current()) {
                    if (FixedArray* new_ool = h->TryFastAllocFixedArray(needed_len, 4, TaggedValue::Empty())) {
                        new_ool->Set(ool_idx, val);
                        js_obj->SetOutOfLineSlots(new_ool);
                        js_obj->SetShape(ic_slot.target_shape);
                        return 1;
                    }
                    if (Realm* realm = Realm::Current()) {
                        h->RefillFastAlloc(interp->GetRootShape(), realm->GetObjectPrototype(), realm->GetArrayPrototype());
                    }
                }
            }
            js_obj->PrepareFastSlot(ic_slot.cached_slot, false);
            js_obj->GetOutOfLineSlots()->Set(ool_idx, val);
            if (AETHER_UNLIKELY(js_obj->IsOld() && val.IsHeapObject())) RecordWriteBarrier(js_obj, val);
            js_obj->SetShape(ic_slot.target_shape);
            return 1;
        }
    }
    TaggedValue name_val = bc->Constants()[name_idx];
    if (!name_val.IsHeapObject() || !name_val.AsHeapObject()->IsString()) return 0;
    std::string fallback;
    std::string_view prop_key = GetStringViewOrUtf8(static_cast<JSString*>(name_val.AsHeapObject()), fallback);
    const bool can_cache_transition = obj_shape && !js_obj->IsArray() && !js_obj->IsFunction() &&
                                      !js_obj->IsFrozen() && js_obj->IsExtensible() && !js_obj->GetExtraData();
    uint32_t next_sid = Realm::Current() ? Realm::Current()->NextShapeId() : 10000;
    js_obj->SetNamedProperty(prop_key, val, next_sid);
    if (Realm::Current()) Realm::Current()->NextShapeId() = next_sid;
    if (interp->HasPendingException()) return 0;
    Shape* new_shape = js_obj->GetShape();
    if (new_shape) {
        if (const PropertyDescriptor* desc = new_shape->LookupProperty(prop_key)) {
            ic_slot.state = FeedbackSlot::State::Monomorphic;
            if (can_cache_transition && new_shape != obj_shape && new_shape->Parent() == obj_shape &&
                desc->slot_index == obj_shape->PropertyCount()) {
                ic_slot.cached_shape = obj_shape;
                ic_slot.target_shape = new_shape;
            } else {
                ic_slot.cached_shape = new_shape;
                ic_slot.target_shape = nullptr;
            }
            ic_slot.cached_slot = desc->slot_index;
            ic_slot.cached_in_object = desc->is_in_object;
        }
    }
    return 1;
}

extern "C" uint64_t Aether_JIT_LdaKeyed(uint64_t obj_raw, uint64_t key_raw) {
    TaggedValue obj_val(obj_raw);
    TaggedValue key_val(key_raw);
    if (AETHER_LIKELY(obj_val.IsHeapObject() && obj_val.AsHeapObject()->IsArray() && key_val.IsSmi())) {
        int32_t idx = key_val.AsSmi();
        auto* arr = static_cast<JSArray*>(obj_val.AsHeapObject());
        if (AETHER_LIKELY(idx >= 0 && static_cast<size_t>(idx) < arr->Length())) {
            return arr->GetElement(static_cast<size_t>(idx)).RawBits();
        }
    }
    return TaggedValue::Empty().RawBits();
}

extern "C" uint64_t Aether_JIT_StaKeyed(uint64_t obj_raw, uint64_t key_raw, uint64_t val_raw) {
    TaggedValue obj_val(obj_raw);
    TaggedValue key_val(key_raw);
    TaggedValue val(val_raw);
    if (AETHER_LIKELY(obj_val.IsHeapObject() && obj_val.AsHeapObject()->IsArray() && key_val.IsSmi())) {
        auto* arr = static_cast<JSArray*>(obj_val.AsHeapObject());
        int32_t idx = key_val.AsSmi();
        if (AETHER_LIKELY(idx >= 0 && !arr->IsFrozen() && !arr->GetExtraData())) {
            arr->SetElement(static_cast<size_t>(idx), val);
            return 1;
        }
    }
    return 0;
}

namespace {
IsolateHeap& ExecutionHeap() {
    auto* heap = IsolateHeap::Current();
    return heap ? *heap : IsolateHeap::RuntimeFallbackHeap();
}

inline void GetThreadStackLimits(uintptr_t* out_low, uintptr_t* out_high) {
#if defined(_WIN32)
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    *out_low = static_cast<uintptr_t>(low);
    *out_high = static_cast<uintptr_t>(high);
#elif defined(__linux__)
    static thread_local uintptr_t cached_low = 0;
    static thread_local uintptr_t cached_high = 0;
    if (AETHER_UNLIKELY(!cached_high)) {
        pthread_attr_t attr;
        if (pthread_getattr_np(pthread_self(), &attr) == 0) {
            void* stackaddr = nullptr;
            size_t stacksize = 0;
            pthread_attr_getstack(&attr, &stackaddr, &stacksize);
            pthread_attr_destroy(&attr);
            cached_low = reinterpret_cast<uintptr_t>(stackaddr);
            cached_high = cached_low + stacksize;
        }
    }
    *out_low = cached_low;
    *out_high = cached_high;
#elif defined(__APPLE__)
    static thread_local uintptr_t cached_low = 0;
    static thread_local uintptr_t cached_high = 0;
    if (AETHER_UNLIKELY(!cached_high)) {
        pthread_t self = pthread_self();
        void* stackaddr = pthread_get_stackaddr_np(self);
        size_t stacksize = pthread_get_stacksize_np(self);
        cached_high = reinterpret_cast<uintptr_t>(stackaddr);
        cached_low = cached_high - stacksize;
    }
    *out_low = cached_low;
    *out_high = cached_high;
#else
    *out_low = 0;
    *out_high = 0;
#endif
}

// Shared by all interpreters on the thread, including native callbacks that
// reenter with another interpreter. Check before entering the large opcode loop.
struct NativeStackGuard {
    static inline thread_local uintptr_t origin = 0;
    uintptr_t previous;
    bool exhausted;
    explicit NativeStackGuard(const void* marker) : previous(origin), exhausted(false) {
#if defined(__GNUC__) || defined(__clang__)
        const auto current = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
#else
        const auto current = reinterpret_cast<uintptr_t>(marker);
#endif
        (void)marker;
        if (!origin) origin = current;
        const auto consumed = current > origin ? current - origin : origin - current;

        // If an explicit stack size limit is configured via Options (--stack-size=N), enforce it
        if (Options::Get().stack_size_kb > 0) {
            size_t limit = Options::Get().stack_size_kb * 1024;
            if (consumed >= limit) {
                exhausted = true;
                return;
            }
        }

        // Real OS stack headroom check
        uintptr_t low = 0, high = 0;
        GetThreadStackLimits(&low, &high);
        if (low != 0 && high != 0 && current >= low && current <= high) {
#if defined(AETHER_SANITIZE_ACTIVE) || defined(__SANITIZE_ADDRESS__) || defined(_MSVC_SANITIZE_ADDRESS)
#if defined(_WIN32)
            constexpr uintptr_t kHeadroom = 256 * 1024;  // 256 KB on Windows under ASan
#else
            constexpr uintptr_t kHeadroom = 1024 * 1024; // 1 MB on Linux/macOS under ASan/TSan
#endif
#else
#if defined(_WIN32)
            constexpr uintptr_t kHeadroom = 64 * 1024;   // 64 KB on Windows release
#else
            constexpr uintptr_t kHeadroom = 128 * 1024;  // 128 KB on Linux/macOS release
#endif
#endif
            if (current - low < kHeadroom) {
                exhausted = true;
                return;
            }
        } else {
            // Fallback budget if OS stack bounds cannot be determined
#if defined(AETHER_SANITIZE_ACTIVE) || defined(__SANITIZE_ADDRESS__) || defined(_MSVC_SANITIZE_ADDRESS)
            constexpr size_t kFallbackBudget = 1024 * 1024;
#else
            constexpr size_t kFallbackBudget = 256 * 1024;
#endif
            if (consumed >= kFallbackBudget) {
                exhausted = true;
            }
        }
    }
    ~NativeStackGuard() { origin = previous; }
};

struct ValueRestore {
    TaggedValue& slot;
    TaggedValue saved;
    explicit ValueRestore(TaggedValue& value) : slot(value), saved(value) {}
    ~ValueRestore() { slot = saved; }
};

struct InstructionRootsGuard {
    HandleScope*& slot;
    HandleScope* previous;
    InstructionRootsGuard(HandleScope*& slot, HandleScope& roots) : slot(slot), previous(slot) { slot = &roots; }
    ~InstructionRootsGuard() { slot = previous; }
};
} // namespace

void Interpreter::UnregisterRoots() noexcept {
    if (!root_heap_) return;
    for (auto* root : {&acc_, &current_new_target_, &pending_exception_,
                      &last_environment_root_, &resource_exception_, &stack_exception_, &last_result_}) {
        root_heap_->UnregisterExtraRoot(root);
    }
    root_heap_ = nullptr;
}

Interpreter::~Interpreter() {
    UnregisterRoots();
}

void Interpreter::EnsureRoots() {
    if (root_heap_) {
        assert(root_heap_ == &ExecutionHeap() && "Interpreter belongs to one isolate");
        return;
    }
    auto& heap = ExecutionHeap();
    TaggedValue* roots[] = {&acc_, &current_new_target_, &pending_exception_,
                           &last_environment_root_, &resource_exception_, &stack_exception_, &last_result_};
    size_t registered = 0;
    try {
        for (auto* root : roots) { heap.RegisterExtraRoot(root); ++registered; }
    } catch (...) {
        while (registered) heap.UnregisterExtraRoot(roots[--registered]);
        throw;
    }
    root_heap_ = &heap;
}

void Interpreter::InitializeResourceExceptions() {
    EnsureRoots();
    NoGCScope no_gc(root_heap_);
    if (resource_exception_.IsUndefined()) {
        resource_exception_ = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("RangeError", "Memory budget exceeded"));
    }
    if (stack_exception_.IsUndefined()) {
        stack_exception_ = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("RangeError", "Maximum call stack size exceeded"));
    }
}

void Interpreter::SetResourceException(TaggedValue exception) {
    EnsureRoots();
    resource_exception_ = exception;
}

void Interpreter::ReportResourceError(std::string_view message) noexcept {
    // Never collect here: the failing native operation may have unpublished
    // temporaries. The emergency object is already rooted and needs no budget.
    try {
        SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("RangeError", message)));
    } catch (...) {
        SetPendingException(resource_exception_);
    }
}

TaggedValue RaiseResourceError(std::string_view message) noexcept {
    if (auto* interpreter = Interpreter::Current()) interpreter->ReportResourceError(message);
    return TaggedValue::Undefined();
}

void Interpreter::IterateRoots(SlotVisitor* visitor) {
    if (!visitor) return;
    visitor->Visit(&acc_);
    visitor->Visit(&current_new_target_);
    visitor->Visit(&pending_exception_);
    visitor->Visit(&last_environment_root_);
    visitor->Visit(&resource_exception_);
    visitor->Visit(&stack_exception_);
    visitor->Visit(&last_result_);
    if (g_jit_current_env) {
        TaggedValue env_val = TaggedValue::FromHeapObject(g_jit_current_env);
        visitor->Visit(&env_val);
        if (env_val.IsHeapObject()) g_jit_current_env = static_cast<LexicalEnvironment*>(env_val.AsHeapObject());
    }
    if (last_lookup_base_) {
        TaggedValue base_val = TaggedValue::FromHeapObject(last_lookup_base_);
        visitor->Visit(&base_val);
        if (base_val.IsHeapObject()) last_lookup_base_ = static_cast<JSObject*>(base_val.AsHeapObject());
    }
    for (auto*& obj : with_stack_) {
        if (obj) {
            TaggedValue val = TaggedValue::FromHeapObject(obj);
            visitor->Visit(&val);
            if (val.IsHeapObject()) obj = static_cast<JSObject*>(val.AsHeapObject());
        }
    }
    for (ExecutionFrame* frame = current_frame_; frame; frame = frame->GetPrevFrame()) {
        const_cast<BytecodeArray&>(frame->GetBytecode()).IterateConstants(visitor);
        TaggedValue this_val = frame->GetThis();
        visitor->Visit(&this_val);
        frame->SetThis(this_val);

        if (frame->GetEnvironment()) {
            TaggedValue env_val = TaggedValue::FromHeapObject(frame->GetEnvironment());
            visitor->Visit(&env_val);
            if (env_val.IsHeapObject()) frame->SetEnvironment(env_val.As<LexicalEnvironment>());
        }

        if (frame->GetGenerator()) {
            TaggedValue gen_val = TaggedValue::FromHeapObject(frame->GetGenerator());
            visitor->Visit(&gen_val);
            if (gen_val.IsHeapObject()) frame->SetGenerator(static_cast<JSGeneratorObject*>(gen_val.AsHeapObject()));
        }

        for (auto& reg : frame->GetRegisters()) {
            visitor->Visit(&reg);
        }
        for (const auto& arg : frame->Args()) {
            TaggedValue arg_copy = arg;
            visitor->Visit(&arg_copy);
        }
        for (auto& handler : frame->Handlers()) {
            if (handler.env) {
                TaggedValue h_env = TaggedValue::FromHeapObject(handler.env);
                visitor->Visit(&h_env);
                if (h_env.IsHeapObject()) handler.env = h_env.As<LexicalEnvironment>();
            }
        }
    }
}

void Interpreter::SnapshotState(HandleScope& roots, const ExecutionFrame* frame) {
    roots.CreateHandle(acc_);
    roots.CreateHandle(current_new_target_);
    roots.CreateHandle(pending_exception_);
    roots.CreateHandle(last_environment_root_);
    roots.CreateHandle(last_lookup_base_);
    for (auto* obj : with_stack_) roots.CreateHandle(obj);
    if (!frame) return;
    roots.CreateHandle(frame->GetThis());
    roots.CreateHandle(frame->GetEnvironment());
    roots.CreateHandle(frame->GetGenerator());
    for (auto value : frame->GetRegisters()) roots.CreateHandle(value);
    for (auto value : frame->Args()) roots.CreateHandle(value);
    for (const auto& handler : frame->Handlers()) roots.CreateHandle(handler.env);
}

TaggedValue Interpreter::PublishResult(TaggedValue result) {
    last_result_ = result;
    return result;
}



static JSBigInt* StringToBigInt(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r' || s.front() == '\f' || s.front() == '\v')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r' || s.back() == '\f' || s.back() == '\v')) {
        s.remove_suffix(1);
    }
    if (s.empty()) return AllocateRuntime<JSBigInt>(0);
    bool is_neg = false;
    if (s.front() == '+') {
        s.remove_prefix(1);
    } else if (s.front() == '-') {
        is_neg = true;
        s.remove_prefix(1);
    }
    if (s.empty()) return nullptr;
    int base = 10;
    if (s.size() >= 2 && s[0] == '0') {
        char prefix = s[1];
        if (prefix == 'x' || prefix == 'X') {
            if (is_neg) return nullptr;
            base = 16;
            s.remove_prefix(2);
        } else if (prefix == 'o' || prefix == 'O') {
            if (is_neg) return nullptr;
            base = 8;
            s.remove_prefix(2);
        } else if (prefix == 'b' || prefix == 'B') {
            if (is_neg) return nullptr;
            base = 2;
            s.remove_prefix(2);
        }
    }
    if (s.empty()) return nullptr;
    for (char c : s) {
        if (base == 10 && (c < '0' || c > '9')) return nullptr;
        else if (base == 16 && !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return nullptr;
        else if (base == 8 && (c < '0' || c > '7')) return nullptr;
        else if (base == 2 && (c != '0' && c != '1')) return nullptr;
    }
    std::string full_str;
    if (is_neg) full_str += '-';
    if (base == 16) full_str += "0x";
    else if (base == 8) full_str += "0o";
    else if (base == 2) full_str += "0b";
    full_str.append(s);
    return AllocateRuntime<JSBigInt>(full_str);
}

static JSBigInt* DoubleToBigInt(double d) {
    if (d == 0.0) return AllocateRuntime<JSBigInt>(0);
    bool is_neg = (d < 0.0);
    d = std::abs(d);
    int exp = 0;
    double mant = std::frexp(d, &exp);
    uint64_t mant_int = static_cast<uint64_t>(mant * 9007199254740992.0); // 2^53
    int shift = exp - 53;
    std::vector<uint32_t> limbs;
    limbs.push_back(static_cast<uint32_t>(mant_int & 0xFFFFFFFFULL));
    limbs.push_back(static_cast<uint32_t>(mant_int >> 32));
    if (shift > 0) {
        int word_shift = shift / 32;
        int bit_shift = shift % 32;
        std::vector<uint32_t> res(word_shift, 0);
        uint64_t carry = 0;
        for (uint32_t l : limbs) {
            uint64_t val = (static_cast<uint64_t>(l) << bit_shift) | carry;
            res.push_back(static_cast<uint32_t>(val & 0xFFFFFFFFULL));
            carry = val >> 32;
        }
        if (carry) res.push_back(static_cast<uint32_t>(carry));
        limbs = std::move(res);
    } else if (shift < 0) {
        int rshift = -shift;
        if (rshift >= 64) {
            limbs.clear();
        } else {
            uint64_t val = mant_int >> rshift;
            limbs.clear();
            limbs.push_back(static_cast<uint32_t>(val & 0xFFFFFFFFULL));
            limbs.push_back(static_cast<uint32_t>(val >> 32));
        }
    }
    return AllocateRuntime<JSBigInt>(is_neg, std::move(limbs));
}

static int CompareBigIntAndNumber(const JSBigInt& bi, double d) {
    if (std::isnan(d)) return 2; // unordered
    if (std::isinf(d)) {
        return (d > 0.0) ? -1 : 1;
    }
    if (d == std::trunc(d)) {
        JSBigInt* bi_d = DoubleToBigInt(d);
        int res = 0;
        if (bi.LessThan(*bi_d)) res = -1;
        else if (bi_d->LessThan(bi)) res = 1;
        return res;
    }
    double d_int = std::trunc(d);
    double d_frac = d - d_int;
    JSBigInt* bi_d = DoubleToBigInt(d_int);
    int res = 0;
    if (bi.LessThan(*bi_d)) res = -1;
    else if (bi_d->LessThan(bi)) res = 1;
    else {
        res = (d_frac > 0.0) ? -1 : 1;
    }
    return res;
}

static inline int32_t ToInt32(TaggedValue v) {
    if (AETHER_LIKELY(v.IsSmi())) return v.AsSmi();
    double d = v.ToDouble();
    if (std::isnan(d) || std::isinf(d) || d == 0.0) return 0;
    d = std::trunc(d);
    double two32 = 4294967296.0;
    double int32_bit = std::fmod(d, two32);
    if (int32_bit < 0.0) int32_bit += two32;
    if (int32_bit >= 2147483648.0) return static_cast<int32_t>(int32_bit - two32);
    return static_cast<int32_t>(int32_bit);
}

static inline uint32_t ToUint32(TaggedValue v) {
    return static_cast<uint32_t>(ToInt32(v));
}

TaggedValue Interpreter::ToPrimitive(TaggedValue input, const char* hint) {
    HandleScope roots(ExecutionHeap());
    roots.CreateHandle(input);
    if (!input.IsHeapObject()) return input;
    HeapObject* ho = input.AsHeapObject();
    if (!ho->IsJSObject() && !ho->IsProxy()) return input;

    std::string prim_key = "@@toPrimitive";
    TaggedValue to_prim_fn;
    if (ho->IsProxy()) {
        to_prim_fn = ProxyGet(static_cast<JSProxy*>(ho), prim_key, input);
    } else {
        to_prim_fn = static_cast<JSObject*>(ho)->GetNamedProperty(prim_key);
    }
    if (has_pending_exception_) return TaggedValue::Undefined();

    if (!to_prim_fn.IsUndefined() && !to_prim_fn.IsNull()) {
        roots.CreateHandle(to_prim_fn);
        if (!to_prim_fn.IsHeapObject() || !to_prim_fn.AsHeapObject()->IsFunction()) {
            SetPendingException(TaggedValue::FromHeapObject(
                AllocateRuntime<JSError>("TypeError", "Symbol.toPrimitive is not a function")));
            return TaggedValue::Undefined();
        }
        TaggedValue hint_val = TaggedValue::FromHeapObject(AllocateRuntime<JSString>(hint));
        TaggedValue res = CallFunction(to_prim_fn, input, {hint_val});
        if (has_pending_exception_) return TaggedValue::Undefined();
        if (!res.IsHeapObject() || (!res.AsHeapObject()->IsJSObject() && !res.AsHeapObject()->IsProxy())) {
            return PublishResult(res);
        }
        SetPendingException(TaggedValue::FromHeapObject(
            AllocateRuntime<JSError>("TypeError", "Cannot convert object to primitive value")));
        return TaggedValue::Undefined();
    }

    const char* first_method = (std::strcmp(hint, "string") == 0) ? "toString" : "valueOf";
    const char* second_method = (std::strcmp(hint, "string") == 0) ? "valueOf" : "toString";

    for (const char* m_name : {first_method, second_method}) {
        TaggedValue method;
        if (ho->IsProxy()) {
            method = ProxyGet(static_cast<JSProxy*>(ho), m_name, input);
        } else {
            method = static_cast<JSObject*>(ho)->GetNamedProperty(m_name);
        }
        if (has_pending_exception_) return TaggedValue::Undefined();
        if (method.IsHeapObject() && method.AsHeapObject()->IsFunction()) {
            roots.CreateHandle(method);
            TaggedValue res = CallFunction(method, input, {});
            if (has_pending_exception_) return TaggedValue::Undefined();
            if (!res.IsHeapObject() || (!res.AsHeapObject()->IsJSObject() && !res.AsHeapObject()->IsProxy())) {
                return PublishResult(res);
            }
        }
    }

    SetPendingException(TaggedValue::FromHeapObject(
        AllocateRuntime<JSError>("TypeError", "Cannot convert object to primitive value")));
    return TaggedValue::Undefined();
}

TaggedValue Interpreter::ToStringOp(TaggedValue val) {
    if (AETHER_LIKELY(val.IsSmi())) {
        char buf[16];
        int32_t v = val.AsSmi();
        uint32_t uv = (v < 0) ? (0U - static_cast<uint32_t>(v)) : static_cast<uint32_t>(v);
        char* p = buf + sizeof(buf);
        do {
            *--p = static_cast<char>('0' + (uv % 10));
            uv /= 10;
        } while (uv != 0);
        if (v < 0) *--p = '-';
        return PublishResult(TaggedValue::FromHeapObject(
            AllocateRuntime<JSString>(std::string_view(p, static_cast<size_t>((buf + sizeof(buf)) - p)))));
    }
    HandleScope roots(ExecutionHeap());
    roots.CreateHandle(val);
    if (val.IsHeapObject()) {
        HeapObject* ho = val.AsHeapObject();
        if (ho->IsString()) return val;
        if (ho->IsSymbol()) {
            SetPendingException(TaggedValue::FromHeapObject(
                AllocateRuntime<JSError>("TypeError", "Cannot convert a Symbol value to a string")));
            return TaggedValue::Undefined();
        }
        if (ho->IsJSObject() || ho->IsProxy()) {
            TaggedValue prim = ToPrimitive(val, "string");
            if (has_pending_exception_) return TaggedValue::Undefined();
            if (prim.IsHeapObject() && prim.AsHeapObject()->IsString()) return prim;
            if (prim.IsHeapObject() && prim.AsHeapObject()->IsSymbol()) {
                SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Cannot convert a Symbol value to a string")));
                return TaggedValue::Undefined();
            }
            return PublishResult(TaggedValue::FromHeapObject(AllocateRuntime<JSString>(prim.ToString())));
        }
    }
    return PublishResult(TaggedValue::FromHeapObject(AllocateRuntime<JSString>(val.ToString())));
}

TaggedValue Interpreter::ToNumeric(TaggedValue val) {
    if (val.IsHeapObject()) {
        HeapObject* ho = val.AsHeapObject();
        if (ho->IsJSObject() || ho->IsProxy()) {
            val = ToPrimitive(val, "number");
            if (has_pending_exception_) return TaggedValue::Undefined();
        }
    }
    if (val.IsBigInt()) {
        return val;
    }
    if (val.IsSymbol()) {
        SetPendingException(TaggedValue::FromHeapObject(
            AllocateRuntime<JSError>("TypeError", "Cannot convert a Symbol value to a number")));
        return TaggedValue::Undefined();
    }
    if (val.IsSmi() || val.IsDouble()) {
        return val;
    }
    return TaggedValue::FromDouble(val.ToDouble());
}

TaggedValue Interpreter::ToPropertyKey(TaggedValue val) {
    if (val.IsHeapObject()) {
        HeapObject* ho = val.AsHeapObject();
        if (ho->IsString() || ho->IsSymbol()) {
            return val;
        }
        TaggedValue prim = ToPrimitive(val, "string");
        if (has_pending_exception_) return TaggedValue::Undefined();
        if (prim.IsHeapObject() && prim.AsHeapObject()->IsSymbol()) {
            return prim;
        }
        return ToStringOp(prim);
    }
    if (val.IsSmi()) {
        return val;
    }
    return ToStringOp(val);
}

Interpreter::RelationalResult Interpreter::AbstractRelationalComparison(TaggedValue x, TaggedValue y, bool left_first) {
    HandleScope roots(ExecutionHeap());
    roots.CreateHandle(x);
    roots.CreateHandle(y);
    TaggedValue px, py;
    if (left_first) {
        px = ToPrimitive(x, "number");
        roots.CreateHandle(px);
        if (has_pending_exception_) return RelationalResult::Undefined;
        py = ToPrimitive(y, "number");
        roots.CreateHandle(py);
        if (has_pending_exception_) return RelationalResult::Undefined;
    } else {
        py = ToPrimitive(y, "number");
        roots.CreateHandle(py);
        if (has_pending_exception_) return RelationalResult::Undefined;
        px = ToPrimitive(x, "number");
        roots.CreateHandle(px);
        if (has_pending_exception_) return RelationalResult::Undefined;
    }

    if (px.IsHeapObject() && px.AsHeapObject()->IsString() &&
        py.IsHeapObject() && py.AsHeapObject()->IsString()) {
        auto* s1 = static_cast<JSString*>(px.AsHeapObject());
        auto* s2 = static_cast<JSString*>(py.AsHeapObject());
        return s1->Compare(s2) < 0 ? RelationalResult::True : RelationalResult::False;
    }

    if (px.IsBigInt() && py.IsHeapObject() && py.AsHeapObject()->IsString()) {
        std::string fallback;
        std::string_view s = GetStringViewOrUtf8(static_cast<JSString*>(py.AsHeapObject()), fallback);
        JSBigInt* ny = StringToBigInt(s);
        if (!ny) return RelationalResult::Undefined;
        auto* bx = static_cast<JSBigInt*>(px.AsHeapObject());
        bool res = bx->LessThan(*ny);
        return res ? RelationalResult::True : RelationalResult::False;
    }

    if (px.IsHeapObject() && px.AsHeapObject()->IsString() && py.IsBigInt()) {
        std::string fallback;
        std::string_view s = GetStringViewOrUtf8(static_cast<JSString*>(px.AsHeapObject()), fallback);
        JSBigInt* nx = StringToBigInt(s);
        if (!nx) return RelationalResult::Undefined;
        auto* by = static_cast<JSBigInt*>(py.AsHeapObject());
        bool res = nx->LessThan(*by);
        return res ? RelationalResult::True : RelationalResult::False;
    }

    TaggedValue nx = ToNumeric(px);
    if (has_pending_exception_) return RelationalResult::Undefined;
    TaggedValue ny = ToNumeric(py);
    if (has_pending_exception_) return RelationalResult::Undefined;

    if (nx.IsBigInt() && ny.IsBigInt()) {
        auto* bx = static_cast<JSBigInt*>(nx.AsHeapObject());
        auto* by = static_cast<JSBigInt*>(ny.AsHeapObject());
        return bx->LessThan(*by) ? RelationalResult::True : RelationalResult::False;
    }

    if (nx.IsBigInt() && !ny.IsBigInt()) {
        auto* bx = static_cast<JSBigInt*>(nx.AsHeapObject());
        double dy = ny.ToDouble();
        int cmp = CompareBigIntAndNumber(*bx, dy);
        if (cmp == 2) return RelationalResult::Undefined;
        return (cmp == -1) ? RelationalResult::True : RelationalResult::False;
    }

    if (!nx.IsBigInt() && ny.IsBigInt()) {
        auto* by = static_cast<JSBigInt*>(ny.AsHeapObject());
        double dx = nx.ToDouble();
        int cmp = CompareBigIntAndNumber(*by, dx);
        if (cmp == 2) return RelationalResult::Undefined;
        return (cmp == 1) ? RelationalResult::True : RelationalResult::False;
    }

    double dx = nx.ToDouble();
    double dy = ny.ToDouble();
    if (std::isnan(dx) || std::isnan(dy)) return RelationalResult::Undefined;
    return (dx < dy) ? RelationalResult::True : RelationalResult::False;
}

bool Interpreter::IsStrictlyEqual(TaggedValue x, TaggedValue y) {
    if (x.IsSmi() && y.IsSmi()) return x.AsSmi() == y.AsSmi();
    if (x.IsNumber() && y.IsNumber()) {
        double d1 = x.ToDouble();
        double d2 = y.ToDouble();
        if (std::isnan(d1) || std::isnan(d2)) return false;
        return d1 == d2;
    }
    if (x.IsBoolean() && y.IsBoolean()) return x.ToBoolean() == y.ToBoolean();
    if (x.IsNull() && y.IsNull()) return true;
    if (x.IsUndefined() && y.IsUndefined()) return true;
    if (x.IsHeapObject() && y.IsHeapObject()) {
        HeapObject* h1 = x.AsHeapObject();
        HeapObject* h2 = y.AsHeapObject();
        if (h1 == h2) return true;
        if (h1->IsString() && h2->IsString()) {
            return static_cast<JSString*>(h1)->Equals(static_cast<JSString*>(h2));
        }
        if (h1->IsBigInt() && h2->IsBigInt()) {
            return static_cast<JSBigInt*>(h1)->Equals(*static_cast<JSBigInt*>(h2));
        }
        if (h1->IsSymbol() && h2->IsSymbol()) {
            return h1 == h2;
        }
        return false;
    }
    return false;
}

bool Interpreter::IsLooselyEqual(TaggedValue x, TaggedValue y) {
    HandleScope roots(ExecutionHeap());
    roots.CreateHandle(x);
    roots.CreateHandle(y);
    // 1. Same type
    if ((x.IsNumber() && y.IsNumber()) ||
        (x.IsBoolean() && y.IsBoolean()) ||
        (x.IsNull() && y.IsNull()) ||
        (x.IsUndefined() && y.IsUndefined()) ||
        (x.IsHeapObject() && y.IsHeapObject() && x.AsHeapObject()->GetType() == y.AsHeapObject()->GetType())) {
        return IsStrictlyEqual(x, y);
    }

    // 2 & 3. null and undefined
    if (x.IsNull() && y.IsUndefined()) return true;
    if (x.IsUndefined() && y.IsNull()) return true;

    // 5 & 6. Number and String
    if (x.IsNumber() && y.IsHeapObject() && y.AsHeapObject()->IsString()) {
        return IsLooselyEqual(x, TaggedValue::FromDouble(y.ToDouble()));
    }
    if (x.IsHeapObject() && x.AsHeapObject()->IsString() && y.IsNumber()) {
        return IsLooselyEqual(TaggedValue::FromDouble(x.ToDouble()), y);
    }

    // 7 & 8. BigInt and String
    if (x.IsBigInt() && y.IsHeapObject() && y.AsHeapObject()->IsString()) {
        std::string fallback;
        std::string_view s = GetStringViewOrUtf8(static_cast<JSString*>(y.AsHeapObject()), fallback);
        JSBigInt* n = StringToBigInt(s);
        if (!n) return false;
        bool res = static_cast<JSBigInt*>(x.AsHeapObject())->Equals(*n);
        return res;
    }
    if (x.IsHeapObject() && x.AsHeapObject()->IsString() && y.IsBigInt()) {
        return IsLooselyEqual(y, x);
    }

    // 9 & 10. Boolean
    if (x.IsBoolean()) {
        return IsLooselyEqual(TaggedValue::FromDouble(x.ToBoolean() ? 1.0 : 0.0), y);
    }
    if (y.IsBoolean()) {
        return IsLooselyEqual(x, TaggedValue::FromDouble(y.ToBoolean() ? 1.0 : 0.0));
    }

    // 11 & 12. Primitive and Object
    auto is_prim = [](TaggedValue v) {
        if (!v.IsHeapObject()) return true;
        auto t = v.AsHeapObject()->GetType();
        return t == HeapObjectType::String || t == HeapObjectType::Symbol || t == HeapObjectType::JSBigInt;
    };
    auto is_obj = [](TaggedValue v) {
        if (!v.IsHeapObject()) return false;
        auto* ho = v.AsHeapObject();
        return ho->IsJSObject() || ho->IsProxy();
    };

    if (is_prim(x) && is_obj(y)) {
        TaggedValue py = ToPrimitive(y, "default");
        if (has_pending_exception_) return false;
        return IsLooselyEqual(x, py);
    }
    if (is_obj(x) && is_prim(y)) {
        TaggedValue px = ToPrimitive(x, "default");
        if (has_pending_exception_) return false;
        return IsLooselyEqual(px, y);
    }

    // 13. BigInt and Number
    if (x.IsBigInt() && y.IsNumber()) {
        double d = y.ToDouble();
        if (std::isnan(d) || std::isinf(d)) return false;
        if (d != std::trunc(d)) return false;
        JSBigInt* bi_d = DoubleToBigInt(d);
        bool eq = static_cast<JSBigInt*>(x.AsHeapObject())->Equals(*bi_d);
        return eq;
    }
    if (x.IsNumber() && y.IsBigInt()) {
        return IsLooselyEqual(y, x);
    }

    return false;
}

TaggedValue Interpreter::Execute(const BytecodeArray& bytecode, const std::vector<TaggedValue>& args, TaggedValue this_val, LexicalEnvironment* env) {
    void* stack_marker = GetCurrentStackPointer();
    NativeStackGuard stack_guard(stack_marker);
    struct StackScope {
        IsolateHeap& heap;
        void* prev;
        StackScope(IsolateHeap& h, void* marker) : heap(h), prev(h.GetStackBase()) {
            if (!prev) heap.SetStackBase(marker);
        }
        ~StackScope() {
            if (!prev) heap.SetStackBase(nullptr);
        }
    } stack_scope(ExecutionHeap(), stack_marker);
    try {
        InitializeResourceExceptions();
        if (stack_guard.exhausted || call_depth_ >= kMaxCallDepth) {
            SetPendingException(stack_exception_);
            return pending_exception_;
        }
        HandleScope entry_roots(ExecutionHeap());
        SnapshotState(entry_roots);
        entry_roots.CreateHandle(this_val);
        entry_roots.CreateHandle(env);
        for (auto value : args) entry_roots.CreateHandle(value);
        for (auto value : bytecode.Constants()) entry_roots.CreateHandle(value);
        if (AETHER_UNLIKELY(ExecutionHeap().GCAllowed() && (ExecutionHeap().IsSafepointRequested() || Options::Get().gc_at_safepoints))) {
            ExecutionHeap().CollectAtSafepoint();
        }
        ValueRestore accumulator(acc_);
        struct LookupGuard {
            Interpreter& interp;
            JSObject* base;
            std::string name;
            int reg;
            ~LookupGuard() {
                interp.last_lookup_base_ = base;
                interp.last_lookup_name_ = std::move(name);
                interp.last_lookup_reg_ = reg;
            }
        } lookup{*this, last_lookup_base_, std::move(last_lookup_name_), last_lookup_reg_};
        ClearLastLookup();
        return PublishResult(ExecuteImpl(bytecode, args, this_val, env));
    } catch (const std::length_error& e) {
        ReportResourceError(e.what());
    } catch (const std::bad_alloc&) {
        ReportResourceError();
    }
    return pending_exception_;
}

namespace {
// General, spec-exact Interpreter loop-OSR Dead-Store Elimination / Scalar Replacement:
// For counted loops `for (let i = cur; i < bound; i++) { last = { k1: e1, k2: e2, ... }; }`
// where the created object never escapes, `last` is never read in the loop, no other side
// effects exist, Object.prototype is clean for all stored keys, and every arithmetic field
// expression is proven free of int32 overflow and -0.0 on [cur, bound - 1]:
// advances `i` to `bound - 1` so the interpreter executes the real final iteration normally.
bool TryOSRScalarObjLoop(const BytecodeArray& bc, ExecutionFrame& frame, size_t loop_start, size_t loop_jump, size_t loop_end) {
    auto fail = [](int line, int extra = 0) -> bool {
        (void)line; (void)extra;
        return false;
    };
    const auto& code = bc.Code();
    if (loop_start >= loop_jump || loop_jump >= loop_end || loop_end > code.size()) return fail(__LINE__);
    auto read_i32 = [&](size_t at) -> int32_t {
        return static_cast<int32_t>(
            static_cast<uint32_t>(code[at]) |
            (static_cast<uint32_t>(code[at + 1]) << 8) |
            (static_cast<uint32_t>(code[at + 2]) << 16) |
            (static_cast<uint32_t>(code[at + 3]) << 24));
    };

    const uint32_t reg_count = std::max<uint32_t>(1, bc.RegisterCount());
    std::vector<uint8_t> r_alias(reg_count);
    for (uint32_t r = 0; r < reg_count; ++r) r_alias[r] = static_cast<uint8_t>(r);

    // 1. Parse loop header: require `iv < bound` (register OR immediate Smi) jumping on false to `loop_end`.
    uint8_t iv_reg = 0, bound_reg = 0, acc_reg = 0;
    bool acc_has_reg = false, has_cmp = false, bound_is_const = false;
    int32_t bound_const = 0;
    std::vector<uint8_t> r_is_const(reg_count, 0);
    std::vector<int32_t> r_const_val(reg_count, 0);
    size_t pc = loop_start;
    size_t loop_body = 0;
    while (pc < loop_jump) {
        Opcode op = static_cast<Opcode>(code[pc++]);
        if (op == Opcode::LdaZero) {
            acc_has_reg = false; bound_is_const = true; bound_const = 0;
        } else if (op == Opcode::LdaSmi) {
            if (pc + 4 > loop_jump) return false;
            acc_has_reg = false; bound_is_const = true; bound_const = read_i32(pc); pc += 4;
        } else if (op == Opcode::Ldar) {
            if (pc + 1 > loop_jump) return false;
            uint8_t r = code[pc++]; if (r >= reg_count) return false;
            acc_reg = r_alias[r]; acc_has_reg = !r_is_const[r];
            if (r_is_const[r]) { bound_is_const = true; bound_const = r_const_val[r]; }
            else bound_is_const = false;
        } else if (op == Opcode::Star) {
            if (pc + 1 > loop_jump) return false;
            uint8_t r = code[pc++]; if (r >= reg_count) return false;
            if (acc_has_reg) { r_alias[r] = acc_reg; r_is_const[r] = 0; }
            else if (bound_is_const) { r_is_const[r] = 1; r_const_val[r] = bound_const; }
            else return false;
        } else if (op == Opcode::TestLessThan) {
            if (pc + 1 > loop_jump || !acc_has_reg || has_cmp) return false;
            uint8_t r = code[pc++]; if (r >= reg_count) return false;
            iv_reg = acc_reg;
            if (r_is_const[r]) {
                bound_is_const = true;
                bound_const = r_const_val[r];
            } else {
                bound_is_const = false;
                bound_reg = r_alias[r];
            }
            has_cmp = true;
        } else if (op == Opcode::JumpIfFalse) {
            if (pc + 4 > loop_jump || !has_cmp) return false;
            int32_t off = read_i32(pc); pc += 4;
            if (static_cast<int64_t>(pc) + off != static_cast<int64_t>(loop_end)) return false;
            loop_body = pc;
            break;
        } else {
            return false;
        }
    }
    if (!has_cmp || loop_body == 0 || (!bound_is_const && iv_reg == bound_reg)) return fail(__LINE__, has_cmp*10 + (loop_body!=0));

    TaggedValue iv_val = frame.GetRegister(iv_reg);
    if (!iv_val.IsSmi()) return fail(__LINE__, 100 + iv_reg);
    int32_t iv_cur = iv_val.AsSmi();
    int32_t bound = 0;
    if (bound_is_const) {
        bound = bound_const;
    } else {
        TaggedValue bound_val = frame.GetRegister(bound_reg);
        if (!bound_val.IsSmi()) return false;
        bound = bound_val.AsSmi();
    }
    // Need at least 2 remaining iterations so skipping to `bound - 1` makes forward progress.
    if (bound == INT32_MAX || iv_cur >= bound - 1) return false;

    // 2. Abstractly analyze loop body [loop_body, loop_jump).
    enum class SK : uint8_t { Unknown, ConstInt, ConstSafe, IV, IVAdd, IVSub, IVMul, FreshObj };
    struct Sym { SK kind{SK::Unknown}; int32_t val{0}; };
    std::vector<Sym> regs(reg_count);
    regs[iv_reg] = Sym{SK::IV};
    Sym acc;
    bool acc_is_iv = false;
    bool has_last_reg = false;
    uint8_t last_reg = 0;
    bool has_iv_inc = false;
    std::vector<uint16_t> name_indices;
    struct ArithCheck { SK kind; int32_t imm; };
    std::vector<ArithCheck> arith_checks;
    uint32_t creates = 0;

    // Reject if any register holds a live FreshObj stored twice or escapes.
    pc = loop_body;
    while (pc < loop_jump) {
        Opcode op = static_cast<Opcode>(code[pc++]);
        switch (op) {
            case Opcode::CreateObject:
                if (++creates > 1) return false;
                acc = Sym{SK::FreshObj}; acc_is_iv = false;
                break;
            case Opcode::LdaZero:
                acc = Sym{SK::ConstInt, 0}; acc_is_iv = false;
                break;
            case Opcode::LdaSmi:
                if (pc + 4 > loop_jump) return false;
                acc = Sym{SK::ConstInt, read_i32(pc)}; pc += 4; acc_is_iv = false;
                break;
            case Opcode::LdaNull: case Opcode::LdaUndefined: case Opcode::LdaTrue: case Opcode::LdaFalse:
                acc = Sym{SK::ConstSafe}; acc_is_iv = false;
                break;
            case Opcode::LdaConstant: {
                if (pc + 2 > loop_jump) return false;
                uint16_t cidx = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8)); pc += 2;
                if (cidx >= bc.Constants().size()) return false;
                TaggedValue cv = bc.Constants()[cidx];
                if (cv.IsSmi()) acc = Sym{SK::ConstInt, cv.AsSmi()};
                else if (cv.IsHeapObject() && cv.AsHeapObject()->IsString()) acc = Sym{SK::ConstSafe};
                else if (cv.IsDouble() || cv.IsBoolean() || cv.IsNullOrUndefined()) acc = Sym{SK::ConstSafe};
                else return false;
                acc_is_iv = false;
                break;
            }
            case Opcode::Ldar: {
                if (pc + 1 > loop_jump) return fail(__LINE__);
                uint8_t r = code[pc++]; if (r >= reg_count) return fail(__LINE__);
                if (r == iv_reg) { acc = Sym{SK::IV}; acc_is_iv = true; acc_reg = r; }
                else { acc = regs[r]; acc_is_iv = false; acc_reg = r; }
                break;
            }
            case Opcode::Star: {
                if (pc + 1 > loop_jump) return fail(__LINE__);
                uint8_t r = code[pc++]; if (r >= reg_count) return fail(__LINE__);
                if (!bound_is_const && r == bound_reg) return fail(__LINE__);
                if (r == iv_reg) {
                    if (acc.kind != SK::IVAdd || acc.val != 1) return fail(__LINE__);
                    has_iv_inc = true;
                    break;
                }
                if (acc.kind == SK::Unknown) return fail(__LINE__);
                regs[r] = acc;
                if (acc.kind == SK::FreshObj) {
                    // Track the most recent destination holding the fresh object (e.g. `Star tmp; ...; Ldar tmp; Star last;`).
                    last_reg = r;
                    has_last_reg = true;
                }
                break;
            }
            case Opcode::AddSmi: case Opcode::SubSmi: case Opcode::MulSmi: {
                if (pc + 6 > loop_jump) return false;
                int32_t imm = read_i32(pc); pc += 6;
                if (acc.kind != SK::IV) return false;
                if (op == Opcode::AddSmi) acc = Sym{SK::IVAdd, imm};
                else if (op == Opcode::SubSmi) acc = Sym{SK::IVSub, imm};
                else acc = Sym{SK::IVMul, imm};
                acc_is_iv = false;
                break;
            }
            case Opcode::Add: case Opcode::Sub: case Opcode::Mul: {
                if (pc + 3 > loop_jump) return false;
                uint8_t r = code[pc++]; pc += 2;
                if (r >= reg_count || acc.kind != SK::IV || regs[r].kind != SK::ConstInt) return false;
                if (op == Opcode::Add) acc = Sym{SK::IVAdd, regs[r].val};
                else if (op == Opcode::Sub) acc = Sym{SK::IVSub, regs[r].val};
                else acc = Sym{SK::IVMul, regs[r].val};
                acc_is_iv = false;
                break;
            }
            case Opcode::StaNamed: {
                if (pc + 5 > loop_jump) return false;
                uint8_t obj_r = code[pc++];
                uint16_t name_idx = static_cast<uint16_t>(code[pc] | (code[pc + 1] << 8));
                pc += 4;
                if (obj_r >= reg_count || regs[obj_r].kind != SK::FreshObj) return false;
                if (acc.kind == SK::Unknown || acc.kind == SK::FreshObj) return false;
                if (acc.kind == SK::IVAdd || acc.kind == SK::IVSub || acc.kind == SK::IVMul) {
                    arith_checks.push_back({acc.kind, acc.val});
                }
                name_indices.push_back(name_idx);
                break;
            }
            case Opcode::ToNumeric:
                if (!acc_is_iv) return false;
                break;
            case Opcode::Inc:
                if (!acc_is_iv || has_iv_inc) return false;
                has_iv_inc = true;
                acc = Sym{SK::IVAdd, 1};
                acc_is_iv = false;
                break;
            default:
                return fail(__LINE__, static_cast<int>(op));
        }
    }
    if (creates != 1 || !has_last_reg || !has_iv_inc || name_indices.empty()) return fail(__LINE__, creates*1000+has_last_reg*100+has_iv_inc*10+static_cast<int>(name_indices.size()));

    // Require that ONLY `last_reg` and `iv_reg` escaped (no FreshObj stored to a second live register that's read later;
    // since there are no calls or reads after loop_body knows only `last_reg`, verify our final write went to a FreshObj).
    if (regs[last_reg].kind != SK::FreshObj) return false;

    // 3. Exact soundness checks on all arithmetic field expressions across [iv_cur, bound - 1].
    const int64_t lo = iv_cur;
    const int64_t hi = static_cast<int64_t>(bound) - 1;
    for (const auto& ac : arith_checks) {
        int64_t r0 = 0, r1 = 0;
        if (ac.kind == SK::IVAdd) { r0 = lo + ac.imm; r1 = hi + ac.imm; }
        else if (ac.kind == SK::IVSub) { r0 = lo - ac.imm; r1 = hi - ac.imm; }
        else if (ac.kind == SK::IVMul) {
            r0 = lo * ac.imm;
            r1 = hi * ac.imm;
            if (ac.imm < 0 && lo <= 0 && hi >= 0) return false; // -0.0
            if (ac.imm == 0 && lo < 0) return false;             // -0.0
        }
        if (r0 < INT32_MIN || r0 > INT32_MAX || r1 < INT32_MIN || r1 > INT32_MAX) return false;
    }

    // 4. Verify NO accessor or non-writable data property exists on Object.prototype chain for any stored key.
    if (!Aether_JIT_CheckCleanProtoForKeys(&bc, name_indices.data(), static_cast<uint32_t>(name_indices.size()))) {
        return false;
    }

    // Advance induction variable to the final iteration so the interpreter executes it genuinely.
    frame.SetRegister(iv_reg, TaggedValue::FromSmi(bound - 1));
    return true;
}
} // namespace

TaggedValue Interpreter::ExecuteImpl(const BytecodeArray& bytecode, const std::vector<TaggedValue>& args, TaggedValue this_val, LexicalEnvironment* env) {
    struct InterpreterScope {
        Interpreter* prev;
        InterpreterScope(Interpreter* cur) : prev(Interpreter::s_current_interpreter_) {
            Interpreter::s_current_interpreter_ = cur;
        }
        ~InterpreterScope() {
            Interpreter::s_current_interpreter_ = prev;
        }
    };
    InterpreterScope current_scope(this);

    struct CallDepthGuard {
        uint32_t& depth;
        explicit CallDepthGuard(uint32_t& d) : depth(d) { depth++; }
        ~CallDepthGuard() { depth--; }
    } depth_guard(call_depth_);

    if (!Options::Get().interpreter_only) {
        struct JITEnvGuard {
            LexicalEnvironment* prev;
            uint64_t prev_this;
            explicit JITEnvGuard(LexicalEnvironment* cur, uint64_t this_raw)
                : prev(g_jit_current_env), prev_this(g_jit_current_this) {
                if (cur) g_jit_current_env = cur;
                g_jit_current_this = this_raw;
            }
            ~JITEnvGuard() {
                g_jit_current_env = prev;
                g_jit_current_this = prev_this;
            }
        };
        const uint64_t eff_this_raw = (!bytecode.IsStrict() && (this_val.IsUndefined() || this_val.IsNull()) && Realm::Current() && Realm::Current()->GetGlobalObject())
            ? TaggedValue::FromHeapObject(Realm::Current()->GetGlobalObject()).RawBits()
            : this_val.RawBits();
        JITEnvGuard jit_env_guard(env, eff_this_raw);
        // 1. Direct dispatch to Tier 2 Optimizing JIT if already compiled
        if (auto t2 = bytecode.GetTier2SharedCode()) {
            ActiveJITCallGuard jit_guard;
            TaggedValue res = BaselineJIT::InvokeWithThis(*t2, args.empty() ? nullptr : args.data(), static_cast<uint32_t>(args.size()), eff_this_raw);
            if (!res.IsEmpty()) return res;
            // Tier 2 deoptimized — fall through to Tier 1 Baseline JIT before interpreter!
        }

        // 2. Direct dispatch to Tier 1 Baseline JIT if already compiled; promote to Tier 2 when hot
        if (auto t1 = bytecode.GetTier1SharedCode()) {
            bytecode.IncrementInvocationCount();
            size_t opt_threshold = Options::Get().always_optimize ? 1 :
                (Options::Get().tier_threshold > 0 ? static_cast<size_t>(Options::Get().tier_threshold) : OptimizingJIT::kInvocationThreshold);
            if (!bytecode.GetTier2SharedCode() && bytecode.InvocationCount() >= opt_threshold && OptimizingJIT::CanCompile(bytecode)) {
                if (BackgroundCompiler::IsEnabled() && BackgroundCompiler::Current()) {
                    if (bytecode.TryBeginTier2Compilation()) {
                        auto fb_snap = feedback_.Snapshot();
                        BackgroundCompiler::Current()->Enqueue(bytecode, fb_snap.get());
                    }
                } else {
                    auto opt_code = OptimizingJIT::Compile(bytecode, &feedback_);
                    if (opt_code) {
                        std::shared_ptr<ExecutableMemory> opt_shared = std::move(opt_code);
                        bytecode.SetTier2Code(opt_shared);
                        ActiveJITCallGuard jit_guard;
                        TaggedValue res = BaselineJIT::InvokeWithThis(*opt_shared, args.empty() ? nullptr : args.data(), static_cast<uint32_t>(args.size()), eff_this_raw);
                        if (!res.IsEmpty()) return res;
                    }
                }
            }
            ActiveJITCallGuard jit_guard;
            TaggedValue res = BaselineJIT::InvokeWithThis(*t1, args.empty() ? nullptr : args.data(), static_cast<uint32_t>(args.size()), eff_this_raw);
            if (!res.IsEmpty()) return res;
        }

        // 3. Increment invocation profile counter; promote to Tier 2 if hot enough, and always keep Tier 1 fallback
        bytecode.IncrementInvocationCount();
        size_t opt_threshold = Options::Get().always_optimize ? 1 :
            (Options::Get().tier_threshold > 0 ? static_cast<size_t>(Options::Get().tier_threshold) : OptimizingJIT::kInvocationThreshold);
        if (!bytecode.GetTier2SharedCode() && bytecode.InvocationCount() >= opt_threshold && OptimizingJIT::CanCompile(bytecode)) {
            if (BackgroundCompiler::IsEnabled() && BackgroundCompiler::Current()) {
                if (bytecode.TryBeginTier2Compilation()) {
                    auto fb_snap = feedback_.Snapshot();
                    BackgroundCompiler::Current()->Enqueue(bytecode, fb_snap.get());
                }
            } else {
                auto opt_code = OptimizingJIT::Compile(bytecode, &feedback_);
                if (opt_code) {
                    std::shared_ptr<ExecutableMemory> opt_shared = std::move(opt_code);
                    bytecode.SetTier2Code(opt_shared);
                    ActiveJITCallGuard jit_guard;
                    TaggedValue res = BaselineJIT::InvokeWithThis(*opt_shared, args.empty() ? nullptr : args.data(), static_cast<uint32_t>(args.size()), eff_this_raw);
                    if (!res.IsEmpty()) return res;
                }
            }
        }
        size_t baseline_threshold = (Options::Get().always_baseline || Options::Get().always_optimize) ? 1 :
            (Options::Get().tier_threshold > 0 ? static_cast<size_t>(Options::Get().tier_threshold) : BaselineJIT::kInvocationThreshold);
        if (!bytecode.GetTier1SharedCode() && bytecode.InvocationCount() >= baseline_threshold && BaselineJIT::CanCompile(bytecode)) {
            auto jit_code = BaselineJIT::Compile(bytecode);
            if (jit_code) {
                // Keep a local shared_ptr alive across Invoke so a mid-call MajorGC code flush
                // cannot unmap ExecutableMemory while RIP is still executing inside it.
                std::shared_ptr<ExecutableMemory> jit_shared = std::move(jit_code);
                bytecode.SetTier1Code(jit_shared);
                ActiveJITCallGuard jit_guard;
                TaggedValue res = BaselineJIT::InvokeWithThis(*jit_shared, args.empty() ? nullptr : args.data(), static_cast<uint32_t>(args.size()), eff_this_raw);
                if (!res.IsEmpty()) return res;
            }
        }
    }

    bool prev_strict = is_strict_mode_;
    is_strict_mode_ = bytecode.IsStrict();
    struct StrictGuard {
        Interpreter* interp;
        bool prev;
        ~StrictGuard() { interp->is_strict_mode_ = prev; }
    } strict_guard{this, prev_strict};

    TaggedValue effective_this = this_val;
    if (!is_strict_mode_ && (effective_this.IsUndefined() || effective_this.IsNull()) && Realm::Current() && Realm::Current()->GetGlobalObject()) {
        effective_this = TaggedValue::FromHeapObject(Realm::Current()->GetGlobalObject());
    }

    ExecutionFrame frame(bytecode, args, effective_this, env);
    ExecutionFrame* prev_active = current_frame_;
    current_frame_ = &frame;
    struct ActiveFrameGuard {
        Interpreter* interp;
        ExecutionFrame* prev;
        ~ActiveFrameGuard() { interp->current_frame_ = prev; }
    } active_frame_guard{this, prev_active};
    frame.SetPrevFrame(prev_active);

    bool is_outermost = (top_level_frame_ == nullptr);
    if (is_outermost) {
        top_level_frame_ = &frame;
    }
    struct TopFrameGuard {
        Interpreter* interp;
        bool is_outermost;
        ~TopFrameGuard() {
            if (is_outermost) interp->top_level_frame_ = nullptr;
        }
    } top_frame_guard{this, is_outermost};

    acc_ = TaggedValue::Undefined();
    return RunExecutionLoop(frame, bytecode.Code().data(), nullptr);
}

TaggedValue Interpreter::ResumeGenerator(JSGeneratorObject* gen, TaggedValue sent_val, bool is_rejection, bool* out_is_await) {
    void* stack_marker = GetCurrentStackPointer();
    NativeStackGuard stack_guard(stack_marker);
    struct StackScope {
        IsolateHeap& heap;
        void* prev;
        StackScope(IsolateHeap& h, void* marker) : heap(h), prev(h.GetStackBase()) {
            if (!prev) heap.SetStackBase(marker);
        }
        ~StackScope() {
            if (!prev) heap.SetStackBase(nullptr);
        }
    } stack_scope(ExecutionHeap(), stack_marker);
    try {
        InitializeResourceExceptions();
        if (stack_guard.exhausted || call_depth_ >= kMaxCallDepth) {
            SetPendingException(stack_exception_);
            return pending_exception_;
        }
        HandleScope roots(ExecutionHeap());
        SnapshotState(roots);
        roots.CreateHandle(gen);
        roots.CreateHandle(sent_val);
        ValueRestore accumulator(acc_);
        struct LookupGuard {
            Interpreter& interp;
            JSObject* base;
            std::string name;
            int reg;
            ~LookupGuard() {
                interp.last_lookup_base_ = base;
                interp.last_lookup_name_ = std::move(name);
                interp.last_lookup_reg_ = reg;
            }
        } lookup{*this, last_lookup_base_, std::move(last_lookup_name_), last_lookup_reg_};
        ClearLastLookup();
        auto* previous = Current();
        SetCurrent(this);
        struct Guard {
            Interpreter* previous;
            uint32_t& depth;
            ~Guard() { --depth; Interpreter::SetCurrent(previous); }
        } guard{previous, call_depth_};
        ++call_depth_;
        return PublishResult(ResumeGeneratorImpl(gen, sent_val, is_rejection, out_is_await));
    } catch (const std::length_error& e) {
        ReportResourceError(e.what());
    } catch (const std::bad_alloc&) {
        ReportResourceError();
    }
    if (gen) gen->SetState(JSGeneratorObject::State::Completed);
    return pending_exception_;
}

TaggedValue Interpreter::ResumeGeneratorImpl(JSGeneratorObject* gen, TaggedValue sent_val, bool is_rejection, bool* out_is_await) {
    if (!gen) return TaggedValue::Undefined();
    if (gen->GetState() == JSGeneratorObject::State::Completed) {
        if (gen->IsAsync()) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(CreateIterResult(TaggedValue::Undefined(), true));
    }
    if (gen->GetState() == JSGeneratorObject::State::Executing) {
        TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Generator is already running"));
        has_pending_exception_ = true;
        pending_exception_ = exc;
        return exc;
    }

    gen->SetState(JSGeneratorObject::State::Executing);
    const BytecodeArray& bytecode = *gen->Function()->GetBytecode();
    ExecutionFrame frame(bytecode, gen->Args(), gen->ThisVal(), gen->Environment());
    ExecutionFrame* prev_active_gen = current_frame_;
    current_frame_ = &frame;
    struct ActiveGenFrameGuard {
        Interpreter* interp;
        ExecutionFrame* prev;
        ~ActiveGenFrameGuard() { interp->current_frame_ = prev; }
    } active_gen_frame_guard{this, prev_active_gen};
    frame.SetPrevFrame(prev_active_gen);
    frame.SetGenerator(gen);

    const uint8_t* code_start = bytecode.Code().data();
    const uint8_t* start_pc = code_start;
    if (gen->PCOffset() > 0) {
        frame.GetRegisters() = gen->SavedRegisters();
        for (const auto& sh : gen->SavedHandlers()) {
            frame.PushExceptionHandler(code_start + sh.target_offset, sh.env);
        }
        start_pc = code_start + gen->PCOffset();
        acc_ = sent_val;
    } else {
        acc_ = TaggedValue::Undefined();
    }

    if (is_rejection) {
        if (frame.HasExceptionHandler()) {
            auto h = frame.PopExceptionHandler();
            start_pc = h.target_pc;
            frame.SetEnvironment(h.env);
            acc_ = sent_val;
            has_pending_exception_ = false;
        } else {
            has_pending_exception_ = true;
            pending_exception_ = sent_val;
            gen->SetState(JSGeneratorObject::State::Completed);
            return pending_exception_;
        }
    }

    bool prev_strict = is_strict_mode_;
    is_strict_mode_ = bytecode.IsStrict();
    struct StrictGuard {
        Interpreter* interp;
        bool prev;
        ~StrictGuard() { interp->is_strict_mode_ = prev; }
    } strict_guard{this, prev_strict};

    bool yielded = false;
    TaggedValue result = RunExecutionLoop(frame, start_pc, &yielded, out_is_await);

    if (has_pending_exception_) {
        gen->SetState(JSGeneratorObject::State::Completed);
        return pending_exception_;
    }

    if (gen->IsAsync()) {
        if (yielded) {
            return result;
        } else {
            gen->SetState(JSGeneratorObject::State::Completed);
            return result;
        }
    }

    if (yielded) {
        return TaggedValue::FromHeapObject(CreateIterResult(result, false));
    } else {
        gen->SetState(JSGeneratorObject::State::Completed);
        return TaggedValue::FromHeapObject(CreateIterResult(result, true));
    }
}

void Interpreter::RunAsyncStep(JSGeneratorObject* gen, TaggedValue sent_val, bool is_rejection) {
    if (!gen) return;
    HandleScope roots(ExecutionHeap());
    roots.CreateHandle(gen);
    roots.CreateHandle(sent_val);
    JSPromise* outer_promise = gen->AsyncPromise();
    ClearPendingException();

    TaggedValue step_result = ResumeGenerator(gen, sent_val, is_rejection);

    if (HasPendingException()) {
        TaggedValue reason = PendingException();
        ClearPendingException();
        if (outer_promise) {
            outer_promise->Reject(reason, CurrentMicrotaskQueue());
        }
        return;
    }

    if (gen->GetState() == JSGeneratorObject::State::Completed) {
        if (outer_promise) {
            outer_promise->Fulfill(step_result, CurrentMicrotaskQueue());
        }
        return;
    }

    JSPromise* awaited_promise = nullptr;
    if (step_result.IsHeapObject() && step_result.AsHeapObject()->IsPromise()) {
        awaited_promise = static_cast<JSPromise*>(step_result.AsHeapObject());
    } else {
        awaited_promise = AllocateRuntime<JSPromise>(Realm::Current() ? Realm::Current()->GetRootShape() : nullptr);
        if (Realm::Current() && Realm::Current()->GetPromisePrototype()) {
            awaited_promise->SetPrototype(Realm::Current()->GetPromisePrototype());
        }
        awaited_promise->Fulfill(step_result, CurrentMicrotaskQueue());
    }

    auto* on_fulfilled = AllocateRuntime<JSNativeFunction>("", [this, gen](const std::vector<TaggedValue>& args) {
        TaggedValue v = args.empty() ? TaggedValue::Undefined() : args[0];
        this->RunAsyncStep(gen, v, false);
        return TaggedValue::Undefined();
    });
    on_fulfilled->AddCapturedRoot(TaggedValue::FromHeapObject(gen));

    auto* on_rejected = AllocateRuntime<JSNativeFunction>("", [this, gen](const std::vector<TaggedValue>& args) {
        TaggedValue r = args.empty() ? TaggedValue::Undefined() : args[0];
        this->RunAsyncStep(gen, r, true);
        return TaggedValue::Undefined();
    });
    on_rejected->AddCapturedRoot(TaggedValue::FromHeapObject(gen));

    awaited_promise->AddReaction(TaggedValue::FromHeapObject(on_fulfilled), TaggedValue::FromHeapObject(on_rejected), nullptr, CurrentMicrotaskQueue());
}

void Interpreter::RunAsyncGeneratorStep(JSGeneratorObject* gen) {
    if (!gen) return;
    if (gen->IsRunningAsync()) return;
    if (gen->AsyncQueue().empty()) return;

    gen->SetRunningAsync(true);
    ExecuteAsyncGeneratorRequest(gen);
}

void Interpreter::ExecuteAsyncGeneratorRequest(JSGeneratorObject* gen, TaggedValue resume_val, bool is_rejection) {
    HandleScope roots(ExecutionHeap());
    roots.CreateHandle(gen);
    roots.CreateHandle(resume_val);
    if (!gen || gen->AsyncQueue().empty()) {
        if (gen) gen->SetRunningAsync(false);
        return;
    }

    auto& req = gen->AsyncQueue().front();
    JSPromise* promise = req.promise;

    if (gen->GetState() == JSGeneratorObject::State::Completed) {
        TaggedValue res_val = req.type == JSGeneratorObject::AsyncRequest::Type::Return
            ? req.value : TaggedValue::Undefined();
        if (req.type == JSGeneratorObject::AsyncRequest::Type::Throw) {
            if (promise) promise->Reject(req.value, CurrentMicrotaskQueue());
        } else {
            if (promise) promise->Fulfill(TaggedValue::FromHeapObject(CreateIterResult(res_val, true)), CurrentMicrotaskQueue());
        }
        gen->AsyncQueue().erase(gen->AsyncQueue().begin());
        gen->SetRunningAsync(false);
        RunAsyncGeneratorStep(gen);
        return;
    }

    if (req.type == JSGeneratorObject::AsyncRequest::Type::Return) {
        gen->SetState(JSGeneratorObject::State::Completed);
        if (promise) promise->Fulfill(TaggedValue::FromHeapObject(CreateIterResult(req.value, true)), CurrentMicrotaskQueue());
        gen->AsyncQueue().erase(gen->AsyncQueue().begin());
        gen->SetRunningAsync(false);
        RunAsyncGeneratorStep(gen);
        return;
    }

    TaggedValue sent_val = resume_val.IsEmpty() ? req.value : resume_val;
    bool rejection = is_rejection || (resume_val.IsEmpty() && req.type == JSGeneratorObject::AsyncRequest::Type::Throw);

    ClearPendingException();
    bool was_await = false;
    TaggedValue step_result = ResumeGenerator(gen, sent_val, rejection, &was_await);

    if (HasPendingException()) {
        TaggedValue reason = PendingException();
        ClearPendingException();
        gen->SetState(JSGeneratorObject::State::Completed);
        if (promise) promise->Reject(reason, CurrentMicrotaskQueue());
        gen->AsyncQueue().erase(gen->AsyncQueue().begin());
        gen->SetRunningAsync(false);
        RunAsyncGeneratorStep(gen);
        return;
    }

    if (gen->GetState() == JSGeneratorObject::State::Completed) {
        if (promise) promise->Fulfill(TaggedValue::FromHeapObject(CreateIterResult(step_result, true)), CurrentMicrotaskQueue());
        gen->AsyncQueue().erase(gen->AsyncQueue().begin());
        gen->SetRunningAsync(false);
        RunAsyncGeneratorStep(gen);
        return;
    }

    if (was_await) {
        JSPromise* awaited_promise = nullptr;
        if (step_result.IsHeapObject() && step_result.AsHeapObject()->IsPromise()) {
            awaited_promise = static_cast<JSPromise*>(step_result.AsHeapObject());
        } else {
            awaited_promise = AllocateRuntime<JSPromise>(Realm::Current() ? Realm::Current()->GetRootShape() : nullptr);
            if (Realm::Current() && Realm::Current()->GetPromisePrototype()) {
                awaited_promise->SetPrototype(Realm::Current()->GetPromisePrototype());
            }
            awaited_promise->Fulfill(step_result, CurrentMicrotaskQueue());
        }

        auto* on_fulfilled = AllocateRuntime<JSNativeFunction>("", [this, gen](const std::vector<TaggedValue>& args) {
            TaggedValue v = args.empty() ? TaggedValue::Undefined() : args[0];
            this->ExecuteAsyncGeneratorRequest(gen, v, false);
            return TaggedValue::Undefined();
        });
        on_fulfilled->AddCapturedRoot(TaggedValue::FromHeapObject(gen));

        auto* on_rejected = AllocateRuntime<JSNativeFunction>("", [this, gen](const std::vector<TaggedValue>& args) {
            TaggedValue r = args.empty() ? TaggedValue::Undefined() : args[0];
            this->ExecuteAsyncGeneratorRequest(gen, r, true);
            return TaggedValue::Undefined();
        });
        on_rejected->AddCapturedRoot(TaggedValue::FromHeapObject(gen));

        awaited_promise->AddReaction(TaggedValue::FromHeapObject(on_fulfilled), TaggedValue::FromHeapObject(on_rejected), nullptr, CurrentMicrotaskQueue());
    } else {
        if (promise) promise->Fulfill(TaggedValue::FromHeapObject(CreateIterResult(step_result, false)), CurrentMicrotaskQueue());
        gen->AsyncQueue().erase(gen->AsyncQueue().begin());
        gen->SetRunningAsync(false);
        RunAsyncGeneratorStep(gen);
    }
}

static void SyncFrameBeforeEval(ExecutionFrame& frame, JSObject* glob, uint32_t& next_shape_id) {
    if (!glob) return;
    for (const auto& [name, reg] : frame.GetBytecode().GetRegisterScope()) {
        if (reg < frame.GetRegisters().size()) {
            TaggedValue val = frame.GetRegister(reg);
            if (!val.IsEmpty() && !val.IsUndefined()) {
                glob->SetNamedProperty(name, val, next_shape_id);
            } else if (val.IsUndefined() && !glob->HasOwnProperty(name)) {
                glob->SetNamedProperty(name, val, next_shape_id);
            }
        }
    }
    if (frame.GetEnvironment()) {
        for (const auto& [name, slot] : frame.GetBytecode().GetContextSlots()) {
            TaggedValue val = frame.GetEnvironment()->Get(0, slot);
            if (!val.IsEmpty() && !val.IsUndefined()) {
                glob->SetNamedProperty(name, val, next_shape_id);
            } else if (val.IsUndefined() && !glob->HasOwnProperty(name)) {
                glob->SetNamedProperty(name, val, next_shape_id);
            }
        }
    }
}

static void SyncFrameAfterEval(ExecutionFrame& frame, JSObject* glob) {
    if (!glob) return;
    for (const auto& [name, reg] : frame.GetBytecode().GetRegisterScope()) {
        if (reg < frame.GetRegisters().size() && (glob->HasNamedProperty(name) || HasProperty(TaggedValue::FromHeapObject(glob), name))) {
            frame.SetRegister(reg, glob->GetNamedProperty(name));
        }
    }
    if (frame.GetEnvironment()) {
        for (const auto& [name, slot] : frame.GetBytecode().GetContextSlots()) {
            if (glob->HasNamedProperty(name) || HasProperty(TaggedValue::FromHeapObject(glob), name)) {
                frame.GetEnvironment()->Set(0, slot, glob->GetNamedProperty(name));
            }
        }
    }
}

TaggedValue Interpreter::RunExecutionLoop(ExecutionFrame& frame, const uint8_t* start_pc, bool* out_yielded, bool* out_is_await) {
    const BytecodeArray& bytecode = frame.GetBytecode();
    auto& heap = ExecutionHeap();
    HandleScope frame_roots(heap);
    SnapshotState(frame_roots, &frame);
    for (auto value : bytecode.Constants()) frame_roots.CreateHandle(value);
    HandleScope op_roots(heap);
    InstructionRootsGuard roots_guard(instruction_roots_, op_roots);

    struct EnvGuard {
        Interpreter& interp;
        ExecutionFrame& frame;
        ~EnvGuard() {
            interp.last_environment_root_ = frame.GetEnvironment()
                ? TaggedValue::FromHeapObject(frame.GetEnvironment()) : TaggedValue::Undefined();
        }
    } env_guard{*this, frame};

    struct WithGuard {
        Interpreter& interp;
        size_t initial_depth;
        ~WithGuard() {
            if (initial_depth < interp.with_stack_.size()) {
                interp.with_stack_.resize(initial_depth);
            }
        }
    } with_guard{*this, with_stack_.size()};

    const uint8_t* code_start = bytecode.Code().data();
    const uint8_t* pc = start_pc;
    const uint8_t* code_end = code_start + bytecode.Code().size();
    uint32_t osr_backedge_count = 0;
    static constexpr size_t kOSRSlots = 16;
    const uint8_t* osr_targets[kOSRSlots]{};
    uint32_t osr_hits[kOSRSlots]{};
    std::shared_ptr<ExecutableMemory> osr_codes[kOSRSlots]{};
    uint8_t osr_deopts[kOSRSlots]{};
    size_t osr_next_evict = 0;

    if (Realm::Current() && Realm::Current()->GetGlobalObject() &&
        frame.GetThis().IsHeapObject() && frame.GetThis().AsHeapObject() == Realm::Current()->GetGlobalObject()) {
        JSObject* glob = Realm::Current()->GetGlobalObject();
        for (const auto& [name, reg] : bytecode.GetRegisterScope()) {
            if (!glob->HasOwnProperty(name)) {
                glob->SetNamedProperty(name, TaggedValue::Undefined(), next_shape_id_);
                glob->SetOwnPropertyAttributes(name, PropertyAttributes::Writable | PropertyAttributes::Enumerable);
            }
        }
    }

    auto do_call = [&](TaggedValue callee_val, TaggedValue rec_this, const std::vector<TaggedValue>& call_args, bool is_direct_eval) -> bool {
        HandleScope call_roots(heap);
        call_roots.CreateHandle(callee_val);
        call_roots.CreateHandle(rec_this);
        for (auto value : call_args) call_roots.CreateHandle(value);
        if (!callee_val.IsHeapObject() || (!callee_val.AsHeapObject()->IsFunction() && !callee_val.AsHeapObject()->IsProxy())) {
            SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "callee is not a function")));
            return false;
        }
        if (callee_val.AsHeapObject()->IsProxy()) {
            acc_ = ProxyApply(static_cast<JSProxy*>(callee_val.AsHeapObject()), rec_this, call_args);
        } else if (callee_val.AsHeapObject()->IsNativeFunction()) {
            auto* native_fn = static_cast<JSNativeFunction*>(callee_val.AsHeapObject());
            TaggedValue this_arg = is_direct_eval ? frame.GetThis() : rec_this;
            if (native_fn->Name() == "eval") {
                JSObject* glob = Realm::Current() ? Realm::Current()->GetGlobalObject() : nullptr;
                if (is_direct_eval) {
                    SyncFrameBeforeEval(frame, glob, next_shape_id_);
                    acc_ = native_fn->Invoke(this_arg, call_args);
                    SyncFrameAfterEval(frame, glob);
                } else {
                    if (top_level_frame_) {
                        SyncFrameBeforeEval(*top_level_frame_, glob, next_shape_id_);
                    }
                    acc_ = native_fn->Invoke(this_arg, call_args);
                    if (top_level_frame_) {
                        SyncFrameAfterEval(*top_level_frame_, glob);
                    }
                }
            } else {
                acc_ = native_fn->Invoke(this_arg, call_args);
            }
        } else {
            auto* func = static_cast<JSFunction*>(callee_val.AsHeapObject());
            if (!func->GetEnvironment() && frame.GetEnvironment()) {
                func->SetEnvironment(frame.GetEnvironment());
            }
            TaggedValue effective_this = func->IsArrow() ? func->GetLexicalThis() : rec_this;
            if (func->IsAsyncGenerator()) {
                auto* gen_obj = AllocateRuntime<JSGeneratorObject>(func, call_args, effective_this, func->GetEnvironment(), GetRootShape());
                if (Realm::Current() && Realm::Current()->GetAsyncGeneratorPrototype()) {
                    gen_obj->SetPrototype(Realm::Current()->GetAsyncGeneratorPrototype());
                }
                acc_ = TaggedValue::FromHeapObject(gen_obj);
            } else if (func->IsGenerator()) {
                auto* gen_obj = AllocateRuntime<JSGeneratorObject>(func, call_args, effective_this, func->GetEnvironment(), GetRootShape());
                if (Realm::Current() && Realm::Current()->GetGeneratorPrototype()) {
                    gen_obj->SetPrototype(Realm::Current()->GetGeneratorPrototype());
                }
                acc_ = TaggedValue::FromHeapObject(gen_obj);
            } else if (func->IsAsync()) {
                auto* gen_obj = AllocateRuntime<JSGeneratorObject>(func, call_args, effective_this, func->GetEnvironment(), GetRootShape());
                auto* promise = AllocateRuntime<JSPromise>(GetRootShape());
                if (Realm::Current() && Realm::Current()->GetPromisePrototype()) {
                    promise->SetPrototype(Realm::Current()->GetPromisePrototype());
                }
                gen_obj->SetAsyncPromise(promise);
                RunAsyncStep(gen_obj, TaggedValue::Undefined(), false);
                acc_ = TaggedValue::FromHeapObject(promise);
            } else {
                size_t prev_with_size = with_stack_.size();
                if (func->HasWithStack()) {
                    FixedArray* ws = func->GetWithStackArray();
                    if (ws) {
                        for (uint32_t i = 0; i < ws->Length(); ++i) {
                            TaggedValue obj_val = ws->Get(i);
                            if (obj_val.IsHeapObject() && obj_val.AsHeapObject()->IsJSObject()) {
                                with_stack_.push_back(obj_val.As<JSObject>());
                            }
                        }
                    }
                }
                TaggedValue prev_target = current_new_target_;
                current_new_target_ = func->IsArrow() ? func->GetLexicalNewTarget() : TaggedValue::Undefined();
                acc_ = Execute(*func->GetBytecode(), call_args, effective_this, func->GetEnvironment());
                current_new_target_ = prev_target;
                with_stack_.resize(prev_with_size);
            }
        }
        return true;
    };

    while (pc < code_end) {
        try {
            while (pc < code_end) {
        Opcode op = static_cast<Opcode>(*pc++);

        switch (op) {
            case Opcode::LdaConstant: {
                uint16_t idx = pc[0] | (pc[1] << 8);
                pc += 2;
                TaggedValue const_val = bytecode.Constants()[idx];
                if (const_val.IsHeapObject() && const_val.AsHeapObject()->IsUserFunction()) {
                    auto* fn = static_cast<JSFunction*>(const_val.AsHeapObject());
                    if (!fn->GetEnvironment() && frame.GetEnvironment()) {
                        fn->SetEnvironment(frame.GetEnvironment());
                        if (fn->GetOrCreateConstructorPrototype()) {
                            auto* proto = fn->GetOrCreateConstructorPrototype();
                            for (const auto& name : proto->GetOwnPropertyNames()) {
                                if (proto->HasAccessor(name)) continue;
                                TaggedValue prop_val = proto->GetNamedProperty(name);
                                if (prop_val.IsHeapObject() && prop_val.AsHeapObject()->IsUserFunction()) {
                                    auto* m_fn = static_cast<JSFunction*>(prop_val.AsHeapObject());
                                    if (!m_fn->GetEnvironment()) {
                                        m_fn->SetEnvironment(frame.GetEnvironment());
                                    }
                                }
                            }
                            for (const auto& [acc_name, acc_desc] : proto->GetAccessors()) {
                                (void)acc_name;
                                if (acc_desc.getter.IsHeapObject() && acc_desc.getter.AsHeapObject()->IsUserFunction()) {
                                    auto* g_fn = static_cast<JSFunction*>(acc_desc.getter.AsHeapObject());
                                    if (!g_fn->GetEnvironment()) {
                                        g_fn->SetEnvironment(frame.GetEnvironment());
                                    }
                                }
                                if (acc_desc.setter.IsHeapObject() && acc_desc.setter.AsHeapObject()->IsUserFunction()) {
                                    auto* s_fn = static_cast<JSFunction*>(acc_desc.setter.AsHeapObject());
                                    if (!s_fn->GetEnvironment()) {
                                        s_fn->SetEnvironment(frame.GetEnvironment());
                                    }
                                }
                            }
                        }
                        // Also bind lexical environment on static methods and static accessors of fn!
                        for (const auto& s_name : fn->GetOwnPropertyNames()) {
                            if (s_name == "prototype" || fn->HasAccessor(s_name)) continue;
                            TaggedValue s_val = fn->GetNamedProperty(s_name);
                            if (s_val.IsHeapObject() && s_val.AsHeapObject()->IsUserFunction()) {
                                auto* sm_fn = static_cast<JSFunction*>(s_val.AsHeapObject());
                                if (!sm_fn->GetEnvironment()) {
                                    sm_fn->SetEnvironment(frame.GetEnvironment());
                                }
                            }
                        }
                        for (const auto& [acc_name, acc_desc] : fn->GetAccessors()) {
                            (void)acc_name;
                            if (acc_desc.getter.IsHeapObject() && acc_desc.getter.AsHeapObject()->IsUserFunction()) {
                                auto* g_fn = static_cast<JSFunction*>(acc_desc.getter.AsHeapObject());
                                if (!g_fn->GetEnvironment()) {
                                    g_fn->SetEnvironment(frame.GetEnvironment());
                                }
                            }
                            if (acc_desc.setter.IsHeapObject() && acc_desc.setter.AsHeapObject()->IsUserFunction()) {
                                auto* s_fn = static_cast<JSFunction*>(acc_desc.setter.AsHeapObject());
                                if (!s_fn->GetEnvironment()) {
                                    s_fn->SetEnvironment(frame.GetEnvironment());
                                }
                            }
                        }
                    }
                }
                acc_ = const_val;
                break;
            }
            case Opcode::LdaZero: {
                acc_ = TaggedValue::FromSmi(0);
                break;
            }
            case Opcode::LdaSmi: {
                int32_t imm = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                acc_ = TaggedValue::FromSmi(imm);
                break;
            }
            case Opcode::LdaUndefined: {
                acc_ = TaggedValue::Undefined();
                break;
            }
            case Opcode::LdaNull: {
                acc_ = TaggedValue::Null();
                break;
            }
            case Opcode::LdaTrue: {
                acc_ = TaggedValue::True();
                break;
            }
            case Opcode::LdaFalse: {
                acc_ = TaggedValue::False();
                break;
            }
            case Opcode::LdaEmpty: {
                acc_ = TaggedValue::Empty();
                break;
            }
            case Opcode::Ldar: {
                uint8_t reg = *pc++;
                acc_ = frame.GetRegister(reg);
                if (acc_.IsEmpty()) {
                    TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("ReferenceError", "Cannot access lexical variable before initialization"));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = exc;
                    } else {
                        has_pending_exception_ = true;
                        pending_exception_ = exc;
                        return exc;
                    }
                }
                break;
            }
            case Opcode::Star: {
                uint8_t reg = *pc++;
                frame.SetRegister(reg, acc_);
                break;
            }
            case Opcode::Mov: {
                uint8_t src = *pc++;
                uint8_t dst = *pc++;
                frame.SetRegister(dst, frame.GetRegister(src));
                break;
            }
            case Opcode::Add: {
                uint8_t reg = *pc++;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;

                TaggedValue rhs = frame.GetRegister(reg);
                if (slot_id != 0) {
                    FeedbackSlot& slot = bytecode.GetFeedbackVector().GetSlotFast(slot_id);
                    slot.RecordType(acc_);
                    slot.RecordType(rhs);
                }

                // Fast path: Both are Smi
                if (AETHER_LIKELY(acc_.IsSmi() && rhs.IsSmi())) {
                    int64_t sum = static_cast<int64_t>(acc_.AsSmi()) + rhs.AsSmi();
                    if (AETHER_LIKELY(sum <= INT32_MAX && sum >= INT32_MIN)) {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(sum));
                    } else {
                        acc_ = TaggedValue::FromDouble(static_cast<double>(sum));
                    }
                } else {
                    TaggedValue lval = acc_;
                    TaggedValue rval = rhs;
                    if (lval.IsHeapObject() && (lval.AsHeapObject()->IsJSObject() || lval.AsHeapObject()->IsProxy())) {
                        lval = ToPrimitive(lval, "default");
                        if (has_pending_exception_) {
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        }
                    }
                    if (rval.IsHeapObject() && (rval.AsHeapObject()->IsJSObject() || rval.AsHeapObject()->IsProxy())) {
                        rval = ToPrimitive(rval, "default");
                        if (has_pending_exception_) {
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        }
                    }
                    if ((lval.IsHeapObject() && lval.AsHeapObject()->IsString()) ||
                        (rval.IsHeapObject() && rval.AsHeapObject()->IsString())) {
                        // Fast path: flat ASCII Latin1 string + Smi (zero temporary JSString/ByteArray for the integer!)
                        if (lval.IsHeapObject() && lval.AsHeapObject()->IsString() && rval.IsSmi()) {
                            JSString* s1 = static_cast<JSString*>(lval.AsHeapObject());
                            if (s1->IsLatin1() && s1->Kind() == StringKind::FlatLatin1 && s1->Length() <= 48) {
                                char num_buf[16];
                                int32_t v = rval.AsSmi();
                                uint32_t uv = (v < 0) ? (0U - static_cast<uint32_t>(v)) : static_cast<uint32_t>(v);
                                char* p = num_buf + sizeof(num_buf);
                                do { *--p = static_cast<char>('0' + (uv % 10)); uv /= 10; } while (uv != 0);
                                if (v < 0) *--p = '-';
                                uint32_t nlen = static_cast<uint32_t>((num_buf + sizeof(num_buf)) - p);
                                uint32_t l1 = static_cast<uint32_t>(s1->Length());
                                std::string_view lv = s1->View();
                                if (lv.size() == l1) {
                                    bool all_ascii = true;
                                    char out_buf[64];
                                    for (uint32_t i = 0; i < l1; ++i) {
                                        if (static_cast<unsigned char>(lv[i]) >= 0x80) { all_ascii = false; break; }
                                        out_buf[i] = lv[i];
                                    }
                                    if (all_ascii) {
                                        std::memcpy(out_buf + l1, p, nlen);
                                        acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>(std::string_view(out_buf, l1 + nlen)));
                                        break;
                                    }
                                }
                            }
                        }
                        // String concatenation
                        TaggedValue s1_val = ToStringOp(lval);
                        if (has_pending_exception_) {
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        }
                        TaggedValue s2_val = ToStringOp(rval);
                        if (has_pending_exception_) {
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        }
                        JSString* s1 = static_cast<JSString*>(s1_val.AsHeapObject());
                        JSString* s2 = static_cast<JSString*>(s2_val.AsHeapObject());
                        if (AETHER_UNLIKELY(static_cast<uint64_t>(s1->Length()) + s2->Length() > kMaxStringLength)) {
                            SetPendingException(TaggedValue::FromHeapObject(
                                AllocateRuntime<JSError>("RangeError", "String length exceeds maximum allowed length")));
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        }
                        acc_ = TaggedValue::FromHeapObject(JSString::Concat(s1, s2));
                    } else {
                        if (lval.IsSymbol() || rval.IsSymbol()) {
                            SetPendingException(TaggedValue::FromHeapObject(
                                AllocateRuntime<JSError>("TypeError", "Cannot convert a Symbol value to a number")));
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        }
                        if (lval.IsBigInt() && rval.IsBigInt()) {
                            auto* b1 = static_cast<JSBigInt*>(lval.AsHeapObject());
                            auto* b2 = static_cast<JSBigInt*>(rval.AsHeapObject());
                            acc_ = TaggedValue::FromHeapObject(b1->Add(*b2));
                        } else if (lval.IsBigInt() || rval.IsBigInt()) {
                            SetPendingException(TaggedValue::FromHeapObject(
                                AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        } else {
                            acc_ = TaggedValue::FromDouble(lval.ToDouble() + rval.ToDouble());
                        }
                    }
                }
                break;
            }
            case Opcode::Sub: {
                uint8_t reg = *pc++;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;

                TaggedValue rhs = frame.GetRegister(reg);
                if (slot_id != 0) {
                    FeedbackSlot& slot = bytecode.GetFeedbackVector().GetSlotFast(slot_id);
                    slot.RecordType(acc_);
                    slot.RecordType(rhs);
                }

                if (AETHER_LIKELY(acc_.IsSmi() && rhs.IsSmi())) {
                    int64_t diff = static_cast<int64_t>(acc_.AsSmi()) - rhs.AsSmi();
                    if (AETHER_LIKELY(diff <= INT32_MAX && diff >= INT32_MIN)) {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(diff));
                    } else {
                        acc_ = TaggedValue::FromDouble(static_cast<double>(diff));
                    }
                } else {
                    TaggedValue lnum = ToNumeric(acc_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    TaggedValue rnum = ToNumeric(rhs);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }

                    if (lnum.IsBigInt() != rnum.IsBigInt()) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }

                    if (lnum.IsBigInt()) {
                        auto* b1 = static_cast<JSBigInt*>(lnum.AsHeapObject());
                        auto* b2 = static_cast<JSBigInt*>(rnum.AsHeapObject());
                        acc_ = TaggedValue::FromHeapObject(b1->Subtract(*b2));
                    } else {
                        acc_ = TaggedValue::FromDouble(lnum.ToDouble() - rnum.ToDouble());
                    }
                }
                break;
            }
            case Opcode::Mul: {
                uint8_t reg = *pc++;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;

                TaggedValue rhs = frame.GetRegister(reg);
                if (slot_id != 0) {
                    FeedbackSlot& slot = bytecode.GetFeedbackVector().GetSlotFast(slot_id);
                    slot.RecordType(acc_);
                    slot.RecordType(rhs);
                }

                if (AETHER_LIKELY(acc_.IsSmi() && rhs.IsSmi())) {
                    int64_t prod = static_cast<int64_t>(acc_.AsSmi()) * rhs.AsSmi();
                    if (AETHER_LIKELY(prod <= INT32_MAX && prod >= INT32_MIN && !(prod == 0 && (acc_.AsSmi() < 0 || rhs.AsSmi() < 0)))) {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(prod));
                    } else if (prod == 0 && (acc_.AsSmi() < 0 || rhs.AsSmi() < 0)) {
                        acc_ = TaggedValue::FromDouble(-0.0);
                    } else {
                        acc_ = TaggedValue::FromDouble(static_cast<double>(prod));
                    }
                } else {
                    TaggedValue lnum = ToNumeric(acc_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    TaggedValue rnum = ToNumeric(rhs);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }

                    if (lnum.IsBigInt() != rnum.IsBigInt()) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }

                    if (lnum.IsBigInt()) {
                        auto* b1 = static_cast<JSBigInt*>(lnum.AsHeapObject());
                        auto* b2 = static_cast<JSBigInt*>(rnum.AsHeapObject());
                        acc_ = TaggedValue::FromHeapObject(b1->Multiply(*b2));
                    } else {
                        acc_ = TaggedValue::FromDouble(lnum.ToDouble() * rnum.ToDouble());
                    }
                }
                break;
            }
            case Opcode::Div: {
                uint8_t reg = *pc++;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;

                TaggedValue rhs = frame.GetRegister(reg);
                if (slot_id != 0) {
                    FeedbackSlot& slot = bytecode.GetFeedbackVector().GetSlotFast(slot_id);
                    slot.RecordType(acc_);
                    slot.RecordType(rhs);
                }
                if (AETHER_LIKELY(acc_.IsSmi() && rhs.IsSmi() && rhs.AsSmi() != 0)) {
                    const int64_t n = acc_.AsSmi();
                    const int64_t d = rhs.AsSmi();
                    const int64_t quotient = n / d;
                    if (n % d == 0 && quotient >= INT32_MIN && quotient <= INT32_MAX && !(n == 0 && d < 0)) {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(quotient));
                    } else {
                        acc_ = TaggedValue::FromDouble(static_cast<double>(n) / static_cast<double>(d));
                    }
                } else {
                    TaggedValue lnum = ToNumeric(acc_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    TaggedValue rnum = ToNumeric(rhs);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }

                    if (lnum.IsBigInt() != rnum.IsBigInt()) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }

                    if (lnum.IsBigInt()) {
                        auto* b1 = static_cast<JSBigInt*>(lnum.AsHeapObject());
                        auto* b2 = static_cast<JSBigInt*>(rnum.AsHeapObject());
                        JSBigInt* res = b1->Divide(*b2);
                        if (!res) {
                            SetPendingException(TaggedValue::FromHeapObject(
                                AllocateRuntime<JSError>("RangeError", "Division by zero")));
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        }
                        acc_ = TaggedValue::FromHeapObject(res);
                    } else {
                        acc_ = TaggedValue::FromDouble(lnum.ToDouble() / rnum.ToDouble());
                    }
                }
                break;
            }
            case Opcode::Mod: {
                uint8_t reg = *pc++;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;

                TaggedValue rhs = frame.GetRegister(reg);
                if (slot_id != 0) {
                    FeedbackSlot& slot = bytecode.GetFeedbackVector().GetSlotFast(slot_id);
                    slot.RecordType(acc_);
                    slot.RecordType(rhs);
                }
                if (AETHER_LIKELY(acc_.IsSmi() && rhs.IsSmi() && rhs.AsSmi() != 0)) {
                    const int32_t n = acc_.AsSmi();
                    const int32_t d = rhs.AsSmi();
                    // ECMAScript remainder preserves the dividend sign. The
                    // INT32_MIN/-1 pair is -0 and must not execute the
                    // overflowing C++ signed remainder operation.
                    if (n == INT32_MIN && d == -1) {
                        acc_ = TaggedValue::FromDouble(-0.0);
                    } else {
                        const int32_t rem = n % d;
                        acc_ = (rem == 0 && n < 0)
                            ? TaggedValue::FromDouble(-0.0)
                            : TaggedValue::FromSmi(rem);
                    }
                } else {
                    TaggedValue lnum = ToNumeric(acc_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    TaggedValue rnum = ToNumeric(rhs);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }

                    if (lnum.IsBigInt() != rnum.IsBigInt()) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }

                    if (lnum.IsBigInt()) {
                        auto* b1 = static_cast<JSBigInt*>(lnum.AsHeapObject());
                        auto* b2 = static_cast<JSBigInt*>(rnum.AsHeapObject());
                        JSBigInt* res = b1->Remainder(*b2);
                        if (!res) {
                            SetPendingException(TaggedValue::FromHeapObject(
                                AllocateRuntime<JSError>("RangeError", "Division by zero")));
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        }
                        acc_ = TaggedValue::FromHeapObject(res);
                    } else {
                        acc_ = TaggedValue::FromDouble(std::fmod(lnum.ToDouble(), rnum.ToDouble()));
                    }
                }
                break;
            }
            case Opcode::Exp: {
                uint8_t reg = *pc++;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;

                TaggedValue rhs = frame.GetRegister(reg);
                TaggedValue lnum = ToNumeric(acc_);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                TaggedValue rnum = ToNumeric(rhs);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }

                if (lnum.IsBigInt() != rnum.IsBigInt()) {
                    SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }

                if (lnum.IsBigInt()) {
                    auto* b1 = static_cast<JSBigInt*>(lnum.AsHeapObject());
                    auto* b2 = static_cast<JSBigInt*>(rnum.AsHeapObject());
                    JSBigInt* res = b1->Exponentiate(*b2);
                    if (!res) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("RangeError", "Cannot exponentiate BigInt with negative exponent")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    acc_ = TaggedValue::FromHeapObject(res);
                } else {
                    double base = lnum.ToDouble();
                    double exp = rnum.ToDouble();
                    if (std::isnan(exp)) {
                        acc_ = TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN());
                    } else if (exp == 0.0) {
                        acc_ = TaggedValue::FromDouble(1.0);
                    } else if (std::isnan(base)) {
                        acc_ = TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN());
                    } else if (std::abs(base) == 1.0 && std::isinf(exp)) {
                        acc_ = TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN());
                    } else {
                        acc_ = TaggedValue::FromDouble(std::pow(base, exp));
                    }
                }
                break;
            }
            case Opcode::BitwiseAnd: {
                uint8_t reg = *pc++;
                TaggedValue rhs = frame.GetRegister(reg);
                TaggedValue lnum = ToNumeric(acc_);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                TaggedValue rnum = ToNumeric(rhs);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (lnum.IsBigInt() != rnum.IsBigInt()) {
                    SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (lnum.IsBigInt()) {
                    auto* b1 = static_cast<JSBigInt*>(lnum.AsHeapObject());
                    auto* b2 = static_cast<JSBigInt*>(rnum.AsHeapObject());
                    acc_ = TaggedValue::FromHeapObject(b1->BitwiseAnd(*b2));
                } else {
                    acc_ = TaggedValue::FromSmi(ToInt32(lnum) & ToInt32(rnum));
                }
                break;
            }
            case Opcode::BitwiseOr: {
                uint8_t reg = *pc++;
                TaggedValue rhs = frame.GetRegister(reg);
                TaggedValue lnum = ToNumeric(acc_);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                TaggedValue rnum = ToNumeric(rhs);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (lnum.IsBigInt() != rnum.IsBigInt()) {
                    SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (lnum.IsBigInt()) {
                    auto* b1 = static_cast<JSBigInt*>(lnum.AsHeapObject());
                    auto* b2 = static_cast<JSBigInt*>(rnum.AsHeapObject());
                    acc_ = TaggedValue::FromHeapObject(b1->BitwiseOr(*b2));
                } else {
                    acc_ = TaggedValue::FromSmi(ToInt32(lnum) | ToInt32(rnum));
                }
                break;
            }
            case Opcode::BitwiseXor: {
                uint8_t reg = *pc++;
                TaggedValue rhs = frame.GetRegister(reg);
                TaggedValue lnum = ToNumeric(acc_);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                TaggedValue rnum = ToNumeric(rhs);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (lnum.IsBigInt() != rnum.IsBigInt()) {
                    SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (lnum.IsBigInt()) {
                    auto* b1 = static_cast<JSBigInt*>(lnum.AsHeapObject());
                    auto* b2 = static_cast<JSBigInt*>(rnum.AsHeapObject());
                    acc_ = TaggedValue::FromHeapObject(b1->BitwiseXor(*b2));
                } else {
                    acc_ = TaggedValue::FromSmi(ToInt32(lnum) ^ ToInt32(rnum));
                }
                break;
            }
            case Opcode::ShiftLeft: {
                uint8_t reg = *pc++;
                TaggedValue rhs = frame.GetRegister(reg);
                TaggedValue lnum = ToNumeric(acc_);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                TaggedValue rnum = ToNumeric(rhs);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (lnum.IsBigInt() != rnum.IsBigInt()) {
                    SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (lnum.IsBigInt()) {
                    auto* b1 = static_cast<JSBigInt*>(lnum.AsHeapObject());
                    auto* b2 = static_cast<JSBigInt*>(rnum.AsHeapObject());
                    JSBigInt* res = b1->ShiftLeft(*b2);
                    if (!res) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("RangeError", "Maximum BigInt size exceeded")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    acc_ = TaggedValue::FromHeapObject(res);
                } else {
                    acc_ = TaggedValue::FromSmi(ToInt32(lnum) << (ToUint32(rnum) & 0x1F));
                }
                break;
            }
            case Opcode::ShiftRight: {
                uint8_t reg = *pc++;
                TaggedValue rhs = frame.GetRegister(reg);
                TaggedValue lnum = ToNumeric(acc_);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                TaggedValue rnum = ToNumeric(rhs);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (lnum.IsBigInt() != rnum.IsBigInt()) {
                    SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (lnum.IsBigInt()) {
                    auto* b1 = static_cast<JSBigInt*>(lnum.AsHeapObject());
                    auto* b2 = static_cast<JSBigInt*>(rnum.AsHeapObject());
                    JSBigInt* res = b1->ShiftRight(*b2);
                    if (!res) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("RangeError", "Maximum BigInt size exceeded")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    acc_ = TaggedValue::FromHeapObject(res);
                } else {
                    acc_ = TaggedValue::FromSmi(ToInt32(lnum) >> (ToUint32(rnum) & 0x1F));
                }
                break;
            }
            case Opcode::ShiftRightUnsigned: {
                uint8_t reg = *pc++;
                TaggedValue rhs = frame.GetRegister(reg);
                TaggedValue lnum = ToNumeric(acc_);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                TaggedValue rnum = ToNumeric(rhs);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (lnum.IsBigInt() || rnum.IsBigInt()) {
                    SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("TypeError", "BigInts have no unsigned right shift, use >> instead")));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                uint32_t a = ToUint32(lnum);
                uint32_t shift = ToUint32(rnum) & 0x1F;
                uint32_t res = a >> shift;
                if (res <= static_cast<uint32_t>(INT32_MAX)) {
                    acc_ = TaggedValue::FromSmi(static_cast<int32_t>(res));
                } else {
                    acc_ = TaggedValue::FromDouble(static_cast<double>(res));
                }
                break;
            }
            case Opcode::AddSmi: {
                int32_t imm = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;
                if (AETHER_LIKELY(acc_.IsSmi())) {
                    int64_t sum = static_cast<int64_t>(acc_.AsSmi()) + imm;
                    if (AETHER_LIKELY(sum <= INT32_MAX && sum >= INT32_MIN)) {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(sum));
                    } else {
                        acc_ = TaggedValue::FromDouble(static_cast<double>(sum));
                    }
                } else {
                    TaggedValue lval = acc_;
                    if (lval.IsHeapObject() && (lval.AsHeapObject()->IsJSObject() || lval.AsHeapObject()->IsProxy())) {
                        lval = ToPrimitive(lval, "default");
                        if (has_pending_exception_) {
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        }
                    }
                    if (lval.IsHeapObject() && lval.AsHeapObject()->IsString()) {
                        TaggedValue s1_val = ToStringOp(lval);
                        if (has_pending_exception_) {
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        }
                        JSString* s1 = static_cast<JSString*>(s1_val.AsHeapObject());
                        std::string s2 = std::to_string(imm);
                        if (AETHER_UNLIKELY(static_cast<uint64_t>(s1->Length()) + s2.size() > kMaxStringLength)) {
                            SetPendingException(TaggedValue::FromHeapObject(
                                AllocateRuntime<JSError>("RangeError", "String length exceeds maximum allowed length")));
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        }
                        JSString* s2_obj = AllocateRuntime<JSString>(s2);
                        acc_ = TaggedValue::FromHeapObject(JSString::Concat(s1, s2_obj));
                    } else {
                        TaggedValue lnum = ToNumeric(lval);
                        if (has_pending_exception_) {
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        }
                        if (lnum.IsBigInt()) {
                            SetPendingException(TaggedValue::FromHeapObject(
                                AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        }
                        acc_ = TaggedValue::FromDouble(lnum.ToDouble() + static_cast<double>(imm));
                    }
                }
                break;
            }
            case Opcode::SubSmi: {
                int32_t imm = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;
                if (AETHER_LIKELY(acc_.IsSmi())) {
                    int64_t diff = static_cast<int64_t>(acc_.AsSmi()) - imm;
                    if (AETHER_LIKELY(diff <= INT32_MAX && diff >= INT32_MIN)) {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(diff));
                    } else {
                        acc_ = TaggedValue::FromDouble(static_cast<double>(diff));
                    }
                } else {
                    TaggedValue lnum = ToNumeric(acc_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    if (lnum.IsBigInt()) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    acc_ = TaggedValue::FromDouble(lnum.ToDouble() - static_cast<double>(imm));
                }
                break;
            }
            case Opcode::MulSmi: {
                int32_t imm = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;
                if (AETHER_LIKELY(acc_.IsSmi())) {
                    int64_t prod = static_cast<int64_t>(acc_.AsSmi()) * imm;
                    if (prod == 0 && (acc_.AsSmi() < 0 || imm < 0)) {
                        acc_ = TaggedValue::FromDouble(-0.0);
                    } else if (prod <= INT32_MAX && prod >= INT32_MIN) {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(prod));
                    } else {
                        acc_ = TaggedValue::FromDouble(static_cast<double>(prod));
                    }
                } else {
                    TaggedValue lnum = ToNumeric(acc_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    if (lnum.IsBigInt()) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    acc_ = TaggedValue::FromDouble(lnum.ToDouble() * static_cast<double>(imm));
                }
                break;
            }
            case Opcode::DivSmi: {
                int32_t imm = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;
                if (AETHER_LIKELY(acc_.IsSmi() && imm != 0)) {
                    int64_t n = acc_.AsSmi();
                    int64_t d = imm;
                    int64_t q = n / d;
                    if (n % d == 0 && q >= INT32_MIN && q <= INT32_MAX && !(n == 0 && d < 0)) {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(q));
                    } else {
                        acc_ = TaggedValue::FromDouble(static_cast<double>(n) / static_cast<double>(d));
                    }
                } else {
                    TaggedValue lnum = ToNumeric(acc_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    if (lnum.IsBigInt()) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    acc_ = TaggedValue::FromDouble(lnum.ToDouble() / static_cast<double>(imm));
                }
                break;
            }
            case Opcode::ModSmi: {
                int32_t imm = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;
                if (AETHER_LIKELY(acc_.IsSmi() && imm != 0)) {
                    int32_t n = acc_.AsSmi();
                    int32_t d = imm;
                    if (n == INT32_MIN && d == -1) {
                        acc_ = TaggedValue::FromDouble(-0.0);
                    } else {
                        int32_t rem = n % d;
                        acc_ = (rem == 0 && n < 0) ? TaggedValue::FromDouble(-0.0) : TaggedValue::FromSmi(rem);
                    }
                } else {
                    TaggedValue lnum = ToNumeric(acc_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    if (lnum.IsBigInt()) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    acc_ = TaggedValue::FromDouble(std::fmod(lnum.ToDouble(), static_cast<double>(imm)));
                }
                break;
            }
            case Opcode::BitwiseAndSmi: {
                int32_t imm = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                if (AETHER_LIKELY(acc_.IsSmi())) {
                    acc_ = TaggedValue::FromSmi(acc_.AsSmi() & imm);
                } else {
                    TaggedValue lnum = ToNumeric(acc_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    if (lnum.IsBigInt()) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    acc_ = TaggedValue::FromSmi(ToInt32(lnum) & imm);
                }
                break;
            }
            case Opcode::BitwiseOrSmi: {
                int32_t imm = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                if (AETHER_LIKELY(acc_.IsSmi())) {
                    acc_ = TaggedValue::FromSmi(acc_.AsSmi() | imm);
                } else {
                    TaggedValue lnum = ToNumeric(acc_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    if (lnum.IsBigInt()) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    acc_ = TaggedValue::FromSmi(ToInt32(lnum) | imm);
                }
                break;
            }
            case Opcode::BitwiseXorSmi: {
                int32_t imm = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                if (AETHER_LIKELY(acc_.IsSmi())) {
                    acc_ = TaggedValue::FromSmi(acc_.AsSmi() ^ imm);
                } else {
                    TaggedValue lnum = ToNumeric(acc_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    if (lnum.IsBigInt()) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    acc_ = TaggedValue::FromSmi(ToInt32(lnum) ^ imm);
                }
                break;
            }
            case Opcode::ShiftLeftSmi: {
                uint8_t imm = *pc++;
                if (AETHER_LIKELY(acc_.IsSmi())) {
                    acc_ = TaggedValue::FromSmi(acc_.AsSmi() << (imm & 0x1F));
                } else {
                    TaggedValue lnum = ToNumeric(acc_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    if (lnum.IsBigInt()) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    acc_ = TaggedValue::FromSmi(ToInt32(lnum) << (imm & 0x1F));
                }
                break;
            }
            case Opcode::ShiftRightSmi: {
                uint8_t imm = *pc++;
                if (AETHER_LIKELY(acc_.IsSmi())) {
                    acc_ = TaggedValue::FromSmi(acc_.AsSmi() >> (imm & 0x1F));
                } else {
                    TaggedValue lnum = ToNumeric(acc_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    if (lnum.IsBigInt()) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    acc_ = TaggedValue::FromSmi(ToInt32(lnum) >> (imm & 0x1F));
                }
                break;
            }
            case Opcode::ShiftRightUnsignedSmi: {
                uint8_t imm = *pc++;
                if (AETHER_LIKELY(acc_.IsSmi())) {
                    uint32_t res = static_cast<uint32_t>(acc_.AsSmi()) >> (imm & 0x1F);
                    if (res <= static_cast<uint32_t>(INT32_MAX)) {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(res));
                    } else {
                        acc_ = TaggedValue::FromDouble(static_cast<double>(res));
                    }
                } else {
                    TaggedValue lnum = ToNumeric(acc_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    if (lnum.IsBigInt()) {
                        SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("TypeError", "Cannot mix BigInt and other types, use explicit conversions")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    uint32_t res = ToUint32(lnum) >> (imm & 0x1F);
                    if (res <= static_cast<uint32_t>(INT32_MAX)) {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(res));
                    } else {
                        acc_ = TaggedValue::FromDouble(static_cast<double>(res));
                    }
                }
                break;
            }
            case Opcode::TestEqual: {
                uint8_t reg = *pc++;
                TaggedValue rhs = frame.GetRegister(reg);
                bool eq = IsLooselyEqual(acc_, rhs);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                acc_ = TaggedValue::FromBoolean(eq);
                break;
            }
            case Opcode::TestStrictEqual: {
                uint8_t reg = *pc++;
                TaggedValue rhs = frame.GetRegister(reg);
                acc_ = TaggedValue::FromBoolean(IsStrictlyEqual(acc_, rhs));
                break;
            }
            case Opcode::TestNotEqual: {
                uint8_t reg = *pc++;
                TaggedValue rhs = frame.GetRegister(reg);
                bool eq = IsLooselyEqual(acc_, rhs);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                acc_ = TaggedValue::FromBoolean(!eq);
                break;
            }
            case Opcode::TestStrictNotEqual: {
                uint8_t reg = *pc++;
                TaggedValue rhs = frame.GetRegister(reg);
                acc_ = TaggedValue::FromBoolean(!IsStrictlyEqual(acc_, rhs));
                break;
            }
            case Opcode::TestLessThan: {
                uint8_t reg = *pc++;
                TaggedValue rhs = frame.GetRegister(reg);
                RelationalResult res = AbstractRelationalComparison(acc_, rhs, true);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                acc_ = TaggedValue::FromBoolean(res == RelationalResult::True);
                break;
            }
            case Opcode::TestGreaterThan: {
                uint8_t reg = *pc++;
                TaggedValue rhs = frame.GetRegister(reg);
                RelationalResult res = AbstractRelationalComparison(rhs, acc_, false);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                acc_ = TaggedValue::FromBoolean(res == RelationalResult::True);
                break;
            }
            case Opcode::TestLessThanOrEqual: {
                uint8_t reg = *pc++;
                TaggedValue rhs = frame.GetRegister(reg);
                RelationalResult res = AbstractRelationalComparison(rhs, acc_, false);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                acc_ = TaggedValue::FromBoolean(res == RelationalResult::False);
                break;
            }
            case Opcode::TestGreaterThanOrEqual: {
                uint8_t reg = *pc++;
                TaggedValue rhs = frame.GetRegister(reg);
                RelationalResult res = AbstractRelationalComparison(acc_, rhs, true);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                acc_ = TaggedValue::FromBoolean(res == RelationalResult::False);
                break;
            }
            case Opcode::TestInstanceOf: {
                uint8_t reg = *pc++;
                TaggedValue rhs = frame.GetRegister(reg);
                TaggedValue res = InstanceofOperator(acc_, rhs);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                acc_ = res;
                break;
            }
            case Opcode::TestIn: {
                uint8_t rhs_reg = *pc++;
                TaggedValue rhs_val = frame.GetRegister(rhs_reg);
                TaggedValue prop_val = acc_;

                if (!rhs_val.IsHeapObject() || !rhs_val.AsHeapObject()->IsJSObject()) {
                    TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot use 'in' operator to search for '" + prop_val.ToString() + "' in non-object"));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = exc;
                    } else {
                        has_pending_exception_ = true;
                        pending_exception_ = exc;
                        return exc;
                    }
                    break;
                }

                std::string prop_name = prop_val.ToString();
                bool res = HasProperty(rhs_val, prop_name);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                acc_ = TaggedValue::FromBoolean(res);
                break;
            }
            case Opcode::TestInWith: {
                uint8_t rhs_reg = *pc++;
                TaggedValue rhs_val = frame.GetRegister(rhs_reg);
                TaggedValue prop_val = acc_;

                if (!rhs_val.IsHeapObject() || !rhs_val.AsHeapObject()->IsJSObject()) {
                    acc_ = TaggedValue::FromBoolean(false);
                    break;
                }

                std::string prop_name = prop_val.ToString();
                bool res = HasProperty(rhs_val, prop_name);
                if (res) {
                    TaggedValue unscopables = GetProperty(rhs_val, "@@unscopables");
                    if (unscopables.IsHeapObject() && unscopables.AsHeapObject()->IsJSObject()) {
                        TaggedValue blocked = GetProperty(unscopables, prop_name);
                        if (blocked.ToBoolean()) {
                            res = false;
                        }
                    }
                }
                acc_ = TaggedValue::FromBoolean(res);
                break;
            }
            case Opcode::TestPrivateIn: {
                uint16_t name_idx = pc[0] | (pc[1] << 8); pc += 2;
                if (!acc_.IsHeapObject() || !acc_.AsHeapObject()->IsJSObject()) {
                    TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot use 'in' operator to search for private field in non-object"));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = exc;
                    } else {
                        has_pending_exception_ = true;
                        pending_exception_ = exc;
                        return exc;
                    }
                    break;
                }

                std::string raw_name = static_cast<JSString*>(bytecode.Constants()[name_idx].AsHeapObject())->Value();
                JSObject* js_obj = static_cast<JSObject*>(acc_.AsHeapObject());
                std::string priv_key = "__private__" + raw_name;
                std::string get_key = "__get__#" + raw_name;
                std::string set_key = "__set__#" + raw_name;
                std::string hash_key = "#" + raw_name;
                std::string static_hash = "__static__#" + raw_name;
                std::string static_get = "__static____get__#" + raw_name;
                std::string static_set = "__static____set__#" + raw_name;

                bool found = js_obj->HasNamedProperty(priv_key) ||
                             js_obj->HasNamedProperty(get_key) ||
                             js_obj->HasNamedProperty(set_key) ||
                             js_obj->HasNamedProperty(hash_key) ||
                             js_obj->HasNamedProperty(static_hash) ||
                             js_obj->HasNamedProperty(static_get) ||
                             js_obj->HasNamedProperty(static_set) ||
                             HasProperty(acc_, priv_key) ||
                             HasProperty(acc_, get_key) ||
                             HasProperty(acc_, set_key) ||
                             HasProperty(acc_, hash_key);
                acc_ = TaggedValue::FromBoolean(found);

                break;
            }
            case Opcode::TestNull: {
                acc_ = TaggedValue::FromBoolean(acc_.IsNull());
                break;
            }
            case Opcode::TestUndefined: {
                acc_ = TaggedValue::FromBoolean(acc_.IsUndefined());
                break;
            }
            case Opcode::TestTypeOf: {
                uint16_t type_const = pc[0] | (pc[1] << 8);
                pc += 2;
                TaggedValue expected_val = bytecode.Constants()[type_const];
                std::string expected = (expected_val.IsHeapObject() && expected_val.AsHeapObject()->IsString()) ?
                                       static_cast<JSString*>(expected_val.AsHeapObject())->Value() : "";
                std::string actual = "";
                if (acc_.IsSmi() || acc_.IsDouble()) {
                    actual = "number";
                } else if (acc_.IsBoolean()) {
                    actual = "boolean";
                } else if (acc_.IsUndefined()) {
                    actual = "undefined";
                } else if (acc_.IsNull()) {
                    actual = "object";
                } else if (acc_.IsSymbol()) {
                    actual = "symbol";
                } else if (acc_.IsHeapObject()) {
                    auto* h = acc_.AsHeapObject();
                    if (h->IsString()) {
                        actual = "string";
                    } else if (h->IsBigInt()) {
                        actual = "bigint";
                    } else if (h->IsFunction() || h->IsNativeFunction() || (h->IsProxy() && static_cast<JSProxy*>(h)->IsCallable())) {
                        actual = "function";
                    } else {
                        actual = "object";
                    }
                } else {
                    actual = "undefined";
                }
                acc_ = TaggedValue::FromBoolean(actual == expected);
                break;
            }
            case Opcode::Jump: {
                const size_t jump_op_off = static_cast<size_t>((pc - 1) - code_start);
                int32_t offset = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                pc += offset;
                if (offset < 0) {
                    if (++osr_backedge_count == 4096) {
                        Aether_JIT_TryPromoteTier2(&bytecode);
                    }
                    size_t osr_idx = kOSRSlots;
                    size_t osr_free = kOSRSlots;
                    for (size_t k = 0; k < kOSRSlots; ++k) {
                        if (osr_targets[k] == pc) { osr_idx = k; break; }
                        if (!osr_targets[k] && osr_free == kOSRSlots) osr_free = k;
                    }
                    if (osr_idx == kOSRSlots) {
                        osr_idx = (osr_free < kOSRSlots) ? osr_free : osr_next_evict;
                        if (osr_free == kOSRSlots) osr_next_evict = (osr_next_evict + 1) & (kOSRSlots - 1);
                        osr_targets[osr_idx] = pc;
                        osr_hits[osr_idx] = 0;
                        osr_codes[osr_idx].reset();
                        osr_deopts[osr_idx] = 0;
                    }
                    if (++osr_hits[osr_idx] == 64 && osr_deopts[osr_idx] < 4 && !Options::Get().interpreter_only) {
                        const size_t lstart = static_cast<size_t>(pc - code_start);
                        const size_t lend = jump_op_off + 5;
                        if (TryOSRScalarObjLoop(bytecode, frame, lstart, jump_op_off, lend)) {
                            osr_hits[osr_idx] = 63;
                        } else {
                            std::shared_ptr<ExecutableMemory> osr_code = osr_codes[osr_idx];
                            if (!osr_code) {
                                osr_code = bytecode.GetLoopOSRCode(lstart, lend);
                                if (!osr_code && BaselineJIT::CanCompileLoopOSR(bytecode, lstart, lend)) {
                                    if (auto compiled = BaselineJIT::CompileLoopOSR(bytecode, lstart, lend)) {
                                        osr_code = std::shared_ptr<ExecutableMemory>(std::move(compiled));
                                        bytecode.SetLoopOSRCode(lstart, lend, osr_code);
                                    }
                                }
                                if (osr_code) osr_codes[osr_idx] = osr_code;
                            }
                            if (osr_code) {
                                ActiveJITCallGuard jit_guard;
                                LexicalEnvironment* prev_env = g_jit_current_env;
                                uint64_t prev_this = g_jit_current_this;
                                g_jit_current_env = frame.GetEnvironment();
                                g_jit_current_this = frame.GetThis().RawBits();
                                uint32_t deopt_pc = static_cast<uint32_t>(lstart);
                                bool exited = BaselineJIT::InvokeLoopOSR(
                                    *osr_code,
                                    frame.GetRegisters().data(),
                                    &acc_,
                                    &deopt_pc);
                                g_jit_current_env = prev_env;
                                g_jit_current_this = prev_this;
                                if (exited) {
                                    pc = code_start + lend;
                                    // Keep compiled OSR code hot: re-enter immediately on the next outer iteration!
                                    osr_hits[osr_idx] = 63;
                                } else if (has_pending_exception_) {
                                    if (frame.HasExceptionHandler()) {
                                        auto h = frame.PopExceptionHandler();
                                        pc = h.target_pc;
                                        frame.SetEnvironment(h.env);
                                        acc_ = pending_exception_;
                                        has_pending_exception_ = false;
                                    } else {
                                        return pending_exception_;
                                    }
                                } else {
                                    pc = code_start + deopt_pc;
                                    osr_hits[osr_idx] = 0;
                                    ++osr_deopts[osr_idx];
                                }
                            }
                        }
                    }
                    if (AETHER_UNLIKELY(heap.GCAllowed() && (heap.IsSafepointRequested() || Options::Get().gc_at_safepoints))) {
                        heap.CollectAtSafepoint();
                    }
                }
                break;
            }
            case Opcode::JumpIfTrue: {
                int32_t offset = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                if (acc_.ToBoolean()) {
                    pc += offset;
                    if (offset < 0 && AETHER_UNLIKELY(heap.GCAllowed() && (heap.IsSafepointRequested() || Options::Get().gc_at_safepoints))) {
                        heap.CollectAtSafepoint();
                    }
                }
                break;
            }
            case Opcode::JumpIfFalse: {
                int32_t offset = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                if (!acc_.ToBoolean()) {
                    pc += offset;
                    if (offset < 0 && AETHER_UNLIKELY(heap.GCAllowed() && (heap.IsSafepointRequested() || Options::Get().gc_at_safepoints))) {
                        heap.CollectAtSafepoint();
                    }
                }
                break;
            }
            case Opcode::JumpIfNotNullish: {
                int32_t offset = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                if (!acc_.IsNull() && !acc_.IsUndefined()) {
                    pc += offset;
                    if (offset < 0 && AETHER_UNLIKELY(heap.GCAllowed() && (heap.IsSafepointRequested() || Options::Get().gc_at_safepoints))) {
                        heap.CollectAtSafepoint();
                    }
                }
                break;
            }
            case Opcode::JumpIfNullish: {
                int32_t offset = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                if (acc_.IsNull() || acc_.IsUndefined()) {
                    pc += offset;
                    if (offset < 0 && AETHER_UNLIKELY(heap.GCAllowed() && (heap.IsSafepointRequested() || Options::Get().gc_at_safepoints))) {
                        heap.CollectAtSafepoint();
                    }
                }
                break;
            }
            case Opcode::JumpIfUndefined: {
                int32_t offset = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                if (acc_.IsUndefined()) {
                    pc += offset;
                    if (offset < 0 && AETHER_UNLIKELY(heap.GCAllowed() && (heap.IsSafepointRequested() || Options::Get().gc_at_safepoints))) {
                        heap.CollectAtSafepoint();
                    }
                }
                break;
            }
            case Opcode::JumpIfNotUndefined: {
                int32_t offset = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                if (!acc_.IsUndefined()) {
                    pc += offset;
                    if (offset < 0 && AETHER_UNLIKELY(heap.GCAllowed() && (heap.IsSafepointRequested() || Options::Get().gc_at_safepoints))) {
                        heap.CollectAtSafepoint();
                    }
                }
                break;
            }
            case Opcode::JumpIfNull: {
                int32_t offset = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                if (acc_.IsNull()) {
                    pc += offset;
                    if (offset < 0 && AETHER_UNLIKELY(heap.GCAllowed() && (heap.IsSafepointRequested() || Options::Get().gc_at_safepoints))) {
                        heap.CollectAtSafepoint();
                    }
                }
                break;
            }
            case Opcode::JumpIfNotNull: {
                int32_t offset = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                if (!acc_.IsNull()) {
                    pc += offset;
                    if (offset < 0 && AETHER_UNLIKELY(heap.GCAllowed() && (heap.IsSafepointRequested() || Options::Get().gc_at_safepoints))) {
                        heap.CollectAtSafepoint();
                    }
                }
                break;
            }
            case Opcode::LdaNamed: {
                uint8_t obj_reg = *pc++;
                uint16_t name_idx = pc[0] | (pc[1] << 8);
                pc += 2;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;

                TaggedValue obj_val = frame.GetRegister(obj_reg);
                TaggedValue prop_name_val = bytecode.Constants()[name_idx];
                assert(prop_name_val.IsHeapObject() && prop_name_val.AsHeapObject()->IsString());
                std::string fallback_prop_str;
                std::string_view prop_key = GetStringViewOrUtf8(static_cast<JSString*>(prop_name_val.AsHeapObject()), fallback_prop_str);

                if (!obj_val.IsHeapObject()) {
                    if (obj_val.IsNumber() && Realm::Current() && Realm::Current()->GetNumberPrototype()) {
                        acc_ = Realm::Current()->GetNumberPrototype()->GetNamedPropertyWithReceiver(prop_key, obj_val);
                        break;
                    }
                    if (obj_val.IsBoolean() && Realm::Current() && Realm::Current()->GetBooleanPrototype()) {
                        acc_ = Realm::Current()->GetBooleanPrototype()->GetNamedPropertyWithReceiver(prop_key, obj_val);
                        break;
                    }
                    if (obj_val.IsString() && Realm::Current() && Realm::Current()->GetStringPrototype()) {
                        if (prop_key == "length") {
                            acc_ = TaggedValue::FromSmi(static_cast<int32_t>(obj_val.ToString().length()));
                            break;
                        }
                        acc_ = Realm::Current()->GetStringPrototype()->GetNamedPropertyWithReceiver(prop_key, obj_val);
                        break;
                    }
                    if (obj_val.IsUndefined() || obj_val.IsNull()) {
                        TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot read properties of undefined or null"));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = exc;
                        } else {
                            has_pending_exception_ = true;
                            pending_exception_ = exc;
                            return exc;
                        }
                        break;
                    }
                    acc_ = TaggedValue::Undefined();
                    break;
                }

                if (obj_val.AsHeapObject()->IsSymbol()) {
                    if (Realm::Current() && Realm::Current()->GetSymbolPrototype()) {
                        acc_ = Realm::Current()->GetSymbolPrototype()->GetNamedPropertyWithReceiver(prop_key, obj_val);
                        break;
                    }
                    acc_ = TaggedValue::Undefined();
                    break;
                }

                if (obj_val.AsHeapObject()->IsBigInt()) {
                    if (Realm::Current() && Realm::Current()->GetBigIntPrototype()) {
                        acc_ = Realm::Current()->GetBigIntPrototype()->GetNamedPropertyWithReceiver(prop_key, obj_val);
                        break;
                    }
                    acc_ = TaggedValue::Undefined();
                    break;
                }

                if (obj_val.AsHeapObject()->IsProxy()) {
                    acc_ = ProxyGet(static_cast<JSProxy*>(obj_val.AsHeapObject()), prop_key, obj_val);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                    }
                    break;
                }

                if (prop_key == "new.target") {
                    acc_ = current_new_target_;
                    break;
                }

                if (obj_val.AsHeapObject()->IsFunction()) {
                    auto* fn_obj = static_cast<JSObject*>(obj_val.AsHeapObject());
                    if (prop_key == "name") {
                        if (fn_obj->HasNamedProperty("name") || fn_obj->HasAccessor("name")) {
                            // Fall through to normal object property lookup
                        } else if (obj_val.AsHeapObject()->GetType() == HeapObjectType::JSFunction) {
                            acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>(static_cast<JSFunction*>(obj_val.AsHeapObject())->Name()));
                            break;
                        } else if (obj_val.AsHeapObject()->GetType() == HeapObjectType::JSNativeFunction) {
                            acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>(static_cast<JSNativeFunction*>(obj_val.AsHeapObject())->Name()));
                            break;
                        }
                    }
                    if (prop_key == "length") {
                        if (fn_obj->HasNamedProperty("length") || fn_obj->HasAccessor("length")) {
                            // Fall through to normal object property lookup
                        } else if (obj_val.AsHeapObject()->GetType() == HeapObjectType::JSFunction) {
                            auto* fn = static_cast<JSFunction*>(obj_val.AsHeapObject());
                            uint32_t len = fn->GetBytecode() ? fn->GetBytecode()->Length() : 0;
                            acc_ = TaggedValue::FromSmi(static_cast<int32_t>(len));
                            break;
                        }
                    }

                    if (obj_val.AsHeapObject()->GetType() == HeapObjectType::JSFunction) {
                        auto* fn = static_cast<JSFunction*>(obj_val.AsHeapObject());
                        if (prop_key == "prototype") {
                            if (!fn->IsArrow() && !fn->IsAsync()) {
                                if (fn->GetConstructorPrototype().IsEmpty()) {
                                    acc_ = TaggedValue::FromHeapObject(fn->GetOrCreateConstructorPrototype());
                                } else {
                                    acc_ = fn->GetConstructorPrototype();
                                }
                                break;
                            }
                        }
                    }
                }

                if (obj_val.AsHeapObject()->IsString()) {
                    auto* str_obj = static_cast<JSString*>(obj_val.AsHeapObject());
                    if (prop_key == "length") {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(str_obj->Length()));
                        break;
                    }
                    if (Realm::Current() && Realm::Current()->GetStringPrototype()) {
                        acc_ = Realm::Current()->GetStringPrototype()->GetNamedProperty(prop_key);
                        break;
                    }
                    acc_ = TaggedValue::Undefined();
                    break;
                }

                if (obj_val.AsHeapObject()->IsArray() && prop_key == "length") {
                    size_t len = static_cast<JSArray*>(obj_val.AsHeapObject())->Length();
                    acc_ = len <= 0x7FFFFFFFULL ? TaggedValue::FromSmi(static_cast<int32_t>(len))
                                                : TaggedValue::FromDouble(static_cast<double>(len));
                    break;
                }

                if (obj_val.AsHeapObject()->IsTypedArray()) {
                    auto* t_arr = static_cast<JSTypedArray*>(obj_val.AsHeapObject());
                    if (prop_key == "length") {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(t_arr->Length()));
                        break;
                    }
                    if (prop_key == "byteLength") {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(t_arr->ByteLength()));
                        break;
                    }
                    if (prop_key == "byteOffset") {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(t_arr->ByteOffset()));
                        break;
                    }
                    if (prop_key == "buffer") {
                        acc_ = t_arr->Buffer() ? TaggedValue::FromHeapObject(t_arr->Buffer()) : TaggedValue::Undefined();
                        break;
                    }
                    if (prop_key == "BYTES_PER_ELEMENT") {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(t_arr->BytesPerElement()));
                        break;
                    }
                }

                if (obj_val.AsHeapObject()->IsArrayBuffer()) {
                    auto* ab = static_cast<JSArrayBuffer*>(obj_val.AsHeapObject());
                    if (prop_key == "byteLength") {
                        acc_ = TaggedValue::FromDouble(static_cast<double>(ab->ByteLength()));
                        break;
                    }
                    if (prop_key == "maxByteLength") {
                        acc_ = TaggedValue::FromDouble(static_cast<double>(ab->MaxByteLength()));
                        break;
                    }
                    if (prop_key == "growable") {
                        acc_ = TaggedValue::FromBoolean(ab->IsGrowable());
                        break;
                    }
                }

                if (obj_val.AsHeapObject()->IsDataView()) {
                    auto* dv = static_cast<JSDataView*>(obj_val.AsHeapObject());
                    if (prop_key == "byteLength") {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(dv->ByteLength()));
                        break;
                    }
                    if (prop_key == "byteOffset") {
                        acc_ = TaggedValue::FromSmi(static_cast<int32_t>(dv->ByteOffset()));
                        break;
                    }
                    if (prop_key == "buffer") {
                        acc_ = dv->Buffer() ? TaggedValue::FromHeapObject(dv->Buffer()) : TaggedValue::Undefined();
                        break;
                    }
                }

                assert(obj_val.AsHeapObject()->IsJSObject());
                JSObject* js_obj = static_cast<JSObject*>(obj_val.AsHeapObject());

                // Inline Cache check (Monomorphic own + depth-1 proto + 4-entry Polymorphic PIC)
                FeedbackSlot& ic_slot = bytecode.GetFeedbackVector().GetSlotFast(slot_id);
                Shape* obj_shape = js_obj->GetShape();
                if (obj_shape == nullptr && Realm::Current()) {
                    obj_shape = Realm::Current()->GetRootShape();
                    js_obj->SetShape(obj_shape);
                }

                if (obj_shape && AETHER_LIKELY(ic_slot.state == FeedbackSlot::State::Monomorphic && ic_slot.cached_shape == obj_shape)) {
                    if (AETHER_LIKELY(!ic_slot.is_proto_load && !js_obj->HasAnyAccessorsOrDeleted())) {
                        // Monomorphic own IC hit
                        TaggedValue v = js_obj->GetFastSlot(ic_slot.cached_slot, ic_slot.cached_in_object);
                        if (AETHER_LIKELY(!v.IsEmpty())) {
                            acc_ = v;
                            break;
                        }
                    }
                    if (ic_slot.is_proto_load && !js_obj->HasAnyAccessorsOrDeleted()) {
                        JSObject* proto = js_obj->GetPrototype();
                        if (proto && proto->GetShape() == ic_slot.target_shape && !proto->HasAnyAccessorsOrDeleted()) {
                            // Monomorphic depth-1 prototype IC hit (e.g. class/prototype methods)
                            TaggedValue v = proto->GetFastSlot(ic_slot.cached_slot, ic_slot.cached_in_object);
                            if (AETHER_LIKELY(!v.IsEmpty())) {
                                acc_ = v;
                                break;
                            }
                        }
                    }
                } else if (obj_shape && ic_slot.state == FeedbackSlot::State::Polymorphic && !js_obj->HasAnyAccessorsOrDeleted()) {
                    bool pic_hit = false;
                    for (uint8_t i = 0; i < ic_slot.poly_count; ++i) {
                        const auto& e = ic_slot.poly[i];
                        if (e.shape == obj_shape) {
                            if (!e.is_proto) {
                                TaggedValue v = js_obj->GetFastSlot(e.slot, e.in_object != 0);
                                if (AETHER_LIKELY(!v.IsEmpty())) { acc_ = v; pic_hit = true; }
                            } else {
                                JSObject* proto = js_obj->GetPrototype();
                                if (proto && proto->GetShape() == e.aux_shape && !proto->HasAnyAccessorsOrDeleted()) {
                                    TaggedValue v = proto->GetFastSlot(e.slot, e.in_object != 0);
                                    if (AETHER_LIKELY(!v.IsEmpty())) { acc_ = v; pic_hit = true; }
                                }
                            }
                            break;
                        }
                    }
                    if (pic_hit) break;
                }

                {
                    // IC Miss: Slow path lookup and PIC update
                    acc_ = js_obj->GetNamedPropertyWithReceiver(prop_key, obj_val);

                    if (obj_shape && ic_slot.state != FeedbackSlot::State::Megamorphic &&
                        !js_obj->IsFunction() && !js_obj->HasAnyAccessorsOrDeleted()) {
                        if (const PropertyDescriptor* desc = obj_shape->LookupProperty(prop_key)) {
                            if (!js_obj->GetFastSlot(desc->slot_index, desc->is_in_object).IsEmpty()) {
                                ic_slot.RecordLoadIC(obj_shape, desc->slot_index, desc->is_in_object, nullptr);
                            }
                        } else if (!js_obj->IsArray() || !js_obj->HasOwnProperty(prop_key)) {
                            if (JSObject* proto = js_obj->GetPrototype()) {
                                Shape* proto_shape = proto->GetShape();
                                if (proto_shape && !proto->HasAnyAccessorsOrDeleted()) {
                                    if (const PropertyDescriptor* pdesc = proto_shape->LookupProperty(prop_key)) {
                                        if (!proto->GetFastSlot(pdesc->slot_index, pdesc->is_in_object).IsEmpty()) {
                                            ic_slot.RecordLoadIC(obj_shape, pdesc->slot_index, pdesc->is_in_object, proto_shape);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                break;
            }
            case Opcode::LdaPrivate: {
                uint8_t obj_reg = *pc++;
                uint16_t name_idx = pc[0] | (pc[1] << 8); pc += 2;
                TaggedValue obj = frame.GetRegister(obj_reg);
                std::string raw_name = static_cast<JSString*>(bytecode.Constants()[name_idx].AsHeapObject())->Value();
                std::string key = "__private__" + raw_name;
                std::string getter_key = "__get__#" + raw_name;
                if (!obj.IsHeapObject() || !obj.AsHeapObject()->IsJSObject()) {
                    SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Private member access on non-object")));
                    return pending_exception_;
                }
                if (HasProperty(obj, getter_key)) {
                    TaggedValue getter = GetProperty(obj, getter_key);
                    frame_roots.CreateHandle(getter);
                    if (getter.IsHeapObject() && getter.AsHeapObject()->IsUserFunction()) {
                        auto* fn = static_cast<JSFunction*>(getter.AsHeapObject());
                        acc_ = Execute(*fn->GetBytecode(), {}, obj, fn->GetEnvironment());
                        if (has_pending_exception_) {
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                        }
                        break;
                    }
                }
                acc_ = static_cast<JSObject*>(obj.AsHeapObject())->GetNamedProperty(key);
                break;
            }
            case Opcode::StaPrivate: {
                uint8_t obj_reg = *pc++;
                uint16_t name_idx = pc[0] | (pc[1] << 8); pc += 2;
                TaggedValue obj = frame.GetRegister(obj_reg);
                std::string raw_name = static_cast<JSString*>(bytecode.Constants()[name_idx].AsHeapObject())->Value();
                std::string key = "__private__" + raw_name;
                std::string setter_key = "__set__#" + raw_name;
                if (!obj.IsHeapObject() || !obj.AsHeapObject()->IsJSObject()) {
                    SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Private member access on non-object")));
                    return pending_exception_;
                }
                JSObject* js_obj = static_cast<JSObject*>(obj.AsHeapObject());
                if (HasProperty(obj, setter_key)) {
                    TaggedValue setter = GetProperty(obj, setter_key);
                    frame_roots.CreateHandle(setter);
                    if (setter.IsHeapObject() && setter.AsHeapObject()->IsUserFunction()) {
                        auto* fn = static_cast<JSFunction*>(setter.AsHeapObject());
                        Execute(*fn->GetBytecode(), {acc_}, obj, fn->GetEnvironment());
                        if (has_pending_exception_) {
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                        }
                        break;
                    }
                }
                if (!js_obj->HasNamedProperty(key) && !HasProperty(obj, key)) {
                    TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot write private member to an object whose class did not declare it"));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = exc;
                    } else {
                        has_pending_exception_ = true;
                        pending_exception_ = exc;
                        return exc;
                    }
                    break;
                }
                if (js_obj->HasNamedProperty(key)) {
                    PropertyAttributes attrs = js_obj->GetOwnPropertyAttributes(key);
                    if (!(attrs & PropertyAttributes::Writable)) {
                        TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot assign to private method"));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = exc;
                        } else {
                            has_pending_exception_ = true;
                            pending_exception_ = exc;
                            return exc;
                        }
                        break;
                    }
                }
                uint32_t sid = 10000;
                js_obj->SetNamedProperty(key, acc_, sid);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                }
                break;
            }
            case Opcode::StaNamed: {
                uint8_t obj_reg = *pc++;
                uint16_t name_idx = pc[0] | (pc[1] << 8);
                pc += 2;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;

                TaggedValue obj_val = frame.GetRegister(obj_reg);
                // Ultra-fast monomorphic JSObject IC hit before string lookup or exotic type checks.
                if (AETHER_LIKELY(obj_val.IsHeapObject())) {
                    HeapObject* ho = obj_val.AsHeapObject();
                    if (AETHER_LIKELY(ho->GetType() == HeapObjectType::JSObject)) {
                        JSObject* js_obj = static_cast<JSObject*>(ho);
                        FeedbackSlot& ic_slot = bytecode.GetFeedbackVector().GetSlotFast(slot_id);
                        Shape* obj_shape = js_obj->GetShape();
                        if (AETHER_LIKELY(ic_slot.state == FeedbackSlot::State::Monomorphic &&
                                          ic_slot.cached_shape == obj_shape &&
                                          !js_obj->IsFrozen() && js_obj->IsExtensible())) {
                            if (AETHER_LIKELY(ic_slot.target_shape == nullptr)) {
                                js_obj->SetFastSlot(ic_slot.cached_slot, ic_slot.cached_in_object, acc_);
                                break;
                            }
                            if (AETHER_LIKELY(!js_obj->GetExtraData())) {
                                JSObject* proto = js_obj->GetPrototype();
                                const bool clean_proto = !proto || (!proto->GetPrototype() && proto->AccessorCount() == 0);
                                if (AETHER_LIKELY(clean_proto)) {
                                    if (AETHER_LIKELY(ic_slot.cached_in_object)) {
                                        js_obj->SetFastSlot(ic_slot.cached_slot, true, acc_);
                                        js_obj->SetShape(ic_slot.target_shape);
                                        break;
                                    }
                                    js_obj->PrepareFastSlot(ic_slot.cached_slot, false);
                                    js_obj->GetOutOfLineSlots()->Set(ic_slot.cached_slot - Shape::kDefaultInObjectProperties, acc_);
                                    if (AETHER_UNLIKELY(js_obj->IsOld() && acc_.IsHeapObject())) {
                                        RecordWriteBarrier(js_obj, acc_);
                                    }
                                    js_obj->SetShape(ic_slot.target_shape);
                                    break;
                                }
                            }
                        }
                    }
                }
                TaggedValue prop_name_val = bytecode.Constants()[name_idx];
                assert(prop_name_val.IsHeapObject() && prop_name_val.AsHeapObject()->IsString());
                std::string fallback_prop_str;
                std::string_view prop_key = GetStringViewOrUtf8(static_cast<JSString*>(prop_name_val.AsHeapObject()), fallback_prop_str);

                if (!obj_val.IsHeapObject()) {
                    if (obj_val.IsNullOrUndefined()) {
                        TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot set property '" + std::string(prop_key) + "' of " + (obj_val.IsNull() ? "null" : "undefined")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = exc;
                        } else {
                            has_pending_exception_ = true;
                            pending_exception_ = exc;
                            return exc;
                        }
                        break;
                    }
                    if (is_strict_mode_) {
                        TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot create property '" + std::string(prop_key) + "' on primitive"));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = exc;
                        } else {
                            has_pending_exception_ = true;
                            pending_exception_ = exc;
                            return exc;
                        }
                    }
                    break;
                }

                if (obj_val.AsHeapObject()->IsProxy()) {
                    ProxySet(static_cast<JSProxy*>(obj_val.AsHeapObject()), prop_key, acc_, obj_val);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                    }
                    break;
                }

                if (obj_val.AsHeapObject()->GetType() == HeapObjectType::JSFunction) {
                    auto* fn = static_cast<JSFunction*>(obj_val.AsHeapObject());
                    if (prop_key == "prototype") {
                        fn->SetConstructorPrototype(acc_);
                        break;
                    }
                }

                if (obj_val.AsHeapObject()->IsString() || obj_val.AsHeapObject()->IsSymbol()) {
                    // String and Symbol primitives are immutable in ECMAScript
                    if (is_strict_mode_) {
                        TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot assign to read only property of primitive"));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = exc;
                        } else {
                            has_pending_exception_ = true;
                            pending_exception_ = exc;
                            return exc;
                        }
                    }
                    break;
                }

                assert(obj_val.AsHeapObject()->IsJSObject());
                JSObject* js_obj = static_cast<JSObject*>(obj_val.AsHeapObject());

                // Inline Cache check (supports both overwrite and transition ICs)
                FeedbackSlot& ic_slot = bytecode.GetFeedbackVector().GetSlotFast(slot_id);
                Shape* obj_shape = js_obj->GetShape();

                if (AETHER_LIKELY(ic_slot.state == FeedbackSlot::State::Monomorphic && ic_slot.cached_shape == obj_shape && !js_obj->IsFrozen() && js_obj->IsExtensible())) {
                    if (AETHER_LIKELY(ic_slot.target_shape == nullptr)) {
                        // Overwrite IC Hit: Direct O(1) slot write
                        js_obj->SetFastSlot(ic_slot.cached_slot, ic_slot.cached_in_object, acc_);
                        break;
                    }
                    JSObject* proto = js_obj->GetPrototype();
                    const bool clean_proto = !proto || (!proto->GetPrototype() && proto->AccessorCount() == 0);
                    if (AETHER_LIKELY(!js_obj->IsArray() && !js_obj->IsFunction() && clean_proto)) {
                        if (AETHER_LIKELY(ic_slot.cached_in_object)) {
                            // Fast in-object transition: zero allocation, zero lookup
                            js_obj->SetFastSlot(ic_slot.cached_slot, true, acc_);
                            js_obj->SetShape(ic_slot.target_shape);
                            break;
                        }
                        if (!js_obj->GetExtraData() || (!js_obj->HasAccessor(prop_key) && !js_obj->IsDeletedProperty(prop_key))) {
                            // Out-of-line transition IC hit: single PrepareFastSlot + direct slot write
                            js_obj->PrepareFastSlot(ic_slot.cached_slot, false);
                            js_obj->GetOutOfLineSlots()->Set(ic_slot.cached_slot - Shape::kDefaultInObjectProperties, acc_);
                            if (AETHER_UNLIKELY(js_obj->IsOld() && acc_.IsHeapObject())) {
                                RecordWriteBarrier(js_obj, acc_);
                            }
                            js_obj->SetShape(ic_slot.target_shape);
                            break;
                        }
                    }
                }
                {
                    // IC Miss: Set property and update Shape / IC
                    const bool can_cache_transition = obj_shape && !js_obj->IsArray() && !js_obj->IsFunction() &&
                                                      !js_obj->IsFrozen() && js_obj->IsExtensible() &&
                                                      !js_obj->GetExtraData();
                    js_obj->SetNamedProperty(prop_key, acc_, next_shape_id_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }

                    Shape* new_shape = js_obj->GetShape();
                    if (new_shape) {
                        prop_name_val = bytecode.Constants()[name_idx];
                        prop_key = GetStringViewOrUtf8(static_cast<JSString*>(prop_name_val.AsHeapObject()), fallback_prop_str);
                        if (const PropertyDescriptor* desc = new_shape->LookupProperty(prop_key)) {
                            if (can_cache_transition && new_shape != obj_shape && new_shape->Parent() == obj_shape &&
                                desc->slot_index == obj_shape->PropertyCount()) {
                                ic_slot.state = FeedbackSlot::State::Monomorphic;
                                ic_slot.cached_shape = obj_shape;
                                ic_slot.target_shape = new_shape;
                                ic_slot.cached_slot = desc->slot_index;
                                ic_slot.cached_in_object = desc->is_in_object;
                            } else {
                                ic_slot.state = FeedbackSlot::State::Monomorphic;
                                ic_slot.cached_shape = new_shape;
                                ic_slot.target_shape = nullptr;
                                ic_slot.cached_slot = desc->slot_index;
                                ic_slot.cached_in_object = desc->is_in_object;
                            }
                        }
                    }
                }
                break;
            }
            case Opcode::LogicalNot: {
                acc_ = TaggedValue::FromBoolean(!acc_.ToBoolean());
                break;
            }
            case Opcode::Negate: {
                if (acc_.IsHeapObject()) {
                    auto* ho = acc_.AsHeapObject();
                    if (ho->IsJSObject() || ho->IsProxy()) {
                        acc_ = ToPrimitive(acc_, "number");
                        if (has_pending_exception_) {
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        }
                    }
                }
                if (acc_.IsBigInt()) {
                    auto* b = static_cast<JSBigInt*>(acc_.AsHeapObject());
                    acc_ = TaggedValue::FromHeapObject(b->Negate());
                    break;
                }
                if (acc_.IsSymbol()) {
                    SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot convert a Symbol value to a number")));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (AETHER_LIKELY(acc_.IsSmi())) {
                    int32_t val = acc_.AsSmi();
                    if (val == 0) {
                        acc_ = TaggedValue::FromDouble(-0.0);
                    } else if (AETHER_LIKELY(val != INT32_MIN)) {
                        acc_ = TaggedValue::FromSmi(-val);
                    } else {
                        acc_ = TaggedValue::FromDouble(-static_cast<double>(val));
                    }
                } else {
                    acc_ = TaggedValue::FromDouble(-acc_.ToDouble());
                }
                break;
            }
            case Opcode::BitwiseNot: {
                TaggedValue num = ToNumeric(acc_);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (num.IsBigInt()) {
                    auto* b = static_cast<JSBigInt*>(num.AsHeapObject());
                    acc_ = TaggedValue::FromHeapObject(b->BitwiseNot());
                } else {
                    int32_t val = ToInt32(num);
                    acc_ = TaggedValue::FromSmi(~val);
                }
                break;
            }
            case Opcode::TypeOf: {
                if (acc_.IsSmi() || acc_.IsDouble()) {
                    acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("number"));
                } else if (acc_.IsBoolean()) {
                    acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("boolean"));
                } else if (acc_.IsUndefined()) {
                    acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("undefined"));
                } else if (acc_.IsNull()) {
                    acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("object"));
                } else if (acc_.IsSymbol()) {
                    acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("symbol"));
                } else if (acc_.IsHeapObject()) {
                    auto* h = acc_.AsHeapObject();
                    if (h->IsString()) {
                        acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("string"));
                    } else if (h->IsBigInt()) {
                        acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("bigint"));
                    } else if (h->IsFunction() || h->IsNativeFunction() || (h->IsProxy() && static_cast<JSProxy*>(h)->IsCallable())) {
                        acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("function"));
                    } else {
                        acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("object"));
                    }
                } else {
                    acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("undefined"));
                }
                break;
            }
            case Opcode::TypeOfGlobal: {
                uint16_t name_idx = pc[0] | (pc[1] << 8);
                pc += 2;
                TaggedValue prop_name_val = bytecode.Constants()[name_idx];
                assert(prop_name_val.IsHeapObject() && prop_name_val.AsHeapObject()->IsString());
                std::string fallback_prop_str;
                std::string_view prop_key = GetStringViewOrUtf8(static_cast<JSString*>(prop_name_val.AsHeapObject()), fallback_prop_str);

                JSObject* glob = Realm::Current() ? Realm::Current()->GetGlobalObject() : nullptr;
                bool has_prop = false;
                TaggedValue val = TaggedValue::Undefined();
                if (prop_key == "new.target") {
                    has_prop = true;
                    val = current_new_target_;
                } else if (glob) {
                    std::string key_str(prop_key);
                    if (glob->GetAccessor(key_str) != nullptr) {
                        has_prop = true;
                        val = glob->GetNamedProperty(key_str);
                    } else if (glob->GetShape() && glob->GetShape()->LookupProperty(key_str) != nullptr) {
                        has_prop = true;
                        val = glob->GetNamedProperty(key_str);
                    } else if (glob->HasNamedProperty(key_str)) {
                        has_prop = true;
                        val = glob->GetNamedProperty(key_str);
                    } else if (HasProperty(TaggedValue::FromHeapObject(glob), key_str)) {
                        has_prop = true;
                        val = GetProperty(TaggedValue::FromHeapObject(glob), key_str);
                    }
                }
                if (has_prop) {
                    if (val.IsSmi() || val.IsDouble()) {
                        acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("number"));
                    } else if (val.IsBoolean()) {
                        acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("boolean"));
                    } else if (val.IsUndefined()) {
                        acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("undefined"));
                    } else if (val.IsNull()) {
                        acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("object"));
                    } else if (val.IsSymbol()) {
                        acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("symbol"));
                    } else if (val.IsHeapObject()) {
                        auto* h = val.AsHeapObject();
                        if (h->IsString()) {
                            acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("string"));
                        } else if (h->IsBigInt()) {
                            acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("bigint"));
                        } else if (h->IsFunction() || h->IsNativeFunction() || (h->IsProxy() && static_cast<JSProxy*>(h)->IsCallable())) {
                            acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("function"));
                        } else {
                            acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("object"));
                        }
                    } else {
                        acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("undefined"));
                    }
                } else {
                    acc_ = TaggedValue::FromHeapObject(AllocateRuntime<JSString>("undefined"));
                }
                break;
            }
            case Opcode::LdaGlobal: {
                uint16_t name_idx = pc[0] | (pc[1] << 8);
                pc += 2;
                TaggedValue prop_name_val = bytecode.Constants()[name_idx];
                assert(prop_name_val.IsHeapObject() && prop_name_val.AsHeapObject()->IsString());
                std::string fallback_prop_str;
                std::string_view prop_key = GetStringViewOrUtf8(static_cast<JSString*>(prop_name_val.AsHeapObject()), fallback_prop_str);

                if (prop_key == "new.target") {
                    acc_ = current_new_target_;
                    break;
                }

                JSObject* glob = Realm::Current() ? Realm::Current()->GetGlobalObject() : nullptr;
                std::string key_str(prop_key);
                bool found_in_with = false;
                for (auto it = with_stack_.rbegin(); it != with_stack_.rend(); ++it) {
                    JSObject* w = *it;
                    if (w && (w->HasNamedProperty(key_str) || HasProperty(TaggedValue::FromHeapObject(w), key_str))) {
                        TaggedValue unscopables = GetProperty(TaggedValue::FromHeapObject(w), "@@unscopables");
                        if (unscopables.IsHeapObject() && unscopables.AsHeapObject()->IsJSObject()) {
                            TaggedValue blocked = GetProperty(unscopables, key_str);
                            if (blocked.ToBoolean()) {
                                continue;
                            }
                        }
                        last_lookup_base_ = w;
                        last_lookup_name_ = key_str;
                        acc_ = GetProperty(TaggedValue::FromHeapObject(w), key_str);
                        found_in_with = true;
                        break;
                    }
                }
                if (found_in_with) {
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                    }
                    break;
                }

                const auto& reg_scope = frame.GetBytecode().GetRegisterScope();
                auto reg_it = reg_scope.find(key_str);
                if (reg_it != reg_scope.end()) {
                    TaggedValue reg_val = frame.GetRegister(reg_it->second);
                    if (reg_val.IsEmpty() && frame.GetBytecode().IsLexicalName(key_str)) {
                        TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("ReferenceError", "Cannot access '" + key_str + "' before initialization"));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = exc;
                        } else {
                            has_pending_exception_ = true;
                            pending_exception_ = exc;
                            return exc;
                        }
                        break;
                    }
                    last_lookup_reg_ = reg_it->second;
                    last_lookup_name_ = key_str;
                    acc_ = reg_val;
                    break;
                }

                const auto& ctx_slots = frame.GetBytecode().GetContextSlots();
                auto cs_it = ctx_slots.find(key_str);
                if (cs_it != ctx_slots.end() && frame.GetEnvironment()) {
                    last_lookup_name_ = key_str;
                    acc_ = frame.GetEnvironment()->Get(0, cs_it->second);
                    break;
                }

                if (glob && (glob->HasNamedProperty(key_str) || HasProperty(TaggedValue::FromHeapObject(glob), key_str))) {
                    last_lookup_base_ = glob;
                    last_lookup_name_ = key_str;
                    acc_ = GetProperty(TaggedValue::FromHeapObject(glob), key_str);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                    }
                    break;
                }
                TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("ReferenceError", key_str + " is not defined"));
                if (frame.HasExceptionHandler()) {
                    auto h = frame.PopExceptionHandler();
                    pc = h.target_pc;
                    frame.SetEnvironment(h.env);
                    acc_ = exc;
                } else {
                    has_pending_exception_ = true;
                    pending_exception_ = exc;
                    return exc;
                }
                break;
            }
            case Opcode::StaGlobal: {
                uint16_t name_idx = pc[0] | (pc[1] << 8);
                pc += 2;
                TaggedValue prop_name_val = bytecode.Constants()[name_idx];
                assert(prop_name_val.IsHeapObject() && prop_name_val.AsHeapObject()->IsString());
                std::string fallback_prop_str;
                std::string_view prop_key = GetStringViewOrUtf8(static_cast<JSString*>(prop_name_val.AsHeapObject()), fallback_prop_str);
                std::string key_str(prop_key);

                if (last_lookup_base_ != nullptr && last_lookup_name_ == key_str) {
                    JSObject* target = last_lookup_base_;
                    ClearLastLookup();
                    if (is_strict_mode_ && !target->HasNamedProperty(key_str) && !HasProperty(TaggedValue::FromHeapObject(target), key_str)) {
                        TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("ReferenceError", key_str + " is not defined"));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = exc;
                        } else {
                            has_pending_exception_ = true;
                            pending_exception_ = exc;
                            return exc;
                        }
                        break;
                    }
                    target->SetNamedProperty(key_str, acc_, next_shape_id_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                    }
                    break;
                } else if (last_lookup_reg_ != -1 && last_lookup_name_ == key_str) {
                    uint8_t dst_reg = static_cast<uint8_t>(last_lookup_reg_);
                    ClearLastLookup();
                    frame.SetRegister(dst_reg, acc_);
                    break;
                }
                ClearLastLookup();

                bool found_in_with = false;
                for (auto it = with_stack_.rbegin(); it != with_stack_.rend(); ++it) {
                    JSObject* w = *it;
                    if (w && (w->HasNamedProperty(key_str) || HasProperty(TaggedValue::FromHeapObject(w), key_str))) {
                        TaggedValue unscopables = GetProperty(TaggedValue::FromHeapObject(w), "@@unscopables");
                        if (unscopables.IsHeapObject() && unscopables.AsHeapObject()->IsJSObject()) {
                            TaggedValue blocked = GetProperty(unscopables, key_str);
                            if (blocked.ToBoolean()) {
                                continue;
                            }
                        }
                        w->SetNamedProperty(key_str, acc_, next_shape_id_);
                        found_in_with = true;
                        break;
                    } else if (w) {
                        if (is_strict_mode_) {
                            TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("ReferenceError", key_str + " is not defined"));
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = exc;
                            } else {
                                has_pending_exception_ = true;
                                pending_exception_ = exc;
                                return exc;
                            }
                            found_in_with = true;
                            break;
                        }
                    }
                }
                if (found_in_with) {
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                    }
                    break;
                }

                const auto& reg_scope = frame.GetBytecode().GetRegisterScope();
                auto reg_it = reg_scope.find(key_str);
                if (reg_it != reg_scope.end()) {
                    frame.SetRegister(reg_it->second, acc_);
                    JSObject* glob = Realm::Current() ? Realm::Current()->GetGlobalObject() : nullptr;
                    if (glob && frame.GetThis().IsHeapObject() && frame.GetThis().AsHeapObject() == glob) {
                        glob->SetNamedProperty(key_str, acc_, next_shape_id_);
                    }
                    break;
                }

                const auto& ctx_slots = frame.GetBytecode().GetContextSlots();
                auto cs_it = ctx_slots.find(key_str);
                if (cs_it != ctx_slots.end() && frame.GetEnvironment()) {
                    frame.GetEnvironment()->Set(0, cs_it->second, acc_);
                    break;
                }

                JSObject* glob = Realm::Current() ? Realm::Current()->GetGlobalObject() : nullptr;
                if (glob) {
                    if (is_strict_mode_ && !glob->HasNamedProperty(key_str) && !HasProperty(TaggedValue::FromHeapObject(glob), key_str)) {
                        TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("ReferenceError", key_str + " is not defined"));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = exc;
                        } else {
                            has_pending_exception_ = true;
                            pending_exception_ = exc;
                            return exc;
                        }
                        break;
                    }
                    glob->SetNamedProperty(key_str, acc_, next_shape_id_);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                }
                break;
            }
            case Opcode::DeleteGlobal: {
                uint16_t name_idx = pc[0] | (pc[1] << 8);
                pc += 2;
                TaggedValue prop_name_val = bytecode.Constants()[name_idx];
                assert(prop_name_val.IsHeapObject() && prop_name_val.AsHeapObject()->IsString());
                std::string key_str = static_cast<JSString*>(prop_name_val.AsHeapObject())->Value();

                // 1. Check with-stack
                bool found_in_with = false;
                for (auto it = with_stack_.rbegin(); it != with_stack_.rend(); ++it) {
                    JSObject* w = *it;
                    if (w && (w->HasNamedProperty(key_str) || HasProperty(TaggedValue::FromHeapObject(w), key_str))) {
                        acc_ = TaggedValue::FromBoolean(DeleteProperty(TaggedValue::FromHeapObject(w), key_str));
                        found_in_with = true;
                        break;
                    }
                }
                if (found_in_with) break;

                // 2. Local register scope or context slots -> cannot delete, return false
                const auto& reg_scope = frame.GetBytecode().GetRegisterScope();
                if (reg_scope.find(key_str) != reg_scope.end()) {
                    acc_ = TaggedValue::False();
                    break;
                }
                const auto& ctx_slots = frame.GetBytecode().GetContextSlots();
                if (ctx_slots.find(key_str) != ctx_slots.end()) {
                    acc_ = TaggedValue::False();
                    break;
                }

                // 3. Global object
                JSObject* glob = Realm::Current() ? Realm::Current()->GetGlobalObject() : nullptr;
                if (glob) {
                    if (glob->HasNamedProperty(key_str) || HasProperty(TaggedValue::FromHeapObject(glob), key_str)) {
                        acc_ = TaggedValue::FromBoolean(DeleteProperty(TaggedValue::FromHeapObject(glob), key_str));
                        break;
                    }
                }

                // 4. Unresolvable reference: in non-strict mode returns true
                acc_ = TaggedValue::True();
                break;
            }
            case Opcode::ToString: {
                acc_ = ToStringOp(acc_);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                }
                break;
            }
            case Opcode::ToNumeric: {
                acc_ = ToNumeric(acc_);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                }
                break;
            }
            case Opcode::ToPropertyKey: {
                acc_ = ToPropertyKey(acc_);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                }
                break;
            }
            case Opcode::CheckObjectCoercible: {
                uint8_t reg = *pc++;
                TaggedValue val = frame.GetRegister(reg);
                if (val.IsNull() || val.IsUndefined()) {
                    TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot read properties of " + std::string(val.IsNull() ? "null" : "undefined")));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = exc;
                    } else {
                        has_pending_exception_ = true;
                        pending_exception_ = exc;
                        return exc;
                    }
                }
                break;
            }
            case Opcode::PushWith: {
                uint8_t reg = *pc++;
                TaggedValue val = frame.GetRegister(reg);
                if (val.IsHeapObject() && val.AsHeapObject()->IsJSObject()) {
                    with_stack_.push_back(static_cast<JSObject*>(val.AsHeapObject()));
                }
                break;
            }
            case Opcode::PopWith: {
                if (!with_stack_.empty()) {
                    with_stack_.pop_back();
                }
                break;
            }
            case Opcode::Inc: {
                TaggedValue num = ToNumeric(acc_);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (num.IsBigInt()) {
                    auto* b = static_cast<JSBigInt*>(num.AsHeapObject());
                    JSBigInt one(1);
                    acc_ = TaggedValue::FromHeapObject(b->Add(one));
                } else if (num.IsSmi()) {
                    int32_t val = num.AsSmi();
                    if (val < INT32_MAX) {
                        acc_ = TaggedValue::FromSmi(val + 1);
                    } else {
                        acc_ = TaggedValue::FromDouble(static_cast<double>(val) + 1.0);
                    }
                } else {
                    acc_ = TaggedValue::FromDouble(num.AsNumber() + 1.0);
                }
                break;
            }
            case Opcode::Dec: {
                TaggedValue num = ToNumeric(acc_);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (num.IsBigInt()) {
                    auto* b = static_cast<JSBigInt*>(num.AsHeapObject());
                    JSBigInt one(1);
                    acc_ = TaggedValue::FromHeapObject(b->Subtract(one));
                } else if (num.IsSmi()) {
                    int32_t val = num.AsSmi();
                    if (val > INT32_MIN) {
                        acc_ = TaggedValue::FromSmi(val - 1);
                    } else {
                        acc_ = TaggedValue::FromDouble(static_cast<double>(val) - 1.0);
                    }
                } else {
                    acc_ = TaggedValue::FromDouble(num.AsNumber() - 1.0);
                }
                break;
            }
            case Opcode::CreateObject: {
                auto* obj = AllocateRuntime<JSObject>(GetRootShape());
                if (Realm* realm = Realm::Current()) {
                    if (JSObject* obj_proto = realm->GetObjectPrototype()) {
                        obj->SetPrototype(obj_proto);
                    }
                }
                acc_ = TaggedValue::FromHeapObject(obj);
                break;
            }
            case Opcode::CreateArray: {
                uint8_t start_reg = *pc++;
                uint16_t count = pc[0] | (pc[1] << 8);
                pc += 2;
                auto* arr = AllocateRuntime<JSArray>(GetRootShape(), static_cast<size_t>(count));
                if (Realm::Current() && Realm::Current()->GetArrayPrototype()) {
                    arr->SetPrototype(Realm::Current()->GetArrayPrototype());
                }
                for (uint16_t i = 0; i < count; ++i) {
                    arr->SetElement(i, frame.GetRegister(static_cast<uint8_t>(start_reg + i)));
                }
                acc_ = TaggedValue::FromHeapObject(arr);
                break;
            }
            case Opcode::CreateEmptyArrayLiteral: {
                auto* arr = AllocateRuntime<JSArray>(GetRootShape(), 0);
                if (Realm::Current() && Realm::Current()->GetArrayPrototype()) {
                    arr->SetPrototype(Realm::Current()->GetArrayPrototype());
                }
                acc_ = TaggedValue::FromHeapObject(arr);
                break;
            }
            case Opcode::CreateRegExpLiteral: {
                uint16_t pat_idx = pc[0] | (pc[1] << 8); pc += 2;
                uint16_t flags_idx = pc[0] | (pc[1] << 8); pc += 2;
                TaggedValue pat_val = bytecode.Constants()[pat_idx];
                TaggedValue flags_val = bytecode.Constants()[flags_idx];
                std::string pat = (pat_val.IsHeapObject() && pat_val.AsHeapObject()->IsString()) ?
                                  static_cast<JSString*>(pat_val.AsHeapObject())->Value() : "";
                std::string flags = (flags_val.IsHeapObject() && flags_val.AsHeapObject()->IsString()) ?
                                    static_cast<JSString*>(flags_val.AsHeapObject())->Value() : "";
                auto* re = AllocateRuntime<JSRegExp>(pat, flags, Realm::Current() ? Realm::Current()->GetRootShape() : nullptr);
                if (Realm::Current() && Realm::Current()->GetRegExpPrototype()) {
                    re->SetPrototype(Realm::Current()->GetRegExpPrototype());
                }
                acc_ = TaggedValue::FromHeapObject(re);
                break;
            }
            case Opcode::ForInEnumerate: {
                uint8_t obj_reg = *pc++;
                TaggedValue target = frame.GetRegister(obj_reg);
                auto* arr = AllocateRuntime<JSArray>(GetRootShape(), 0);
                if (Realm::Current() && Realm::Current()->GetArrayPrototype()) {
                    arr->SetPrototype(Realm::Current()->GetArrayPrototype());
                }
                if (target.IsHeapObject() && target.AsHeapObject()->IsJSObject()) {
                    JSObject* obj = static_cast<JSObject*>(target.AsHeapObject());
                    std::vector<std::string> keys = obj->GetOwnPropertyNames();
                    for (const auto& k : keys) {
                        arr->Push(TaggedValue::FromHeapObject(AllocateRuntime<JSString>(k)));
                    }
                }
                acc_ = TaggedValue::FromHeapObject(arr);
                break;
            }
            case Opcode::ForInNext: {
                uint8_t obj_reg = *pc++;
                uint8_t enum_reg = *pc++;
                uint8_t idx_reg = *pc++;
                TaggedValue target = frame.GetRegister(obj_reg);
                TaggedValue enum_val = frame.GetRegister(enum_reg);
                TaggedValue idx_val = frame.GetRegister(idx_reg);
                acc_ = TaggedValue::Undefined();
                if (enum_val.IsHeapObject() && enum_val.AsHeapObject()->IsArray() && idx_val.IsSmi()) {
                    auto* arr = static_cast<JSArray*>(enum_val.AsHeapObject());
                    int32_t idx = idx_val.AsSmi();
                    if (idx >= 0 && static_cast<size_t>(idx) < arr->Length()) {
                        TaggedValue key_val = arr->GetElement(static_cast<size_t>(idx));
                        if (target.IsHeapObject() && target.AsHeapObject()->IsJSObject()) {
                            std::string key_str = key_val.ToString();
                            if (HasProperty(target, key_str)) {
                                acc_ = key_val;
                            }
                        } else {
                            acc_ = key_val;
                        }
                    }
                }
                break;
            }
            case Opcode::ArrayPush: {
                uint8_t arr_reg = *pc++;
                uint8_t val_reg = *pc++;
                TaggedValue arr_val = frame.GetRegister(arr_reg);
                TaggedValue val = frame.GetRegister(val_reg);
                if (arr_val.IsHeapObject() && arr_val.AsHeapObject()->IsArray()) {
                    static_cast<JSArray*>(arr_val.AsHeapObject())->Push(val);
                }
                break;
            }
            case Opcode::ArraySpread: {
                uint8_t target_arr_reg = *pc++;
                uint8_t src_reg = *pc++;
                TaggedValue target_val = frame.GetRegister(target_arr_reg);
                TaggedValue src_val = frame.GetRegister(src_reg);
                if (target_val.IsHeapObject() && target_val.AsHeapObject()->IsArray()) {
                    auto* target_arr = static_cast<JSArray*>(target_val.AsHeapObject());
                    if (!src_val.IsHeapObject() && !src_val.IsString()) {
                        SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Spread target is not iterable")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    HeapObject* src_ho = src_val.IsHeapObject() ? src_val.AsHeapObject() : nullptr;
                    // Fast path: untampered JSArray without own @@iterator
                    bool has_own_iter = src_ho && ((src_ho->GetShape() && src_ho->GetShape()->LookupProperty("@@iterator")) || static_cast<JSObject*>(src_ho)->HasAccessor("@@iterator"));
                    if (src_ho && src_ho->IsArray() && !has_own_iter) {
                        auto* src_arr = static_cast<JSArray*>(src_ho);
                        for (size_t i = 0; i < src_arr->Length(); ++i) {
                            target_arr->Push(src_arr->GetElement(i));
                        }
                        break;
                    }
                    if (src_ho && src_ho->IsTypedArray()) {
                        auto* src_ta = static_cast<JSTypedArray*>(src_ho);
                        for (size_t i = 0; i < src_ta->Length(); ++i) {
                            target_arr->Push(src_ta->GetElement(i));
                        }
                        break;
                    }
                    if (src_ho && src_ho->IsString()) {
                        auto* src_str = static_cast<JSString*>(src_ho);
                        for (size_t i = 0; i < src_str->Length(); ++i) {
                            target_arr->Push(TaggedValue::FromHeapObject(src_str->CharAt(static_cast<uint32_t>(i))));
                        }
                        break;
                    }

                    // Generic iterator protocol
                    TaggedValue iter_fn = TaggedValue::Undefined();
                    if (src_ho) {
                        if (src_ho->IsProxy()) {
                            iter_fn = ProxyGet(static_cast<JSProxy*>(src_ho), "@@iterator", src_val);
                        } else if (src_ho->IsJSObject()) {
                            iter_fn = static_cast<JSObject*>(src_ho)->GetNamedProperty("@@iterator");
                        }
                    }
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    if (!iter_fn.IsHeapObject() || !iter_fn.AsHeapObject()->IsFunction()) {
                        SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Spread target is not iterable")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }

                    TaggedValue iterator = CallFunction(iter_fn, src_val, {});
                    frame_roots.CreateHandle(iterator);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    if (!iterator.IsHeapObject() || (!iterator.AsHeapObject()->IsJSObject() && !iterator.AsHeapObject()->IsProxy())) {
                        SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Iterator is not an object")));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }

                    // Iterate calling next()
                    while (true) {
                        HandleScope iteration_roots(heap);
                        InstructionRootsGuard iteration_guard(instruction_roots_, iteration_roots);
                        if (AETHER_UNLIKELY(heap.GCAllowed() && (heap.IsSafepointRequested() || Options::Get().gc_at_safepoints))) heap.CollectAtSafepoint();
                        TaggedValue next_fn;
                        if (iterator.AsHeapObject()->IsProxy()) {
                            next_fn = ProxyGet(static_cast<JSProxy*>(iterator.AsHeapObject()), "next", iterator);
                        } else {
                            next_fn = static_cast<JSObject*>(iterator.AsHeapObject())->GetNamedProperty("next");
                        }
                        if (has_pending_exception_) break;
                        if (!next_fn.IsHeapObject() || !next_fn.AsHeapObject()->IsFunction()) {
                            SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "iterator.next is not a function")));
                            break;
                        }
                        iteration_roots.CreateHandle(next_fn);
                        TaggedValue next_res = CallFunction(next_fn, iterator, {});
                        iteration_roots.CreateHandle(next_res);
                        if (has_pending_exception_) break;
                        if (!next_res.IsHeapObject() || (!next_res.AsHeapObject()->IsJSObject() && !next_res.AsHeapObject()->IsProxy())) {
                            SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Iterator result is not an object")));
                            break;
                        }
                        TaggedValue done_val;
                        if (next_res.AsHeapObject()->IsProxy()) {
                            done_val = ProxyGet(static_cast<JSProxy*>(next_res.AsHeapObject()), "done", next_res);
                        } else {
                            done_val = static_cast<JSObject*>(next_res.AsHeapObject())->GetNamedProperty("done");
                        }
                        if (has_pending_exception_) break;
                        if (done_val.ToBoolean()) {
                            break;
                        }
                        TaggedValue item_val;
                        if (next_res.AsHeapObject()->IsProxy()) {
                            item_val = ProxyGet(static_cast<JSProxy*>(next_res.AsHeapObject()), "value", next_res);
                        } else {
                            item_val = static_cast<JSObject*>(next_res.AsHeapObject())->GetNamedProperty("value");
                        }
                        if (has_pending_exception_) break;
                        target_arr->Push(item_val);
                    }

                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                }
                break;
            }
            case Opcode::ObjectSpread: {
                uint8_t target_reg = *pc++;
                uint8_t src_reg = *pc++;
                TaggedValue target_val = frame.GetRegister(target_reg);
                TaggedValue src_val = frame.GetRegister(src_reg);
                if (target_val.IsHeapObject() && target_val.AsHeapObject()->IsJSObject() &&
                    src_val.IsHeapObject() && src_val.AsHeapObject()->IsJSObject()) {
                    auto* target_obj = static_cast<JSObject*>(target_val.AsHeapObject());
                    auto* src_obj = static_cast<JSObject*>(src_val.AsHeapObject());
                    TaggedValue keys_val = GetOwnKeys(src_val);
                    frame_roots.CreateHandle(keys_val);
                    if (keys_val.IsHeapObject() && keys_val.AsHeapObject()->IsArray()) {
                        auto* k_arr = static_cast<JSArray*>(keys_val.AsHeapObject());
                        for (size_t i = 0; i < k_arr->Length(); ++i) {
                            HandleScope iteration_roots(heap);
                            InstructionRootsGuard iteration_guard(instruction_roots_, iteration_roots);
                            std::string k_str = k_arr->GetElement(i).ToString();
                            bool is_enumerable = false;
                            if (src_obj->IsProxy()) {
                                TaggedValue desc = ProxyGetOwnPropertyDescriptor(static_cast<JSProxy*>(src_obj), k_str);
                                if (desc.IsHeapObject() && desc.AsHeapObject()->IsJSObject()) {
                                    TaggedValue enum_val = static_cast<JSObject*>(desc.AsHeapObject())->GetNamedProperty("enumerable");
                                    is_enumerable = enum_val.IsUndefined() || enum_val.ToBoolean();
                                } else {
                                    is_enumerable = true;
                                }
                            } else {
                                is_enumerable = (src_obj->GetOwnPropertyAttributes(k_str) & PropertyAttributes::Enumerable) != 0;
                            }
                            if (is_enumerable) {
                                TaggedValue val = GetProperty(src_val, k_str);
                                target_obj->SetNamedProperty(k_str, val, next_shape_id_);
                            }
                        }
                    }
                }
                break;
            }
            case Opcode::CreateRestArray: {
                uint8_t dest_reg = *pc++;
                uint16_t start_idx = pc[0] | (pc[1] << 8);
                pc += 2;
                size_t count = (frame.Args().size() > start_idx) ? (frame.Args().size() - start_idx) : 0;
                auto* arr = AllocateRuntime<JSArray>(GetRootShape(), count);
                if (Realm::Current() && Realm::Current()->GetArrayPrototype()) {
                    arr->SetPrototype(Realm::Current()->GetArrayPrototype());
                }
                for (size_t i = 0; i < count; ++i) {
                    arr->SetElement(i, frame.Args()[start_idx + i]);
                }
                frame.SetRegister(dest_reg, TaggedValue::FromHeapObject(arr));
                break;
            }
            case Opcode::CreateArguments: {
                uint8_t dest_reg = *pc++;
                Shape* root_shape = GetRootShape();
                auto* args_obj = AllocateRuntime<JSObject>(root_shape);
                if (Realm::Current() && Realm::Current()->GetObjectPrototype()) {
                    args_obj->SetPrototype(Realm::Current()->GetObjectPrototype());
                }
                args_obj->SetNamedProperty("length", TaggedValue::FromSmi(static_cast<int32_t>(frame.Args().size())), next_shape_id_);
                for (size_t i = 0; i < frame.Args().size(); ++i) {
                    args_obj->SetNamedProperty(std::to_string(i), frame.Args()[i], next_shape_id_);
                }
                args_obj->SetNamedProperty("@@toStringTag", TaggedValue::FromHeapObject(AllocateRuntime<JSString>("Arguments")), next_shape_id_);
                if (Realm::Current() && Realm::Current()->GetArrayPrototype()) {
                    TaggedValue iter_fn = Realm::Current()->GetArrayPrototype()->GetNamedProperty("values");
                    if (iter_fn.IsUndefined() || iter_fn.IsNull()) {
                        iter_fn = Realm::Current()->GetArrayPrototype()->GetNamedProperty("@@iterator");
                    }
                    if (!iter_fn.IsUndefined() && !iter_fn.IsNull()) {
                        args_obj->SetNamedProperty("@@iterator", iter_fn, next_shape_id_);
                    }
                }
                frame.SetRegister(dest_reg, TaggedValue::FromHeapObject(args_obj));
                break;
            }
            case Opcode::LdaKeyed: {
                uint8_t obj_reg = *pc++;
                uint8_t key_reg = *pc++;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;

                TaggedValue obj_val = frame.GetRegister(obj_reg);
                TaggedValue key_val = frame.GetRegister(key_reg);

                if (!obj_val.IsHeapObject() && obj_val.IsNullOrUndefined()) {
                    TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot read properties of " + (obj_val.IsNull() ? std::string("null") : std::string("undefined"))));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = exc;
                    } else {
                        has_pending_exception_ = true;
                        pending_exception_ = exc;
                        return exc;
                    }
                    break;
                }

                if (!key_val.IsSmi() && !key_val.IsSymbol() && (!key_val.IsHeapObject() || !key_val.AsHeapObject()->IsString())) {
                    key_val = ToPropertyKey(key_val);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    frame.SetRegister(key_reg, key_val);
                }

                if (!obj_val.IsHeapObject()) {
                    std::string key_str;
                    if (key_val.IsSymbol()) {
                        key_str = static_cast<JSSymbol*>(key_val.AsHeapObject())->Key();
                    } else if (key_val.IsHeapObject() && key_val.AsHeapObject()->IsString()) {
                        key_str = static_cast<JSString*>(key_val.AsHeapObject())->Value();
                    } else if (key_val.IsSmi()) {
                        key_str = std::to_string(key_val.AsSmi());
                    } else {
                        key_str = key_val.ToString();
                    }

                    if (obj_val.IsNumber() && Realm::Current() && Realm::Current()->GetNumberPrototype()) {
                        acc_ = Realm::Current()->GetNumberPrototype()->GetNamedProperty(key_str);
                        break;
                    }
                    if (obj_val.IsBoolean() && Realm::Current() && Realm::Current()->GetBooleanPrototype()) {
                        acc_ = Realm::Current()->GetBooleanPrototype()->GetNamedProperty(key_str);
                        break;
                    }
                    if (obj_val.IsString() && Realm::Current() && Realm::Current()->GetStringPrototype()) {
                        if (key_str == "length") {
                            acc_ = TaggedValue::FromSmi(static_cast<int32_t>(obj_val.ToString().length()));
                            break;
                        }
                        acc_ = Realm::Current()->GetStringPrototype()->GetNamedProperty(key_str);
                        break;
                    }
                    acc_ = TaggedValue::Undefined();
                    break;
                }

                HeapObject* h_obj = obj_val.AsHeapObject();
                if (h_obj->IsProxy()) {
                    std::string key_str;
                    if (key_val.IsSymbol()) {
                        key_str = static_cast<JSSymbol*>(key_val.AsHeapObject())->Key();
                    } else if (key_val.IsHeapObject() && key_val.AsHeapObject()->IsString()) {
                        key_str = static_cast<JSString*>(key_val.AsHeapObject())->Value();
                    } else if (key_val.IsSmi()) {
                        key_str = std::to_string(key_val.AsSmi());
                    } else {
                        key_str = key_val.ToString();
                    }
                    acc_ = ProxyGet(static_cast<JSProxy*>(h_obj), key_str, obj_val);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                    }
                    break;
                }

                if (key_val.IsSymbol()) {
                    auto* sym = static_cast<JSSymbol*>(key_val.AsHeapObject());
                    HeapObject* ho = obj_val.AsHeapObject();
                    if (ho->IsJSObject()) {
                        acc_ = static_cast<JSObject*>(ho)->GetNamedPropertyWithReceiver(sym->Key(), obj_val);
                    } else if (ho->IsString()) {
                        if (Realm::Current() && Realm::Current()->GetStringPrototype()) {
                            acc_ = Realm::Current()->GetStringPrototype()->GetNamedPropertyWithReceiver(sym->Key(), obj_val);
                        } else {
                            acc_ = TaggedValue::Undefined();
                        }
                    } else if (ho->IsSymbol()) {
                        if (Realm::Current() && Realm::Current()->GetSymbolPrototype()) {
                            acc_ = Realm::Current()->GetSymbolPrototype()->GetNamedPropertyWithReceiver(sym->Key(), obj_val);
                        } else {
                            acc_ = TaggedValue::Undefined();
                        }
                    } else if (ho->IsBigInt()) {
                        if (Realm::Current() && Realm::Current()->GetBigIntPrototype()) {
                            acc_ = Realm::Current()->GetBigIntPrototype()->GetNamedPropertyWithReceiver(sym->Key(), obj_val);
                        } else {
                            acc_ = TaggedValue::Undefined();
                        }
                    } else {
                        acc_ = TaggedValue::Undefined();
                    }
                    break;
                }

                if (h_obj->IsArray()) {
                    auto* arr = static_cast<JSArray*>(h_obj);
                    const bool has_acc = (arr->AccessorCount() > 0);
                    if (key_val.IsSmi()) {
                        int32_t idx = key_val.AsSmi();
                        if (idx >= 0 && !has_acc && arr->HasElement(static_cast<size_t>(idx))) {
                            acc_ = arr->GetElement(static_cast<size_t>(idx));
                        } else if (idx >= 0) {
                            std::string idx_str = std::to_string(idx);
                            if (arr->HasAccessor(idx_str)) {
                                acc_ = arr->GetNamedPropertyWithReceiver(idx_str, obj_val);
                            } else if (arr->HasElement(static_cast<size_t>(idx))) {
                                acc_ = arr->GetElement(static_cast<size_t>(idx));
                            } else {
                                acc_ = arr->GetNamedPropertyWithReceiver(idx_str, obj_val);
                            }
                        } else {
                            acc_ = arr->GetNamedPropertyWithReceiver(std::to_string(idx), obj_val);
                        }
                    } else if (key_val.IsNumber()) {
                        double d = key_val.AsNumber();
                        if (d >= 0.0 && std::floor(d) == d) {
                            size_t idx = static_cast<size_t>(d);
                            std::string idx_str = std::to_string(idx);
                            if (!has_acc && arr->HasElement(idx)) {
                                acc_ = arr->GetElement(idx);
                            } else if (arr->HasAccessor(idx_str)) {
                                acc_ = arr->GetNamedPropertyWithReceiver(idx_str, obj_val);
                            } else if (arr->HasElement(idx)) {
                                acc_ = arr->GetElement(idx);
                            } else {
                                acc_ = arr->GetNamedPropertyWithReceiver(idx_str, obj_val);
                            }
                        } else {
                            acc_ = arr->GetNamedPropertyWithReceiver(key_val.ToString(), obj_val);
                        }
                    } else if (key_val.IsHeapObject() && key_val.AsHeapObject()->IsString()) {
                        std::string fallback_k;
                        acc_ = arr->GetNamedPropertyWithReceiver(GetStringViewOrUtf8(static_cast<JSString*>(key_val.AsHeapObject()), fallback_k), obj_val);
                    } else {
                        acc_ = arr->GetNamedPropertyWithReceiver(key_val.ToString(), obj_val);
                    }
                } else if (h_obj->IsString()) {
                    auto* str_obj = static_cast<JSString*>(h_obj);
                    int32_t idx = -1;
                    if (key_val.IsSmi()) idx = key_val.AsSmi();
                    else if (key_val.IsNumber()) {
                        double d = key_val.AsNumber();
                        if (d >= 0.0 && std::floor(d) == d) idx = static_cast<int32_t>(d);
                    }
                    if (idx >= 0 && static_cast<size_t>(idx) < str_obj->Length()) {
                        acc_ = TaggedValue::FromHeapObject(str_obj->CharAt(static_cast<uint32_t>(idx)));
                    } else if (key_val.IsHeapObject() && key_val.AsHeapObject()->IsString()) {
                        std::string fallback_k;
                        std::string_view k = GetStringViewOrUtf8(static_cast<JSString*>(key_val.AsHeapObject()), fallback_k);
                        if (k == "length") {
                            acc_ = TaggedValue::FromSmi(static_cast<int32_t>(str_obj->Length()));
                        } else if (Realm::Current() && Realm::Current()->GetStringPrototype()) {
                            acc_ = Realm::Current()->GetStringPrototype()->GetNamedProperty(k);
                        } else {
                            acc_ = TaggedValue::Undefined();
                        }
                    } else {
                        acc_ = TaggedValue::Undefined();
                    }
                } else if (h_obj->IsTypedArray()) {
                    auto* t_arr = static_cast<JSTypedArray*>(h_obj);
                    if (key_val.IsSmi()) {
                        int32_t idx = key_val.AsSmi();
                        acc_ = idx >= 0 ? t_arr->GetElement(static_cast<size_t>(idx)) : TaggedValue::Undefined();
                    } else if (key_val.IsNumber()) {
                        double d = key_val.AsNumber();
                        acc_ = (d >= 0.0 && std::floor(d) == d) ? t_arr->GetElement(static_cast<size_t>(d)) : TaggedValue::Undefined();
                    } else if (key_val.IsHeapObject() && key_val.AsHeapObject()->IsString()) {
                        std::string fallback_k;
                        std::string_view k = GetStringViewOrUtf8(static_cast<JSString*>(key_val.AsHeapObject()), fallback_k);
                        if (k == "length") {
                            acc_ = TaggedValue::FromSmi(static_cast<int32_t>(t_arr->Length()));
                        } else if (k == "byteLength") {
                            acc_ = TaggedValue::FromSmi(static_cast<int32_t>(t_arr->ByteLength()));
                        } else if (k == "byteOffset") {
                            acc_ = TaggedValue::FromSmi(static_cast<int32_t>(t_arr->ByteOffset()));
                        } else if (k == "buffer") {
                            acc_ = t_arr->Buffer() ? TaggedValue::FromHeapObject(t_arr->Buffer()) : TaggedValue::Undefined();
                        } else if (k == "BYTES_PER_ELEMENT") {
                            acc_ = TaggedValue::FromSmi(static_cast<int32_t>(t_arr->BytesPerElement()));
                        } else {
                            acc_ = t_arr->GetNamedProperty(k);
                        }
                    } else {
                        acc_ = TaggedValue::Undefined();
                    }
                } else if (h_obj->IsJSObject()) {
                    auto* js_obj = static_cast<JSObject*>(h_obj);
                    if (key_val.IsSymbol()) {
                        acc_ = js_obj->GetNamedProperty(static_cast<JSSymbol*>(key_val.AsHeapObject())->Key());
                    } else if (key_val.IsHeapObject() && key_val.AsHeapObject()->IsString()) {
                        std::string fallback_k;
                        acc_ = js_obj->GetNamedProperty(GetStringViewOrUtf8(static_cast<JSString*>(key_val.AsHeapObject()), fallback_k));
                    } else if (key_val.IsSmi()) {
                        acc_ = js_obj->GetNamedProperty(std::to_string(key_val.AsSmi()));
                    } else {
                        acc_ = js_obj->GetNamedProperty(key_val.ToString());
                    }
                } else {
                    acc_ = TaggedValue::Undefined();
                }
                break;
            }
            case Opcode::StaKeyed: {
                uint8_t obj_reg = *pc++;
                uint8_t key_reg = *pc++;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;

                TaggedValue obj_val = frame.GetRegister(obj_reg);
                TaggedValue key_val = frame.GetRegister(key_reg);

                if (!obj_val.IsHeapObject() && obj_val.IsNullOrUndefined()) {
                    TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot set properties of " + (obj_val.IsNull() ? std::string("null") : std::string("undefined"))));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = exc;
                    } else {
                        has_pending_exception_ = true;
                        pending_exception_ = exc;
                        return exc;
                    }
                    break;
                }

                if (!key_val.IsSmi() && !key_val.IsSymbol() && (!key_val.IsHeapObject() || !key_val.AsHeapObject()->IsString())) {
                    key_val = ToPropertyKey(key_val);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                    frame.SetRegister(key_reg, key_val);
                }

                if (obj_val.IsHeapObject()) {
                    HeapObject* h_obj = obj_val.AsHeapObject();
                    if (h_obj->IsProxy()) {
                        std::string key_str;
                        if (key_val.IsSymbol()) {
                            key_str = static_cast<JSSymbol*>(key_val.AsHeapObject())->Key();
                        } else if (key_val.IsHeapObject() && key_val.AsHeapObject()->IsString()) {
                            key_str = static_cast<JSString*>(key_val.AsHeapObject())->Value();
                        } else if (key_val.IsSmi()) {
                            key_str = std::to_string(key_val.AsSmi());
                        } else {
                            key_str = key_val.ToString();
                        }
                        ProxySet(static_cast<JSProxy*>(h_obj), key_str, acc_, obj_val);
                        if (has_pending_exception_) {
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                        }
                        break;
                    }

                    if (key_val.IsSymbol()) {
                        auto* sym = static_cast<JSSymbol*>(key_val.AsHeapObject());
                        HeapObject* ho = obj_val.AsHeapObject();
                        if (ho->IsJSObject()) {
                            static_cast<JSObject*>(ho)->SetNamedProperty(sym->Key(), acc_, next_shape_id_);
                        }
                        break;
                    }
                    if (h_obj->IsArray()) {
                        auto* arr = static_cast<JSArray*>(h_obj);
                        if (arr->IsFrozen()) {
                            if (is_strict_mode_) {
                                TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot assign to read only property"));
                                if (frame.HasExceptionHandler()) {
                                    auto h = frame.PopExceptionHandler();
                                    pc = h.target_pc;
                                    frame.SetEnvironment(h.env);
                                    acc_ = exc;
                                } else {
                                    has_pending_exception_ = true;
                                    pending_exception_ = exc;
                                    return exc;
                                }
                            }
                            break;
                        }
                        const bool arr_has_overrides = arr->OwnAttributeOverrideCount() > 0 || arr->AccessorCount() > 0;
                        if (key_val.IsSmi()) {
                            int32_t idx = key_val.AsSmi();
                            if (idx >= 0) {
                                if (arr_has_overrides) {
                                    arr->SetNamedProperty(std::to_string(idx), acc_, next_shape_id_);
                                } else {
                                    arr->SetElement(static_cast<size_t>(idx), acc_);
                                }
                            }
                        } else if (key_val.IsNumber()) {
                            double d = key_val.AsNumber();
                            if (d >= 0.0 && std::floor(d) == d) {
                                if (arr_has_overrides) {
                                    arr->SetNamedProperty(std::to_string(static_cast<size_t>(d)), acc_, next_shape_id_);
                                } else {
                                    arr->SetElement(static_cast<size_t>(d), acc_);
                                }
                            } else {
                                arr->SetNamedProperty(key_val.ToString(), acc_, next_shape_id_);
                            }
                        } else if (key_val.IsHeapObject() && key_val.AsHeapObject()->IsString()) {
                            std::string fallback_k;
                            arr->SetNamedProperty(GetStringViewOrUtf8(static_cast<JSString*>(key_val.AsHeapObject()), fallback_k), acc_, next_shape_id_);
                        } else {
                            arr->SetNamedProperty(key_val.ToString(), acc_, next_shape_id_);
                        }
                        if (has_pending_exception_) {
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                        }
                    } else if (h_obj->IsTypedArray()) {
                        auto* t_arr = static_cast<JSTypedArray*>(h_obj);
                        if (key_val.IsSmi()) {
                            int32_t idx = key_val.AsSmi();
                            if (idx >= 0) t_arr->SetElement(static_cast<size_t>(idx), acc_);
                        } else if (key_val.IsNumber()) {
                            double d = key_val.AsNumber();
                            if (d >= 0.0 && std::floor(d) == d) t_arr->SetElement(static_cast<size_t>(d), acc_);
                        } else if (key_val.IsHeapObject() && key_val.AsHeapObject()->IsString()) {
                            std::string fallback_k;
                            t_arr->SetNamedProperty(GetStringViewOrUtf8(static_cast<JSString*>(key_val.AsHeapObject()), fallback_k), acc_, next_shape_id_);
                        }
                    } else if (h_obj->IsJSObject()) {
                        auto* js_obj = static_cast<JSObject*>(h_obj);
                        if (key_val.IsSymbol()) {
                            js_obj->SetNamedProperty(static_cast<JSSymbol*>(key_val.AsHeapObject())->Key(), acc_, next_shape_id_);
                        } else if (key_val.IsHeapObject() && key_val.AsHeapObject()->IsString()) {
                            std::string fallback_k;
                            js_obj->SetNamedProperty(GetStringViewOrUtf8(static_cast<JSString*>(key_val.AsHeapObject()), fallback_k), acc_, next_shape_id_);
                        } else if (key_val.IsSmi()) {
                            js_obj->SetNamedProperty(std::to_string(key_val.AsSmi()), acc_, next_shape_id_);
                        } else {
                            js_obj->SetNamedProperty(key_val.ToString(), acc_, next_shape_id_);
                        }
                    }

                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                        break;
                    }
                }
                break;
            }
            case Opcode::DeleteNamed: {
                uint8_t obj_reg = *pc++;
                uint16_t name_idx = pc[0] | (pc[1] << 8);
                pc += 2;

                TaggedValue obj_val = frame.GetRegister(obj_reg);
                if (obj_val.IsNull() || obj_val.IsUndefined()) {
                    TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot delete property of null or undefined"));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = exc;
                    } else {
                        has_pending_exception_ = true;
                        pending_exception_ = exc;
                        return exc;
                    }
                    break;
                }
                TaggedValue prop_name_val = bytecode.Constants()[name_idx];
                assert(prop_name_val.IsHeapObject() && prop_name_val.AsHeapObject()->IsString());
                std::string fallback_prop_str;
                std::string_view prop_key = GetStringViewOrUtf8(static_cast<JSString*>(prop_name_val.AsHeapObject()), fallback_prop_str);

                bool success = DeleteProperty(obj_val, prop_key);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (bytecode.IsStrict() && !success) {
                    TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot delete property in strict mode"));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = exc;
                    } else {
                        has_pending_exception_ = true;
                        pending_exception_ = exc;
                        return exc;
                    }
                    break;
                }
                acc_ = TaggedValue::FromBoolean(success);
                break;
            }
            case Opcode::DeleteKeyed: {
                uint8_t obj_reg = *pc++;
                uint8_t key_reg = *pc++;

                TaggedValue obj_val = frame.GetRegister(obj_reg);
                if (obj_val.IsNull() || obj_val.IsUndefined()) {
                    TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot delete property of null or undefined"));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = exc;
                    } else {
                        has_pending_exception_ = true;
                        pending_exception_ = exc;
                        return exc;
                    }
                    break;
                }
                TaggedValue key_val = frame.GetRegister(key_reg);

                std::string key_str;
                if (key_val.IsSymbol()) {
                    key_str = static_cast<JSSymbol*>(key_val.AsHeapObject())->Key();
                } else if (key_val.IsHeapObject() && key_val.AsHeapObject()->IsString()) {
                    key_str = static_cast<JSString*>(key_val.AsHeapObject())->Value();
                } else if (key_val.IsSmi()) {
                    key_str = std::to_string(key_val.AsSmi());
                } else {
                    key_str = key_val.ToString();
                }

                bool success = DeleteProperty(obj_val, key_str);
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (bytecode.IsStrict() && !success) {
                    TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot delete property in strict mode"));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = exc;
                    } else {
                        has_pending_exception_ = true;
                        pending_exception_ = exc;
                        return exc;
                    }
                    break;
                }
                acc_ = TaggedValue::FromBoolean(success);
                break;
            }
            case Opcode::DefineGetter: {
                uint8_t obj_reg = *pc++;
                uint16_t name_idx = pc[0] | (pc[1] << 8);
                pc += 2;
                TaggedValue obj_val = frame.GetRegister(obj_reg);
                if (obj_val.IsHeapObject() && obj_val.AsHeapObject()->IsJSObject()) {
                    JSObject* obj = static_cast<JSObject*>(obj_val.AsHeapObject());
                    TaggedValue name_val = bytecode.Constants()[name_idx];
                    assert(name_val.IsHeapObject() && name_val.AsHeapObject()->IsString());
                    std::string key_str = static_cast<JSString*>(name_val.AsHeapObject())->Value();
                    const auto* existing = obj->GetAccessor(key_str);
                    TaggedValue setter = existing ? existing->setter : TaggedValue::Undefined();
                    obj->SetAccessor(key_str, acc_, setter, PropertyAttributes::Enumerable | PropertyAttributes::Configurable);
                    Aether_BumpProtoAttrEpoch();
                }
                break;
            }
            case Opcode::DefineSetter: {
                uint8_t obj_reg = *pc++;
                uint16_t name_idx = pc[0] | (pc[1] << 8);
                pc += 2;
                TaggedValue obj_val = frame.GetRegister(obj_reg);
                if (obj_val.IsHeapObject() && obj_val.AsHeapObject()->IsJSObject()) {
                    JSObject* obj = static_cast<JSObject*>(obj_val.AsHeapObject());
                    TaggedValue name_val = bytecode.Constants()[name_idx];
                    assert(name_val.IsHeapObject() && name_val.AsHeapObject()->IsString());
                    std::string key_str = static_cast<JSString*>(name_val.AsHeapObject())->Value();
                    const auto* existing = obj->GetAccessor(key_str);
                    TaggedValue getter = existing ? existing->getter : TaggedValue::Undefined();
                    obj->SetAccessor(key_str, getter, acc_, PropertyAttributes::Enumerable | PropertyAttributes::Configurable);
                    Aether_BumpProtoAttrEpoch();
                }
                break;
            }
            case Opcode::DefineGetterKeyed: {
                uint8_t obj_reg = *pc++;
                uint8_t key_reg = *pc++;
                TaggedValue obj_val = frame.GetRegister(obj_reg);
                TaggedValue key_val = frame.GetRegister(key_reg);
                if (obj_val.IsHeapObject() && obj_val.AsHeapObject()->IsJSObject()) {
                    JSObject* obj = static_cast<JSObject*>(obj_val.AsHeapObject());
                    std::string key_str;
                    if (key_val.IsSymbol()) {
                        key_str = static_cast<JSSymbol*>(key_val.AsHeapObject())->Key();
                    } else if (key_val.IsHeapObject() && key_val.AsHeapObject()->IsString()) {
                        key_str = static_cast<JSString*>(key_val.AsHeapObject())->Value();
                    } else if (key_val.IsSmi()) {
                        key_str = std::to_string(key_val.AsSmi());
                    } else {
                        key_str = key_val.ToString();
                    }
                    const auto* existing = obj->GetAccessor(key_str);
                    TaggedValue setter = existing ? existing->setter : TaggedValue::Undefined();
                    obj->SetAccessor(key_str, acc_, setter, PropertyAttributes::Enumerable | PropertyAttributes::Configurable);
                    Aether_BumpProtoAttrEpoch();
                }
                break;
            }
            case Opcode::DefineSetterKeyed: {
                uint8_t obj_reg = *pc++;
                uint8_t key_reg = *pc++;
                TaggedValue obj_val = frame.GetRegister(obj_reg);
                TaggedValue key_val = frame.GetRegister(key_reg);
                if (obj_val.IsHeapObject() && obj_val.AsHeapObject()->IsJSObject()) {
                    JSObject* obj = static_cast<JSObject*>(obj_val.AsHeapObject());
                    std::string key_str;
                    if (key_val.IsSymbol()) {
                        key_str = static_cast<JSSymbol*>(key_val.AsHeapObject())->Key();
                    } else if (key_val.IsHeapObject() && key_val.AsHeapObject()->IsString()) {
                        key_str = static_cast<JSString*>(key_val.AsHeapObject())->Value();
                    } else if (key_val.IsSmi()) {
                        key_str = std::to_string(key_val.AsSmi());
                    } else {
                        key_str = key_val.ToString();
                    }
                    const auto* existing = obj->GetAccessor(key_str);
                    TaggedValue getter = existing ? existing->getter : TaggedValue::Undefined();
                    obj->SetAccessor(key_str, getter, acc_, PropertyAttributes::Enumerable | PropertyAttributes::Configurable);
                    Aether_BumpProtoAttrEpoch();
                }
                break;
            }
            case Opcode::LdaThis: {
                acc_ = frame.GetThis();
                break;
            }
            case Opcode::CreateClosure: {
                uint16_t const_idx = pc[0] | (pc[1] << 8);
                pc += 2;
                TaggedValue proto_val = bytecode.Constants()[const_idx];
                assert(proto_val.IsHeapObject() && proto_val.AsHeapObject()->IsUserFunction());
                auto* proto_fn = static_cast<JSFunction*>(proto_val.AsHeapObject());
                auto* closure = AllocateRuntime<JSFunction>(proto_fn->Name(),
                                               proto_fn->GetSharedBytecode() ? proto_fn->GetSharedBytecode() : std::shared_ptr<const BytecodeArray>(proto_fn->GetBytecode(), [](const BytecodeArray*){}), 
                                               frame.GetEnvironment());
                if (proto_fn->GetPrototype()) {
                    closure->SetPrototype(proto_fn->GetPrototype());
                } else if (Realm::Current() && Realm::Current()->GetFunctionPrototype()) {
                    closure->SetPrototype(Realm::Current()->GetFunctionPrototype());
                }
                closure->SetGenerator(proto_fn->IsGenerator());
                closure->SetAsync(proto_fn->IsAsync());
                closure->SetArrow(proto_fn->IsArrow());
                if (proto_fn->IsArrow()) {
                    closure->SetLexicalThis(frame.GetThis());
                    closure->SetLexicalNewTarget(current_new_target_);
                }
                if (!with_stack_.empty()) {
                    closure->SetWithStack(with_stack_);
                }
                acc_ = TaggedValue::FromHeapObject(closure);
                break;
            }
            case Opcode::CreateFunctionContext: {
                uint16_t slot_count = pc[0] | (pc[1] << 8);
                pc += 2;
                auto* new_env = AllocateRuntime<LexicalEnvironment>(frame.GetEnvironment(), slot_count);
                frame.SetEnvironment(new_env);
                last_environment_root_ = TaggedValue::FromHeapObject(new_env);
                break;
            }
            case Opcode::LdaContextSlot: {
                uint8_t depth = *pc++;
                uint16_t slot = pc[0] | (pc[1] << 8);
                pc += 2;
                LexicalEnvironment* cur_env = frame.GetEnvironment();
                acc_ = cur_env ? cur_env->Get(depth, slot) : TaggedValue::Undefined();
                break;
            }
            case Opcode::StaContextSlot: {
                uint8_t depth = *pc++;
                uint16_t slot = pc[0] | (pc[1] << 8);
                pc += 2;
                LexicalEnvironment* cur_env = frame.GetEnvironment();
                if (cur_env) {
                    cur_env->Set(depth, slot, acc_);
                }
                break;
            }
            case Opcode::LdaCurrentContextSlot: {
                uint16_t slot = pc[0] | (pc[1] << 8);
                pc += 2;
                LexicalEnvironment* cur_env = frame.GetEnvironment();
                acc_ = cur_env ? cur_env->Get(0, slot) : TaggedValue::Undefined();
                break;
            }
            case Opcode::StaCurrentContextSlot: {
                uint16_t slot = pc[0] | (pc[1] << 8);
                pc += 2;
                LexicalEnvironment* cur_env = frame.GetEnvironment();
                if (cur_env) {
                    cur_env->Set(0, slot, acc_);
                }
                break;
            }
            case Opcode::LdaImmutableContextSlot: {
                uint8_t depth = *pc++;
                uint16_t slot = pc[0] | (pc[1] << 8);
                pc += 2;
                LexicalEnvironment* cur_env = frame.GetEnvironment();
                acc_ = cur_env ? cur_env->Get(depth, slot) : TaggedValue::Undefined();
                break;
            }
            case Opcode::Construct: {
                uint8_t ctor_reg = *pc++;
                uint8_t args_start = *pc++;
                uint8_t arg_count = *pc++;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;

                TaggedValue ctor_val = frame.GetRegister(ctor_reg);
                if (!ctor_val.IsHeapObject() || (!ctor_val.AsHeapObject()->IsFunction() && !ctor_val.AsHeapObject()->IsProxy())) {
                    TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "value is not a constructor"));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = exc;
                    } else {
                        has_pending_exception_ = true;
                        pending_exception_ = exc;
                        return exc;
                    }
                    break;
                }

                // Fast path: invoke already-JIT-compiled user constructor directly with stack args (zero vector malloc / Execute() frame).
                if (ctor_val.IsHeapObject() && ctor_val.AsHeapObject()->IsUserFunction()) {
                    const uint32_t call_op_pc = static_cast<uint32_t>((pc - code_start) - 6);
                    auto* ctor_fn_ic = static_cast<JSFunction*>(ctor_val.AsHeapObject());
                    if (const BytecodeArray* ic_bc = ctor_fn_ic->GetBytecode()) {
                        bytecode.RecordCallIC(call_op_pc, ic_bc, true);
                    }
                }
                if (!Options::Get().interpreter_only && arg_count <= 16 &&
                    ctor_val.IsHeapObject() && ctor_val.AsHeapObject()->IsUserFunction()) {
                    auto* ctor_fn = static_cast<JSFunction*>(ctor_val.AsHeapObject());
                    const BytecodeArray* ctor_bc = ctor_fn->GetBytecode();
                    if (ctor_bc && !ctor_fn->IsArrow() && !ctor_fn->IsAsync() && !ctor_fn->IsGenerator() &&
                        !ctor_fn->HasInstanceFields() && call_depth_ < kMaxCallDepth) {
                        auto code_obj = ctor_bc->GetTier2SharedCode();
                        if (!code_obj) code_obj = ctor_bc->GetTier1SharedCode();
                        if (code_obj) {
                            if (!ctor_fn->GetEnvironment() && frame.GetEnvironment()) {
                                ctor_fn->SetEnvironment(frame.GetEnvironment());
                            }
                            TaggedValue stack_args[16];
                            for (uint8_t i = 0; i < arg_count; ++i) {
                                stack_args[i] = frame.GetRegister(static_cast<uint8_t>(args_start + i));
                            }
                            JSObject* proto = ctor_fn->GetOrCreateConstructorPrototype();
                            auto* instance = AllocateRuntime<JSObject>(GetRootShape());
                            if (proto != nullptr) {
                                instance->SetInitialPrototype(proto);
                            } else if (Realm* realm = Realm::Current()) {
                                if (JSObject* obj_proto = realm->GetObjectPrototype()) {
                                    instance->SetInitialPrototype(obj_proto);
                                }
                            }
                            TaggedValue instance_val = TaggedValue::FromHeapObject(instance);
                            HandleScope fast_roots(heap);
                            fast_roots.CreateHandle(instance_val);
                            for (uint8_t i = 0; i < arg_count; ++i) fast_roots.CreateHandle(stack_args[i]);
                            TaggedValue prev_target = current_new_target_;
                            LexicalEnvironment* prev_env = g_jit_current_env;
                            uint64_t prev_this = g_jit_current_this;
                            current_new_target_ = ctor_val;
                            if (ctor_fn->GetEnvironment()) g_jit_current_env = ctor_fn->GetEnvironment();
                            g_jit_current_this = instance_val.RawBits();
                            ++call_depth_;
                            ActiveJITCallGuard jit_guard;
                            TaggedValue ret = BaselineJIT::InvokeWithThis(*code_obj, arg_count ? stack_args : nullptr, arg_count, instance_val.RawBits());
                            --call_depth_;
                            g_jit_current_env = prev_env;
                            g_jit_current_this = prev_this;
                            current_new_target_ = prev_target;
                            if (ret.IsEmpty() && !has_pending_exception_ && code_obj == ctor_bc->GetTier2SharedCode()) {
                                if (auto t1 = ctor_bc->GetTier1SharedCode()) {
                                    prev_target = current_new_target_;
                                    prev_env = g_jit_current_env;
                                    prev_this = g_jit_current_this;
                                    current_new_target_ = ctor_val;
                                    if (ctor_fn->GetEnvironment()) g_jit_current_env = ctor_fn->GetEnvironment();
                                    g_jit_current_this = instance_val.RawBits();
                                    ++call_depth_;
                                    ActiveJITCallGuard jit_guard1;
                                    ret = BaselineJIT::InvokeWithThis(*t1, arg_count ? stack_args : nullptr, arg_count, instance_val.RawBits());
                                    --call_depth_;
                                    g_jit_current_env = prev_env;
                                    g_jit_current_this = prev_this;
                                    current_new_target_ = prev_target;
                                }
                            }
                            if (!ret.IsEmpty() && !has_pending_exception_) {
                                acc_ = (ret.IsHeapObject() && ret.AsHeapObject()->IsJSObject()) ? ret : instance_val;
                                break;
                            }
                            if (has_pending_exception_) {
                                if (frame.HasExceptionHandler()) {
                                    auto h = frame.PopExceptionHandler();
                                    pc = h.target_pc;
                                    frame.SetEnvironment(h.env);
                                    acc_ = pending_exception_;
                                    has_pending_exception_ = false;
                                } else {
                                    return pending_exception_;
                                }
                                break;
                            }
                            // Deopt fallback: re-execute on the exact same instance_val.
                            std::vector<TaggedValue> fallback_args(stack_args, stack_args + arg_count);
                            current_new_target_ = ctor_val;
                            TaggedValue fb_ret = Execute(*ctor_bc, fallback_args, instance_val, ctor_fn->GetEnvironment());
                            current_new_target_ = prev_target;
                            if (has_pending_exception_) {
                                if (frame.HasExceptionHandler()) {
                                    auto h = frame.PopExceptionHandler();
                                    pc = h.target_pc;
                                    frame.SetEnvironment(h.env);
                                    acc_ = pending_exception_;
                                    has_pending_exception_ = false;
                                } else {
                                    return pending_exception_;
                                }
                            } else {
                                acc_ = (fb_ret.IsHeapObject() && fb_ret.AsHeapObject()->IsJSObject()) ? fb_ret : instance_val;
                            }
                            break;
                        }
                    }
                }

                std::vector<TaggedValue> call_args;
                call_args.reserve(arg_count);
                for (uint8_t i = 0; i < arg_count; ++i) {
                    call_args.push_back(frame.GetRegister(static_cast<uint8_t>(args_start + i)));
                }

                if (ctor_val.AsHeapObject()->IsProxy()) {
                    acc_ = ProxyConstruct(static_cast<JSProxy*>(ctor_val.AsHeapObject()), call_args);
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                    }
                    break;
                }

                if (ctor_val.AsHeapObject()->IsNativeFunction()) {
                    auto* native_fn = static_cast<JSNativeFunction*>(ctor_val.AsHeapObject());
                    if (!native_fn->IsConstructor()) {
                        TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Function is not a constructor"));
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = exc;
                        } else {
                            has_pending_exception_ = true;
                            pending_exception_ = exc;
                            return exc;
                        }
                        break;
                    }
                    TaggedValue prev_target = current_new_target_;
                    current_new_target_ = ctor_val;
                    acc_ = native_fn->Invoke(TaggedValue::Undefined(), call_args);
                    current_new_target_ = prev_target;
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                    }
                    break;
                }

                auto* ctor_fn = static_cast<JSFunction*>(ctor_val.AsHeapObject());
                if (ctor_fn->IsArrow() || ctor_fn->IsAsync() || ctor_fn->IsGenerator()) {
                    TaggedValue exc = TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Function is not a constructor"));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = exc;
                    } else {
                        has_pending_exception_ = true;
                        pending_exception_ = exc;
                        return exc;
                    }
                    break;
                }
                if (!ctor_fn->GetEnvironment() && frame.GetEnvironment()) {
                    ctor_fn->SetEnvironment(frame.GetEnvironment());
                }
                JSObject* proto = ctor_fn->GetOrCreateConstructorPrototype();
                auto* instance = AllocateRuntime<JSObject>(GetRootShape());
                if (proto != nullptr) {
                    instance->SetPrototype(proto);
                } else if (Realm::Current() && Realm::Current()->GetObjectPrototype()) {
                    instance->SetPrototype(Realm::Current()->GetObjectPrototype());
                }
                TaggedValue instance_val = TaggedValue::FromHeapObject(instance);
                uint32_t field_sid = 11000;
                if (ctor_fn->HasInstanceFields()) {
                    for (const auto& f : ctor_fn->InstanceFields()) {
                        std::string property = f.name.size() > 0 && f.name[0] == '#'
                            ? "__private__" + f.name.substr(1) : f.name;
                        instance->SetNamedProperty(property, f.initial_value, field_sid);
                        if (f.is_method) {
                            instance->SetOwnPropertyAttributes(property, PropertyAttributes::None);
                        }
                    }
                }

                TaggedValue prev_target = current_new_target_;
                current_new_target_ = ctor_val;
                TaggedValue ret = Execute(*ctor_fn->GetBytecode(), call_args, instance_val, ctor_fn->GetEnvironment());
                current_new_target_ = prev_target;
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                } else {
                    if (ret.IsHeapObject() && ret.AsHeapObject()->IsJSObject()) {
                        acc_ = ret;
                    } else {
                        acc_ = instance_val;
                    }
                }
                break;
            }
            case Opcode::CallMethod: {
                uint8_t callee_reg = *pc++;
                uint8_t this_reg = *pc++;
                uint8_t args_start = *pc++;
                uint8_t arg_count = *pc++;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;

                TaggedValue callee_val = frame.GetRegister(callee_reg);
                TaggedValue rec_this = frame.GetRegister(this_reg);
                // Fast path: canonical Array.prototype.push on a plain writable JSArray.
                if (AETHER_LIKELY(arg_count == 1 && callee_val.IsHeapObject() && rec_this.IsHeapObject() && rec_this.AsHeapObject()->IsArray())) {
                    if (Realm* realm = Realm::Current()) {
                        if (callee_val.AsHeapObject() == realm->GetArrayPushFunction()) {
                            auto* arr = static_cast<JSArray*>(rec_this.AsHeapObject());
                            if (AETHER_LIKELY(!arr->IsFrozen() && arr->IsExtensible() && !arr->GetExtraData() && arr->Length() < kMaxArrayLength)) {
                                arr->Push(frame.GetRegister(args_start));
                                uint64_t new_len = arr->Length();
                                acc_ = (new_len <= 0x7FFFFFFFU)
                                    ? TaggedValue::FromSmi(static_cast<int32_t>(new_len))
                                    : TaggedValue::FromDouble(static_cast<double>(new_len));
                                break;
                            }
                        }
                    }
                }
                // Fast path: invoke already-JIT-compiled user method directly with stack args (zero vector malloc / Execute() frame).
                if (callee_val.IsHeapObject() && callee_val.AsHeapObject()->IsUserFunction() &&
                    rec_this.IsHeapObject() && rec_this.AsHeapObject()->IsJSObject()) {
                    const uint32_t call_op_pc = static_cast<uint32_t>((pc - code_start) - 7);
                    auto* fn_ic = static_cast<JSFunction*>(callee_val.AsHeapObject());
                    if (const BytecodeArray* ic_bc = fn_ic->GetBytecode()) {
                        bytecode.RecordCallIC(call_op_pc, ic_bc, false);
                    }
                }
                if (!Options::Get().interpreter_only && arg_count <= 16 &&
                    callee_val.IsHeapObject() && callee_val.AsHeapObject()->IsUserFunction() &&
                    rec_this.IsHeapObject() && rec_this.AsHeapObject()->IsJSObject()) {
                    auto* fn = static_cast<JSFunction*>(callee_val.AsHeapObject());
                    const BytecodeArray* fn_bc = fn->GetBytecode();
                    if (fn_bc && call_depth_ < kMaxCallDepth) {
                        auto code_obj = fn_bc->GetTier2SharedCode();
                        if (!code_obj) code_obj = fn_bc->GetTier1SharedCode();
                        if (code_obj) {
                            if (!fn->GetEnvironment() && frame.GetEnvironment()) {
                                fn->SetEnvironment(frame.GetEnvironment());
                            }
                            TaggedValue stack_args[16];
                            for (uint8_t i = 0; i < arg_count; ++i) {
                                stack_args[i] = frame.GetRegister(static_cast<uint8_t>(args_start + i));
                            }
                            LexicalEnvironment* prev_env = g_jit_current_env;
                            uint64_t prev_this = g_jit_current_this;
                            if (fn->GetEnvironment()) g_jit_current_env = fn->GetEnvironment();
                            g_jit_current_this = rec_this.RawBits();
                            ++call_depth_;
                            ActiveJITCallGuard jit_guard;
                            TaggedValue ret = BaselineJIT::InvokeWithThis(*code_obj, arg_count ? stack_args : nullptr, arg_count, rec_this.RawBits());
                            --call_depth_;
                            g_jit_current_env = prev_env;
                            g_jit_current_this = prev_this;
                            if (!ret.IsEmpty() && !has_pending_exception_) {
                                acc_ = ret;
                                break;
                            }
                            if (has_pending_exception_) {
                                if (frame.HasExceptionHandler()) {
                                    auto h = frame.PopExceptionHandler();
                                    pc = h.target_pc;
                                    frame.SetEnvironment(h.env);
                                    acc_ = pending_exception_;
                                    has_pending_exception_ = false;
                                } else {
                                    return pending_exception_;
                                }
                                break;
                            }
                        }
                    }
                }
                std::vector<TaggedValue> call_args;
                call_args.reserve(arg_count);
                for (uint8_t i = 0; i < arg_count; ++i) {
                    call_args.push_back(frame.GetRegister(static_cast<uint8_t>(args_start + i)));
                }

                if (!do_call(callee_val, rec_this, call_args, false)) {
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                    }
                    break;
                }
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                }
                break;
            }
            case Opcode::CallMethodWithSpread: {
                uint8_t callee_reg = *pc++;
                uint8_t this_reg = *pc++;
                uint8_t arr_reg = *pc++;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;

                TaggedValue callee_val = frame.GetRegister(callee_reg);
                TaggedValue rec_this = frame.GetRegister(this_reg);
                TaggedValue arr_val = frame.GetRegister(arr_reg);
                std::vector<TaggedValue> call_args;
                if (arr_val.IsHeapObject() && arr_val.AsHeapObject()->IsArray()) {
                    auto* arr = static_cast<JSArray*>(arr_val.AsHeapObject());
                    call_args.reserve(arr->Length());
                    for (size_t i = 0; i < arr->Length(); ++i) {
                        call_args.push_back(arr->GetElement(i));
                    }
                }

                if (!do_call(callee_val, rec_this, call_args, false)) {
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                    }
                    break;
                }
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                }
                break;
            }
            case Opcode::ToNumber: {
                if (acc_.IsHeapObject()) {
                    auto* ho = acc_.AsHeapObject();
                    if (ho->IsJSObject() || ho->IsProxy()) {
                        acc_ = ToPrimitive(acc_, "number");
                        if (has_pending_exception_) {
                            if (frame.HasExceptionHandler()) {
                                auto h = frame.PopExceptionHandler();
                                pc = h.target_pc;
                                frame.SetEnvironment(h.env);
                                acc_ = pending_exception_;
                                has_pending_exception_ = false;
                            } else {
                                return pending_exception_;
                            }
                            break;
                        }
                    }
                }
                if (acc_.IsBigInt()) {
                    SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot convert a BigInt value to a number")));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (acc_.IsSymbol()) {
                    SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot convert a Symbol value to a number")));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }
                if (AETHER_UNLIKELY(!acc_.IsNumber())) {
                    acc_ = TaggedValue::FromDouble(acc_.ToDouble());
                }
                break;
            }
            case Opcode::CallSuper: {
                uint8_t callee_reg = *pc++;
                uint8_t args_start = *pc++;
                uint8_t arg_count = *pc++;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;

                TaggedValue callee_val = frame.GetRegister(callee_reg);
                if (!callee_val.IsHeapObject() || (!callee_val.AsHeapObject()->IsFunction() && !callee_val.AsHeapObject()->IsProxy())) {
                    SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "super is not a function")));
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                    break;
                }

                std::vector<TaggedValue> call_args;
                call_args.reserve(arg_count);
                for (uint8_t i = 0; i < arg_count; ++i) {
                    call_args.push_back(frame.GetRegister(static_cast<uint8_t>(args_start + i)));
                }

                TaggedValue effective_this = frame.GetThis();
                if (callee_val.AsHeapObject()->IsNativeFunction()) {
                    auto* native_fn = static_cast<JSNativeFunction*>(callee_val.AsHeapObject());
                    acc_ = native_fn->Invoke(effective_this, call_args);
                } else if (callee_val.AsHeapObject()->IsUserFunction()) {
                    auto* func = static_cast<JSFunction*>(callee_val.AsHeapObject());
                    if (!func->GetEnvironment() && frame.GetEnvironment()) {
                        func->SetEnvironment(frame.GetEnvironment());
                    }
                    acc_ = Execute(*func->GetBytecode(), call_args, effective_this, func->GetEnvironment());
                }
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                }
                acc_ = effective_this;
                break;
            }
            case Opcode::Call: {
                uint8_t callee_reg = *pc++;
                uint8_t args_start = *pc++;
                uint8_t arg_count = *pc++;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;

                TaggedValue callee_val = frame.GetRegister(callee_reg);
                // Fast path: invoke already-JIT-compiled user function directly with stack args (zero vector malloc / Execute() frame).
                if (callee_val.IsHeapObject() && callee_val.AsHeapObject()->IsUserFunction()) {
                    const uint32_t call_op_pc = static_cast<uint32_t>((pc - code_start) - 6);
                    auto* fn_ic = static_cast<JSFunction*>(callee_val.AsHeapObject());
                    if (const BytecodeArray* ic_bc = fn_ic->GetBytecode()) {
                        bytecode.RecordCallIC(call_op_pc, ic_bc, false);
                    }
                }
                if (!Options::Get().interpreter_only && arg_count <= 16 &&
                    callee_val.IsHeapObject() && callee_val.AsHeapObject()->IsUserFunction()) {
                    auto* fn = static_cast<JSFunction*>(callee_val.AsHeapObject());
                    const BytecodeArray* fn_bc = fn->GetBytecode();
                    if (fn_bc && !fn->IsArrow() && !fn->IsAsync() && !fn->IsGenerator() && call_depth_ < kMaxCallDepth) {
                        auto t2 = fn_bc->GetTier2SharedCode();
                        auto t1 = fn_bc->GetTier1SharedCode();
                        if (t2 || t1) {
                            if (!fn->GetEnvironment() && frame.GetEnvironment()) {
                                fn->SetEnvironment(frame.GetEnvironment());
                            }
                            TaggedValue stack_args[16];
                            for (uint8_t i = 0; i < arg_count; ++i) {
                                stack_args[i] = frame.GetRegister(static_cast<uint8_t>(args_start + i));
                            }
                            uint64_t eff_this = (!fn_bc->IsStrict() && Realm::Current() && Realm::Current()->GetGlobalObject())
                                ? TaggedValue::FromHeapObject(Realm::Current()->GetGlobalObject()).RawBits()
                                : TaggedValue::Undefined().RawBits();
                            auto invoke_fn = [&](const std::shared_ptr<ExecutableMemory>& code_obj) -> TaggedValue {
                                TaggedValue prev_target = current_new_target_;
                                LexicalEnvironment* prev_env = g_jit_current_env;
                                uint64_t prev_this = g_jit_current_this;
                                current_new_target_ = TaggedValue::Undefined();
                                if (fn->GetEnvironment()) g_jit_current_env = fn->GetEnvironment();
                                g_jit_current_this = eff_this;
                                ++call_depth_;
                                ActiveJITCallGuard jit_guard;
                                TaggedValue r = BaselineJIT::InvokeWithThis(*code_obj, arg_count ? stack_args : nullptr, arg_count, eff_this);
                                --call_depth_;
                                g_jit_current_env = prev_env;
                                g_jit_current_this = prev_this;
                                current_new_target_ = prev_target;
                                return r;
                            };
                            TaggedValue ret = TaggedValue::Empty();
                            if (t2) ret = invoke_fn(t2);
                            if (ret.IsEmpty() && !has_pending_exception_ && t1) ret = invoke_fn(t1);
                            if (!ret.IsEmpty() && !has_pending_exception_) {
                                acc_ = ret;
                                break;
                            }
                            if (has_pending_exception_) {
                                if (frame.HasExceptionHandler()) {
                                    auto h = frame.PopExceptionHandler();
                                    pc = h.target_pc;
                                    frame.SetEnvironment(h.env);
                                    acc_ = pending_exception_;
                                    has_pending_exception_ = false;
                                } else {
                                    return pending_exception_;
                                }
                                break;
                            }
                        }
                    }
                }
                std::vector<TaggedValue> call_args;
                call_args.reserve(arg_count);
                for (uint8_t i = 0; i < arg_count; ++i) {
                    call_args.push_back(frame.GetRegister(static_cast<uint8_t>(args_start + i)));
                }

                if (!do_call(callee_val, TaggedValue::Undefined(), call_args, false)) {
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                    }
                    break;
                }
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                }
                break;
            }
            case Opcode::CallDirectEval: {
                uint8_t callee_reg = *pc++;
                uint8_t args_start = *pc++;
                uint8_t arg_count = *pc++;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;

                TaggedValue callee_val = frame.GetRegister(callee_reg);
                std::vector<TaggedValue> call_args;
                call_args.reserve(arg_count);
                for (uint8_t i = 0; i < arg_count; ++i) {
                    call_args.push_back(frame.GetRegister(static_cast<uint8_t>(args_start + i)));
                }

                if (!do_call(callee_val, TaggedValue::Undefined(), call_args, true)) {
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                    }
                    break;
                }
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                }
                break;
            }
            case Opcode::CallWithSpread: {
                uint8_t callee_reg = *pc++;
                uint8_t arr_reg = *pc++;
                uint16_t slot_id = pc[0] | (pc[1] << 8);
                pc += 2;
                (void)slot_id;

                TaggedValue callee_val = frame.GetRegister(callee_reg);
                TaggedValue arr_val = frame.GetRegister(arr_reg);
                std::vector<TaggedValue> call_args;
                if (arr_val.IsHeapObject() && arr_val.AsHeapObject()->IsArray()) {
                    auto* arr = static_cast<JSArray*>(arr_val.AsHeapObject());
                    call_args.reserve(arr->Length());
                    for (size_t i = 0; i < arr->Length(); ++i) {
                        call_args.push_back(arr->GetElement(i));
                    }
                }

                if (!do_call(callee_val, TaggedValue::Undefined(), call_args, false)) {
                    if (has_pending_exception_) {
                        if (frame.HasExceptionHandler()) {
                            auto h = frame.PopExceptionHandler();
                            pc = h.target_pc;
                            frame.SetEnvironment(h.env);
                            acc_ = pending_exception_;
                            has_pending_exception_ = false;
                        } else {
                            return pending_exception_;
                        }
                    }
                    break;
                }
                if (has_pending_exception_) {
                    if (frame.HasExceptionHandler()) {
                        auto h = frame.PopExceptionHandler();
                        pc = h.target_pc;
                        frame.SetEnvironment(h.env);
                        acc_ = pending_exception_;
                        has_pending_exception_ = false;
                    } else {
                        return pending_exception_;
                    }
                }
                break;
            }
            case Opcode::PushExceptionHandler: {
                int32_t offset = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;
                const uint8_t* target = pc + offset;
                frame.PushExceptionHandler(target, frame.GetEnvironment());
                break;
            }
            case Opcode::PopExceptionHandler: {
                frame.PopExceptionHandler();
                break;
            }
            case Opcode::Throw: {
                TaggedValue exc = acc_;
                if (frame.HasExceptionHandler()) {
                    auto h = frame.PopExceptionHandler();
                    pc = h.target_pc;
                    frame.SetEnvironment(h.env);
                    acc_ = exc;
                } else {
                    has_pending_exception_ = true;
                    pending_exception_ = exc;
                    if (frame.GetGenerator()) {
                        frame.GetGenerator()->SetState(JSGeneratorObject::State::Completed);
                    }
                    return exc;
                }
                break;
            }
            case Opcode::Await: {
                if (frame.GetGenerator()) {
                    auto* gen = frame.GetGenerator();
                    TaggedValue yielded_val = acc_;
                    gen->SetPCOffset(static_cast<uint32_t>(pc - code_start));
                    gen->SaveRegisters(frame.GetRegisters());
                    gen->SetEnvironment(frame.GetEnvironment());
                    gen->SavedHandlers().clear();
                    for (const auto& h : frame.Handlers()) {
                        gen->SavedHandlers().push_back({static_cast<uint32_t>(h.target_pc - code_start), h.env});
                    }
                    gen->SetState(JSGeneratorObject::State::SuspendedYield);
                    if (out_yielded) *out_yielded = true;
                    if (out_is_await) *out_is_await = true;
                    return yielded_val;
                }
                acc_ = TaggedValue::Undefined();
                break;
            }
            case Opcode::Yield: {
                if (frame.GetGenerator()) {
                    auto* gen = frame.GetGenerator();
                    TaggedValue yielded_val = acc_;
                    gen->SetPCOffset(static_cast<uint32_t>(pc - code_start));
                    gen->SaveRegisters(frame.GetRegisters());
                    gen->SetEnvironment(frame.GetEnvironment());
                    gen->SavedHandlers().clear();
                    for (const auto& h : frame.Handlers()) {
                        gen->SavedHandlers().push_back({static_cast<uint32_t>(h.target_pc - code_start), h.env});
                    }
                    gen->SetState(JSGeneratorObject::State::SuspendedYield);
                    if (out_yielded) *out_yielded = true;
                    if (out_is_await) *out_is_await = false;
                    return yielded_val;
                }
                acc_ = TaggedValue::Undefined();
                break;
            }
            case Opcode::Debugger: {
                // Breakpoint hook / no-op in normal execution
                break;
            }
            case Opcode::Return: {
                if (frame.GetGenerator()) {
                    frame.GetGenerator()->SetState(JSGeneratorObject::State::Completed);
                }
                return acc_;
            }
            case Opcode::Halt: {
                if (frame.GetGenerator()) {
                    frame.GetGenerator()->SetState(JSGeneratorObject::State::Completed);
                }
                return acc_;
            }
            default:
                assert(false && "Unhandled bytecode opcode");
                return TaggedValue::Undefined();
        }
        if (AETHER_UNLIKELY(has_pending_exception_)) {
            if (!frame.HasExceptionHandler()) return pending_exception_;
            auto handler = frame.PopExceptionHandler();
            pc = handler.target_pc;
            frame.SetEnvironment(handler.env);
            acc_ = pending_exception_;
            ClearPendingException();
        }
            } // inner while (pc < code_end)
        } catch (const std::length_error& e) {
            ReportResourceError(e.what());
        } catch (const std::bad_alloc&) {
            ReportResourceError();
        }
        if (AETHER_UNLIKELY(has_pending_exception_)) {
            if (!frame.HasExceptionHandler()) return pending_exception_;
            auto handler = frame.PopExceptionHandler();
            pc = handler.target_pc;
            frame.SetEnvironment(handler.env);
            acc_ = pending_exception_;
            ClearPendingException();
        }
    }

    if (frame.GetGenerator()) {
        frame.GetGenerator()->SetState(JSGeneratorObject::State::Completed);
    }
    return acc_;
}

} // namespace aether
