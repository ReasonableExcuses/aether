#ifndef AETHER_HEAP_H
#define AETHER_HEAP_H

#include "aether/common.h"
#include "aether/value.h"
#include "aether/heap_object.h"
#include "aether/gc.h"
#include "aether/memory_budget.h"
#include "aether/options.h"
#include <deque>
#include <map>
#include <thread>
#include <vector>
#include <unordered_set>
#include <functional>
#include <iostream>

namespace aether {

class IsolateHeap;
class HandleScope;
class ConcurrentMarker;

// Protect raw native temporaries, constructor arguments and partially built
// objects. Exiting does NOT collect: publish/root the result before a safepoint.
class NoGCScope {
public:
    explicit NoGCScope(IsolateHeap& heap);
    explicit NoGCScope(IsolateHeap* heap = nullptr);
    ~NoGCScope();
    NoGCScope(const NoGCScope&) = delete;
    NoGCScope& operator=(const NoGCScope&) = delete;
private:
    IsolateHeap* heap_;
};

template <typename T>
class Handle {
public:
    Handle() : slot_(nullptr) {}
    explicit Handle(TaggedValue* slot) : slot_(slot) {}

    T* operator->() const noexcept {
        assert(slot_ != nullptr && slot_->IsHeapObject());
        return slot_->As<T>();
    }

    T* Get() const noexcept {
        if (!slot_ || !slot_->IsHeapObject()) return nullptr;
        return slot_->As<T>();
    }

    TaggedValue GetTagged() const noexcept {
        return slot_ ? *slot_ : TaggedValue::Undefined();
    }

    TaggedValue* Slot() const noexcept { return slot_; }

private:
    TaggedValue* slot_;
};

/**
 * @brief RAII HandleScope registering root variables for precise garbage collection.
 *
 * NOTE: With conservative native stack scanning (D2), HandleScope is OPTIONAL
 * for embedders; raw HeapObject* and TaggedValue references on the native stack
 * are automatically pinned and traced during garbage collection.
 */
class HandleScope {
public:
    static constexpr uint32_t kInlineSlots = 8;

    explicit HandleScope(IsolateHeap& heap);
    ~HandleScope();
    HandleScope(const HandleScope&) = delete;
    HandleScope& operator=(const HandleScope&) = delete;

    template <typename T>
    Handle<T> CreateHandle(T* obj) {
        TaggedValue val = obj ? TaggedValue::FromHeapObject(obj) : TaggedValue::Null();
        return Handle<T>(PushSlot(val));
    }

    Handle<HeapObject> CreateHandle(TaggedValue val) {
        return Handle<HeapObject>(PushSlot(val));
    }

    template <typename Fn>
    void ForEachSlot(Fn&& fn) {
        for (uint32_t i = 0; i < inline_count_; ++i) fn(inline_slots_[i]);
        if (AETHER_UNLIKELY(overflow_slots_ != nullptr)) {
            for (auto& v : *overflow_slots_) fn(v);
        }
    }

    void Clear() noexcept {
        inline_count_ = 0;
        if (overflow_slots_) overflow_slots_->clear();
    }
    HandleScope* PrevScope() const noexcept { return prev_scope_; }

private:
    TaggedValue* PushSlot(TaggedValue val) {
        if (AETHER_LIKELY(inline_count_ < kInlineSlots)) {
            inline_slots_[inline_count_] = val;
            return &inline_slots_[inline_count_++];
        }
        if (!overflow_slots_) overflow_slots_ = std::make_unique<std::deque<TaggedValue>>();
        overflow_slots_->push_back(val);
        return &overflow_slots_->back();
    }

    friend class IsolateHeap;
    IsolateHeap& heap_;
    TaggedValue inline_slots_[kInlineSlots]{};
    uint32_t inline_count_{0};
    std::unique_ptr<std::deque<TaggedValue>> overflow_slots_;
    HandleScope* prev_scope_{nullptr};
};

/**
 * @brief Managed 4GB Isolate Heap orchestrating Nursery, Immix, and GC passes.
 */
class IsolateHeap {
public:
    explicit IsolateHeap(size_t nursery_size = 0);
    ~IsolateHeap();

