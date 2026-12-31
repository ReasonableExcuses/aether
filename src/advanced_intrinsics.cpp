#include "aether/advanced_intrinsics.h"
#include "aether/heap.h"
#include "aether/interpreter.h"
#include "aether/event_loop.h"

#include <thread>
#include <limits>
#include <string>
#include <optional>

namespace aether {

// ============================================================================
// Helper: ValueToNumber
// ============================================================================

static inline double ValueToNumber(TaggedValue v) {
    if (v.IsNumber()) return v.AsNumber();
    if (v.IsBoolean()) return v.AsBoolean() ? 1.0 : 0.0;
    if (v.IsNull()) return 0.0;
    if (v.IsUndefined()) return std::numeric_limits<double>::quiet_NaN();
    if (v.IsHeapObject() && v.AsHeapObject()->IsString()) {
        std::string s(static_cast<JSString*>(v.AsHeapObject())->View());
        size_t first = s.find_first_not_of(" \t\n\r");
        if (first == std::string::npos) return 0.0;
        size_t last = s.find_last_not_of(" \t\n\r");
        std::string trimmed = s.substr(first, last - first + 1);
        try {
            size_t idx = 0;
            double d = std::stod(trimmed, &idx);
            if (idx == trimmed.length()) return d;
            return std::numeric_limits<double>::quiet_NaN();
        } catch (...) {
            return std::numeric_limits<double>::quiet_NaN();
        }
    }
    return std::numeric_limits<double>::quiet_NaN();
}

// ============================================================================
// Managed Async Wait Thread Pool
// ============================================================================

namespace {
// Only used while publishing a wait: the queue takes over the backing-store
// root before native code can reach a safepoint. The promise does not retain it
// after settlement/cancellation.
class AsyncWaitPromise final : public JSPromise {
public:
    AsyncWaitPromise(TaggedValue buffer, Shape* shape) : JSPromise(shape), buffer_(buffer) {}
    AsyncWaitPromise(AsyncWaitPromise&&) noexcept = default;
    size_t ObjectSize() const override { return sizeof(AsyncWaitPromise); }
    HeapObject* RelocateTo(void* dst) override { return new (dst) AsyncWaitPromise(std::move(*this)); }
    void IteratePointers(SlotVisitor* visitor) override {
        JSPromise::IteratePointers(visitor);
        visitor->Visit(&buffer_);
    }
    TaggedValue BufferRoot() const { return buffer_; }
    void ReleaseBuffer() { buffer_ = TaggedValue::Undefined(); }
private:
    TaggedValue buffer_;
};

struct AsyncWaitState : AsyncWaitManager::WaitTask {
    std::optional<MicrotaskQueue::PendingTask> completion;
    void* address{nullptr};
    std::atomic<bool> finished{false};
    std::string result;
    bool resource_failed{false};
};

void JoinCancelledWait(const std::shared_ptr<AsyncWaitManager::WaitTask>& base) {
    auto task = std::static_pointer_cast<AsyncWaitState>(base);
    // Cancellation may win just before Wait32 registers its waiter. Repeat the
    // wake until the worker exits, rather than relying on one racy global Clear.
    // Normal waits keep one continuous futex registration (no polling gaps).
    while (!task->finished.load(std::memory_order_acquire)) {
        FutexManager::Instance().Notify(task->address, UINT32_MAX);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (task->worker.joinable()) task->worker.join();
    task->completion->Cancel();
}
}

AsyncWaitManager& AsyncWaitManager::Instance() {
    static AsyncWaitManager s_mgr;
    return s_mgr;
}

void AsyncWaitManager::SpawnWait(int32_t* ptr, int32_t expected, double timeout, JSPromise* promise, Agent* agent, Realm* realm) {
    (void)realm;
    NoGCScope guard;
    if (std::isnan(timeout)) timeout = std::numeric_limits<double>::infinity();
    if (timeout < 0.0) timeout = 0.0;
    auto& queue = agent ? agent->GetMicrotasks() : CurrentMicrotaskQueue();
    auto task = std::make_shared<AsyncWaitState>();
    task->agent = agent;
    task->address = ptr;
    std::vector<TaggedValue> roots{TaggedValue::FromHeapObject(promise)};
    auto* wait_promise = dynamic_cast<AsyncWaitPromise*>(promise);
    if (wait_promise) roots.push_back(wait_promise->BufferRoot());
    task->completion.emplace(queue.Prepare([this, promise, task, &queue]() {
        // Join and retire native state even if fulfillment fails its budget.
        if (task->worker.joinable()) task->worker.join();
        {
            std::lock_guard<std::mutex> lock(mtx_);
            std::erase(tasks_, task);
        }
        if (task->cancelled.load(std::memory_order_acquire)) return;
        if (task->resource_failed) {
            RaiseResourceError("Async wait allocation failed");
            if (auto* interpreter = Interpreter::Current()) {
                TaggedValue reason = interpreter->PendingException();
                interpreter->ClearPendingException();
                promise->Reject(reason, queue);
            }
            return;
        }
        promise->Fulfill(TaggedValue::FromHeapObject(AllocateRuntime<JSString>(task->result)), queue);
    }, std::move(roots)));
    if (wait_promise) wait_promise->ReleaseBuffer();

    std::lock_guard<std::mutex> lock(mtx_);
    try {
        // Publish manager ownership before creating a joinable thread.
        tasks_.push_back(task);
        task->worker = std::thread([ptr, expected, timeout, task]() {
            try {
                // Workers touch only the pre-rooted backing store and host state.
                if (!task->cancelled.load(std::memory_order_acquire)) {
                    task->result = FutexManager::Instance().Wait32(ptr, expected, timeout);
                }
            } catch (...) {
                task->resource_failed = true;
            }
            task->completion->Publish();
            task->finished.store(true, std::memory_order_release);
        });
    } catch (...) {
        std::erase(tasks_, task);
        task->completion->Cancel();
        throw;
    }
}

void AsyncWaitManager::SpawnWait64(int64_t* ptr, int64_t expected, double timeout, JSPromise* promise, Agent* agent, Realm* realm) {
    (void)realm;
    NoGCScope guard;
    if (std::isnan(timeout)) timeout = std::numeric_limits<double>::infinity();
    if (timeout < 0.0) timeout = 0.0;
    auto& queue = agent ? agent->GetMicrotasks() : CurrentMicrotaskQueue();
    auto task = std::make_shared<AsyncWaitState>();
    task->agent = agent;
    task->address = static_cast<void*>(ptr);
    std::vector<TaggedValue> roots{TaggedValue::FromHeapObject(promise)};
    auto* wait_promise = dynamic_cast<AsyncWaitPromise*>(promise);
    if (wait_promise) roots.push_back(wait_promise->BufferRoot());
    task->completion.emplace(queue.Prepare([this, promise, task, &queue]() {
        if (task->worker.joinable()) task->worker.join();
        {
            std::lock_guard<std::mutex> lock(mtx_);
            std::erase(tasks_, task);
        }
        if (task->cancelled.load(std::memory_order_acquire)) return;
        if (task->resource_failed) {
            RaiseResourceError("Async wait allocation failed");
            if (auto* interpreter = Interpreter::Current()) {
                TaggedValue reason = interpreter->PendingException();
                interpreter->ClearPendingException();
                promise->Reject(reason, queue);
            }
            return;
        }
        promise->Fulfill(TaggedValue::FromHeapObject(AllocateRuntime<JSString>(task->result)), queue);
    }, std::move(roots)));
    if (wait_promise) wait_promise->ReleaseBuffer();

    std::lock_guard<std::mutex> lock(mtx_);
    try {
        tasks_.push_back(task);
        task->worker = std::thread([ptr, expected, timeout, task]() {
            try {
                if (!task->cancelled.load(std::memory_order_acquire)) {
                    task->result = FutexManager::Instance().Wait64(ptr, expected, timeout);
                }
            } catch (...) {
                task->resource_failed = true;
            }
            task->completion->Publish();
            task->finished.store(true, std::memory_order_release);
        });
    } catch (...) {
        std::erase(tasks_, task);
        task->completion->Cancel();
        throw;
    }
}

void AsyncWaitManager::CancelAndJoinForAgent(Agent* agent) {
    std::vector<std::shared_ptr<WaitTask>> agent_tasks;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        for (auto it = tasks_.begin(); it != tasks_.end(); ) {
            if ((*it)->agent == agent) {
                (*it)->cancelled.store(true, std::memory_order_release);
                agent_tasks.push_back(*it);
                it = tasks_.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (!agent_tasks.empty()) {
        for (auto& t : agent_tasks) {
            JoinCancelledWait(t);
        }
    }
}

void AsyncWaitManager::Shutdown() {
    std::vector<std::shared_ptr<WaitTask>> all_tasks;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        for (auto& t : tasks_) {
            t->cancelled.store(true, std::memory_order_release);
            all_tasks.push_back(t);
        }
        tasks_.clear();
    }
    if (!all_tasks.empty()) {
        for (auto& t : all_tasks) {
            JoinCancelledWait(t);
        }
    }
}

// ============================================================================
// Helper: ECMAScript Conversion & Atomic Operations Dispatcher for Atomics.*
// ============================================================================

static bool ECMAScriptToIndex(TaggedValue val, size_t max_len, size_t& out_idx, std::string* err_type, std::string* err_msg) {
    if (val.IsSmi()) {
        int32_t s = val.AsSmi();
        if (s < 0 || static_cast<size_t>(s) >= max_len) {
            if (err_type) *err_type = "RangeError";
            if (err_msg) *err_msg = "index out of bounds";
            return false;
        }
        out_idx = static_cast<size_t>(s);
        return true;
    }
    if (val.IsDouble()) {
        double d = val.AsDouble();
        if (std::isnan(d) || d < 0.0 || d >= static_cast<double>(max_len) || d != std::floor(d)) {
            if (err_type) *err_type = "RangeError";
            if (err_msg) *err_msg = "index out of bounds";
            return false;
        }
        out_idx = static_cast<size_t>(d);
        return true;
    }
    if (val.IsHeapObject() && val.AsHeapObject()->IsString()) {
        try {
            int64_t s = std::stoll(static_cast<JSString*>(val.AsHeapObject())->Value());
            if (s < 0 || static_cast<size_t>(s) >= max_len) {
                if (err_type) *err_type = "RangeError";
                if (err_msg) *err_msg = "index out of bounds";
                return false;
            }
            out_idx = static_cast<size_t>(s);
            return true;
        } catch (...) {
            if (err_type) *err_type = "RangeError";
            if (err_msg) *err_msg = "invalid index";
            return false;
        }
    }
    double d = ValueToNumber(val);
    if (std::isnan(d) || d < 0.0 || d >= static_cast<double>(max_len) || d != std::floor(d)) {
        if (err_type) *err_type = "RangeError";
        if (err_msg) *err_msg = "index out of bounds";
        return false;
    }
    out_idx = static_cast<size_t>(d);
    return true;
}

static int64_t ECMAScriptToBigInt64(TaggedValue val) {
    if (val.IsHeapObject()) {
        HeapObject* ho = val.AsHeapObject();
        if (ho->GetType() == HeapObjectType::JSBigInt) {
            return static_cast<JSBigInt*>(ho)->ToInt64();
        }
        if (ho->GetType() == HeapObjectType::String) {
            try {
                return std::stoll(static_cast<JSString*>(ho)->Value());
            } catch (...) {
                return 0;
            }
        }
        return static_cast<int64_t>(ValueToNumber(val));
    }
    if (val.IsSmi()) return static_cast<int64_t>(val.AsSmi());
    if (val.IsDouble()) return static_cast<int64_t>(val.AsDouble());
    if (val.IsBoolean()) return val.ToBoolean() ? 1LL : 0LL;
    return static_cast<int64_t>(ValueToNumber(val));
}

static uint64_t ECMAScriptToBigUint64(TaggedValue val) {
    if (val.IsHeapObject()) {
        HeapObject* ho = val.AsHeapObject();
        if (ho->GetType() == HeapObjectType::JSBigInt) {
            return static_cast<JSBigInt*>(ho)->ToUint64();
        }
        if (ho->GetType() == HeapObjectType::String) {
            try {
                return std::stoull(static_cast<JSString*>(ho)->Value());
            } catch (...) {
                return 0;
            }
        }
        return static_cast<uint64_t>(ValueToNumber(val));
    }
    if (val.IsSmi()) return static_cast<uint64_t>(val.AsSmi());
    if (val.IsDouble()) return static_cast<uint64_t>(val.AsDouble());
    if (val.IsBoolean()) return val.ToBoolean() ? 1ULL : 0ULL;
    return static_cast<uint64_t>(ValueToNumber(val));
}

template <typename Op>
static TaggedValue PerformAtomicOp(const std::vector<TaggedValue>& args, std::string_view op_name, Op&& op) {
    if (args.size() < 2) {
        if (Interpreter::Current()) {
            Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                AllocateRuntime<JSError>("TypeError", std::string(op_name) + ": requires at least 2 arguments")));
        }
        return TaggedValue::Undefined();
    }

