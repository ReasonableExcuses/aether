#include "aether/heap.h"
#include "aether/interpreter.h"
extern "C" uint32_t Aether_GetActiveJITCallDepth() noexcept;
extern "C" void Aether_JIT_ClearGlobalICTable() noexcept;
#include "aether/concurrent_marker.h"
#include <algorithm>
#include <setjmp.h>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define AETHER_ASAN_ACTIVE 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#define AETHER_ASAN_ACTIVE 1
#endif

#if defined(AETHER_ASAN_ACTIVE) && (defined(__GNUC__) || defined(__clang__))
#if defined(__has_include)
#if __has_include(<sanitizer/asan_interface.h>)
#include <sanitizer/asan_interface.h>
#define AETHER_HAS_ASAN_INTERFACE 1
#endif
#endif
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#elif defined(__linux__)
#if !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <pthread.h>
#endif
#include "aether/advanced_intrinsics.h"
#include "aether/runtime.h"
#include "aether/wasm.h"
#include "aether/heap_verifier.h"
#include "aether/options.h"
#include <deque>
#include <cstring>
#include <stdexcept>

namespace aether {

#if defined(_WIN32)
[[maybe_unused]] static void* DetectThreadStackBase() {
    auto* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
    return tib ? tib->StackBase : nullptr;
}
#elif defined(__APPLE__)
[[maybe_unused]] static void* DetectThreadStackBase() {
    return pthread_get_stackaddr_np(pthread_self());
}
#elif defined(__linux__)
[[maybe_unused]] static void* DetectThreadStackBase() {
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void* stack_addr = nullptr;
        size_t stack_size = 0;
        pthread_attr_getstack(&attr, &stack_addr, &stack_size);
        pthread_attr_destroy(&attr);
        return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(stack_addr) + stack_size);
    }
    return nullptr;
}
#else
[[maybe_unused]] static void* DetectThreadStackBase() {
    return nullptr;
}
#endif

static thread_local IsolateHeap* s_current_heap_{nullptr};
static thread_local IsolateHeap* s_active_heaps_head{nullptr};

IsolateHeap* IsolateHeap::Current() noexcept { return s_current_heap_; }
void IsolateHeap::SetCurrent(IsolateHeap* heap) noexcept { s_current_heap_ = heap; }

IsolateHeap* IsolateHeap::HeapForObject(const void* ptr) noexcept {
    if (!ptr) return nullptr;
    if (s_current_heap_ && s_current_heap_->Contains(ptr)) {
        return s_current_heap_;
    }
    for (IsolateHeap* h = s_active_heaps_head; h != nullptr; h = h->active_next_) {
        if (h->Contains(ptr)) {
            return h;
        }
    }
    return nullptr;
}

std::shared_ptr<MemoryBudgetState> CurrentMemoryBudgetState() noexcept {
    return IsolateHeap::Current() ? IsolateHeap::Current()->BudgetState() : nullptr;
}

NoGCScope::NoGCScope(IsolateHeap& heap) : NoGCScope(&heap) {}
NoGCScope::NoGCScope(IsolateHeap* heap) : heap_(heap ? heap : IsolateHeap::Current()) {
    if (heap_) {
        heap_->AssertOwnerThread();
        ++heap_->no_gc_depth_;
    }
}
NoGCScope::~NoGCScope() { if (heap_) --heap_->no_gc_depth_; }

namespace {
struct CollectionScope {
    explicit CollectionScope(bool& active) : active(active) { active = true; }
    ~CollectionScope() { active = false; }
    bool& active;
};
}

void IsolateHeap::AssertOwnerThread() const {
    if (owner_thread_ != std::this_thread::get_id()) {
        throw std::logic_error("Isolate heap accessed from a non-owning thread");
    }
}

IsolateHeap& IsolateHeap::RuntimeFallbackHeap() {
    static thread_local std::unique_ptr<IsolateHeap> fallback;
    if (!fallback) {
        IsolateHeap* previous = Current();
        fallback = std::make_unique<IsolateHeap>();
        SetCurrent(previous);
    }
    return *fallback;
}

void RecordWriteBarrier(HeapObject* source, TaggedValue value) {
    if (s_current_heap_) {
        s_current_heap_->WriteBarrier(source, value);
    }
}

IsolateHeap::IsolateHeap(size_t nursery_size)
    : nursery_(nursery_size),
      old_gen_(),
      card_table_(nursery_.FromSpaceStart(), kHeapReservationSize) {
    if (nursery_size > 0) {
        young_budget_ = nursery_size;
        min_young_budget_ = std::min<size_t>(kMinYoungBudget, nursery_size);
        max_young_budget_ = std::max<size_t>(min_young_budget_, nursery_size * 4);
    } else {
        young_budget_ = kDefaultYoungBudget;
        min_young_budget_ = kMinYoungBudget;
        max_young_budget_ = kMaxYoungBudget;
    }
    old_gen_.SetBudget(budget_);
    if (nursery_.HasReservation()) {
        old_gen_.SetReservation(nursery_.OldGenStart(), kHeapReservationSize - (nursery_size * 2));
    }
    concurrent_marker_ = std::make_unique<ConcurrentMarker>(*this);
    if (Options::Get().max_heap_mb > 0) {
        SetHeapBudget(Options::Get().max_heap_mb * 1024 * 1024);
    }
    stack_base_ = nullptr;
    previous_current_heap_ = s_current_heap_;
    s_current_heap_ = this;
    active_prev_ = nullptr;
    active_next_ = s_active_heaps_head;
    if (s_active_heaps_head) {
        s_active_heaps_head->active_prev_ = this;
    }
    s_active_heaps_head = this;
}

IsolateHeap::~IsolateHeap() {
    if (concurrent_marker_) {
        concurrent_marker_->Stop();
    }
    collecting_ = true;
    FlushFastAlloc();
    young_objects_.clear();
    remembered_set_.clear();
    weak_containers_.clear();
    old_gen_.DestroyAll();
    if (active_prev_) {
        active_prev_->active_next_ = active_next_;
    } else if (s_active_heaps_head == this) {
        s_active_heaps_head = active_next_;
    }
    if (active_next_) {
        active_next_->active_prev_ = active_prev_;
    }
    active_prev_ = nullptr;
    active_next_ = nullptr;
    if (s_current_heap_ == this) {
        s_current_heap_ = previous_current_heap_;
    }
}

void IsolateHeap::ReserveManaged(size_t bytes) {
    if (collecting_) throw std::logic_error("Allocation during GC/destruction");
    if (budget_->TryReserveManaged(bytes)) return;
    // No moving collection here: constructor argument roots are snapshots of
    // raw parameters. Runtime/native allocation uses NoGCScope and must retry
    // only after publishing its temporaries at a safe boundary.
    if (GCAllowed()) {
        MajorGC();
        if (budget_->TryReserveManaged(bytes)) return;
    }
    throw std::length_error("Aether managed heap budget exceeded");
}

void IsolateHeap::VisitRoots(SlotVisitor* visitor) {
    if (!visitor) return;
    for (HandleScope* scope = top_scope_; scope; scope = scope->PrevScope()) {
        scope->ForEachSlot([&](TaggedValue& value) { visitor->Visit(&value); });
    }
    for (auto* root : extra_roots_) if (root) visitor->Visit(root);
    for (auto& entry : finalizers_) {
        visitor->Visit(&entry.callback);
        visitor->Visit(&entry.held_value);
    }
    if (auto* interp = Interpreter::Current()) {
        interp->IterateRoots(visitor);
    }
}