    // Precise managed allocation. Root all live values across allocation. For
    // opaque constructor/native arguments use NoGCScope. Constructors always
    // run with GC inhibited. Only argument-free/non-pointer scalar allocation
    // may automatically move the nursery; other allocation pressure uses STW
    // nonmoving MajorGC, with direct object/TaggedValue arguments rooted.
    template <typename T, typename... Args>
    T* Allocate(Args&&... args) {
        if constexpr (std::is_same_v<T, FixedArray>) {
            return AllocateFixedArrayHelper(false, std::forward<Args>(args)...);
        } else if constexpr (std::is_same_v<T, ByteArray>) {
            return AllocateByteArrayHelper(false, std::forward<Args>(args)...);
        } else {
            return AllocateImpl<T>(false, std::forward<Args>(args)...);
        }
    }

    template <typename T, typename... Args>
    T* AllocateOld(Args&&... args) {
        if constexpr (std::is_same_v<T, FixedArray>) {
            return AllocateFixedArrayHelper(true, std::forward<Args>(args)...);
        } else if constexpr (std::is_same_v<T, ByteArray>) {
            return AllocateByteArrayHelper(true, std::forward<Args>(args)...);
        } else {
            return AllocateImpl<T>(true, std::forward<Args>(args)...);
        }
    }

    template <typename T, typename... Args>
    T* AllocateStable(Args&&... args) {
        NoGCScope guard(*this);
        auto* obj = AllocateOld<T>(std::forward<Args>(args)...);
        if (obj) obj->SetStable(true);
        return obj;
    }

    FixedArray* AllocateFixedArray(uint32_t length, uint32_t capacity, TaggedValue init, bool old) {
        HandleScope argument_roots(*this);
        RootArgument(argument_roots, init);
        uint32_t actual_cap = capacity >= length ? capacity : length;
        size_t bytes = FixedArray::ComputeAllocationSize(actual_cap);
        return AllocateVariableImpl<FixedArray>(old, bytes, [&](void* mem) {
            return new (mem) FixedArray(length, actual_cap, init);
        });
    }

    FixedArray* AllocateFixedArray(uint32_t length, uint32_t capacity = 0, TaggedValue init = TaggedValue::Empty()) {
        return AllocateFixedArray(length, capacity, init, false);
    }

    ByteArray* AllocateByteArray(uint32_t length, bool old = false) {
        size_t bytes = ByteArray::ComputeAllocationSize(length);
        return AllocateVariableImpl<ByteArray>(old, bytes, [&](void* mem) {
            return new (mem) ByteArray(length);
        });
    }

    // Generational Write Barrier
    AETHER_ALWAYS_INLINE void WriteBarrier(HeapObject* source, TaggedValue value) noexcept {
        if (source != nullptr && source->IsOld() && value.IsHeapObject()) {
            HeapObject* target = value.AsHeapObject();
            if (target && target->IsYoung()) {
                if (!source->IsRemembered()) {
                    source->SetRemembered(true);
                    remembered_set_.push_back(source);
                }
                card_table_.MarkCard(source);
                if (nursery_.FromSpaceStart() == 0) {
                    nursery_.SetFromSpaceStart(card_table_.HeapBase());
                }
            }
        }
        NotifyConcurrentWrite(source, value);
    }

    void NotifyConcurrentWrite(HeapObject* source, TaggedValue value) noexcept;

    // GC Passes
    void MinorGC(); // Cheney Scavenge
    void MajorGC(); // Full Mark-Sweep
    void Shrink();
    void StartConcurrentMark();
    void FinalizeConcurrentGC();
    // Owning thread only, all native temporaries published/rooted; nonmoving.
    // Returns false when inside NoGCScope. No deferred collection on scope exit.
    bool CollectAtSafepoint();
    bool GCAllowed() const noexcept { return no_gc_depth_ == 0 && !collecting_; }
    void AssertOwnerThread() const;

    static IsolateHeap* Current() noexcept;
    static void SetCurrent(IsolateHeap* heap) noexcept;
    static IsolateHeap* HeapForObject(const void* ptr) noexcept;
    // Thread-owned fallback heap (collectible at explicit safe boundaries and
    // destroyed at thread exit). Prefer an explicit IsolateScope in embedders.
    // Roots belong to the allocation heap; moving a value to another isolate
    // does not transfer ownership or establish a root in this fallback heap.
    static IsolateHeap& RuntimeFallbackHeap();

    // Root management
    void PushHandleScope(HandleScope* scope) noexcept {
        scope->prev_scope_ = top_scope_;
        top_scope_ = scope;
    }