    if (!args[0].IsHeapObject() || !args[0].AsHeapObject()->IsTypedArray()) {
        if (Interpreter::Current()) {
            Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                AllocateRuntime<JSError>("TypeError", std::string(op_name) + ": argument 0 must be a TypedArray")));
        }
        return TaggedValue::Undefined();
    }

    auto* ta = static_cast<JSTypedArray*>(args[0].AsHeapObject());
    if (!ta->Buffer() || !ta->Buffer()->IsShared()) {
        if (Interpreter::Current()) {
            Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                AllocateRuntime<JSError>("TypeError", std::string(op_name) + ": typedArray must be backed by a SharedArrayBuffer")));
        }
        return TaggedValue::Undefined();
    }

    if (ta->Kind() == TypedArrayKind::Uint8Clamped ||
        ta->Kind() == TypedArrayKind::Float32 ||
        ta->Kind() == TypedArrayKind::Float64) {
        if (Interpreter::Current()) {
            Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                AllocateRuntime<JSError>("TypeError", std::string(op_name) + ": unsupported TypedArray element type")));
        }
        return TaggedValue::Undefined();
    }

    size_t uidx = 0;
    std::string err_type, err_msg;
    if (!ECMAScriptToIndex(args[1], ta->Length(), uidx, &err_type, &err_msg)) {
        if (Interpreter::Current()) {
            Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                AllocateRuntime<JSError>(err_type, std::string(op_name) + ": " + err_msg)));
        }
        return TaggedValue::Undefined();
    }

    uint8_t* ptr = ta->Data() + uidx * ta->BytesPerElement();

    switch (ta->Kind()) {
        case TypedArrayKind::Int8: {
            auto* p = reinterpret_cast<int8_t*>(ptr);
            std::atomic_ref<int8_t> ref(*p);
            return TaggedValue::FromSmi(op(ref, static_cast<int8_t>(args.size() > 2 ? ValueToNumber(args[2]) : 0)));
        }
        case TypedArrayKind::Uint8: {
            auto* p = reinterpret_cast<uint8_t*>(ptr);
            std::atomic_ref<uint8_t> ref(*p);
            return TaggedValue::FromSmi(op(ref, static_cast<uint8_t>(args.size() > 2 ? ValueToNumber(args[2]) : 0)));
        }
        case TypedArrayKind::Int16: {
            auto* p = reinterpret_cast<int16_t*>(ptr);
            std::atomic_ref<int16_t> ref(*p);
            return TaggedValue::FromSmi(op(ref, static_cast<int16_t>(args.size() > 2 ? ValueToNumber(args[2]) : 0)));
        }
        case TypedArrayKind::Uint16: {
            auto* p = reinterpret_cast<uint16_t*>(ptr);
            std::atomic_ref<uint16_t> ref(*p);
            return TaggedValue::FromSmi(op(ref, static_cast<uint16_t>(args.size() > 2 ? ValueToNumber(args[2]) : 0)));
        }
        case TypedArrayKind::Int32: {
            auto* p = reinterpret_cast<int32_t*>(ptr);
            std::atomic_ref<int32_t> ref(*p);
            return TaggedValue::FromSmi(op(ref, static_cast<int32_t>(args.size() > 2 ? ValueToNumber(args[2]) : 0)));
        }
        case TypedArrayKind::Uint32: {
            auto* p = reinterpret_cast<uint32_t*>(ptr);
            std::atomic_ref<uint32_t> ref(*p);
            return TaggedValue::FromDouble(static_cast<double>(op(ref, static_cast<uint32_t>(args.size() > 2 ? ValueToNumber(args[2]) : 0))));
        }
        case TypedArrayKind::BigInt64: {
            auto* p = reinterpret_cast<int64_t*>(ptr);
            std::atomic_ref<int64_t> ref(*p);
            int64_t arg_val = 0;
            if (args.size() > 2) {
                arg_val = ECMAScriptToBigInt64(args[2]);
            }
            int64_t res = op(ref, arg_val);
            return TaggedValue::FromHeapObject(JSBigInt::Create(res));
        }
        case TypedArrayKind::BigUint64: {
            auto* p = reinterpret_cast<uint64_t*>(ptr);
            std::atomic_ref<uint64_t> ref(*p);
            uint64_t arg_val = 0;
            if (args.size() > 2) {
                arg_val = ECMAScriptToBigUint64(args[2]);
            }
            uint64_t res = op(ref, arg_val);
            return TaggedValue::FromHeapObject(JSBigInt::Create(res));
        }
        default: {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", std::string(op_name) + ": unsupported TypedArray element type")));
            }
            return TaggedValue::Undefined();
        }
    }
}

// ============================================================================
// Initialization Entrypoint: InitializeAdvancedIntrinsics
// ============================================================================

// Bound before converting: converting NaN, infinity or an out-of-range double
// to size_t/int64_t is undefined behavior. The engine cap is exactly representable.
static size_t SharedBufferLength(double value) {
    if (!std::isfinite(value) || value < 0.0 || value > static_cast<double>(kMaxArrayBufferSize)) {
        throw std::length_error("Invalid SharedArrayBuffer byte length");
    }
    return static_cast<size_t>(value);
}

static int64_t SharedBufferSliceIndex(TaggedValue value, size_t length) {
    double number = ValueToNumber(value);
    if (std::isnan(number)) return 0;
    const double bound = static_cast<double>(length);
    return static_cast<int64_t>(std::clamp(number, -bound, bound));
}