void IsolateHeap::VisitRoots(const std::function<void(TaggedValue&)>& visitor) {
    if (!visitor) return;
    for (HandleScope* scope = top_scope_; scope; scope = scope->PrevScope()) {
        scope->ForEachSlot(visitor);
    }
    for (auto* root : extra_roots_) if (root) visitor(*root);
    for (auto& entry : finalizers_) {
        visitor(entry.callback);
        visitor(entry.held_value);
    }
    if (auto* interp = Interpreter::Current()) {
        LambdaSlotVisitor slot_visitor(visitor);
        interp->IterateRoots(&slot_visitor);
    }
}

std::vector<HeapObject*> IsolateHeap::Trace(const std::vector<HeapObject*>& roots) {
    auto mark_start = std::chrono::steady_clock::now();
    old_gen_.ClearMarks();
    for (auto* obj : young_objects_) {
        obj->SetMarked(false);
        obj->SetPinned(false);
    }

    mark_stack_.clear();
    std::vector<HeapObject*> live;
    std::vector<JSWeakMap*> weak_maps;

    class MarkVisitor final : public SlotVisitor {
    public:
        MarkVisitor(std::vector<HeapObject*>& mark_stack,
                    std::vector<HeapObject*>& live,
                    std::vector<JSWeakMap*>& weak_maps,
                    ImmixSpace& old_gen)
            : mark_stack_(mark_stack), live_(live), weak_maps_(weak_maps), old_gen_(old_gen) {}

        void Visit(TaggedValue* slot) override {
            if (!slot) return;
            TaggedValue val = *slot;
            if (val.IsHeapObject()) {
                HeapObject* obj = val.AsHeapObject();
                if (obj && !obj->IsMarked()) {
                    obj->SetMarked(true);
                    old_gen_.MarkObject(obj);
                    mark_stack_.push_back(obj);
                    live_.push_back(obj);
                    if (obj->IsWeakMap()) {
                        weak_maps_.push_back(static_cast<JSWeakMap*>(obj));
                    }
                }
            }
        }

    private:
        std::vector<HeapObject*>& mark_stack_;
        std::vector<HeapObject*>& live_;
        std::vector<JSWeakMap*>& weak_maps_;
        ImmixSpace& old_gen_;
    };

    MarkVisitor mark_visitor(mark_stack_, live, weak_maps, old_gen_);

    // 1. Visit roots
    VisitRoots(&mark_visitor);
    for (auto* root : roots) {
        if (root && !root->IsMarked()) {
            root->SetMarked(true);
            old_gen_.MarkObject(root);
            mark_stack_.push_back(root);
            live.push_back(root);
            if (root->IsWeakMap()) {
                weak_maps.push_back(static_cast<JSWeakMap*>(root));
            }
        }
    }

    // 2. Conservative native stack scan (D2)
    ScanStack([&](HeapObject* obj) {
        if (!obj) return;
        obj->SetPinned(true);
        if (!obj->IsMarked()) {
            obj->SetMarked(true);
            old_gen_.MarkObject(obj);
            mark_stack_.push_back(obj);
            live.push_back(obj);
            if (obj->IsWeakMap()) {
                weak_maps.push_back(static_cast<JSWeakMap*>(obj));
            }
        }
    });

    // 3. Drain mark stack (DFS order)
    while (!mark_stack_.empty()) {
        HeapObject* obj = mark_stack_.back();
        mark_stack_.pop_back();
        obj->IteratePointers(&mark_visitor);
    }

    // 3. Ephemeron fixpoint loop
    for (;;) {
        const size_t before = live.size();
        for (auto* wm : weak_maps) {
            wm->TraceEphemerons(
                [](HeapObject* key) { return key && key->IsMarked(); },
                &mark_visitor);
        }
        while (!mark_stack_.empty()) {
            HeapObject* obj = mark_stack_.back();
            mark_stack_.pop_back();
            obj->IteratePointers(&mark_visitor);
        }
        if (live.size() == before) break;
    }

    if (Options::Get().trace_gc) {
        auto mark_end = std::chrono::steady_clock::now();
        double mark_ms = std::chrono::duration<double, std::milli>(mark_end - mark_start).count();
        std::cout << "[GC] Mark completed in " << mark_ms << "ms: " << live.size() << " live objects\n";
    }

    return live;
}

void IsolateHeap::ProcessWeak(const std::vector<HeapObject*>& live,
                             const std::function<HeapObject*(HeapObject*)>& resolve) {
    for (auto* obj : live) {
        if (obj->IsWeakRef()) {
            auto* weak = static_cast<JSWeakRef*>(obj);
            weak->SetTarget(resolve(weak->Target()));
        } else if (obj->IsWeakMap()) {
            static_cast<JSWeakMap*>(obj)->ResolveWeakKeys(resolve);
        } else if (obj->IsWeakSet()) {
            static_cast<JSWeakSet*>(obj)->ResolveWeakEntries(resolve);
        } else if (obj->IsFinalizationRegistry()) {
            static_cast<JSFinalizationRegistry*>(obj)->ProcessWeakTargets(resolve,
                [this](TaggedValue callback, TaggedValue held) {
                    finalizers_.push_back({callback, held});
                });
        }
    }
}

void IsolateHeap::InvalidateFastAlloc() noexcept {
    FlushFastAlloc();
}

void IsolateHeap::FlushFastAlloc() noexcept {
    if (fast_alloc_.young_count > 0) {
        young_objects_.insert(young_objects_.end(),
                              fast_young_buf_.begin(),
                              fast_young_buf_.begin() + fast_alloc_.young_count);
        fast_alloc_.young_count = 0;
    }
    if (fast_alloc_.cursor != nullptr) {
        if (fast_alloc_.limit >= fast_alloc_.cursor) {
            const size_t unused = static_cast<size_t>(fast_alloc_.limit - fast_alloc_.cursor);
            if (unused > 0) {
                budget_->ReleaseManaged(unused);
                if (unused <= young_bytes_allocated_) young_bytes_allocated_ -= unused;
                else young_bytes_allocated_ = 0;
                if (fast_alloc_.lab_base) {
                    ImmixBlock* blk = ImmixBlock::BlockFor(fast_alloc_.lab_base);
                    const uint32_t limit_off = static_cast<uint32_t>(fast_alloc_.limit - reinterpret_cast<uint8_t*>(blk));
                    if (blk->cursor_offset == limit_off) {
                        blk->cursor_offset = static_cast<uint32_t>(fast_alloc_.cursor - reinterpret_cast<uint8_t*>(blk));
                    }
                }
            }
        }
        fast_alloc_.cursor = nullptr;
        fast_alloc_.limit = nullptr;
        fast_alloc_.lab_base = nullptr;
        fast_alloc_.lab_reserved_bytes = 0;
    }
}