    void PopHandleScope(HandleScope* scope) noexcept {
        assert(top_scope_ == scope);
        top_scope_ = scope->PrevScope();
    }

    void RegisterExtraRoot(TaggedValue* root) {
        extra_roots_.push_back(root);
    }

    void UnregisterExtraRoot(TaggedValue* root) {
        for (auto it = extra_roots_.begin(); it != extra_roots_.end(); ++it) {
            if (*it == root) {
                extra_roots_.erase(it);
                break;
            }
        }
    }

    // Queries
    NurserySpace& GetNursery() noexcept { return nursery_; }
    ImmixSpace& GetOldGen() noexcept { return old_gen_; }
    CardTable& GetCardTable() noexcept { return card_table_; }
    const std::vector<HeapObject*>& GetRememberedSet() const noexcept { return remembered_set_; }
    std::vector<HeapObject*>& GetRememberedSet() noexcept { return remembered_set_; }
    void VerifyBarrierInvariant();
    ConcurrentMarker* GetConcurrentMarker() noexcept;

    struct FastAllocState {
        uint8_t* cursor{nullptr};         // offset 0
        uint8_t* limit{nullptr};          // offset 8
        uint64_t jsobj_vptr{0};           // offset 16
        uint64_t jsarr_vptr{0};           // offset 24
        uint64_t jsobj_meta_packed{0};    // offset 32
        uint64_t jsarr_meta_packed{0};    // offset 40
        Shape* root_shape{nullptr};       // offset 48
        JSObject* obj_proto{nullptr};     // offset 56
        JSObject* arr_proto{nullptr};     // offset 64
        HeapObject** young_buf{nullptr};  // offset 72
        uint32_t young_count{0};          // offset 80
        uint32_t young_cap{0};            // offset 84
        uint64_t fixed_arr_vptr{0};       // offset 88
        uint64_t fixed_arr_meta4{0};      // offset 96
        uint8_t* lab_base{nullptr};       // offset 104 (C++ only)
        uint64_t lab_reserved_bytes{0};   // offset 112 (C++ only)
    };

    FastAllocState& GetFastAllocState() noexcept { return fast_alloc_; }
    void FlushFastAlloc() noexcept;
    void RefillFastAlloc(Shape* root_shape, JSObject* obj_proto, JSObject* arr_proto);
    void InvalidateFastAlloc() noexcept;
    JSObject* TryFastAllocJSObject(Shape* root_shape, JSObject* proto) noexcept;
    FixedArray* TryFastAllocFixedArray(uint32_t length, uint32_t capacity, TaggedValue init) noexcept;
    JSString* TryFastAllocJSStringAscii(const char* ascii, uint32_t length) noexcept;
    JSString* TryFastAllocJSStringCons(JSString* left, JSString* right) noexcept;

    size_t MinorGCCount() const noexcept { return minor_gc_count_; }
    size_t MajorGCCount() const noexcept { return major_gc_count_; }

    // Heap budget and pressure
    size_t TotalAllocatedBytes() const noexcept { return budget_->ChargedBytes(); }
    size_t ManagedBytes() const noexcept { return budget_->ManagedBytes(); }
    size_t HeapBudget() const noexcept { return budget_->TotalLimit(); }
    void SetHeapBudget(size_t budget) noexcept {
        if (budget > 0) {
            budget_->SetTotalLimit(budget, true);
            size_t max_young = std::max<size_t>(1024, budget / 4);
            young_budget_ = std::min(young_budget_, max_young);
            min_young_budget_ = std::min(min_young_budget_, max_young);
            max_young_budget_ = std::min(max_young_budget_, max_young);
            old_gen_growth_threshold_ = std::max<size_t>(1024, budget * 75 / 100);
        } else {
            budget_->ClearTotalLimit();
            young_budget_ = kDefaultYoungBudget;
            min_young_budget_ = kMinYoungBudget;
            max_young_budget_ = kMaxYoungBudget;
            old_gen_growth_threshold_ = kMinMajorGCThreshold;
        }
    }
    std::shared_ptr<MemoryBudgetState> BudgetState() const noexcept { return budget_; }
    double HeapPressure() const noexcept {
        return HeapBudget() > 0 ? static_cast<double>(TotalAllocatedBytes()) / static_cast<double>(HeapBudget()) * 100.0 : 0.0;
    }
    size_t ActiveCommittedBytes() const noexcept { return old_gen_.ActiveCommittedBytes(); }
    size_t TotalCommittedBytes() const noexcept { return old_gen_.TotalCommittedBytes(); }
    size_t LastMajorLiveBytes() const noexcept { return last_major_live_bytes_; }
    double FragmentationRatio() const noexcept {
        size_t live = last_major_live_bytes_;
        if (live == 0) return 1.0;
        return static_cast<double>(ActiveCommittedBytes()) / static_cast<double>(live);
    }
    bool IsSafepointRequested() const noexcept { return safepoint_requested_; }
    void RequestSafepoint() noexcept { safepoint_requested_ = true; }
    void ClearSafepointRequest() noexcept { safepoint_requested_ = false; }
    size_t YoungBudget() const noexcept { return young_budget_; }
    size_t OldGenGrowthThreshold() const noexcept { return old_gen_growth_threshold_; }
    size_t OldBytesAllocated() const noexcept { return old_bytes_allocated_; }