void InitializeAdvancedIntrinsics(Realm& realm) {
    IsolateScope isolate(realm.GetHeap());
    NoGCScope guard(realm.GetHeap());
    Shape* root = realm.GetRootShape();
    uint32_t& next_sid = realm.NextShapeId();
    JSObject* global = realm.GetGlobalObject();

    auto make_native = [root](std::string_view name, JSNativeFunction::CallbackType cb) -> JSNativeFunction* {
        return AllocateRuntime<JSNativeFunction>(name, cb, root);
    };

    auto make_method = [root](std::string_view name, JSNativeFunction::MethodCallbackType cb) -> JSNativeFunction* {
        return AllocateRuntime<JSNativeFunction>(name, cb, root);
    };

    auto set_string_tag = [root, &next_sid](JSObject* target, std::string_view tag) {
        auto* tag_str = AllocateRuntime<JSString>(tag);
        target->SetNamedProperty("@@toStringTag", TaggedValue::FromHeapObject(tag_str), next_sid);
        target->SetNamedProperty("toStringTag", TaggedValue::FromHeapObject(tag_str), next_sid);
    };

    // ========================================================================
    // 1. WeakMap Intrinsic
    // ========================================================================
    auto* weak_map_proto = AllocateRuntime<JSObject>(root);
    set_string_tag(weak_map_proto, "WeakMap");

    weak_map_proto->SetNamedProperty("set", TaggedValue::FromHeapObject(make_method("set", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsWeakMap()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Method WeakMap.prototype.set called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        }
        auto* wm = static_cast<JSWeakMap*>(this_val.AsHeapObject());
        TaggedValue k = args.size() > 0 ? args[0] : TaggedValue::Undefined();
        if (!k.IsHeapObject() || !k.AsHeapObject()->IsECMAObject()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Invalid value used as weak map key")));
            }
            return TaggedValue::Undefined();
        }
        TaggedValue v = args.size() > 1 ? args[1] : TaggedValue::Undefined();
        wm->Set(k.AsHeapObject(), v);
        return this_val;
    })), next_sid);

    weak_map_proto->SetNamedProperty("get", TaggedValue::FromHeapObject(make_method("get", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsWeakMap()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Method WeakMap.prototype.get called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        }
        auto* wm = static_cast<JSWeakMap*>(this_val.AsHeapObject());
        TaggedValue k = args.size() > 0 ? args[0] : TaggedValue::Undefined();
        if (!k.IsHeapObject() || !k.AsHeapObject()->IsECMAObject()) {
            return TaggedValue::Undefined();
        }
        return wm->Get(k.AsHeapObject());
    })), next_sid);

    weak_map_proto->SetNamedProperty("has", TaggedValue::FromHeapObject(make_method("has", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsWeakMap()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Method WeakMap.prototype.has called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        }
        auto* wm = static_cast<JSWeakMap*>(this_val.AsHeapObject());
        TaggedValue k = args.size() > 0 ? args[0] : TaggedValue::Undefined();
        if (!k.IsHeapObject() || !k.AsHeapObject()->IsECMAObject()) {
            return TaggedValue::FromBoolean(false);
        }
        return TaggedValue::FromBoolean(wm->Has(k.AsHeapObject()));
    })), next_sid);

    weak_map_proto->SetNamedProperty("delete", TaggedValue::FromHeapObject(make_method("delete", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsWeakMap()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Method WeakMap.prototype.delete called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        }
        auto* wm = static_cast<JSWeakMap*>(this_val.AsHeapObject());
        TaggedValue k = args.size() > 0 ? args[0] : TaggedValue::Undefined();
        if (!k.IsHeapObject() || !k.AsHeapObject()->IsECMAObject()) {
            return TaggedValue::FromBoolean(false);
        }
        return TaggedValue::FromBoolean(wm->Delete(k.AsHeapObject()));
    })), next_sid);

    auto set_wm_len = [&next_sid](JSObject* proto, const char* m, int32_t len) {
        TaggedValue v = proto->GetNamedProperty(m);
        if (v.IsHeapObject() && v.AsHeapObject()->IsJSObject()) {
            auto* fn = static_cast<JSObject*>(v.AsHeapObject());
            fn->SetNamedProperty("length", TaggedValue::FromSmi(len), next_sid);
            fn->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
        }
    };
    set_wm_len(weak_map_proto, "get", 1);
    set_wm_len(weak_map_proto, "has", 1);
    set_wm_len(weak_map_proto, "delete", 1);
    set_wm_len(weak_map_proto, "set", 2);

    auto* wm_goi = make_method("getOrInsert", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsWeakMap()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Method WeakMap.prototype.getOrInsert called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        }
        auto* wm = static_cast<JSWeakMap*>(this_val.AsHeapObject());
        TaggedValue k = args.empty() ? TaggedValue::Undefined() : args[0];
        if (!k.IsHeapObject() || !k.AsHeapObject()->IsECMAObject()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Invalid value used as weak map key")));
            }
            return TaggedValue::Undefined();
        }
        if (wm->Has(k.AsHeapObject())) return wm->Get(k.AsHeapObject());
        TaggedValue v = args.size() > 1 ? args[1] : TaggedValue::Undefined();
        wm->Set(k.AsHeapObject(), v);
        return v;
    });
    wm_goi->SetNamedProperty("length", TaggedValue::FromSmi(2), next_sid);
    wm_goi->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
    weak_map_proto->SetNamedProperty("getOrInsert", TaggedValue::FromHeapObject(wm_goi), next_sid);
    weak_map_proto->SetOwnPropertyAttributes("getOrInsert", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    auto* wm_goic = make_method("getOrInsertComputed", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsWeakMap()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Method WeakMap.prototype.getOrInsertComputed called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        }
        auto* wm = static_cast<JSWeakMap*>(this_val.AsHeapObject());
        TaggedValue k = args.empty() ? TaggedValue::Undefined() : args[0];
        if (!k.IsHeapObject() || !k.AsHeapObject()->IsECMAObject()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Invalid value used as weak map key")));
            }
            return TaggedValue::Undefined();
        }
        TaggedValue cb = args.size() > 1 ? args[1] : TaggedValue::Undefined();
        if (!cb.IsHeapObject() || !cb.AsHeapObject()->IsFunction()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "callbackfn is not a function")));
            }
            return TaggedValue::Undefined();
        }
        if (wm->Has(k.AsHeapObject())) return wm->Get(k.AsHeapObject());
        TaggedValue v = CallFunction(cb, TaggedValue::Undefined(), {k});
        if (Interpreter::Current() && Interpreter::Current()->HasPendingException()) return TaggedValue::Undefined();
        wm->Set(k.AsHeapObject(), v);
        return v;
    });
    wm_goic->SetNamedProperty("length", TaggedValue::FromSmi(2), next_sid);
    wm_goic->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
    weak_map_proto->SetNamedProperty("getOrInsertComputed", TaggedValue::FromHeapObject(wm_goic), next_sid);
    weak_map_proto->SetOwnPropertyAttributes("getOrInsertComputed", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    auto* weak_map_ctor = make_native("WeakMap", [root, weak_map_proto](const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* wm = AllocateRuntime<JSWeakMap>(root);
        wm->SetPrototype(weak_map_proto);

        // Populate from iterable if provided
        if (!args.empty() && args[0].IsHeapObject() && args[0].AsHeapObject()->IsArray()) {
            auto* arr = static_cast<JSArray*>(args[0].AsHeapObject());
            for (size_t i = 0; i < arr->Length(); ++i) {
                TaggedValue elem = arr->GetElement(i);
                if (elem.IsHeapObject() && elem.AsHeapObject()->IsArray()) {
                    auto* pair = static_cast<JSArray*>(elem.AsHeapObject());
                    if (pair->Length() >= 1) {
                        TaggedValue k = pair->GetElement(0);
                        TaggedValue v = pair->Length() >= 2 ? pair->GetElement(1) : TaggedValue::Undefined();
                        if (k.IsHeapObject() && k.AsHeapObject()->IsECMAObject()) {
                            wm->Set(k.AsHeapObject(), v);
                        }
                    }
                }
            }
        }
        return TaggedValue::FromHeapObject(wm);
    });

    weak_map_ctor->SetIsConstructor(true);
    weak_map_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(weak_map_proto));
    weak_map_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(weak_map_proto), next_sid);
    weak_map_proto->SetNamedProperty("constructor", TaggedValue::FromHeapObject(weak_map_ctor), next_sid);
    global->SetNamedProperty("WeakMap", TaggedValue::FromHeapObject(weak_map_ctor), next_sid);

    // ========================================================================
    // 2. WeakSet Intrinsic
    // ========================================================================
    auto* weak_set_proto = AllocateRuntime<JSObject>(root);
    set_string_tag(weak_set_proto, "WeakSet");

    weak_set_proto->SetNamedProperty("add", TaggedValue::FromHeapObject(make_method("add", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsWeakSet()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Method WeakSet.prototype.add called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        }
        auto* ws = static_cast<JSWeakSet*>(this_val.AsHeapObject());
        TaggedValue v = args.size() > 0 ? args[0] : TaggedValue::Undefined();
        if (!v.IsHeapObject() || !v.AsHeapObject()->IsECMAObject()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Invalid value used in weak set")));
            }
            return TaggedValue::Undefined();
        }
        ws->Add(v.AsHeapObject());
        return this_val;
    })), next_sid);

    weak_set_proto->SetNamedProperty("has", TaggedValue::FromHeapObject(make_method("has", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsWeakSet()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Method WeakSet.prototype.has called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        }
        auto* ws = static_cast<JSWeakSet*>(this_val.AsHeapObject());
        TaggedValue v = args.size() > 0 ? args[0] : TaggedValue::Undefined();
        if (!v.IsHeapObject() || !v.AsHeapObject()->IsECMAObject()) {
            return TaggedValue::FromBoolean(false);
        }
        return TaggedValue::FromBoolean(ws->Has(v.AsHeapObject()));
    })), next_sid);

    weak_set_proto->SetNamedProperty("delete", TaggedValue::FromHeapObject(make_method("delete", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsWeakSet()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Method WeakSet.prototype.delete called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        }
        auto* ws = static_cast<JSWeakSet*>(this_val.AsHeapObject());
        TaggedValue v = args.size() > 0 ? args[0] : TaggedValue::Undefined();
        if (!v.IsHeapObject() || !v.AsHeapObject()->IsECMAObject()) {
            return TaggedValue::FromBoolean(false);
        }
        return TaggedValue::FromBoolean(ws->Delete(v.AsHeapObject()));
    })), next_sid);

    auto* weak_set_ctor = make_native("WeakSet", [root, weak_set_proto](const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* ws = AllocateRuntime<JSWeakSet>(root);
        ws->SetPrototype(weak_set_proto);

        // Populate from iterable if provided
        if (!args.empty() && args[0].IsHeapObject() && args[0].AsHeapObject()->IsArray()) {
            auto* arr = static_cast<JSArray*>(args[0].AsHeapObject());
            for (size_t i = 0; i < arr->Length(); ++i) {
                TaggedValue elem = arr->GetElement(i);
                if (elem.IsHeapObject() && elem.AsHeapObject()->IsECMAObject()) {
                    ws->Add(elem.AsHeapObject());
                }
            }
        }
        return TaggedValue::FromHeapObject(ws);
    });

    weak_set_ctor->SetIsConstructor(true);
    weak_set_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(weak_set_proto));
    weak_set_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(weak_set_proto), next_sid);
    weak_set_proto->SetNamedProperty("constructor", TaggedValue::FromHeapObject(weak_set_ctor), next_sid);
    global->SetNamedProperty("WeakSet", TaggedValue::FromHeapObject(weak_set_ctor), next_sid);

    // ========================================================================
    // 3. SharedArrayBuffer Intrinsic
    // ========================================================================
    auto* sab_proto = AllocateRuntime<JSObject>(root);
    set_string_tag(sab_proto, "SharedArrayBuffer");

    auto* sab_slice = make_method("slice", [sab_proto](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsArrayBuffer()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Method SharedArrayBuffer.prototype.slice called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        }
        auto* sab = static_cast<JSArrayBuffer*>(this_val.AsHeapObject());
        int64_t begin = 0;
        int64_t end = static_cast<int64_t>(sab->ByteLength());
        if (!args.empty()) begin = SharedBufferSliceIndex(args[0], sab->ByteLength());
        if (args.size() > 1 && !args[1].IsUndefined()) end = SharedBufferSliceIndex(args[1], sab->ByteLength());
        auto* copy = sab->Slice(begin, end, Realm::Current() ? Realm::Current()->GetRootShape() : nullptr);
        copy->SetPrototype(sab_proto);
        return TaggedValue::FromHeapObject(copy);
    });
    sab_slice->AddCapturedRoot(TaggedValue::FromHeapObject(sab_proto));
    sab_proto->SetNamedProperty("slice", TaggedValue::FromHeapObject(sab_slice), next_sid);

    sab_proto->SetNamedProperty("grow", TaggedValue::FromHeapObject(make_method("grow", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsArrayBuffer()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Method SharedArrayBuffer.prototype.grow called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        }
        auto* sab = static_cast<JSArrayBuffer*>(this_val.AsHeapObject());
        if (!sab->IsGrowable()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "SharedArrayBuffer is not growable")));
            }
            return TaggedValue::Undefined();
        }
        double new_len_d = args.empty() ? 0.0 : ValueToNumber(args[0]);
        size_t new_length = SharedBufferLength(new_len_d);
        if (!sab->Grow(new_length)) return RaiseResourceError("Invalid new byte length for SharedArrayBuffer");
        return TaggedValue::Undefined();
    })), next_sid);

    auto* sab_ctor = make_native("SharedArrayBuffer", [root, sab_proto](const std::vector<TaggedValue>& args) -> TaggedValue {
        double byte_length_d = 0.0;
        if (!args.empty()) {
            byte_length_d = ValueToNumber(args[0]);
        }
        size_t byte_length = SharedBufferLength(byte_length_d);
        size_t max_byte_length = byte_length;

        // Check options: { maxByteLength: N }
        if (args.size() > 1 && args[1].IsHeapObject() && args[1].AsHeapObject()->IsJSObject()) {
            auto* opts_obj = static_cast<JSObject*>(args[1].AsHeapObject());
            TaggedValue max_bl_val = opts_obj->GetNamedProperty("maxByteLength");
            if (!max_bl_val.IsUndefined()) {
                max_byte_length = SharedBufferLength(ValueToNumber(max_bl_val));
                if (max_byte_length < byte_length) {
                    return RaiseResourceError("maxByteLength must be greater than or equal to byteLength");
                }
            }
        }

        auto* sab = AllocateRuntime<JSArrayBuffer>(byte_length, max_byte_length, /*is_shared=*/true, root);
        sab->SetPrototype(sab_proto);
        return TaggedValue::FromHeapObject(sab);
    });

    sab_ctor->SetIsConstructor(true);
    sab_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(sab_proto));
    sab_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(sab_proto), next_sid);
    sab_proto->SetNamedProperty("constructor", TaggedValue::FromHeapObject(sab_ctor), next_sid);
    global->SetNamedProperty("SharedArrayBuffer", TaggedValue::FromHeapObject(sab_ctor), next_sid);

    // ========================================================================
    // 4. Atomics Global Namespace & 13 Standard Methods
    // ========================================================================
    auto* atomics_obj = AllocateRuntime<JSObject>(root);
    set_string_tag(atomics_obj, "Atomics");

    // 1. Atomics.isLockFree(size)
    atomics_obj->SetNamedProperty("isLockFree", TaggedValue::FromHeapObject(make_native("isLockFree", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (args.empty()) return TaggedValue::FromBoolean(false);
        int32_t size = 0;
        if (args[0].IsSmi()) size = args[0].AsSmi();
        else if (args[0].IsNumber()) size = static_cast<int32_t>(args[0].AsNumber());
        else return TaggedValue::FromBoolean(false);
        return TaggedValue::FromBoolean(size == 1 || size == 2 || size == 4 || size == 8);
    })), next_sid);

    // 2. Atomics.load(typedArray, index)
    atomics_obj->SetNamedProperty("load", TaggedValue::FromHeapObject(make_native("load", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        return PerformAtomicOp(args, "Atomics.load", [](auto& ref, auto) {
            return ref.load(std::memory_order_seq_cst);
        });
    })), next_sid);

    // 3. Atomics.store(typedArray, index, value)
    atomics_obj->SetNamedProperty("store", TaggedValue::FromHeapObject(make_native("store", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        return PerformAtomicOp(args, "Atomics.store", [](auto& ref, auto val) {
            ref.store(val, std::memory_order_seq_cst);
            return val;
        });
    })), next_sid);

    // 4. Atomics.add(typedArray, index, value)
    atomics_obj->SetNamedProperty("add", TaggedValue::FromHeapObject(make_native("add", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        return PerformAtomicOp(args, "Atomics.add", [](auto& ref, auto val) {
            return ref.fetch_add(val, std::memory_order_seq_cst);
        });
    })), next_sid);

    // 5. Atomics.sub(typedArray, index, value)
    atomics_obj->SetNamedProperty("sub", TaggedValue::FromHeapObject(make_native("sub", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        return PerformAtomicOp(args, "Atomics.sub", [](auto& ref, auto val) {
            return ref.fetch_sub(val, std::memory_order_seq_cst);
        });
    })), next_sid);

    // 6. Atomics.and(typedArray, index, value)
    atomics_obj->SetNamedProperty("and", TaggedValue::FromHeapObject(make_native("and", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        return PerformAtomicOp(args, "Atomics.and", [](auto& ref, auto val) {
            return ref.fetch_and(val, std::memory_order_seq_cst);
        });
    })), next_sid);

    // 7. Atomics.or(typedArray, index, value)
    atomics_obj->SetNamedProperty("or", TaggedValue::FromHeapObject(make_native("or", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        return PerformAtomicOp(args, "Atomics.or", [](auto& ref, auto val) {
            return ref.fetch_or(val, std::memory_order_seq_cst);
        });
    })), next_sid);

    // 8. Atomics.xor(typedArray, index, value)
    atomics_obj->SetNamedProperty("xor", TaggedValue::FromHeapObject(make_native("xor", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        return PerformAtomicOp(args, "Atomics.xor", [](auto& ref, auto val) {
            return ref.fetch_xor(val, std::memory_order_seq_cst);
        });
    })), next_sid);

    // 9. Atomics.exchange(typedArray, index, value)
    atomics_obj->SetNamedProperty("exchange", TaggedValue::FromHeapObject(make_native("exchange", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        return PerformAtomicOp(args, "Atomics.exchange", [](auto& ref, auto val) {
            return ref.exchange(val, std::memory_order_seq_cst);
        });
    })), next_sid);

    // 10. Atomics.compareExchange(typedArray, index, expectedValue, replacementValue)
    atomics_obj->SetNamedProperty("compareExchange", TaggedValue::FromHeapObject(make_native("compareExchange", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (args.size() < 4) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.compareExchange: requires 4 arguments")));
            }
            return TaggedValue::Undefined();
        }
        if (!args[0].IsHeapObject() || !args[0].AsHeapObject()->IsTypedArray()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.compareExchange: argument 0 must be a TypedArray")));
            }
            return TaggedValue::Undefined();
        }
        auto* ta = static_cast<JSTypedArray*>(args[0].AsHeapObject());
        if (!ta->Buffer() || !ta->Buffer()->IsShared()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.compareExchange: typedArray buffer must be a SharedArrayBuffer")));
            }
            return TaggedValue::Undefined();
        }
        if (ta->Kind() == TypedArrayKind::Uint8Clamped ||
            ta->Kind() == TypedArrayKind::Float32 ||
            ta->Kind() == TypedArrayKind::Float64) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.compareExchange: unsupported TypedArray element type")));
            }
            return TaggedValue::Undefined();
        }
        size_t uidx = 0;
        std::string err_type, err_msg;
        if (!ECMAScriptToIndex(args[1], ta->Length(), uidx, &err_type, &err_msg)) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>(err_type, "Atomics.compareExchange: " + err_msg)));
            }
            return TaggedValue::Undefined();
        }
        uint8_t* ptr = ta->Data() + uidx * ta->BytesPerElement();

        if (ta->Kind() == TypedArrayKind::Int32) {
            auto* p = reinterpret_cast<int32_t*>(ptr);
            std::atomic_ref<int32_t> ref(*p);
            int32_t expected = static_cast<int32_t>(ValueToNumber(args[2]));
            int32_t replacement = static_cast<int32_t>(ValueToNumber(args[3]));
            ref.compare_exchange_strong(expected, replacement, std::memory_order_seq_cst);
            return TaggedValue::FromSmi(expected);
        } else if (ta->Kind() == TypedArrayKind::Uint32) {
            auto* p = reinterpret_cast<uint32_t*>(ptr);
            std::atomic_ref<uint32_t> ref(*p);
            uint32_t expected = static_cast<uint32_t>(ValueToNumber(args[2]));
            uint32_t replacement = static_cast<uint32_t>(ValueToNumber(args[3]));
            ref.compare_exchange_strong(expected, replacement, std::memory_order_seq_cst);
            return TaggedValue::FromDouble(static_cast<double>(expected));
        } else if (ta->Kind() == TypedArrayKind::Int8) {
            auto* p = reinterpret_cast<int8_t*>(ptr);
            std::atomic_ref<int8_t> ref(*p);
            int8_t expected = static_cast<int8_t>(ValueToNumber(args[2]));
            int8_t replacement = static_cast<int8_t>(ValueToNumber(args[3]));
            ref.compare_exchange_strong(expected, replacement, std::memory_order_seq_cst);
            return TaggedValue::FromSmi(expected);
        } else if (ta->Kind() == TypedArrayKind::Uint8) {
            auto* p = reinterpret_cast<uint8_t*>(ptr);
            std::atomic_ref<uint8_t> ref(*p);
            uint8_t expected = static_cast<uint8_t>(ValueToNumber(args[2]));
            uint8_t replacement = static_cast<uint8_t>(ValueToNumber(args[3]));
            ref.compare_exchange_strong(expected, replacement, std::memory_order_seq_cst);
            return TaggedValue::FromSmi(expected);
        } else if (ta->Kind() == TypedArrayKind::Int16) {
            auto* p = reinterpret_cast<int16_t*>(ptr);
            std::atomic_ref<int16_t> ref(*p);
            int16_t expected = static_cast<int16_t>(ValueToNumber(args[2]));
            int16_t replacement = static_cast<int16_t>(ValueToNumber(args[3]));
            ref.compare_exchange_strong(expected, replacement, std::memory_order_seq_cst);
            return TaggedValue::FromSmi(expected);
        } else if (ta->Kind() == TypedArrayKind::Uint16) {
            auto* p = reinterpret_cast<uint16_t*>(ptr);
            std::atomic_ref<uint16_t> ref(*p);
            uint16_t expected = static_cast<uint16_t>(ValueToNumber(args[2]));
            uint16_t replacement = static_cast<uint16_t>(ValueToNumber(args[3]));
            ref.compare_exchange_strong(expected, replacement, std::memory_order_seq_cst);
            return TaggedValue::FromSmi(expected);
        } else if (ta->Kind() == TypedArrayKind::BigInt64) {
            auto* p = reinterpret_cast<int64_t*>(ptr);
            std::atomic_ref<int64_t> ref(*p);
            int64_t expected = ECMAScriptToBigInt64(args[2]);
            int64_t replacement = ECMAScriptToBigInt64(args[3]);
            ref.compare_exchange_strong(expected, replacement, std::memory_order_seq_cst);
            return TaggedValue::FromHeapObject(JSBigInt::Create(expected));
        } else if (ta->Kind() == TypedArrayKind::BigUint64) {
            auto* p = reinterpret_cast<uint64_t*>(ptr);
            std::atomic_ref<uint64_t> ref(*p);
            uint64_t expected = ECMAScriptToBigUint64(args[2]);
            uint64_t replacement = ECMAScriptToBigUint64(args[3]);
            ref.compare_exchange_strong(expected, replacement, std::memory_order_seq_cst);
            return TaggedValue::FromHeapObject(JSBigInt::Create(expected));
        }

        if (Interpreter::Current()) {
            Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                AllocateRuntime<JSError>("TypeError", "Atomics.compareExchange: unsupported element type")));
        }
        return TaggedValue::Undefined();
    })), next_sid);

    // 11. Atomics.wait(typedArray, index, value, timeout)
    atomics_obj->SetNamedProperty("wait", TaggedValue::FromHeapObject(make_native("wait", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (args.size() < 3) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.wait: requires at least 3 arguments")));
            }
            return TaggedValue::Undefined();
        }
        if (!args[0].IsHeapObject() || !args[0].AsHeapObject()->IsTypedArray()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.wait: argument 0 must be an Int32Array or BigInt64Array")));
            }
            return TaggedValue::Undefined();
        }
        auto* ta = static_cast<JSTypedArray*>(args[0].AsHeapObject());
        if (ta->Kind() != TypedArrayKind::Int32 && ta->Kind() != TypedArrayKind::BigInt64) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.wait: typedArray must be an Int32Array or BigInt64Array")));
            }
            return TaggedValue::Undefined();
        }
        if (!ta->Buffer() || !ta->Buffer()->IsShared()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.wait: typedArray buffer must be a SharedArrayBuffer")));
            }
            return TaggedValue::Undefined();
        }

        size_t uidx = 0;
        std::string err_type, err_msg;
        if (!ECMAScriptToIndex(args[1], ta->Length(), uidx, &err_type, &err_msg)) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>(err_type, "Atomics.wait: " + err_msg)));
            }
            return TaggedValue::Undefined();
        }

        double timeout = std::numeric_limits<double>::infinity();
        if (args.size() > 3 && !args[3].IsUndefined()) {
            timeout = args[3].AsNumber();
            if (std::isnan(timeout)) timeout = std::numeric_limits<double>::infinity();
            if (timeout < 0.0) timeout = 0.0;
        }

        if (ta->Kind() == TypedArrayKind::BigInt64) {
            int64_t expected = ECMAScriptToBigInt64(args[2]);
            int64_t* ptr = reinterpret_cast<int64_t*>(ta->Data() + uidx * sizeof(int64_t));
            std::string res = FutexManager::Instance().Wait64(ptr, expected, timeout);
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(res));
        }

        int32_t expected = static_cast<int32_t>(ValueToNumber(args[2]));
        int32_t* ptr = reinterpret_cast<int32_t*>(ta->Data() + uidx * sizeof(int32_t));
        std::string res = FutexManager::Instance().Wait32(ptr, expected, timeout);
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(res));
    })), next_sid);

    // 12. Atomics.notify(typedArray, index, count)
    atomics_obj->SetNamedProperty("notify", TaggedValue::FromHeapObject(make_native("notify", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (args.size() < 2) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.notify: requires at least 2 arguments")));
            }
            return TaggedValue::Undefined();
        }
        if (!args[0].IsHeapObject() || !args[0].AsHeapObject()->IsTypedArray()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.notify: argument 0 must be an Int32Array or BigInt64Array")));
            }
            return TaggedValue::Undefined();
        }
        auto* ta = static_cast<JSTypedArray*>(args[0].AsHeapObject());
        if (ta->Kind() != TypedArrayKind::Int32 && ta->Kind() != TypedArrayKind::BigInt64) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.notify: typedArray must be an Int32Array or BigInt64Array")));
            }
            return TaggedValue::Undefined();
        }
        if (!ta->Buffer() || !ta->Buffer()->IsShared()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.notify: typedArray buffer must be a SharedArrayBuffer")));
            }
            return TaggedValue::Undefined();
        }

        size_t uidx = 0;
        std::string err_type, err_msg;
        if (!ECMAScriptToIndex(args[1], ta->Length(), uidx, &err_type, &err_msg)) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>(err_type, "Atomics.notify: " + err_msg)));
            }
            return TaggedValue::Undefined();
        }

        uint32_t count = UINT32_MAX;
        if (args.size() > 2 && !args[2].IsUndefined()) {
            double d = args[2].AsNumber();
            if (d >= 0.0) count = static_cast<uint32_t>(d);
            else count = 0;
        }

        void* ptr = static_cast<void*>(ta->Data() + uidx * ta->BytesPerElement());
        uint32_t awakened = FutexManager::Instance().Notify(ptr, count);
        return TaggedValue::FromSmi(static_cast<int32_t>(awakened));
    })), next_sid);

    // 13. Atomics.waitAsync(typedArray, index, value, timeout)
    atomics_obj->SetNamedProperty("waitAsync", TaggedValue::FromHeapObject(make_native("waitAsync", [root](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (args.size() < 3) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.waitAsync: requires at least 3 arguments")));
            }
            return TaggedValue::Undefined();
        }
        if (!args[0].IsHeapObject() || !args[0].AsHeapObject()->IsTypedArray()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.waitAsync: argument 0 must be an Int32Array or BigInt64Array")));
            }
            return TaggedValue::Undefined();
        }
        auto* ta = static_cast<JSTypedArray*>(args[0].AsHeapObject());
        if (ta->Kind() != TypedArrayKind::Int32 && ta->Kind() != TypedArrayKind::BigInt64) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.waitAsync: typedArray must be an Int32Array or BigInt64Array")));
            }
            return TaggedValue::Undefined();
        }
        if (!ta->Buffer() || !ta->Buffer()->IsShared()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Atomics.waitAsync: typedArray buffer must be a SharedArrayBuffer")));
            }
            return TaggedValue::Undefined();
        }

        size_t uidx = 0;
        std::string err_type, err_msg;
        if (!ECMAScriptToIndex(args[1], ta->Length(), uidx, &err_type, &err_msg)) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>(err_type, "Atomics.waitAsync: " + err_msg)));
            }
            return TaggedValue::Undefined();
        }

        double timeout = std::numeric_limits<double>::infinity();
        if (args.size() > 3 && !args[3].IsUndefined()) {
            timeout = args[3].AsNumber();
            if (std::isnan(timeout)) timeout = std::numeric_limits<double>::infinity();
            if (timeout < 0.0) timeout = 0.0;
        }

        auto* res_obj = AllocateRuntime<JSObject>(root);
        uint32_t sid = 9100;

        if (ta->Kind() == TypedArrayKind::BigInt64) {
            int64_t expected = ECMAScriptToBigInt64(args[2]);
            int64_t* ptr = reinterpret_cast<int64_t*>(ta->Data() + uidx * sizeof(int64_t));
            std::atomic_ref<int64_t> ref(*ptr);

            if (ref.load(std::memory_order_seq_cst) != expected) {
                res_obj->SetNamedProperty("async", TaggedValue::FromBoolean(false), sid);
                res_obj->SetNamedProperty("value", TaggedValue::FromHeapObject(AllocateRuntime<JSString>("not-equal")), sid);
                return TaggedValue::FromHeapObject(res_obj);
            }

            if (timeout == 0.0) {
                res_obj->SetNamedProperty("async", TaggedValue::FromBoolean(false), sid);
                res_obj->SetNamedProperty("value", TaggedValue::FromHeapObject(AllocateRuntime<JSString>("timed-out")), sid);
                return TaggedValue::FromHeapObject(res_obj);
            }

            auto* promise = AllocateRuntime<AsyncWaitPromise>(TaggedValue::FromHeapObject(ta->Buffer()), root);
            if (Realm::Current() && Realm::Current()->GetPromisePrototype()) {
                promise->SetPrototype(Realm::Current()->GetPromisePrototype());
            }

            AsyncWaitManager::Instance().SpawnWait64(ptr, expected, timeout, promise, Agent::Current(), Realm::Current());

            res_obj->SetNamedProperty("async", TaggedValue::FromBoolean(true), sid);
            res_obj->SetNamedProperty("value", TaggedValue::FromHeapObject(promise), sid);
            return TaggedValue::FromHeapObject(res_obj);
        }

        int32_t expected = static_cast<int32_t>(ValueToNumber(args[2]));
        int32_t* ptr = reinterpret_cast<int32_t*>(ta->Data() + uidx * sizeof(int32_t));
        std::atomic_ref<int32_t> ref(*ptr);

        if (ref.load(std::memory_order_seq_cst) != expected) {
            res_obj->SetNamedProperty("async", TaggedValue::FromBoolean(false), sid);
            res_obj->SetNamedProperty("value", TaggedValue::FromHeapObject(AllocateRuntime<JSString>("not-equal")), sid);
            return TaggedValue::FromHeapObject(res_obj);
        }

        if (timeout == 0.0) {
            res_obj->SetNamedProperty("async", TaggedValue::FromBoolean(false), sid);
            res_obj->SetNamedProperty("value", TaggedValue::FromHeapObject(AllocateRuntime<JSString>("timed-out")), sid);
            return TaggedValue::FromHeapObject(res_obj);
        }

        auto* promise = AllocateRuntime<AsyncWaitPromise>(TaggedValue::FromHeapObject(ta->Buffer()), root);
        if (Realm::Current() && Realm::Current()->GetPromisePrototype()) {
            promise->SetPrototype(Realm::Current()->GetPromisePrototype());
        }

        AsyncWaitManager::Instance().SpawnWait(ptr, expected, timeout, promise, Agent::Current(), Realm::Current());

        res_obj->SetNamedProperty("async", TaggedValue::FromBoolean(true), sid);
        res_obj->SetNamedProperty("value", TaggedValue::FromHeapObject(promise), sid);
        return TaggedValue::FromHeapObject(res_obj);
    })), next_sid);

    global->SetNamedProperty("Atomics", TaggedValue::FromHeapObject(atomics_obj), next_sid);

    // ========================================================================
    // 5. WeakRef Intrinsic
    // ========================================================================
    auto* weak_ref_proto = AllocateRuntime<JSObject>(root);
    set_string_tag(weak_ref_proto, "WeakRef");

    weak_ref_proto->SetNamedProperty("deref", TaggedValue::FromHeapObject(make_method("deref", [](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsWeakRef()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Method WeakRef.prototype.deref called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        }
        auto* wr = static_cast<JSWeakRef*>(this_val.AsHeapObject());
        return wr->Deref();
    })), next_sid);

    auto* weak_ref_ctor = make_native("WeakRef", [root, weak_ref_proto](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsECMAObject()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "WeakRef: target must be an object")));
            }
            return TaggedValue::Undefined();
        }
        auto* wr = AllocateRuntime<JSWeakRef>(args[0].AsHeapObject(), root);
        wr->SetPrototype(weak_ref_proto);
        return TaggedValue::FromHeapObject(wr);
    });

    weak_ref_ctor->SetIsConstructor(true);
    weak_ref_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(weak_ref_proto));
    weak_ref_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(weak_ref_proto), next_sid);
    weak_ref_proto->SetNamedProperty("constructor", TaggedValue::FromHeapObject(weak_ref_ctor), next_sid);
    global->SetNamedProperty("WeakRef", TaggedValue::FromHeapObject(weak_ref_ctor), next_sid);

    // ========================================================================
    // 6. FinalizationRegistry Intrinsic
    // ========================================================================
    auto* fr_proto = AllocateRuntime<JSObject>(root);
    set_string_tag(fr_proto, "FinalizationRegistry");

    fr_proto->SetNamedProperty("register", TaggedValue::FromHeapObject(make_method("register", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsFinalizationRegistry()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Method FinalizationRegistry.prototype.register called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        }
        auto* fr = static_cast<JSFinalizationRegistry*>(this_val.AsHeapObject());
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsECMAObject()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "FinalizationRegistry.prototype.register: target must be an object")));
            }
            return TaggedValue::Undefined();
        }
        TaggedValue target = args[0];
        TaggedValue held = args.size() > 1 ? args[1] : TaggedValue::Undefined();
        HeapObject* token = nullptr;
        if (args.size() > 2 && !args[2].IsUndefined()) {
            if (!args[2].IsHeapObject() || !args[2].AsHeapObject()->IsECMAObject()) {
                if (Interpreter::Current()) {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("TypeError", "FinalizationRegistry.prototype.register: unregisterToken must be an object")));
                }
                return TaggedValue::Undefined();
            }
            token = args[2].AsHeapObject();
        }

        fr->Register(target.AsHeapObject(), held, token);
        return TaggedValue::Undefined();
    })), next_sid);

    fr_proto->SetNamedProperty("unregister", TaggedValue::FromHeapObject(make_method("unregister", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsFinalizationRegistry()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Method FinalizationRegistry.prototype.unregister called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        }
        auto* fr = static_cast<JSFinalizationRegistry*>(this_val.AsHeapObject());
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsECMAObject()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "FinalizationRegistry.prototype.unregister: unregisterToken must be an object")));
            }
            return TaggedValue::Undefined();
        }

        bool removed = fr->Unregister(args[0].AsHeapObject());
        return TaggedValue::FromBoolean(removed);
    })), next_sid);

    // cleanupSome / triggerCleanup helper for testability & microtask pump
    fr_proto->SetNamedProperty("cleanupSome", TaggedValue::FromHeapObject(make_method("cleanupSome", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsFinalizationRegistry()) {
            return TaggedValue::Undefined();
        }
        auto* fr = static_cast<JSFinalizationRegistry*>(this_val.AsHeapObject());
        HeapObject* target = args.empty() ? nullptr : (args[0].IsHeapObject() ? args[0].AsHeapObject() : nullptr);
        size_t count = fr->CleanupForTarget(target, [](TaggedValue cb, TaggedValue held) {
            CallFunction(cb, TaggedValue::Undefined(), {held});
        });
        return TaggedValue::FromSmi(static_cast<int32_t>(count));
    })), next_sid);

    auto* fr_ctor = make_native("FinalizationRegistry", [root, fr_proto](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsFunction()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "FinalizationRegistry: cleanupCallback must be a function")));
            }
            return TaggedValue::Undefined();
        }
        auto* fr = AllocateRuntime<JSFinalizationRegistry>(args[0], root);
        fr->SetPrototype(fr_proto);
        return TaggedValue::FromHeapObject(fr);
    });

    fr_ctor->SetIsConstructor(true);
    fr_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(fr_proto));
    fr_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(fr_proto), next_sid);
    fr_proto->SetNamedProperty("constructor", TaggedValue::FromHeapObject(fr_ctor), next_sid);
    global->SetNamedProperty("FinalizationRegistry", TaggedValue::FromHeapObject(fr_ctor), next_sid);

    extern void InitializeIteratorHelpersImpl(Realm&, JSObject*, Shape*, uint32_t&);
    InitializeIteratorHelpersImpl(realm, global, root, next_sid);
}