void IsolateHeap::RefillFastAlloc(Shape* root_shape, JSObject* obj_proto, JSObject* arr_proto) {
    if (Options::Get().gc_stress > 0 || Options::Get().gc_verify || !GCAllowed() || collecting_ || safepoint_requested_) {
        return;
    }
    const size_t heap_budget = HeapBudget();
    const bool budget_pressure = (heap_budget > 0 && TotalAllocatedBytes() >= heap_budget * 75 / 100);
    if (budget_pressure || old_bytes_allocated_ >= old_gen_growth_threshold_) return;
    static constexpr size_t kLabSliceBytes = 8192;
    if (young_bytes_allocated_ + kLabSliceBytes > young_budget_) return;

    FlushFastAlloc();
    if (fast_young_buf_.empty()) {
        fast_young_buf_.resize(256, nullptr);
        fast_alloc_.young_buf = fast_young_buf_.data();
        fast_alloc_.young_cap = static_cast<uint32_t>(fast_young_buf_.size());
    }
    if (fast_alloc_.jsobj_vptr == 0) {
        JSObject dummy_obj(nullptr);
        JSArray dummy_arr(nullptr);
        FixedArray dummy_fa(0, 0);
        dummy_obj.SetCharged(true);
        dummy_arr.SetCharged(true);
        dummy_fa.SetCharged(true);
        dummy_obj.SetAllocatedSize(static_cast<uint32_t>(sizeof(JSObject)));
        dummy_arr.SetAllocatedSize(static_cast<uint32_t>(sizeof(JSArray)));
        dummy_fa.SetAllocatedSize(static_cast<uint32_t>(FixedArray::ComputeAllocationSize(4)));
        std::memcpy(&fast_alloc_.jsobj_vptr, &dummy_obj, sizeof(uint64_t));
        std::memcpy(&fast_alloc_.jsarr_vptr, &dummy_arr, sizeof(uint64_t));
        std::memcpy(&fast_alloc_.fixed_arr_vptr, &dummy_fa, sizeof(uint64_t));
        std::memcpy(&fast_alloc_.jsobj_meta_packed, reinterpret_cast<const uint8_t*>(&dummy_obj) + 16, sizeof(uint64_t));
        std::memcpy(&fast_alloc_.jsarr_meta_packed, reinterpret_cast<const uint8_t*>(&dummy_arr) + 16, sizeof(uint64_t));
        std::memcpy(&fast_alloc_.fixed_arr_meta4, reinterpret_cast<const uint8_t*>(&dummy_fa) + 16, sizeof(uint64_t));
    }
    if (!budget_->TryReserveManaged(kLabSliceBytes)) return;
    void* mem = nullptr;
    try { mem = old_gen_.Allocate(kLabSliceBytes); } catch (const std::bad_alloc&) { mem = nullptr; }
    if (!mem) {
        budget_->ReleaseManaged(kLabSliceBytes);
        return;
    }
    old_gen_.last_allocation_ptr_ = nullptr;
    old_gen_.last_allocation_bytes_ = 0;
    young_bytes_allocated_ += kLabSliceBytes;
    fast_alloc_.lab_base = static_cast<uint8_t*>(mem);
    fast_alloc_.cursor = static_cast<uint8_t*>(mem);
    fast_alloc_.limit = static_cast<uint8_t*>(mem) + kLabSliceBytes;
    fast_alloc_.lab_reserved_bytes = kLabSliceBytes;
    fast_alloc_.root_shape = root_shape;
    fast_alloc_.obj_proto = obj_proto;
    fast_alloc_.arr_proto = arr_proto;
}

JSObject* IsolateHeap::TryFastAllocJSObject(Shape* root_shape, JSObject* proto) noexcept {
    if (AETHER_UNLIKELY(Options::Get().gc_stress > 0 || Options::Get().gc_verify)) return nullptr;
    uint8_t* cur = fast_alloc_.cursor;
    uint8_t* next = cur + sizeof(JSObject);
    if (AETHER_UNLIKELY(!cur || next > fast_alloc_.limit || fast_alloc_.young_count >= fast_alloc_.young_cap)) {
        return nullptr;
    }
    fast_alloc_.cursor = next;
    std::memcpy(cur, &fast_alloc_.jsobj_vptr, sizeof(uint64_t));
    *reinterpret_cast<Shape**>(cur + 8) = root_shape;
    std::memcpy(cur + 16, &fast_alloc_.jsobj_meta_packed, sizeof(uint64_t));
    *reinterpret_cast<JSObject**>(cur + 24) = proto;
    const uint64_t empty_raw = TaggedValue::Empty().RawBits();
    std::memcpy(cur + 32, &empty_raw, sizeof(uint64_t));
    std::memcpy(cur + 40, &empty_raw, sizeof(uint64_t));
    *reinterpret_cast<uintptr_t*>(cur + 48) = 0;
    ImmixBlock* blk = ImmixBlock::BlockFor(cur);
    blk->state = BlockState::Recyclable;
    blk->SetObjectStart(cur);
    auto* obj = reinterpret_cast<JSObject*>(cur);
    fast_alloc_.young_buf[fast_alloc_.young_count++] = obj;
    return obj;
}

FixedArray* IsolateHeap::TryFastAllocFixedArray(uint32_t length, uint32_t capacity, TaggedValue init) noexcept {
    if (AETHER_UNLIKELY(capacity != 4 || length > capacity ||
                        Options::Get().gc_stress > 0 || Options::Get().gc_verify)) {
        return nullptr;
    }
    constexpr size_t bytes = FixedArray::ComputeAllocationSize(4);
    uint8_t* cur = fast_alloc_.cursor;
    uint8_t* next = cur + bytes;
    if (AETHER_UNLIKELY(!cur || next > fast_alloc_.limit || fast_alloc_.young_count >= fast_alloc_.young_cap)) {
        return nullptr;
    }
    fast_alloc_.cursor = next;
    std::memcpy(cur, &fast_alloc_.fixed_arr_vptr, sizeof(uint64_t));
    *reinterpret_cast<Shape**>(cur + 8) = nullptr;
    std::memcpy(cur + 16, &fast_alloc_.fixed_arr_meta4, sizeof(uint64_t));
    uint64_t lc = (static_cast<uint64_t>(capacity) << 32) | static_cast<uint64_t>(length);
    std::memcpy(cur + sizeof(HeapObject), &lc, sizeof(uint64_t));
    auto* elems = reinterpret_cast<TaggedValue*>(cur + FixedArray::kHeaderSize);
    for (uint32_t i = 0; i < capacity; ++i) elems[i] = init;
    ImmixBlock* blk = ImmixBlock::BlockFor(cur);
    blk->state = BlockState::Recyclable;
    blk->SetObjectStart(cur);
    auto* fa = reinterpret_cast<FixedArray*>(cur);
    fast_alloc_.young_buf[fast_alloc_.young_count++] = fa;
    return fa;
}