    size_t PendingFinalizationCount() const noexcept { return finalizers_.size(); }
    // Called by the owning Agent outside sweep. Values stay rooted for the
    // entire call; the sink must install its own roots if scheduling later.
    size_t DrainFinalizationQueue(const std::function<void(TaggedValue, TaggedValue)>& sink);

    // Mark-only STW entry used by the compatibility ConcurrentMarker facade.
    size_t MarkFromRoots(const std::vector<HeapObject*>& roots, bool process_weak = false);

    void PruneDeadMetadata(const std::vector<HeapObject*>& live);

    bool Contains(const void* ptr) const noexcept;
    bool IsValidObjectStart(const void* ptr) const noexcept;
    void ScanStack(const std::function<void(HeapObject*)>& on_root);
    void* GetStackBase() const noexcept { return stack_base_; }
    void SetStackBase(void* base) noexcept { stack_base_ = base; }

private:
    friend class NoGCScope;
    friend class HeapVerifier;
    template <typename A>
    static constexpr bool IsPotentialGCRoot() {
        using U = std::remove_cvref_t<A>;
        if constexpr (std::is_same_v<U, TaggedValue>) return true;
        else if constexpr (std::is_pointer_v<U>) {
            return std::is_base_of_v<HeapObject, std::remove_pointer_t<U>>;
        } else if constexpr (std::is_same_v<U, std::vector<TaggedValue>>) return true;
        return false;
    }

    template <typename A>
    void RootArgument(HandleScope& roots, const A& arg) {
        using U = std::remove_cvref_t<A>;
        if constexpr (std::is_same_v<U, TaggedValue>) roots.CreateHandle(arg);
        else if constexpr (std::is_pointer_v<U>) {
            if constexpr (std::is_base_of_v<HeapObject, std::remove_pointer_t<U>>) {
                if (arg) roots.CreateHandle(TaggedValue::FromHeapObject(arg));
            }
        } else if constexpr (std::is_same_v<U, std::vector<TaggedValue>>) {
            for (auto value : arg) roots.CreateHandle(value);
        }
    }