namespace {

void IterThrowType(const char* msg) {
    if (Interpreter::Current()) {
        Interpreter::Current()->SetPendingException(
            TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", msg)));
    }
}

void IterThrowRange(const char* msg) {
    if (Interpreter::Current()) {
        Interpreter::Current()->SetPendingException(
            TaggedValue::FromHeapObject(AllocateRuntime<JSError>("RangeError", msg)));
    }
}

bool IterHasExc() {
    return Interpreter::Current() && Interpreter::Current()->HasPendingException();
}

TaggedValue MakeIterResObj(TaggedValue value, bool done) {
    Shape* root = Realm::Current() ? Realm::Current()->GetRootShape() : nullptr;
    auto* r = AllocateRuntime<JSObject>(root);
    if (Realm::Current() && Realm::Current()->GetObjectPrototype()) {
        r->SetPrototype(Realm::Current()->GetObjectPrototype());
    }
    uint32_t sid = 9600;
    r->SetNamedProperty("value", value, sid);
    r->SetNamedProperty("done", TaggedValue::FromBoolean(done), sid);
    return TaggedValue::FromHeapObject(r);
}

void IterClose(TaggedValue iter_val) {
    if (!iter_val.IsHeapObject() || !iter_val.AsHeapObject()->IsJSObject()) return;
    TaggedValue saved_exc = TaggedValue::Undefined();
    bool had_exc = IterHasExc();
    if (had_exc) {
        saved_exc = Interpreter::Current()->PendingException();
        Interpreter::Current()->ClearPendingException();
    }
    TaggedValue ret_fn = GetProperty(iter_val, "return");
    if (!IterHasExc() && ret_fn.IsHeapObject() && ret_fn.AsHeapObject()->IsFunction()) {
        CallFunction(ret_fn, iter_val, {});
    }
    if (had_exc && Interpreter::Current()) {
        Interpreter::Current()->SetPendingException(saved_exc);
    }
}

bool GetIterRecord(TaggedValue iter_val, TaggedValue& out_next) {
    if (!iter_val.IsHeapObject() || !iter_val.AsHeapObject()->IsECMAObject()) {
        IterThrowType("Iterator method called on non-object");
        return false;
    }
    out_next = GetProperty(iter_val, "next");
    if (IterHasExc()) return false;
    if (!out_next.IsHeapObject() || !out_next.AsHeapObject()->IsFunction()) {
        IterThrowType("Iterator next is not a function");
        return false;
    }
    return true;
}

bool IterStep(TaggedValue iter_val, TaggedValue next_fn, TaggedValue& out_value, bool& out_done) {
    TaggedValue res = CallFunction(next_fn, iter_val, {});
    if (IterHasExc()) return false;
    if (!res.IsHeapObject() || !res.AsHeapObject()->IsECMAObject()) {
        IterThrowType("Iterator result is not an object");
        return false;
    }
    TaggedValue done = GetProperty(res, "done");
    if (IterHasExc()) return false;
    out_done = done.ToBoolean();
    if (out_done) {
        out_value = TaggedValue::Undefined();
        return true;
    }
    out_value = GetProperty(res, "value");
    return !IterHasExc();
}

bool ToNonNegIterLimit(TaggedValue v, double& out) {
    if (v.IsSymbol() || v.IsBigInt()) {
        IterThrowType("Cannot convert a Symbol or BigInt value to a number");
        return false;
    }
    double d = v.ToDouble();
    if (std::isnan(d)) {
        IterThrowRange("Iterator limit cannot be NaN");
        return false;
    }
    if (d < 0.0) {
        IterThrowRange("Iterator limit must be non-negative");
        return false;
    }
    out = std::isinf(d) ? d : std::trunc(d);
    return true;
}

TaggedValue MakeIterHelperObj(TaggedValue src, TaggedValue next_fn, TaggedValue helper_fn,
                              JSNativeFunction::MethodCallbackType step_cb) {
    Shape* root = Realm::Current() ? Realm::Current()->GetRootShape() : nullptr;
    auto* helper = AllocateRuntime<JSObject>(root);
    if (Realm::Current() && Realm::Current()->GetIteratorPrototype()) {
        helper->SetPrototype(Realm::Current()->GetIteratorPrototype());
    }
    uint32_t sid = 9610;
    helper->SetNamedProperty("__private__iter_src", src, sid);
    helper->SetNamedProperty("__private__iter_next", next_fn, sid);
    if (!helper_fn.IsUndefined()) {
        helper->SetNamedProperty("__private__iter_fn", helper_fn, sid);
    }
    helper->SetNamedProperty("__private__iter_idx", TaggedValue::FromDouble(0.0), sid);
    helper->SetNamedProperty("__private__iter_done", TaggedValue::FromBoolean(false), sid);
    auto* nf_obj = AllocateRuntime<JSNativeFunction>("next", std::move(step_cb), root, 0);
    if (Realm::Current() && Realm::Current()->GetFunctionPrototype()) nf_obj->SetPrototype(Realm::Current()->GetFunctionPrototype());
    helper->SetNamedProperty("next", TaggedValue::FromHeapObject(nf_obj), sid);
    auto* rf_obj = AllocateRuntime<JSNativeFunction>("return", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        if (self.IsHeapObject() && self.AsHeapObject()->IsJSObject()) {
            auto* s = static_cast<JSObject*>(self.AsHeapObject());
            bool already_done = s->GetNamedProperty("__private__iter_done").ToBoolean();
            uint32_t rsid = 9610;
            s->SetNamedProperty("__private__iter_done", TaggedValue::FromBoolean(true), rsid);
            if (!already_done) {
                IterClose(s->GetNamedProperty("__private__iter_src"));
            }
        }
        return MakeIterResObj(TaggedValue::Undefined(), true);
    }, root, 0);
    if (Realm::Current() && Realm::Current()->GetFunctionPrototype()) rf_obj->SetPrototype(Realm::Current()->GetFunctionPrototype());
    helper->SetNamedProperty("return", TaggedValue::FromHeapObject(rf_obj), sid);
    return TaggedValue::FromHeapObject(helper);
}

} // namespace