JSString* IsolateHeap::TryFastAllocJSStringAscii(const char* ascii, uint32_t length) noexcept {
    if (AETHER_UNLIKELY(!ascii || length == 0 || length > 63 ||
                        Options::Get().gc_stress > 0 || Options::Get().gc_verify)) {
        return nullptr;
    }
    const size_t ba_bytes = ByteArray::ComputeAllocationSize(length + 1);
    constexpr size_t str_bytes = (sizeof(JSString) + kObjectAlignment - 1) & ~(kObjectAlignment - 1);
    const size_t total_bytes = ba_bytes + str_bytes;
    uint8_t* cur = fast_alloc_.cursor;
    uint8_t* next = cur + total_bytes;
    if (AETHER_UNLIKELY(!cur || next > fast_alloc_.limit || fast_alloc_.young_count + 2 > fast_alloc_.young_cap)) {
        return nullptr;
    }
    fast_alloc_.cursor = next;
    uint8_t* ba_mem = cur;
    uint8_t* str_mem = cur + ba_bytes;
    auto* ba = new (ba_mem) ByteArray(length + 1);
    ba->SetAllocatedSize(static_cast<uint32_t>(ba_bytes));
    ba->SetCharged(true);
    std::memcpy(ba->data(), ascii, length);
    ba->data()[length] = '\0';
    uint32_t h = 2166136261u;
    const auto* p = reinterpret_cast<const uint8_t*>(ascii);
    for (uint32_t i = 0; i < length; ++i) {
        h ^= p[i];
        h *= 16777619u;
    }
    auto* s = new (str_mem) JSString(ba, length, h);
    s->SetAllocatedSize(static_cast<uint32_t>(str_bytes));
    s->SetCharged(true);
    ImmixBlock* blk = ImmixBlock::BlockFor(cur);
    blk->state = BlockState::Recyclable;
    blk->SetObjectStart(ba_mem);
    blk->SetObjectStart(str_mem);
    fast_alloc_.young_buf[fast_alloc_.young_count++] = ba;
    fast_alloc_.young_buf[fast_alloc_.young_count++] = s;
    return s;
}

JSString* IsolateHeap::TryFastAllocJSStringCons(JSString* left, JSString* right) noexcept {
    if (AETHER_UNLIKELY(!left || !right || left->ConsDepth() >= 240 || right->ConsDepth() >= 240 ||
                        Options::Get().gc_stress > 0 || Options::Get().gc_verify)) {
        return nullptr;
    }
    constexpr size_t str_bytes = (sizeof(JSString) + kObjectAlignment - 1) & ~(kObjectAlignment - 1);
    uint8_t* cur = fast_alloc_.cursor;
    uint8_t* next = cur + str_bytes;
    if (AETHER_UNLIKELY(!cur || next > fast_alloc_.limit || fast_alloc_.young_count >= fast_alloc_.young_cap)) {
        return nullptr;
    }
    fast_alloc_.cursor = next;
    auto* s = new (cur) JSString(left, right);
    s->SetAllocatedSize(static_cast<uint32_t>(str_bytes));
    s->SetCharged(true);
    ImmixBlock* blk = ImmixBlock::BlockFor(cur);
    blk->state = BlockState::Recyclable;
    blk->SetObjectStart(cur);
    fast_alloc_.young_buf[fast_alloc_.young_count++] = s;
    return s;
}