    template <typename T, typename InitFn>
    T* AllocateVariableImpl(bool old, size_t bytes, InitFn&& init_fn) {
        AssertOwnerThread();
        if (Options::Get().gc_stress > 0 && GCAllowed() && !collecting_) {
            static thread_local int s_alloc_counter = 0;
            if (++s_alloc_counter >= Options::Get().gc_stress) {
                s_alloc_counter = 0;
                if (!old && !young_objects_.empty()) {
                    MinorGC();
                    if (minor_gc_count_ > 0 && (minor_gc_count_ % 5) == 0) {
                        MajorGC();
                    }
                } else {
                    MajorGC();
                    }
            }
        }
        const size_t heap_budget = HeapBudget();
        const bool budget_pressure = (heap_budget > 0 && TotalAllocatedBytes() >= heap_budget * 75 / 100);
        const bool major_due = (old_bytes_allocated_ >= old_gen_growth_threshold_) || budget_pressure;
        if (!old) {
            young_bytes_allocated_ += bytes;
            if (AETHER_UNLIKELY(major_due || young_bytes_allocated_ >= young_budget_)) {
                if (GCAllowed() && !collecting_) {
                    if (major_due) {
                        MajorGC();
                    } else {
                        MinorGC();
                        if (heap_budget > 0 && (minor_gc_count_ % 10) == 0 &&
                            (heap_budget <= 16 * 1024 * 1024 ||
                             TotalAllocatedBytes() >= heap_budget / 2)) {
                            MajorGC();
                        }
                    }
                } else {
                    RequestSafepoint();
                }
            }
        } else {
            old_bytes_allocated_ += bytes;
            if (GCAllowed() && !collecting_) {
                if (major_due) {
                    MajorGC();
                }
            } else if (major_due) {
                RequestSafepoint();
            }
        }
        ReserveManaged(bytes);
        void* mem = nullptr;
        T* obj = nullptr;
        try {
            try { mem = old_gen_.Allocate(bytes); } catch (const std::bad_alloc&) { mem = nullptr; }
            if (!mem && GCAllowed() && !collecting_) {
                if (!young_objects_.empty()) {
                    MinorGC();
                    try { mem = old_gen_.Allocate(bytes); } catch (const std::bad_alloc&) { mem = nullptr; }
                }
                if (!mem) {
                    MajorGC();
                    try { mem = old_gen_.Allocate(bytes); } catch (const std::bad_alloc&) { mem = nullptr; }
                }
            }
            if (!mem) throw std::bad_alloc();
            NoGCScope construction(*this);
            // Member MemoryCharges must capture THIS heap even when callers
            // invoke a heap directly while another isolate is current.
            IsolateHeap* previous = Current();
            SetCurrent(this);
            try { obj = init_fn(mem); }
            catch (...) { SetCurrent(previous); throw; }
            SetCurrent(previous);
            obj->SetAllocatedSize(static_cast<uint32_t>(bytes));
            obj->SetCharged(true);
            obj->SetOld(old);
            if (old) {
                old_gen_.RegisterObject(obj, true, true);
                bool points_to_young = false;
                LambdaSlotVisitor visitor([&](TaggedValue* slot) {
                    if (slot && slot->IsHeapObject() && slot->AsHeapObject()->IsYoung()) {
                        points_to_young = true;
                    }
                });
                obj->IteratePointers(&visitor);
                if (points_to_young && !obj->IsRemembered()) {
                    obj->SetRemembered(true);
                    remembered_set_.push_back(obj);
                    card_table_.MarkCard(obj);
                }
            } else {
                old_gen_.RegisterObject(obj, true, false);
                young_objects_.push_back(obj);
            }
            if (obj->IsWeakRef() || obj->IsWeakMap() || obj->IsWeakSet() || obj->IsFinalizationRegistry()) {
                weak_containers_.push_back(obj);
            }
            return obj;
        } catch (...) {
            if (obj) static_cast<HeapObject*>(obj)->~HeapObject();
            if (mem) old_gen_.DiscardAllocation(mem);
            budget_->ReleaseManaged(bytes);
            throw;
        }
    }

    template <typename T, typename... Args>
    T* AllocateImpl(bool old, Args&&... args) {
        static_assert(std::is_base_of_v<HeapObject, T>);
        static_assert(alignof(T) <= kObjectAlignment, "over-aligned heap object");
        constexpr size_t bytes = (sizeof(T) + kObjectAlignment - 1) & ~(kObjectAlignment - 1);
        constexpr bool kNeedArgRoots = (IsPotentialGCRoot<Args>() || ...);
        if constexpr (kNeedArgRoots) {
            HandleScope argument_roots(*this);
            (RootArgument(argument_roots, args), ...);
            return AllocateVariableImpl<T>(old, bytes, [&](void* mem) {
                return new (mem) T(std::forward<Args>(args)...);
            });
        } else {
            return AllocateVariableImpl<T>(old, bytes, [&](void* mem) {
                return new (mem) T(std::forward<Args>(args)...);
            });
        }
    }

    FixedArray* AllocateFixedArrayHelper(bool old, uint32_t length, uint32_t capacity, TaggedValue init) {
        return AllocateFixedArray(length, capacity, init, old);
    }
    FixedArray* AllocateFixedArrayHelper(bool old, uint32_t length, uint32_t capacity) {
        return AllocateFixedArray(length, capacity, TaggedValue::Empty(), old);
    }
    FixedArray* AllocateFixedArrayHelper(bool old, uint32_t length) {
        return AllocateFixedArray(length, length, TaggedValue::Empty(), old);
    }
    FixedArray* AllocateFixedArrayHelper(bool old) {
        return AllocateFixedArray(0, 0, TaggedValue::Empty(), old);
    }