void InitializeIteratorHelpersImpl(Realm& realm, JSObject* global, Shape* root, uint32_t& next_sid) {
    auto make_iter_method = [root](std::string_view name, JSNativeFunction::MethodCallbackType cb, uint32_t len = 1) -> JSNativeFunction* {
        auto* fn = AllocateRuntime<JSNativeFunction>(name, std::move(cb), root, len);
        if (Realm::Current() && Realm::Current()->GetFunctionPrototype()) fn->SetPrototype(Realm::Current()->GetFunctionPrototype());
        return fn;
    };
    auto* iter_proto = AllocateRuntime<JSObject>(root);
    if (realm.GetObjectPrototype()) {
        iter_proto->SetPrototype(realm.GetObjectPrototype());
    }
    realm.SetIteratorPrototype(iter_proto);
    if (realm.GetGeneratorPrototype()) {
        realm.GetGeneratorPrototype()->SetPrototype(iter_proto);
    }

    auto* iter_ctor = AllocateRuntime<JSNativeFunction>("Iterator", [](const std::vector<TaggedValue>&) -> TaggedValue {
        IterThrowType("Abstract class Iterator not directly constructable");
        return TaggedValue::Undefined();
    }, root, 0);
    if (realm.GetFunctionPrototype()) iter_ctor->SetPrototype(realm.GetFunctionPrototype());
    iter_ctor->SetIsConstructor(true);
    iter_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(iter_proto));
    iter_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(iter_proto), next_sid);
    auto* from_fn = AllocateRuntime<JSNativeFunction>("from", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (args.empty() || args[0].IsNull() || args[0].IsUndefined()) {
            IterThrowType("Iterator.from called on null or undefined");
            return TaggedValue::Undefined();
        }
        Shape* rshape = Realm::Current() ? Realm::Current()->GetRootShape() : nullptr;
        JSObject* iproto = Realm::Current() ? Realm::Current()->GetIteratorPrototype() : nullptr;
        JSObject* fproto = Realm::Current() ? Realm::Current()->GetFunctionPrototype() : nullptr;
        TaggedValue val = args[0];
        if (val.IsHeapObject() && val.AsHeapObject()->IsString()) {
            auto* w = AllocateRuntime<JSObject>(rshape);
            if (iproto) w->SetPrototype(iproto);
            uint32_t sid = 9620;
            w->SetNamedProperty("__private__str", val, sid);
            w->SetNamedProperty("__private__idx", TaggedValue::FromSmi(0), sid);
            auto* wn = AllocateRuntime<JSNativeFunction>("next", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
                auto* s = static_cast<JSObject*>(self.AsHeapObject());
                TaggedValue sv = s->GetNamedProperty("__private__str");
                int32_t idx = s->GetNamedProperty("__private__idx").IsSmi() ? s->GetNamedProperty("__private__idx").AsSmi() : 0;
                std::string str(static_cast<JSString*>(sv.AsHeapObject())->View());
                if (static_cast<size_t>(idx) < str.size()) {
                    uint32_t sid2 = 9620;
                    s->SetNamedProperty("__private__idx", TaggedValue::FromSmi(idx + 1), sid2);
                    return MakeIterResObj(TaggedValue::FromHeapObject(AllocateRuntime<JSString>(str.substr(static_cast<size_t>(idx), 1))), false);
                }
                return MakeIterResObj(TaggedValue::Undefined(), true);
            }, rshape, 0);
            if (fproto) wn->SetPrototype(fproto);
            w->SetNamedProperty("next", TaggedValue::FromHeapObject(wn), sid);
            return TaggedValue::FromHeapObject(w);
        }
        if (!val.IsHeapObject() || !val.AsHeapObject()->IsECMAObject()) {
            IterThrowType("Iterator.from called on non-object");
            return TaggedValue::Undefined();
        }
        TaggedValue iter_fn = GetProperty(val, "@@iterator");
        if (IterHasExc()) return TaggedValue::Undefined();
        TaggedValue iterator = val;
        if (!iter_fn.IsUndefined() && !iter_fn.IsNull()) {
            if (!iter_fn.IsHeapObject() || !iter_fn.AsHeapObject()->IsFunction()) {
                IterThrowType("Symbol.iterator is not a function");
                return TaggedValue::Undefined();
            }
            iterator = CallFunction(iter_fn, val, {});
            if (IterHasExc()) return TaggedValue::Undefined();
            if (!iterator.IsHeapObject() || !iterator.AsHeapObject()->IsECMAObject()) {
                IterThrowType("Symbol.iterator did not return an object");
                return TaggedValue::Undefined();
            }
        }
        JSObject* p = static_cast<JSObject*>(iterator.AsHeapObject())->GetPrototype();
        while (p) {
            if (p == iproto) return iterator;
            p = p->GetPrototype();
        }
        TaggedValue next_fn = GetProperty(iterator, "next");
        if (IterHasExc()) return TaggedValue::Undefined();
        auto* wrap = AllocateRuntime<JSObject>(rshape);
        if (iproto) wrap->SetPrototype(iproto);
        uint32_t sid = 9625;
        wrap->SetNamedProperty("__private__wrap_iter", iterator, sid);
        wrap->SetNamedProperty("__private__wrap_next", next_fn, sid);
        auto* wn = AllocateRuntime<JSNativeFunction>("next", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
            auto* s = static_cast<JSObject*>(self.AsHeapObject());
            return CallFunction(s->GetNamedProperty("__private__wrap_next"), s->GetNamedProperty("__private__wrap_iter"), {});
        }, rshape, 0);
        if (fproto) wn->SetPrototype(fproto);
        wrap->SetNamedProperty("next", TaggedValue::FromHeapObject(wn), sid);
        auto* wr = AllocateRuntime<JSNativeFunction>("return", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
            auto* s = static_cast<JSObject*>(self.AsHeapObject());
            TaggedValue it = s->GetNamedProperty("__private__wrap_iter");
            TaggedValue rf = GetProperty(it, "return");
            if (IterHasExc()) return TaggedValue::Undefined();
            if (rf.IsUndefined() || rf.IsNull()) return MakeIterResObj(TaggedValue::Undefined(), true);
            return CallFunction(rf, it, {});
        }, rshape, 0);
        if (fproto) wr->SetPrototype(fproto);
        wrap->SetNamedProperty("return", TaggedValue::FromHeapObject(wr), sid);
        return TaggedValue::FromHeapObject(wrap);
    }, root, 1);
    if (realm.GetFunctionPrototype()) from_fn->SetPrototype(realm.GetFunctionPrototype());
    iter_ctor->SetNamedProperty("from", TaggedValue::FromHeapObject(from_fn), next_sid);

    iter_proto->SetNamedProperty("constructor", TaggedValue::FromHeapObject(iter_ctor), next_sid);
    iter_proto->SetNamedProperty("@@toStringTag", TaggedValue::FromHeapObject(AllocateRuntime<JSString>("Iterator")), next_sid);
    iter_proto->SetOwnPropertyAttributes("@@toStringTag", PropertyAttributes::Configurable);
    iter_proto->SetNamedProperty("@@iterator", TaggedValue::FromHeapObject(make_iter_method("[Symbol.iterator]", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        return self;
    }, 0)), next_sid);

    iter_proto->SetNamedProperty("map", TaggedValue::FromHeapObject(make_iter_method("map", [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        TaggedValue next_fn;
        if (!GetIterRecord(self, next_fn)) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsFunction()) {
            IterClose(self);
            IterThrowType("Iterator.prototype.map: mapper must be a function");
            return TaggedValue::Undefined();
        }
        return MakeIterHelperObj(self, next_fn, args[0], [](TaggedValue helper, const std::vector<TaggedValue>&) -> TaggedValue {
            auto* h = static_cast<JSObject*>(helper.AsHeapObject());
            if (h->GetNamedProperty("__private__iter_done").ToBoolean()) return MakeIterResObj(TaggedValue::Undefined(), true);
            TaggedValue src = h->GetNamedProperty("__private__iter_src");
            TaggedValue nf = h->GetNamedProperty("__private__iter_next");
            TaggedValue fn = h->GetNamedProperty("__private__iter_fn");
            double idx = h->GetNamedProperty("__private__iter_idx").ToDouble();
            TaggedValue val; bool done = false;
            if (!IterStep(src, nf, val, done)) return TaggedValue::Undefined();
            uint32_t sid = 9610;
            if (done) {
                h->SetNamedProperty("__private__iter_done", TaggedValue::FromBoolean(true), sid);
                return MakeIterResObj(TaggedValue::Undefined(), true);
            }
            h->SetNamedProperty("__private__iter_idx", TaggedValue::FromDouble(idx + 1.0), sid);
            TaggedValue mapped = CallFunction(fn, TaggedValue::Undefined(), {val, TaggedValue::FromDouble(idx)});
            if (IterHasExc()) { IterClose(src); return TaggedValue::Undefined(); }
            return MakeIterResObj(mapped, false);
        });
    })), next_sid);

    iter_proto->SetNamedProperty("filter", TaggedValue::FromHeapObject(make_iter_method("filter", [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        TaggedValue next_fn;
        if (!GetIterRecord(self, next_fn)) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsFunction()) {
            IterClose(self);
            IterThrowType("Iterator.prototype.filter: predicate must be a function");
            return TaggedValue::Undefined();
        }
        return MakeIterHelperObj(self, next_fn, args[0], [](TaggedValue helper, const std::vector<TaggedValue>&) -> TaggedValue {
            auto* h = static_cast<JSObject*>(helper.AsHeapObject());
            if (h->GetNamedProperty("__private__iter_done").ToBoolean()) return MakeIterResObj(TaggedValue::Undefined(), true);
            TaggedValue src = h->GetNamedProperty("__private__iter_src");
            TaggedValue nf = h->GetNamedProperty("__private__iter_next");
            TaggedValue fn = h->GetNamedProperty("__private__iter_fn");
            uint32_t sid = 9610;
            while (true) {
                double idx = h->GetNamedProperty("__private__iter_idx").ToDouble();
                TaggedValue val; bool done = false;
                if (!IterStep(src, nf, val, done)) return TaggedValue::Undefined();
                if (done) {
                    h->SetNamedProperty("__private__iter_done", TaggedValue::FromBoolean(true), sid);
                    return MakeIterResObj(TaggedValue::Undefined(), true);
                }
                h->SetNamedProperty("__private__iter_idx", TaggedValue::FromDouble(idx + 1.0), sid);
                TaggedValue ok = CallFunction(fn, TaggedValue::Undefined(), {val, TaggedValue::FromDouble(idx)});
                if (IterHasExc()) { IterClose(src); return TaggedValue::Undefined(); }
                if (ok.ToBoolean()) return MakeIterResObj(val, false);
            }
        });
    })), next_sid);

    iter_proto->SetNamedProperty("take", TaggedValue::FromHeapObject(make_iter_method("take", [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        TaggedValue next_fn;
        if (!GetIterRecord(self, next_fn)) return TaggedValue::Undefined();
        double limit = 0.0;
        if (!ToNonNegIterLimit(args.empty() ? TaggedValue::Undefined() : args[0], limit)) {
            IterClose(self);
            return TaggedValue::Undefined();
        }
        TaggedValue h = MakeIterHelperObj(self, next_fn, TaggedValue::Undefined(), [](TaggedValue helper, const std::vector<TaggedValue>&) -> TaggedValue {
            auto* ho = static_cast<JSObject*>(helper.AsHeapObject());
            if (ho->GetNamedProperty("__private__iter_done").ToBoolean()) return MakeIterResObj(TaggedValue::Undefined(), true);
            double rem = ho->GetNamedProperty("__private__iter_rem").ToDouble();
            TaggedValue src = ho->GetNamedProperty("__private__iter_src");
            uint32_t sid = 9610;
            if (rem <= 0.0) {
                ho->SetNamedProperty("__private__iter_done", TaggedValue::FromBoolean(true), sid);
                IterClose(src);
                return MakeIterResObj(TaggedValue::Undefined(), true);
            }
            if (!std::isinf(rem)) ho->SetNamedProperty("__private__iter_rem", TaggedValue::FromDouble(rem - 1.0), sid);
            TaggedValue val; bool done = false;
            if (!IterStep(src, ho->GetNamedProperty("__private__iter_next"), val, done)) return TaggedValue::Undefined();
            if (done) {
                ho->SetNamedProperty("__private__iter_done", TaggedValue::FromBoolean(true), sid);
                return MakeIterResObj(TaggedValue::Undefined(), true);
            }
            return MakeIterResObj(val, false);
        });
        uint32_t sid = 9610;
        static_cast<JSObject*>(h.AsHeapObject())->SetNamedProperty("__private__iter_rem", TaggedValue::FromDouble(limit), sid);
        return h;
    })), next_sid);

    iter_proto->SetNamedProperty("drop", TaggedValue::FromHeapObject(make_iter_method("drop", [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        TaggedValue next_fn;
        if (!GetIterRecord(self, next_fn)) return TaggedValue::Undefined();
        double limit = 0.0;
        if (!ToNonNegIterLimit(args.empty() ? TaggedValue::Undefined() : args[0], limit)) {
            IterClose(self);
            return TaggedValue::Undefined();
        }
        TaggedValue h = MakeIterHelperObj(self, next_fn, TaggedValue::Undefined(), [](TaggedValue helper, const std::vector<TaggedValue>&) -> TaggedValue {
            auto* ho = static_cast<JSObject*>(helper.AsHeapObject());
            if (ho->GetNamedProperty("__private__iter_done").ToBoolean()) return MakeIterResObj(TaggedValue::Undefined(), true);
            TaggedValue src = ho->GetNamedProperty("__private__iter_src");
            TaggedValue nf = ho->GetNamedProperty("__private__iter_next");
            double rem = ho->GetNamedProperty("__private__iter_rem").ToDouble();
            uint32_t sid = 9610;
            while (rem > 0.0) {
                TaggedValue tmp; bool done = false;
                if (!IterStep(src, nf, tmp, done)) return TaggedValue::Undefined();
                if (done) {
                    ho->SetNamedProperty("__private__iter_done", TaggedValue::FromBoolean(true), sid);
                    return MakeIterResObj(TaggedValue::Undefined(), true);
                }
                if (!std::isinf(rem)) { rem -= 1.0; ho->SetNamedProperty("__private__iter_rem", TaggedValue::FromDouble(rem), sid); }
            }
            TaggedValue val; bool done = false;
            if (!IterStep(src, nf, val, done)) return TaggedValue::Undefined();
            if (done) {
                ho->SetNamedProperty("__private__iter_done", TaggedValue::FromBoolean(true), sid);
                return MakeIterResObj(TaggedValue::Undefined(), true);
            }
            return MakeIterResObj(val, false);
        });
        uint32_t sid = 9610;
        static_cast<JSObject*>(h.AsHeapObject())->SetNamedProperty("__private__iter_rem", TaggedValue::FromDouble(limit), sid);
        return h;
    })), next_sid);

    iter_proto->SetNamedProperty("flatMap", TaggedValue::FromHeapObject(make_iter_method("flatMap", [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        TaggedValue next_fn;
        if (!GetIterRecord(self, next_fn)) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsFunction()) {
            IterClose(self);
            IterThrowType("Iterator.prototype.flatMap: mapper must be a function");
            return TaggedValue::Undefined();
        }
        return MakeIterHelperObj(self, next_fn, args[0], [](TaggedValue helper, const std::vector<TaggedValue>&) -> TaggedValue {
            auto* h = static_cast<JSObject*>(helper.AsHeapObject());
            if (h->GetNamedProperty("__private__iter_done").ToBoolean()) return MakeIterResObj(TaggedValue::Undefined(), true);
            TaggedValue src = h->GetNamedProperty("__private__iter_src");
            TaggedValue nf = h->GetNamedProperty("__private__iter_next");
            TaggedValue fn = h->GetNamedProperty("__private__iter_fn");
            uint32_t sid = 9610;
            while (true) {
                TaggedValue inner = h->GetNamedProperty("__private__iter_inner");
                if (!inner.IsUndefined() && !inner.IsEmpty()) {
                    TaggedValue inner_next = h->GetNamedProperty("__private__iter_inner_next");
                    TaggedValue iv; bool idone = false;
                    if (!IterStep(inner, inner_next, iv, idone)) {
                        IterClose(src);
                        return TaggedValue::Undefined();
                    }
                    if (!idone) return MakeIterResObj(iv, false);
                    h->SetNamedProperty("__private__iter_inner", TaggedValue::Undefined(), sid);
                }
                double idx = h->GetNamedProperty("__private__iter_idx").ToDouble();
                TaggedValue val; bool done = false;
                if (!IterStep(src, nf, val, done)) return TaggedValue::Undefined();
                if (done) {
                    h->SetNamedProperty("__private__iter_done", TaggedValue::FromBoolean(true), sid);
                    return MakeIterResObj(TaggedValue::Undefined(), true);
                }
                h->SetNamedProperty("__private__iter_idx", TaggedValue::FromDouble(idx + 1.0), sid);
                TaggedValue mapped = CallFunction(fn, TaggedValue::Undefined(), {val, TaggedValue::FromDouble(idx)});
                if (IterHasExc()) { IterClose(src); return TaggedValue::Undefined(); }
                if (!mapped.IsHeapObject() || !mapped.AsHeapObject()->IsECMAObject()) {
                    IterClose(src);
                    IterThrowType("Iterator.prototype.flatMap: mapper did not return an iterable");
                    return TaggedValue::Undefined();
                }
                TaggedValue it_fn = GetProperty(mapped, "@@iterator");
                if (IterHasExc()) { IterClose(src); return TaggedValue::Undefined(); }
                TaggedValue new_inner = mapped;
                if (!it_fn.IsUndefined() && !it_fn.IsNull()) {
                    if (!it_fn.IsHeapObject() || !it_fn.AsHeapObject()->IsFunction()) {
                        IterClose(src);
                        IterThrowType("Symbol.iterator is not a function");
                        return TaggedValue::Undefined();
                    }
                    new_inner = CallFunction(it_fn, mapped, {});
                    if (IterHasExc()) { IterClose(src); return TaggedValue::Undefined(); }
                }
                TaggedValue new_inner_next = GetProperty(new_inner, "next");
                if (IterHasExc() || !new_inner_next.IsHeapObject() || !new_inner_next.AsHeapObject()->IsFunction()) {
                    IterClose(src);
                    if (!IterHasExc()) IterThrowType("Iterator next is not a function");
                    return TaggedValue::Undefined();
                }
                h->SetNamedProperty("__private__iter_inner", new_inner, sid);
                h->SetNamedProperty("__private__iter_inner_next", new_inner_next, sid);
            }
        });
    })), next_sid);

    iter_proto->SetNamedProperty("toArray", TaggedValue::FromHeapObject(make_iter_method("toArray", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        TaggedValue next_fn;
        if (!GetIterRecord(self, next_fn)) return TaggedValue::Undefined();
        auto* arr = AllocateRuntime<JSArray>(Realm::Current() ? Realm::Current()->GetRootShape() : nullptr);
        if (Realm::Current() && Realm::Current()->GetArrayPrototype()) arr->SetPrototype(Realm::Current()->GetArrayPrototype());
        while (true) {
            TaggedValue val; bool done = false;
            if (!IterStep(self, next_fn, val, done)) return TaggedValue::Undefined();
            if (done) return TaggedValue::FromHeapObject(arr);
            arr->Push(val);
        }
    }, 0)), next_sid);

    iter_proto->SetNamedProperty("forEach", TaggedValue::FromHeapObject(make_iter_method("forEach", [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        TaggedValue next_fn;
        if (!GetIterRecord(self, next_fn)) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsFunction()) {
            IterClose(self);
            IterThrowType("Iterator.prototype.forEach: callback must be a function");
            return TaggedValue::Undefined();
        }
        double idx = 0.0;
        while (true) {
            TaggedValue val; bool done = false;
            if (!IterStep(self, next_fn, val, done)) return TaggedValue::Undefined();
            if (done) return TaggedValue::Undefined();
            CallFunction(args[0], TaggedValue::Undefined(), {val, TaggedValue::FromDouble(idx++)});
            if (IterHasExc()) { IterClose(self); return TaggedValue::Undefined(); }
        }
    })), next_sid);

    iter_proto->SetNamedProperty("reduce", TaggedValue::FromHeapObject(make_iter_method("reduce", [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        TaggedValue next_fn;
        if (!GetIterRecord(self, next_fn)) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsFunction()) {
            IterClose(self);
            IterThrowType("Iterator.prototype.reduce: reducer must be a function");
            return TaggedValue::Undefined();
        }
        bool has_acc = args.size() > 1;
        TaggedValue acc = has_acc ? args[1] : TaggedValue::Undefined();
        double idx = 0.0;
        if (!has_acc) {
            TaggedValue val; bool done = false;
            if (!IterStep(self, next_fn, val, done)) return TaggedValue::Undefined();
            if (done) {
                IterThrowType("Reduce of empty iterator with no initial value");
                return TaggedValue::Undefined();
            }
            acc = val;
            idx = 1.0;
        }
        while (true) {
            TaggedValue val; bool done = false;
            if (!IterStep(self, next_fn, val, done)) return TaggedValue::Undefined();
            if (done) return acc;
            acc = CallFunction(args[0], TaggedValue::Undefined(), {acc, val, TaggedValue::FromDouble(idx++)});
            if (IterHasExc()) { IterClose(self); return TaggedValue::Undefined(); }
        }
    })), next_sid);

    iter_proto->SetNamedProperty("some", TaggedValue::FromHeapObject(make_iter_method("some", [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        TaggedValue next_fn;
        if (!GetIterRecord(self, next_fn)) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsFunction()) {
            IterClose(self);
            IterThrowType("Iterator.prototype.some: predicate must be a function");
            return TaggedValue::Undefined();
        }
        double idx = 0.0;
        while (true) {
            TaggedValue val; bool done = false;
            if (!IterStep(self, next_fn, val, done)) return TaggedValue::Undefined();
            if (done) return TaggedValue::FromBoolean(false);
            TaggedValue res = CallFunction(args[0], TaggedValue::Undefined(), {val, TaggedValue::FromDouble(idx++)});
            if (IterHasExc()) { IterClose(self); return TaggedValue::Undefined(); }
            if (res.ToBoolean()) { IterClose(self); return TaggedValue::FromBoolean(true); }
        }
    })), next_sid);

    iter_proto->SetNamedProperty("every", TaggedValue::FromHeapObject(make_iter_method("every", [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        TaggedValue next_fn;
        if (!GetIterRecord(self, next_fn)) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsFunction()) {
            IterClose(self);
            IterThrowType("Iterator.prototype.every: predicate must be a function");
            return TaggedValue::Undefined();
        }
        double idx = 0.0;
        while (true) {
            TaggedValue val; bool done = false;
            if (!IterStep(self, next_fn, val, done)) return TaggedValue::Undefined();
            if (done) return TaggedValue::FromBoolean(true);
            TaggedValue res = CallFunction(args[0], TaggedValue::Undefined(), {val, TaggedValue::FromDouble(idx++)});
            if (IterHasExc()) { IterClose(self); return TaggedValue::Undefined(); }
            if (!res.ToBoolean()) { IterClose(self); return TaggedValue::FromBoolean(false); }
        }
    })), next_sid);

    iter_proto->SetNamedProperty("find", TaggedValue::FromHeapObject(make_iter_method("find", [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        TaggedValue next_fn;
        if (!GetIterRecord(self, next_fn)) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsFunction()) {
            IterClose(self);
            IterThrowType("Iterator.prototype.find: predicate must be a function");
            return TaggedValue::Undefined();
        }
        double idx = 0.0;
        while (true) {
            TaggedValue val; bool done = false;
            if (!IterStep(self, next_fn, val, done)) return TaggedValue::Undefined();
            if (done) return TaggedValue::Undefined();
            TaggedValue res = CallFunction(args[0], TaggedValue::Undefined(), {val, TaggedValue::FromDouble(idx++)});
            if (IterHasExc()) { IterClose(self); return TaggedValue::Undefined(); }
            if (res.ToBoolean()) { IterClose(self); return val; }
        }
    })), next_sid);

    iter_proto->SetNamedProperty("includes", TaggedValue::FromHeapObject(make_iter_method("includes", [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        TaggedValue next_fn;
        if (!GetIterRecord(self, next_fn)) return TaggedValue::Undefined();
        TaggedValue search = args.empty() ? TaggedValue::Undefined() : args[0];
        auto same_value_zero = [](TaggedValue a, TaggedValue b) -> bool {
            if (a == b) return true;
            if (a.IsNumber() && b.IsNumber()) {
                double da = a.AsNumber(), db = b.AsNumber();
                if (std::isnan(da) && std::isnan(db)) return true;
                return da == db;
            }
            if (a.IsHeapObject() && b.IsHeapObject()) {
                HeapObject* ha = a.AsHeapObject();
                HeapObject* hb = b.AsHeapObject();
                if (ha->IsString() && hb->IsString()) {
                    return static_cast<JSString*>(ha)->Equals(static_cast<JSString*>(hb));
                }
                return ha == hb;
            }
            return false;
        };
        while (true) {
            TaggedValue val; bool done = false;
            if (!IterStep(self, next_fn, val, done)) return TaggedValue::Undefined();
            if (done) return TaggedValue::FromBoolean(false);
            if (same_value_zero(val, search)) {
                IterClose(self);
                return TaggedValue::FromBoolean(true);
            }
        }
    }, 1)), next_sid);

    iter_proto->SetNamedProperty("join", TaggedValue::FromHeapObject(make_iter_method("join", [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        TaggedValue next_fn;
        if (!GetIterRecord(self, next_fn)) return TaggedValue::Undefined();
        std::string sep = (!args.empty() && !args[0].IsUndefined()) ? args[0].ToString() : ",";
        if (IterHasExc()) { IterClose(self); return TaggedValue::Undefined(); }
        std::string out;
        bool first = true;
        while (true) {
            TaggedValue val; bool done = false;
            if (!IterStep(self, next_fn, val, done)) return TaggedValue::Undefined();
            if (done) return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(out));
            if (!first) out += sep;
            first = false;
            if (!val.IsNull() && !val.IsUndefined()) {
                out += val.ToString();
                if (IterHasExc()) { IterClose(self); return TaggedValue::Undefined(); }
            }
        }
    }, 1)), next_sid);

    auto make_window_or_chunk = [&](const char* name, bool sliding) {
        iter_proto->SetNamedProperty(name, TaggedValue::FromHeapObject(make_iter_method(name, [name, sliding](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
            if (!self.IsHeapObject() || !self.AsHeapObject()->IsECMAObject()) {
                IterThrowType((std::string("Iterator.prototype.") + name + " called on non-object").c_str());
                return TaggedValue::Undefined();
            }
            // Per TC39 iterator-chunking: validate size BEFORE GetIteratorDirect(O)!
            if (args.empty() || !args[0].IsNumber()) {
                IterThrowType((std::string("Iterator.prototype.") + name + ": size must be an integral Number").c_str());
                IterClose(self);
                return TaggedValue::Undefined();
            }
            double raw = args[0].AsNumber();
            if (!std::isfinite(raw) || std::trunc(raw) != raw) {
                IterThrowType((std::string("Iterator.prototype.") + name + ": size must be an integral Number").c_str());
                IterClose(self);
                return TaggedValue::Undefined();
            }
            if (raw < 1.0 || raw > 4294967295.0) {
                if (Interpreter::Current()) {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("RangeError", std::string("Iterator.prototype.") + name + ": invalid size")));
                }
                IterClose(self);
                return TaggedValue::Undefined();
            }
            TaggedValue next_fn;
            if (!GetIterRecord(self, next_fn)) return TaggedValue::Undefined();
            const size_t size = static_cast<size_t>(raw);
            auto buf = std::make_shared<std::vector<TaggedValue>>();
            auto finished = std::make_shared<bool>(false);
            auto* helper = AllocateRuntime<JSObject>(Realm::Current() ? Realm::Current()->GetRootShape() : nullptr);
            if (Realm::Current() && Realm::Current()->GetIteratorPrototype()) {
                helper->SetPrototype(Realm::Current()->GetIteratorPrototype());
            }
            auto* helper_next = AllocateRuntime<JSNativeFunction>("next", [self, next_fn, buf, finished, size, sliding](const std::vector<TaggedValue>&) -> TaggedValue {
                if (*finished) return TaggedValue::FromHeapObject(CreateIterResult(TaggedValue::Undefined(), true));
                while (buf->size() < size) {
                    TaggedValue v; bool done = false;
                    if (!IterStep(self, next_fn, v, done)) { *finished = true; return TaggedValue::Undefined(); }
                    if (done) {
                        *finished = true;
                        if (!sliding && !buf->empty()) {
                            auto* arr = AllocateRuntime<JSArray>(Realm::Current() ? Realm::Current()->GetRootShape() : nullptr);
                            if (Realm::Current() && Realm::Current()->GetArrayPrototype()) arr->SetPrototype(Realm::Current()->GetArrayPrototype());
                            for (TaggedValue e : *buf) arr->Push(e);
                            buf->clear();
                            return TaggedValue::FromHeapObject(CreateIterResult(TaggedValue::FromHeapObject(arr), false));
                        }
                        return TaggedValue::FromHeapObject(CreateIterResult(TaggedValue::Undefined(), true));
                    }
                    buf->push_back(v);
                }
                auto* arr = AllocateRuntime<JSArray>(Realm::Current() ? Realm::Current()->GetRootShape() : nullptr);
                if (Realm::Current() && Realm::Current()->GetArrayPrototype()) arr->SetPrototype(Realm::Current()->GetArrayPrototype());
                for (TaggedValue e : *buf) arr->Push(e);
                if (sliding) {
                    buf->erase(buf->begin());
                } else {
                    buf->clear();
                }
                return TaggedValue::FromHeapObject(CreateIterResult(TaggedValue::FromHeapObject(arr), false));
            });
            helper_next->AddCapturedRoot(self);
            helper_next->AddCapturedRoot(next_fn);
            uint32_t sid = 8900;
            helper->SetNamedProperty("next", TaggedValue::FromHeapObject(helper_next), sid);
            auto* helper_ret = AllocateRuntime<JSNativeFunction>("return", [self, finished](const std::vector<TaggedValue>&) -> TaggedValue {
                *finished = true;
                IterClose(self);
                return TaggedValue::FromHeapObject(CreateIterResult(TaggedValue::Undefined(), true));
            });
            helper_ret->AddCapturedRoot(self);
            helper->SetNamedProperty("return", TaggedValue::FromHeapObject(helper_ret), sid);
            return TaggedValue::FromHeapObject(helper);
        }, 1)), next_sid);
    };
    make_window_or_chunk("windows", true);
    make_window_or_chunk("chunks", false);

    global->SetNamedProperty("Iterator", TaggedValue::FromHeapObject(iter_ctor), next_sid);
}

} // namespace aether