void IsolateHeap::MinorGC() {
    AssertOwnerThread();
    if (!GCAllowed()) return;
    FlushFastAlloc();
    HeapVerifier::VerifyBeforeGC(*this);
    CollectionScope collecting(collecting_);
    auto gc_start = std::chrono::steady_clock::now();

    class MinorMarkVisitor final : public SlotVisitor {
    public:
        explicit MinorMarkVisitor(std::vector<HeapObject*>& mark_stack)
            : mark_stack_(mark_stack) {}

        void Visit(TaggedValue* slot) override {
            if (!slot) return;
            TaggedValue val = *slot;
            if (val.IsHeapObject()) {
                HeapObject* obj = val.AsHeapObject();
                if (obj && obj->IsForwarded()) {
                    obj = obj->GetForwardedAddress();
                    *slot = TaggedValue::FromHeapObject(obj);
                }
                if (obj && obj->IsYoung() && !obj->IsMarked()) {
                    obj->SetMarked(true);
                    mark_stack_.push_back(obj);
                }
            }
        }
    private:
        std::vector<HeapObject*>& mark_stack_;
    };

    MinorMarkVisitor visitor(mark_stack_);

    // 1. Visit roots
    VisitRoots(&visitor);

    // 2. Visit native stack conservatively (pinned roots)
    ScanStack([&](HeapObject* obj) {
        if (!obj) return;
        if (obj->IsForwarded()) {
            obj = obj->GetForwardedAddress();
        }
        obj->SetPinned(true);
        if (obj->IsYoung() && !obj->IsMarked()) {
            obj->SetMarked(true);
            mark_stack_.push_back(obj);
        }
    });

    // 3. Mark from Remembered Set
    for (HeapObject* old_source : remembered_set_) {
        if (old_source && old_source->IsOld()) {
            old_source->IteratePointers(&visitor);
        }
    }

    if (ConcurrentMarker::Current() && ConcurrentMarker::Current()->IsActive()) {
        for (HeapObject* old_obj : old_gen_.Objects()) {
            if (old_obj && old_obj->IsOld()) {
                old_obj->IteratePointers(&visitor);
            }
        }
    }

    // 4. Drain mark stack
    while (!mark_stack_.empty()) {
        HeapObject* obj = mark_stack_.back();
        mark_stack_.pop_back();
        obj->IteratePointers(&visitor);
    }

    // 5. Ephemeron fixpoint for weak maps
    while (true) {
        size_t before = mark_stack_.size();
        for (HeapObject* obj : weak_containers_) {
            if (obj && obj->IsWeakMap() && (obj->IsOld() || obj->IsMarked())) {
                static_cast<JSWeakMap*>(obj)->TraceEphemerons(
                    [](HeapObject* key) { return key && (key->IsOld() || key->IsMarked()); },
                    &visitor);
            }
        }
        while (!mark_stack_.empty()) {
            HeapObject* obj = mark_stack_.back();
            mark_stack_.pop_back();
            obj->IteratePointers(&visitor);
        }
        if (mark_stack_.size() == before) break;
    }

    // 6. Process weak references
    std::vector<HeapObject*> live_weak_containers;
    live_weak_containers.reserve(weak_containers_.size());
    for (HeapObject* obj : weak_containers_) {
        if (!obj) continue;
        bool is_container_alive = obj->IsOld() || obj->IsMarked();
        if (!is_container_alive) {
            continue;
        }
        live_weak_containers.push_back(obj);
        if (obj->IsWeakRef()) {
            auto* weak = static_cast<JSWeakRef*>(obj);
            if (weak->Target() && weak->Target()->IsYoung() && !weak->Target()->IsMarked()) {
                weak->SetTarget(nullptr);
            }
        } else if (obj->IsWeakMap()) {
            static_cast<JSWeakMap*>(obj)->PruneDeadKeys([](HeapObject* key) {
                return key && (key->IsOld() || key->IsMarked());
            });
        } else if (obj->IsWeakSet()) {
            static_cast<JSWeakSet*>(obj)->PruneDeadEntries([](HeapObject* val) {
                return val && (val->IsOld() || val->IsMarked());
            });
        } else if (obj->IsFinalizationRegistry()) {
            static_cast<JSFinalizationRegistry*>(obj)->ProcessWeakTargets(
                [](HeapObject* target) -> HeapObject* {
                    if (!target) return nullptr;
                    if (target->IsOld() || target->IsMarked()) return target;
                    return nullptr;
                },
                [this](TaggedValue callback, TaggedValue held) {
                    finalizers_.push_back({callback, held});
                });
        }
    }
    weak_containers_.swap(live_weak_containers);

    // 7. Sweep and promote in Immix
    size_t allocated_before = young_bytes_allocated_;
    size_t surviving_bytes = 0;
    size_t released_bytes = 0;
    std::vector<HeapObject*> surviving_young;
    surviving_young.reserve(std::min<size_t>(young_objects_.size(), 1024));
    std::vector<HeapObject*> newly_tenured;
    std::vector<ImmixBlock*> minor_dirty_blocks;
    constexpr uint16_t kBlockFlagMinorDirty = 1 << 2;

    for (HeapObject* obj : young_objects_) {
        if (!obj) continue;
        if (obj->IsMarked()) {
            // Survivor!
            size_t bytes = obj->GetAllocatedSize();
            if (bytes == 0) bytes = sizeof(HeapObject);
            surviving_bytes += bytes;
            obj->IncrementAge();
            obj->SetMarked(false);
            obj->SetPinned(false);
            if (obj->GetAge() >= kTenuringAgeThreshold) {
                obj->SetOld(true);
                newly_tenured.push_back(obj);
                old_bytes_allocated_ += bytes;
            } else {
                surviving_young.push_back(obj);
            }

            // Valid young_objects_ entry: either a large object or inside a committed ImmixBlock.
            if (bytes <= kLargeObjectThreshold || !old_gen_.IsLargeObject(obj)) {
                ImmixBlock* block = ImmixBlock::BlockFor(obj);
                size_t start_line = block->LineFor(obj);
                size_t end_line = block->LineFor(reinterpret_cast<const uint8_t*>(obj) + bytes - 1);
                for (size_t l = start_line; l <= end_line && l < kLinesPerBlock; ++l) {
                    block->line_marks[l] = 1;
                }
            }
        } else {
            // Dead young object: reclaim in-place
            size_t bytes = obj->GetAllocatedSize();
            const bool was_charged = obj->IsCharged();
            obj->~HeapObject();
            if (bytes <= kLargeObjectThreshold || !old_gen_.IsLargeObject(obj)) {
                ImmixBlock* block = ImmixBlock::BlockFor(obj);
                block->ClearObjectStart(obj);
                if (!(block->flags & kBlockFlagMinorDirty)) {
                    block->flags |= kBlockFlagMinorDirty;
                    minor_dirty_blocks.push_back(block);
                }
                if (Options::Get().gc_verify) {
                    std::memset(static_cast<void*>(obj), kNurseryPoisonByte, bytes);
                }
            } else {
                old_gen_.FreeLarge(LargeObjectHeader::FromObject(obj));
            }
            if (was_charged) released_bytes += bytes;
        }
    }
    if (released_bytes > 0 && budget_) {
        budget_->ReleaseManaged(released_bytes);
    }
    // Recycle dead lines/blocks immediately so ImmixSpace reuses nursery memory without
    // allocating new virtual pages or waiting for a stop-the-world MajorGC.
    if (!minor_dirty_blocks.empty()) {
        const bool poison = Options::Get().gc_verify;
        for (ImmixBlock* block : minor_dirty_blocks) {
            block->flags &= ~kBlockFlagMinorDirty;
            // Never alter line_marks/line_allocated on a block still awaiting lazy MajorGC sweep.
            if (block->flags & ImmixBlock::kBlockFlagNeedsSweep) continue;
            bool has_any_obj = false;
            constexpr size_t kStartWord = (kHeaderSize >> 6) / sizeof(uint64_t);
            constexpr size_t kEndWord = kObjectStartBitmapSize / sizeof(uint64_t);
            const auto* words = reinterpret_cast<const uint64_t*>(block->object_starts);
            for (size_t w = kStartWord; w < kEndWord; ++w) {
                if (words[w] != 0) { has_any_obj = true; break; }
            }
            if (!has_any_obj) {
                if (poison) {
                    std::memset(block->payload, kNurseryPoisonByte, kPayloadSize);
                }
                block->line_allocated.reset();
                for (size_t l = 0; l < kHeaderLines; ++l) block->line_allocated.set(l);
                std::memset(block->line_marks, 0, sizeof(block->line_marks));
                block->flags &= ~ImmixBlock::kBlockFlagNeedsSweep;
                block->live_lines_count = 0;
                block->state = BlockState::Free;
                block->cursor_offset = static_cast<uint32_t>(kHeaderSize);
                block->limit_offset = static_cast<uint32_t>(kImmixBlockSize);
            } else {
                std::memset(block->line_marks, 0, sizeof(block->line_marks));
                block->ForEachObject([&](HeapObject* live_obj) {
                    size_t sz = live_obj->GetAllocatedSize();
                    if (sz == 0) sz = sizeof(HeapObject);
                    size_t s_line = block->LineFor(live_obj);
                    size_t e_line = block->LineFor(reinterpret_cast<const uint8_t*>(live_obj) + sz - 1);
                    for (size_t l = s_line; l <= e_line && l < kLinesPerBlock; ++l) {
                        block->line_marks[l] = 1;
                    }
                });
                size_t live_lines = 0;
                bool freed_any = false;
                for (size_t l = kHeaderLines; l < kLinesPerBlock; ++l) {
                    if (block->line_allocated.test(l)) {
                        if (block->line_marks[l]) {
                            ++live_lines;
                        } else {
                            if (poison) {
                                std::memset(block->AddressForLine(l), kNurseryPoisonByte, kImmixLineSize);
                            }
                            block->line_allocated.reset(l);
                            freed_any = true;
                        }
                    }
                }
                std::memset(block->line_marks, 0, sizeof(block->line_marks));
                block->live_lines_count = static_cast<uint8_t>(live_lines);
                if (freed_any) {
                    block->state = BlockState::Recyclable;
                    block->cursor_offset = static_cast<uint32_t>(kHeaderSize);
                    block->limit_offset = static_cast<uint32_t>(kHeaderSize);
                }
            }
        }
        old_gen_.ResetActiveBlock();
    }
    young_objects_.swap(surviving_young);
    young_bytes_allocated_ = 0;

    // Adaptive young budget adjustment based on survival rate
    if (allocated_before > 0) {
        double survival_rate = static_cast<double>(surviving_bytes) / allocated_before;
        if (survival_rate > 0.6) {
            young_budget_ = std::min(max_young_budget_, static_cast<size_t>(young_budget_ * 1.5));
        } else if (survival_rate < 0.2) {
            young_budget_ = std::max(min_young_budget_, static_cast<size_t>(young_budget_ * 0.8));
        }
    }

    const bool budget_pressure = (HeapBudget() > 0 && TotalAllocatedBytes() >= HeapBudget() * 75 / 100);
    if (old_bytes_allocated_ >= old_gen_growth_threshold_ || budget_pressure) {
        RequestSafepoint();
    }

    // Check newly tenured objects: if they reference young objects, add to remembered set
    for (HeapObject* obj : newly_tenured) {
        bool points_to_young = false;
        LambdaSlotVisitor check_young([&](TaggedValue* s) {
            if (s && s->IsHeapObject() && s->AsHeapObject()->IsYoung()) {
                points_to_young = true;
            }
        });
        obj->IteratePointers(&check_young);
        if (points_to_young && !obj->IsRemembered()) {
            obj->SetRemembered(true);
            remembered_set_.push_back(obj);
            card_table_.MarkCard(obj);
        }
    }

    // 8. Prune remembered set: retain only old objects that still point to young objects
    std::vector<HeapObject*> active_remembered;
    for (HeapObject* old_source : remembered_set_) {
        if (!old_source || !old_source->IsOld()) continue;
        bool still_points_to_young = false;
        LambdaSlotVisitor check_visitor([&](TaggedValue* slot) {
            if (slot && slot->IsHeapObject() && slot->AsHeapObject()->IsYoung()) {
                still_points_to_young = true;
            }
        });
        old_source->IteratePointers(&check_visitor);
        if (still_points_to_young) {
            active_remembered.push_back(old_source);
        } else {
            old_source->SetRemembered(false);
            card_table_.ClearCard(old_source);
        }
    }
    remembered_set_.swap(active_remembered);

    ++minor_gc_count_;

    if (Options::Get().gc_verify_barrier || Options::Get().gc_verify) {
        VerifyBarrierInvariant();
    }

    HeapVerifier::VerifyAfterGC(*this);

    if (Options::Get().trace_gc) {
        auto gc_end = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(gc_end - gc_start).count();
        std::cout << "[GC] MinorGC #" << minor_gc_count_ << " completed in " << ms
                  << "ms: live young=" << young_objects_.size() << ", remembered=" << remembered_set_.size() << std::endl;
    }
}