    ByteArray* AllocateByteArrayHelper(bool old, uint32_t length) {
        return AllocateByteArray(length, old);
    }
    ByteArray* AllocateByteArrayHelper(bool old) {
        return AllocateByteArray(0, old);
    }
    void ReserveManaged(size_t bytes);
    void VisitRoots(SlotVisitor* visitor);
    void VisitRoots(const std::function<void(TaggedValue&)>& visitor);
    std::vector<HeapObject*> Trace(const std::vector<HeapObject*>& roots);
    void Defragment(const std::vector<ImmixBlock*>& candidates, std::vector<HeapObject*>& live);
    void ProcessWeak(const std::vector<HeapObject*>& live,
                     const std::function<HeapObject*(HeapObject*)>& resolve);

    std::shared_ptr<MemoryBudgetState> budget_{std::make_shared<MemoryBudgetState>()};
    IsolateHeap* previous_current_heap_{nullptr};
    NurserySpace nursery_;
    ImmixSpace old_gen_;
    CardTable card_table_;
    std::vector<HeapObject*> remembered_set_;
    static constexpr size_t kDefaultYoungBudget = 8 * 1024 * 1024;
    static constexpr size_t kMinYoungBudget = 1024 * 1024;
    static constexpr size_t kMaxYoungBudget = 32 * 1024 * 1024;
    static constexpr size_t kMinMajorGCThreshold = 32 * 1024 * 1024;

    size_t young_budget_{kDefaultYoungBudget};
    size_t min_young_budget_{kMinYoungBudget};
    size_t max_young_budget_{kMaxYoungBudget};
    size_t young_bytes_allocated_{0};
    size_t old_bytes_allocated_{0};
    size_t last_major_live_bytes_{0};
    size_t old_gen_growth_threshold_{kMinMajorGCThreshold};
    bool safepoint_requested_{false};
    std::unique_ptr<ConcurrentMarker> concurrent_marker_;

    HandleScope* top_scope_{nullptr};
    std::vector<TaggedValue*> extra_roots_;
    std::vector<HeapObject*> young_objects_;
    std::vector<HeapObject*> fast_young_buf_;
    FastAllocState fast_alloc_{};
    std::vector<HeapObject*> weak_containers_;
    std::vector<HeapObject*> mark_stack_;
    struct Finalization { TaggedValue callback; TaggedValue held_value; };
    std::deque<Finalization> finalizers_;