void IsolateHeap::VerifyBarrierInvariant() {
    for (HeapObject* old_obj : old_gen_.Objects()) {
        if (!old_obj || !old_obj->IsOld()) continue;
        LambdaSlotVisitor check_visitor([&](TaggedValue* slot) {
            if (slot && slot->IsHeapObject()) {
                HeapObject* child = slot->AsHeapObject();
                if (child && child->IsYoung()) {
                    if (!old_obj->IsRemembered()) {
                        throw std::runtime_error(
                            "Barrier Invariant Violation: Old object at " +
                            std::to_string(reinterpret_cast<uintptr_t>(old_obj)) +
                            " points to young object at " +
                            std::to_string(reinterpret_cast<uintptr_t>(child)) +
                            " but is not in the remembered set!");
                    }
                }
            }
        });
        old_obj->IteratePointers(&check_visitor);
    }
}

void IsolateHeap::NotifyConcurrentWrite(HeapObject* source, TaggedValue value) noexcept {
    if (concurrent_marker_ && concurrent_marker_->IsActive()) {
        concurrent_marker_->NotifyWrite(source, value);
    }
}

ConcurrentMarker* IsolateHeap::GetConcurrentMarker() noexcept {
    return concurrent_marker_.get();
}

void IsolateHeap::StartConcurrentMark() {
    AssertOwnerThread();
    if (GCAllowed() && concurrent_marker_) concurrent_marker_->Start({});
}

void IsolateHeap::FinalizeConcurrentGC() {
    AssertOwnerThread();
    if (!GCAllowed()) return;
    // A fresh STW trace sees the current graph, not an obsolete snapshot.
    MajorGC();
    if (concurrent_marker_) concurrent_marker_->Stop();
}

namespace {
bool CanEvacuate(const HeapObject* obj) noexcept {
    if (!obj || obj->IsPinned() || obj->IsStable() || obj->IsForwarded()) return false;
    switch (obj->GetType()) {
        case HeapObjectType::String:
        case HeapObjectType::ByteArray:
        case HeapObjectType::FixedArray:
        case HeapObjectType::JSArray:
        case HeapObjectType::JSMap:
        case HeapObjectType::JSSet:
        case HeapObjectType::LexicalEnvironment:
            return true;
        case HeapObjectType::JSObject:
            return obj->GetAllocatedSize() == 0 || obj->GetAllocatedSize() == sizeof(JSObject);
        default:
            return false;
    }
}
} // namespace

void IsolateHeap::Defragment(const std::vector<ImmixBlock*>& candidates, std::vector<HeapObject*>& live) {
    if (candidates.empty()) return;

    struct EvacuatedPair {
        HeapObject* old_obj;
        HeapObject* new_obj;
        ImmixBlock* old_block;
    };
    std::vector<EvacuatedPair> evacuated;

    // Phase 1: Evacuate unpinned, relocatable objects from candidate blocks
    for (auto* block : candidates) {
        block->ForEachObject([&](HeapObject* obj) {
            if (!obj->IsMarked()) return;
            if (!CanEvacuate(obj)) return;

            size_t bytes = obj->GetAllocatedSize();
            if (bytes == 0) bytes = obj->ObjectSize();
            bytes = (bytes + kObjectAlignment - 1) & ~(kObjectAlignment - 1);

            void* dst = old_gen_.AllocateForEvacuation(bytes);
            if (!dst) return;

            HeapObject* new_obj = obj->RelocateTo(dst);
            new_obj->SetMarked(true);
            new_obj->SetOld(true);
            new_obj->SetPinned(false);
            new_obj->SetAllocatedSize(static_cast<uint32_t>(bytes));
            if (obj->IsCharged()) new_obj->SetCharged(true);

            // Register new_obj in dst block
            ImmixBlock* dst_block = ImmixBlock::BlockFor(new_obj);
            dst_block->SetObjectStart(new_obj);
            size_t start_line = dst_block->LineFor(new_obj);
            size_t end_line = dst_block->LineFor(reinterpret_cast<const uint8_t*>(new_obj) + bytes - 1);
            for (size_t l = start_line; l <= end_line && l < kLinesPerBlock; ++l) {
                dst_block->line_marks[l] = 1;
                dst_block->line_allocated.set(l);
            }

            // Remove from candidate block's object starts
            block->ClearObjectStart(obj);

            // Overwrite old header with forwarding address
            obj->SetForwardedAddress(new_obj);
            evacuated.push_back({obj, new_obj, block});
        });
    }

    if (evacuated.empty()) {
        for (auto* block : candidates) {
            block->flags &= ~ImmixBlock::kBlockFlagEvacuate;
        }
        return;
    }

    // Phase 2: Pointer fixup across all roots and live heap objects
    class FixupVisitor final : public SlotVisitor {
    public:
        void Visit(TaggedValue* slot) override {
            if (!slot) return;
            if (slot->IsHeapObject()) {
                HeapObject* target = slot->AsHeapObject();
                if (target && target->IsForwarded()) {
                    *slot = TaggedValue::FromHeapObject(target->GetForwardedAddress());
                }
            }
        }
    } fixup;

    // (a) Fix roots
    VisitRoots(&fixup);

    // (b) Fix all live objects in the heap (both young and old)
    for (HeapObject* obj : live) {
        if (obj && !obj->IsForwarded()) {
            obj->IteratePointers(&fixup);
        }
    }

    // Newly evacuated objects
    for (const auto& pair : evacuated) {
        pair.new_obj->IteratePointers(&fixup);
    }

    // Large objects
    for (auto* lobj = old_gen_.large_objects_head_; lobj; lobj = lobj->next) {
        if (lobj->constructed && (lobj->marked || lobj->Object()->IsMarked())) {
            lobj->Object()->IteratePointers(&fixup);
        }
    }

    // (c) Fix containers and registries
    for (auto*& obj : remembered_set_) {
        if (obj && obj->IsForwarded()) { obj = obj->GetForwardedAddress(); card_table_.MarkCard(obj); }
    }
    for (auto*& obj : weak_containers_) { if (obj && obj->IsForwarded()) obj = obj->GetForwardedAddress(); }
    for (auto*& obj : young_objects_) { if (obj && obj->IsForwarded()) obj = obj->GetForwardedAddress(); }
    for (auto*& obj : live) { if (obj && obj->IsForwarded()) obj = obj->GetForwardedAddress(); }

    if (Realm* realm = Realm::Current()) {
        realm->UpdatePointers([](HeapObject* obj) -> HeapObject* {
            if (!obj) return nullptr;
            if (obj->IsForwarded()) return obj->GetForwardedAddress();
            return obj;
        });
    }

    WasmRegistryRelocate([this](JSObject* obj) -> JSObject* {
        if (!obj || !Contains(obj)) return obj;
        if (obj->IsForwarded()) return static_cast<JSObject*>(obj->GetForwardedAddress());
        return obj;
    });

    // Phase 3: Cleanup candidate blocks
    for (auto* block : candidates) {
        std::memset(block->line_marks, 0, sizeof(block->line_marks));
    }

    for (const auto& pair : evacuated) {
        size_t bytes = pair.old_obj->GetAllocatedSize();
        if (bytes == 0) bytes = pair.old_obj->ObjectSize();
        if (Options::Get().gc_verify) {
            std::memset(static_cast<void*>(pair.old_obj), kOldGenPoisonByte, bytes);
        }
    }

    for (auto* block : candidates) {
        block->flags &= ~ImmixBlock::kBlockFlagEvacuate;
    }
}

void IsolateHeap::MajorGC() {
    AssertOwnerThread();
    if (!GCAllowed()) return;
    FlushFastAlloc();
    HeapVerifier::VerifyBeforeGC(*this);
    CollectionScope collecting(collecting_);
    auto live = Trace({});

    // Opportunistic Immix Defragmentation (T2.3)
    auto candidates = old_gen_.SelectEvacuationCandidates();
    if (!candidates.empty()) {
        Defragment(candidates, live);
    }

    // Liveness is tracked directly in object mark bits.
    ProcessWeak(live, [&](HeapObject* obj) -> HeapObject* {
        if (!obj) return nullptr;
        if (obj->IsForwarded()) obj = obj->GetForwardedAddress();
        return (obj && obj->IsMarked()) ? obj : nullptr;
    });
    WasmRegistryPruneDead([&](JSObject* obj) {
        if (!obj || !Contains(obj)) return false;
        if (obj->IsForwarded()) obj = static_cast<JSObject*>(obj->GetForwardedAddress());
        return obj && obj->IsMarked();
    });

    PruneDeadMetadata(live);

    // In Major GC, any live young object promotes to old
    for (auto* obj : young_objects_) {
        if (obj && obj->IsMarked()) {
            obj->SetOld(true);
        }
    }
    young_objects_.clear();
    young_bytes_allocated_ = 0;

    std::vector<HeapObject*> live_weak_containers;
    for (HeapObject* obj : weak_containers_) {
        if (obj && obj->IsMarked()) {
            live_weak_containers.push_back(obj);
        }
    }
    weak_containers_.swap(live_weak_containers);

    // Clear remembered set since all live objects are now Old
    for (auto* obj : remembered_set_) {
        if (obj) obj->SetRemembered(false);
    }
    remembered_set_.clear();

    old_gen_.SweepLargeObjects();
    old_gen_.PrepareLazySweep();
    if (Options::Get().gc_verify) {
        old_gen_.EnsureAllSwept();
        old_gen_.Shrink();
    }
    old_gen_.ResetActiveBlock();
    card_table_.Clear();
    ++major_gc_count_;

    size_t post_major_live_bytes = 0;
    for (auto* obj : live) {
        if (obj) post_major_live_bytes += obj->GetAllocatedSize();
    }
    last_major_live_bytes_ = post_major_live_bytes;
    old_bytes_allocated_ = 0;
    safepoint_requested_ = false;

    // Major GC threshold: 1.5-2x over post-last-major live size (min 32 MB)
    size_t target_threshold = std::max(kMinMajorGCThreshold, static_cast<size_t>(last_major_live_bytes_ * 1.75));
    if (budget_->TotalLimit() > 0 && target_threshold > budget_->TotalLimit()) {
        target_threshold = std::max<size_t>(1024, budget_->TotalLimit() * 75 / 100);
    }
    old_gen_growth_threshold_ = target_threshold;

    HeapVerifier::VerifyAfterGC(*this);
    if (Options::Get().trace_gc) {
        std::cout << "[GC] MajorGC #" << major_gc_count_ << ": live=" << live.size() << " objects, usage=" << (budget_->ChargedBytes() / 1024) << "KB"
                  << ", frag=" << FragmentationRatio() << "x" << std::endl;
    }
}

void IsolateHeap::Shrink() {
    old_gen_.EnsureAllSwept();
    old_gen_.Shrink();
}

void IsolateHeap::PruneDeadMetadata(const std::vector<HeapObject*>& live) {
    Aether_JIT_ClearGlobalICTable();
    std::unordered_set<Shape*> live_shapes;
    if (Realm* realm = Realm::Current()) {
        if (Shape* root = realm->GetRootShape()) {
            live_shapes.insert(root);
        }
    }
    if (Interpreter* interp = Interpreter::Current()) {
        if (Shape* root = interp->GetRootShape()) {
            live_shapes.insert(root);
        }
    }
    for (HeapObject* obj : live) {
        if (!obj) continue;
        if (obj->IsForwarded()) obj = obj->GetForwardedAddress();
        Shape* s = obj->GetShape();
        while (s && live_shapes.insert(s).second) {
            s = s->Parent();
        }
    }

    if (Realm* realm = Realm::Current()) {
        if (Shape* root = realm->GetRootShape()) {
            root->PruneDeadTransitions(live_shapes);
        }
    }
    if (Interpreter* interp = Interpreter::Current()) {
        if (Shape* root = interp->GetRootShape()) {
            root->PruneDeadTransitions(live_shapes);
        }
    }

    std::unordered_set<const BytecodeArray*> active_bytecodes;
    std::unordered_set<const BytecodeArray*> live_bytecodes;
    if (Interpreter* interp = Interpreter::Current()) {
        interp->GetFeedbackVector().PruneDeadShapes(live_shapes);
        for (ExecutionFrame* f = interp->GetCurrentFrame(); f; f = f->GetPrevFrame()) {
            active_bytecodes.insert(&f->GetBytecode());
            live_bytecodes.insert(&f->GetBytecode());
            const_cast<BytecodeArray&>(f->GetBytecode()).GetFeedbackVector().PruneDeadShapes(live_shapes);
        }
    }

    for (HeapObject* obj : live) {
        if (!obj) continue;
        if (obj->IsForwarded()) obj = obj->GetForwardedAddress();
        if (obj->IsUserFunction()) {
            auto* fn = static_cast<JSFunction*>(obj);
            if (const BytecodeArray* bc = fn->GetBytecode()) {
                live_bytecodes.insert(bc);
            }
        }
    }

    for (const BytecodeArray* bc : live_bytecodes) {
        bc->PruneDeadCallICs(live_bytecodes);
    }

    for (HeapObject* obj : live) {
        if (!obj) continue;
        if (obj->IsForwarded()) obj = obj->GetForwardedAddress();
        if (obj->IsUserFunction()) {
            auto* fn = static_cast<JSFunction*>(obj);
            if (const BytecodeArray* bc = fn->GetBytecode()) {
                const_cast<BytecodeArray*>(bc)->GetFeedbackVector().PruneDeadShapes(live_shapes);

                if (active_bytecodes.find(bc) == active_bytecodes.end()) {
                    if (bc->GetTier1Code() || bc->GetTier2Code()) {
                        if (bc->InvocationCount() == 0 && Aether_GetActiveJITCallDepth() == 0) {
                            bc->FlushJITCode();
                        } else {
                            const_cast<BytecodeArray*>(bc)->ResetInvocationCount();
                        }
                    }
                }
            }
        }
    }
}