    size_t minor_gc_count_{0};
    size_t major_gc_count_{0};
    size_t no_gc_depth_{0};
    bool collecting_{false};
    bool draining_finalizers_{false};
    void* stack_base_{nullptr};
    const std::thread::id owner_thread_{std::this_thread::get_id()};
    IsolateHeap* active_next_{nullptr};
    IsolateHeap* active_prev_{nullptr};
};

inline HandleScope::HandleScope(IsolateHeap& heap)
    : heap_(heap), prev_scope_(nullptr) {
    heap_.AssertOwnerThread();
    heap_.PushHandleScope(this);
}

inline HandleScope::~HandleScope() {
    heap_.PopHandleScope(this);
}

/**
 * @brief RAII Scope for managing active IsolateHeap context switches across threads/agents.
 */
class IsolateScope {
public:
    explicit IsolateScope(IsolateHeap* heap)
        : prev_heap_(IsolateHeap::Current()) {
        IsolateHeap::SetCurrent(heap);
    }
    explicit IsolateScope(IsolateHeap& heap)
        : IsolateScope(&heap) {}
    ~IsolateScope() {
        IsolateHeap::SetCurrent(prev_heap_);
    }
    IsolateScope(const IsolateScope&) = delete;
    IsolateScope& operator=(const IsolateScope&) = delete;

private:
    IsolateHeap* prev_heap_;
};

using Heap = IsolateHeap;

/**
 * @brief Enterprise-grade allocation facade.
 *
 * Stable, owned runtime allocation. With conservative native stack scanning (D2),
 * native stack frames and registers are scanned as pinned roots, allowing safe
 * collection at allocation boundaries.
 */
template <typename T, typename... Args>
inline T* AllocateRuntime(Args&&... args) {
    T* obj = nullptr;
    if (IsolateHeap* h = IsolateHeap::Current()) {
        obj = h->Allocate<T>(std::forward<Args>(args)...);
    } else {
        obj = IsolateHeap::RuntimeFallbackHeap().Allocate<T>(std::forward<Args>(args)...);
    }
    if (obj) obj->SetStable(true);
    return obj;
}

inline FixedArray* AllocateRuntimeFixedArray(uint32_t length, uint32_t capacity = 0, TaggedValue init = TaggedValue::Empty()) {
    FixedArray* arr = nullptr;
    if (IsolateHeap* h = IsolateHeap::Current()) {
        arr = h->AllocateFixedArray(length, capacity, init);
    } else {
        arr = IsolateHeap::RuntimeFallbackHeap().AllocateFixedArray(length, capacity, init);
    }
    if (arr) arr->SetStable(true);
    return arr;
}

inline ByteArray* AllocateRuntimeByteArray(uint32_t length) {
    ByteArray* arr = nullptr;
    if (IsolateHeap* h = IsolateHeap::Current()) {
        arr = h->AllocateByteArray(length);
    } else {
        arr = IsolateHeap::RuntimeFallbackHeap().AllocateByteArray(length);
    }
    if (arr) arr->SetStable(true);
    return arr;
}

inline FixedArray* AllocateRuntimeFixedArrayFor(const void* owner, uint32_t length, uint32_t capacity = 0, TaggedValue init = TaggedValue::Empty()) {
    IsolateHeap* cur = IsolateHeap::Current();
    if (cur && !cur->GCAllowed()) {
        return cur->AllocateFixedArray(length, capacity, init);
    }
    IsolateHeap* h = (cur && owner && cur->Contains(owner)) ? cur : IsolateHeap::HeapForObject(owner);
    if (!h && owner) {
        auto* heap_obj = static_cast<const HeapObject*>(owner);
        const_cast<HeapObject*>(heap_obj)->IteratePointers([&](TaggedValue* slot) {
            if (!h && slot && slot->IsHeapObject()) {
                h = IsolateHeap::HeapForObject(slot->AsHeapObject());
            }
        });
    }
    if (!h) h = cur;
    if (!h) h = &IsolateHeap::RuntimeFallbackHeap();
    if (!h->GCAllowed()) {
        return h->AllocateFixedArray(length, capacity, init);
    }
    HandleScope scope(*h);
    if (owner) {
        if (h->Contains(owner)) {
            scope.CreateHandle(const_cast<HeapObject*>(static_cast<const HeapObject*>(owner)));
        } else {
            auto* heap_obj = const_cast<HeapObject*>(static_cast<const HeapObject*>(owner));
            LambdaSlotVisitor visitor([&](TaggedValue* slot) {
                if (slot && slot->IsHeapObject()) {
                    scope.CreateHandle(slot->AsHeapObject());
                }
            });
            heap_obj->IteratePointers(&visitor);
        }
    }
    return h->AllocateFixedArray(length, capacity, init);
}

inline ByteArray* AllocateRuntimeByteArrayFor(const void* owner, uint32_t length) {
    IsolateHeap* cur = IsolateHeap::Current();
    if (cur && !cur->GCAllowed()) {
        return cur->AllocateByteArray(length);
    }
    IsolateHeap* h = (cur && owner && cur->Contains(owner)) ? cur : IsolateHeap::HeapForObject(owner);
    if (!h && owner) {
        auto* heap_obj = static_cast<const HeapObject*>(owner);
        const_cast<HeapObject*>(heap_obj)->IteratePointers([&](TaggedValue* slot) {
            if (!h && slot && slot->IsHeapObject()) {
                h = IsolateHeap::HeapForObject(slot->AsHeapObject());
            }
        });
    }
    if (!h) h = cur;
    if (!h) h = &IsolateHeap::RuntimeFallbackHeap();
    if (!h->GCAllowed()) {
        return h->AllocateByteArray(length);
    }
    HandleScope scope(*h);
    if (owner) {
        if (h->Contains(owner)) {
            scope.CreateHandle(const_cast<HeapObject*>(static_cast<const HeapObject*>(owner)));
        } else {
            auto* heap_obj = const_cast<HeapObject*>(static_cast<const HeapObject*>(owner));
            LambdaSlotVisitor visitor([&](TaggedValue* slot) {
                if (slot && slot->IsHeapObject()) {
                    scope.CreateHandle(slot->AsHeapObject());
                }
            });
            heap_obj->IteratePointers(&visitor);
        }
    }
    return h->AllocateByteArray(length);
}

} // namespace aether

#endif // AETHER_HEAP_H