bool IsolateHeap::CollectAtSafepoint() {
    AssertOwnerThread();
    if (!GCAllowed()) return false;
    safepoint_requested_ = false;
    const bool budget_pressure = (HeapBudget() > 0 && TotalAllocatedBytes() >= HeapBudget() * 75 / 100);
    if (budget_pressure || old_bytes_allocated_ >= old_gen_growth_threshold_ || young_objects_.empty()) {
        MajorGC();
    } else {
        MinorGC();
        if ((budget_->TotalLimit() > 0 && (minor_gc_count_ % 10) == 0) || (minor_gc_count_ % 50) == 0) {
            MajorGC();
        }
    }
    return true;
}

size_t IsolateHeap::MarkFromRoots(const std::vector<HeapObject*>& roots, bool process_weak) {
    AssertOwnerThread();
    if (!GCAllowed()) throw std::logic_error("Marking inside NoGCScope");
    CollectionScope collecting(collecting_);
    auto live = Trace(roots);
    if (process_weak) {
        ProcessWeak(live, [&](HeapObject* obj) -> HeapObject* {
            return (obj && obj->IsMarked()) ? obj : nullptr;
        });
    }
    return live.size();
}

bool IsolateHeap::Contains(const void* ptr) const noexcept {
    if (!ptr) return false;
    uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    if (addr >= nursery_.FromSpaceStart() && addr < nursery_.FromSpaceLimit()) {
        return true;
    }
    if (addr >= nursery_.ToSpaceStart() && addr < nursery_.ToSpaceLimit()) {
        return true;
    }
    return old_gen_.Contains(ptr);
}

bool IsolateHeap::IsValidObjectStart(const void* ptr) const noexcept {
    return old_gen_.IsValidObjectStart(ptr);
}

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 4611)
#endif
AETHER_NOINLINE
static void CaptureRegisters(jmp_buf env) {
    setjmp(env);
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

AETHER_NOINLINE
AETHER_NO_SANITIZE_ADDRESS
void IsolateHeap::ScanStack(const std::function<void(HeapObject*)>& on_root) {
    AssertOwnerThread();
    if (!stack_base_) return;
    void* base_ptr = stack_base_;

    jmp_buf jmp_buffer;
    CaptureRegisters(jmp_buffer);

#if defined(_WIN32) && defined(_M_X64)
    CONTEXT win_context;
    RtlCaptureContext(&win_context);
#endif

    uintptr_t sp = reinterpret_cast<uintptr_t>(GetCurrentStackPointer()) & ~(sizeof(void*) - 1);
    uintptr_t base = reinterpret_cast<uintptr_t>(base_ptr);

    // Stacks grow downward on all supported targets (x86-64, ARM64):
    // stack_base_ (caller) must be greater than current sp (callee).
    if (sp >= base) {
        return;
    }

    constexpr size_t kMaxScanWords = (8 * 1024 * 1024) / sizeof(uintptr_t);
    if ((base - sp) / sizeof(uintptr_t) > kMaxScanWords) {
        return;
    }

#if defined(AETHER_HAS_ASAN_INTERFACE)
    void* fake_stack = __asan_get_current_fake_stack();
#endif

    auto* current = reinterpret_cast<uintptr_t*>(sp);
    auto* limit   = reinterpret_cast<uintptr_t*>(base);

    while (current < limit) {
        uintptr_t word = *current++;

        // 1. Check if word is a raw pointer to a valid HeapObject start
        if (word != 0 && (word & (kObjectAlignment - 1)) == 0) {
            void* raw_ptr = reinterpret_cast<void*>(word);
            if (IsValidObjectStart(raw_ptr)) {
                on_root(static_cast<HeapObject*>(raw_ptr));
                continue;
            }
        }

        // 2. Check if word is a TaggedValue holding a HeapObject
        if ((word & TaggedValue::kTagMask) == TaggedValue::kTagHeapObject) {
            uintptr_t payload = word & TaggedValue::kPayloadMask;
            if (payload != 0 && (payload & (kObjectAlignment - 1)) == 0) {
                void* tagged_ptr = reinterpret_cast<void*>(payload);
                if (IsValidObjectStart(tagged_ptr)) {
                    on_root(static_cast<HeapObject*>(tagged_ptr));
                }
            }
        }

#if defined(AETHER_HAS_ASAN_INTERFACE)
        if (fake_stack != nullptr && word != 0) {
            void* beg = nullptr;
            void* end = nullptr;
            void* real_frame = __asan_addr_is_in_fake_stack(fake_stack, reinterpret_cast<void*>(word), &beg, &end);
            if (real_frame != nullptr && beg != nullptr && end != nullptr && beg < end) {
                auto* f_cur = reinterpret_cast<uintptr_t*>(beg);
                auto* f_lim = reinterpret_cast<uintptr_t*>(end);
                while (f_cur < f_lim) {
                    uintptr_t f_word = *f_cur++;
                    if (f_word != 0 && (f_word & (kObjectAlignment - 1)) == 0) {
                        void* r_ptr = reinterpret_cast<void*>(f_word);
                        if (IsValidObjectStart(r_ptr)) {
                            on_root(static_cast<HeapObject*>(r_ptr));
                            continue;
                        }
                    }
                    if ((f_word & TaggedValue::kTagMask) == TaggedValue::kTagHeapObject) {
                        uintptr_t f_payload = f_word & TaggedValue::kPayloadMask;
                        if (f_payload != 0 && (f_payload & (kObjectAlignment - 1)) == 0) {
                            void* t_ptr = reinterpret_cast<void*>(f_payload);
                            if (IsValidObjectStart(t_ptr)) {
                                on_root(static_cast<HeapObject*>(t_ptr));
                            }
                        }
                    }
                }
            }
        }
#endif
    }
}

size_t IsolateHeap::DrainFinalizationQueue(const std::function<void(TaggedValue, TaggedValue)>& sink) {
    AssertOwnerThread();
    if (collecting_ || draining_finalizers_ || !sink) return 0;
    CollectionScope draining(draining_finalizers_);
    const size_t count = finalizers_.size();
    for (size_t i = 0; i < count; ++i) {
        // Pop before invoking so a throwing sink cannot deliver a callback
        // twice. Scope roots protect both values across nested GC/callbacks.
        HandleScope roots(*this);
        auto callback = roots.CreateHandle(finalizers_.front().callback);
        auto held = roots.CreateHandle(finalizers_.front().held_value);
        finalizers_.pop_front();
        NoGCScope native_temporaries(*this);
        sink(callback.GetTagged(), held.GetTagged());
    }
    return count;
}

} // namespace aether
