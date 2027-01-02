#ifndef AETHER_HEAP_OBJECT_H
#define AETHER_HEAP_OBJECT_H

#include "aether/common.h"
#include "aether/memory_budget.h"
#include "aether/value.h"
#include "aether/shape.h"
#include <string>
#include <string_view>
#include <vector>
#include <functional>
#include <unordered_set>
#include <unordered_map>
#include <new>
#include <utility>
#include <atomic>
#include <algorithm>
#include <limits>

namespace aether {

class HeapObject;
void RecordWriteBarrier(HeapObject* source, TaggedValue value);

class SlotVisitor {
public:
    virtual ~SlotVisitor() = default;
    virtual void Visit(TaggedValue* slot) = 0;
    AETHER_ALWAYS_INLINE void Visit(TaggedValue& slot) { Visit(&slot); }
};

template <typename F>
class LambdaSlotVisitor final : public SlotVisitor {
public:
    explicit LambdaSlotVisitor(F fn) : fn_(std::move(fn)) {}

    void Visit(TaggedValue* slot) override {
        if (!slot) return;
        if constexpr (std::is_invocable_v<F, TaggedValue*>) {
            fn_(slot);
        } else {
            fn_(*slot);
        }
    }

private:
    F fn_;
};

template <typename F>
inline LambdaSlotVisitor<std::decay_t<F>> MakeSlotVisitor(F&& fn) {
    return LambdaSlotVisitor<std::decay_t<F>>(std::forward<F>(fn));
}

namespace detail {

inline size_t StringStorageBytes(const std::string& value) noexcept {
    // Small-string storage is part of sizeof(std::string), not external memory.
    const auto data = reinterpret_cast<uintptr_t>(value.data());
    const auto object = reinterpret_cast<uintptr_t>(&value);
    return data >= object && data < object + sizeof(value) ? 0 : value.capacity() + 1;
}

inline std::string ChargedString(std::string_view value, MemoryCharge& charge) {
    CheckedStringLength(value.size());
    // Preflight the copy plus initial string growth/rounding slack, then settle
    // to actual external capacity (including the terminating byte).
    std::string result;
    charge.Resize(value.size() <= result.capacity() ? 0 : value.size() + result.capacity() + 1);
    result.assign(value);
    charge.Resize(StringStorageBytes(result));
    return result;
}

template <typename T>
void ReserveStorage(std::vector<T>& values, MemoryCharge& charge,
                    size_t required, size_t limit = kMaxArrayLength) {
    if (required > limit) throw std::length_error("collection size limit exceeded");
    if (required <= values.capacity()) return;
    const size_t old_bytes = charge.Bytes();
    const size_t capacity = values.capacity();
    const size_t grown = capacity > limit / 2 ? limit : std::max<size_t>(capacity * 2, 4);
    const size_t target = std::min(limit, std::max(required, grown));
    const size_t new_bytes = CheckedStorageBytes(target, sizeof(T));
    if (new_bytes > std::numeric_limits<size_t>::max() - old_bytes) {
        throw std::length_error("collection storage overflow");
    }
    charge.Resize(old_bytes + new_bytes);
    try {
        std::vector<T> replacement;
        replacement.reserve(target);
        const size_t actual = CheckedStorageBytes(replacement.capacity(), sizeof(T));
        if (actual > std::numeric_limits<size_t>::max() - old_bytes) {
            throw std::length_error("collection storage overflow");
        }
        charge.Resize(old_bytes + actual);
        // Reserve and budget failure happen before touching existing elements.
        // All callers use nothrow movable values.
        static_assert(std::is_nothrow_move_constructible_v<T>);
        replacement.insert(replacement.end(), std::make_move_iterator(values.begin()),
                           std::make_move_iterator(values.end()));
        values.swap(replacement);
    } catch (...) {
        charge.Resize(old_bytes);
        throw;
    }
    charge.Resize(CheckedStorageBytes(values.capacity(), sizeof(T)));
}

// STL containers request their node/bucket/character storage through this
// allocator, so accounting follows actual allocations, including rehash peaks.
// Rebinds share a charge captured when the owning container is constructed.
template <typename T>
class StorageAllocator {
public:
    using value_type = T;
    using propagate_on_container_move_assignment = std::true_type;
    using propagate_on_container_swap = std::true_type;
    StorageAllocator() : charge_(std::make_shared<MemoryCharge>()) {}
    StorageAllocator(const StorageAllocator&) noexcept = default;
    StorageAllocator& operator=(const StorageAllocator&) noexcept = default;
    // A moved-from container can still own allocator-backed bookkeeping (in
    // particular MSVC's debug string proxy). Moving an allocator must preserve
    // its ability to free that storage through the original budget owner.
    StorageAllocator(StorageAllocator&& other) noexcept : charge_(other.charge_) {}
    StorageAllocator& operator=(StorageAllocator&& other) noexcept {
        charge_ = other.charge_;
        return *this;
    }
    template <typename U>
    StorageAllocator(const StorageAllocator<U>& other) noexcept : charge_(other.charge_) {}

    T* allocate(size_t count) {
        if (!charge_) charge_ = std::make_shared<MemoryCharge>();
        const size_t bytes = CheckedStorageBytes(count, sizeof(T));
        const size_t old = charge_->Bytes();
        if (bytes > std::numeric_limits<size_t>::max() - old) {
            throw std::length_error("property storage overflow");
        }
        charge_->Resize(old + bytes);
        try { return std::allocator<T>{}.allocate(count); }
        catch (...) { charge_->Resize(old); throw; }
    }
    void deallocate(T* pointer, size_t count) noexcept {
        std::allocator<T>{}.deallocate(pointer, count);
        if (!charge_) return;
        const size_t bytes = count * sizeof(T);
        const size_t current = charge_->Bytes();
        charge_->Resize(current >= bytes ? current - bytes : 0);
    }
    template <typename U>
    bool operator==(const StorageAllocator<U>& other) const noexcept {
        return charge_ == other.charge_;
    }
private:
    template <typename> friend class StorageAllocator;
    std::shared_ptr<MemoryCharge> charge_;
};

using PropertyKey = std::basic_string<char, std::char_traits<char>, StorageAllocator<char>>;
inline PropertyKey MakePropertyKey(std::string_view key, const StorageAllocator<char>& allocator) {
    if (key.size() > kMaxStringLength) throw std::length_error("property key is too long");
    return PropertyKey(key, allocator);
}
struct PropertyHash {
    using is_transparent = void;
    size_t operator()(std::string_view key) const noexcept {
        return std::hash<std::string_view>{}(key);
    }
};
struct PropertyEqual {
    using is_transparent = void;
    bool operator()(std::string_view lhs, std::string_view rhs) const noexcept { return lhs == rhs; }
};

// MSVC unordered containers allocate an empty sentinel even in their move
// constructor. Move the container itself by pointer so GC relocation is
// allocation-free and cannot consume a second charge or throw under pressure.
template <typename Container>
class PropertyStorage {
public:
    PropertyStorage() : container_charge_(sizeof(Container)), storage_(std::make_unique<Container>()) {}
    PropertyStorage(PropertyStorage&&) noexcept = default;
    PropertyStorage& operator=(PropertyStorage&&) noexcept = default;
    auto begin() { return storage_->begin(); }
    auto end() { return storage_->end(); }
    auto begin() const { return storage_->cbegin(); }
    auto end() const { return storage_->cend(); }
    size_t size() const noexcept { return storage_->size(); }
    template <typename Key> auto find(const Key& key) { return storage_->find(key); }
    template <typename Key> auto find(const Key& key) const { return std::as_const(*storage_).find(key); }
    template <typename Key> auto count(const Key& key) const { return storage_->count(key); }
    template <typename Key> bool contains(const Key& key) const { return storage_->contains(key); }
    template <typename... Args> auto insert(Args&&... args) { return storage_->insert(std::forward<Args>(args)...); }
    template <typename... Args> auto erase(Args&&... args) { return storage_->erase(std::forward<Args>(args)...); }
    template <typename... Args> auto try_emplace(Args&&... args) { return storage_->try_emplace(std::forward<Args>(args)...); }
    template <typename... Args> auto insert_or_assign(Args&&... args) { return storage_->insert_or_assign(std::forward<Args>(args)...); }
    const Container& Get() const noexcept { return *storage_; }
private:
    MemoryCharge container_charge_;
    std::unique_ptr<Container> storage_;
};

template <typename T>
using PropertyMap = PropertyStorage<std::unordered_map<PropertyKey, T, PropertyHash, PropertyEqual,
    StorageAllocator<std::pair<const PropertyKey, T>>>>;
using PropertySet = PropertyStorage<std::unordered_set<PropertyKey, PropertyHash, PropertyEqual,
    StorageAllocator<PropertyKey>>>;

} // namespace detail

enum class HeapObjectType : uint16_t {
    Shape       = 0x01,
    String      = 0x02,
    Symbol      = 0x03,
    JSObject    = 0x04,
    JSArray     = 0x05,
    JSFunction        = 0x06,
    FixedArray        = 0x07,
    JSNativeFunction  = 0x08,
    LexicalEnvironment= 0x09,
    JSError           = 0x0A,
    JSMap             = 0x0B,
    JSSet             = 0x0C,
    JSPromise         = 0x0D,
    JSRegExp          = 0x0E,
    JSArrayBuffer     = 0x0F,
    JSTypedArray      = 0x10,
    JSDataView        = 0x11,
    JSGenerator       = 0x12,
    JSProxy           = 0x13,
    JSWeakMap         = 0x14,
    JSWeakSet         = 0x15,
    JSWeakRef         = 0x16,
    JSFinalizationRegistry = 0x17,
    JSBigInt          = 0x18,
    ByteArray         = 0x19,
};

/**
 * @brief Base class for all managed garbage-collected heap objects.
 *
 * Header Layout (8 bytes):
 * - Shape* shape_ (32-bit compressed pointer in production heap)
 * - uint16_t type_ (HeapObjectType)
 * - uint16_t gc_metadata_ (mark state, age, pinned bit)
 */
class HeapObject {
public:
    HeapObject(HeapObjectType type, Shape* shape)
        : shape_(shape), type_(type), gc_metadata_(kExtensibleBit), allocated_size_(0) {}
    virtual ~HeapObject() = default;

    AETHER_ALWAYS_INLINE Shape* GetShape() const noexcept { return shape_; }
    AETHER_ALWAYS_INLINE void SetShape(Shape* shape) noexcept { shape_ = shape; }

    AETHER_ALWAYS_INLINE HeapObjectType GetType() const noexcept { return type_; }
    int32_t TypeByteOffset() const noexcept {
        return static_cast<int32_t>(reinterpret_cast<const char*>(&type_) - reinterpret_cast<const char*>(this));
    }
    int32_t ShapeByteOffset() const noexcept {
        return static_cast<int32_t>(reinterpret_cast<const char*>(&shape_) - reinterpret_cast<const char*>(this));
    }
    int32_t GCMetadataByteOffset() const noexcept {
        return static_cast<int32_t>(reinterpret_cast<const char*>(&gc_metadata_) - reinterpret_cast<const char*>(this));
    }
    AETHER_ALWAYS_INLINE bool IsJSObject() const noexcept {
        return type_ == HeapObjectType::JSObject ||
               type_ == HeapObjectType::JSArray  ||
               type_ == HeapObjectType::JSFunction ||
               type_ == HeapObjectType::JSNativeFunction ||
               type_ == HeapObjectType::JSMap    ||
               type_ == HeapObjectType::JSSet    ||
               type_ == HeapObjectType::JSPromise ||
               type_ == HeapObjectType::JSRegExp ||
               type_ == HeapObjectType::JSError  ||
               type_ == HeapObjectType::JSArrayBuffer ||
               type_ == HeapObjectType::JSTypedArray ||
               type_ == HeapObjectType::JSDataView ||
               type_ == HeapObjectType::JSGenerator ||
               type_ == HeapObjectType::JSProxy  ||
               type_ == HeapObjectType::JSWeakMap ||
               type_ == HeapObjectType::JSWeakSet ||
               type_ == HeapObjectType::JSWeakRef ||
               type_ == HeapObjectType::JSFinalizationRegistry;
    }
    AETHER_ALWAYS_INLINE bool IsECMAObject() const noexcept {
        return IsJSObject() || IsFunction();
    }
    AETHER_ALWAYS_INLINE bool IsPlainObject() const noexcept { return type_ == HeapObjectType::JSObject; }
    AETHER_ALWAYS_INLINE bool IsString() const noexcept { return type_ == HeapObjectType::String; }
    AETHER_ALWAYS_INLINE bool IsArray() const noexcept { return type_ == HeapObjectType::JSArray; }
    AETHER_ALWAYS_INLINE bool IsFunction() const noexcept { return type_ == HeapObjectType::JSFunction || type_ == HeapObjectType::JSNativeFunction; }
    AETHER_ALWAYS_INLINE bool IsUserFunction() const noexcept { return type_ == HeapObjectType::JSFunction; }
    AETHER_ALWAYS_INLINE bool IsNativeFunction() const noexcept { return type_ == HeapObjectType::JSNativeFunction; }
    AETHER_ALWAYS_INLINE bool IsEnvironment() const noexcept { return type_ == HeapObjectType::LexicalEnvironment; }
    AETHER_ALWAYS_INLINE bool IsError() const noexcept { return type_ == HeapObjectType::JSError; }
    AETHER_ALWAYS_INLINE bool IsMap() const noexcept { return type_ == HeapObjectType::JSMap; }
    AETHER_ALWAYS_INLINE bool IsSet() const noexcept { return type_ == HeapObjectType::JSSet; }
    AETHER_ALWAYS_INLINE bool IsPromise() const noexcept { return type_ == HeapObjectType::JSPromise; }
    AETHER_ALWAYS_INLINE bool IsRegExp() const noexcept { return type_ == HeapObjectType::JSRegExp; }
    AETHER_ALWAYS_INLINE bool IsArrayBuffer() const noexcept { return type_ == HeapObjectType::JSArrayBuffer; }
    AETHER_ALWAYS_INLINE bool IsTypedArray() const noexcept { return type_ == HeapObjectType::JSTypedArray; }
    AETHER_ALWAYS_INLINE bool IsDataView() const noexcept { return type_ == HeapObjectType::JSDataView; }
    AETHER_ALWAYS_INLINE bool IsSymbol() const noexcept { return type_ == HeapObjectType::Symbol; }
    AETHER_ALWAYS_INLINE bool IsGeneratorObject() const noexcept { return type_ == HeapObjectType::JSGenerator; }
    AETHER_ALWAYS_INLINE bool IsProxy() const noexcept { return type_ == HeapObjectType::JSProxy; }
    AETHER_ALWAYS_INLINE bool IsWeakMap() const noexcept { return type_ == HeapObjectType::JSWeakMap; }
    AETHER_ALWAYS_INLINE bool IsWeakSet() const noexcept { return type_ == HeapObjectType::JSWeakSet; }
    AETHER_ALWAYS_INLINE bool IsWeakRef() const noexcept { return type_ == HeapObjectType::JSWeakRef; }
    AETHER_ALWAYS_INLINE bool IsFinalizationRegistry() const noexcept { return type_ == HeapObjectType::JSFinalizationRegistry; }
    AETHER_ALWAYS_INLINE bool IsBigInt() const noexcept { return type_ == HeapObjectType::JSBigInt; }
    AETHER_ALWAYS_INLINE bool IsFixedArray() const noexcept { return type_ == HeapObjectType::FixedArray; }
    AETHER_ALWAYS_INLINE bool IsByteArray() const noexcept { return type_ == HeapObjectType::ByteArray; }

    static constexpr uint16_t kMarkBit        = 1 << 0;
    static constexpr uint16_t kForwardedBit   = 1 << 1;
    static constexpr uint16_t kOldGenBit      = 1 << 2;
    static constexpr uint16_t kRememberedBit  = 1 << 3;
    static constexpr uint16_t kPinnedBit      = 1 << 4;
    static constexpr uint16_t kChargedBit     = 1 << 5;
    static constexpr uint16_t kAgeShift       = 6;
    static constexpr uint16_t kAgeMask        = 0x03C0; // 4 bits: 6..9 (0..15)
    static constexpr uint16_t kExtensibleBit  = 1 << 10;
    static constexpr uint16_t kSealedBit      = 1 << 11;
    static constexpr uint16_t kFrozenBit      = 1 << 12;
    static constexpr uint16_t kStableBit      = 1 << 13;

    AETHER_ALWAYS_INLINE bool IsStable() const noexcept { return (gc_metadata_ & kStableBit) != 0; }
    AETHER_ALWAYS_INLINE void SetStable(bool s) noexcept {
        if (s) gc_metadata_ |= kStableBit;
        else   gc_metadata_ &= ~kStableBit;
    }

    AETHER_ALWAYS_INLINE bool IsExtensible() const noexcept { return (gc_metadata_ & kExtensibleBit) != 0; }
    AETHER_ALWAYS_INLINE void SetExtensible(bool e) noexcept {
        if (e) gc_metadata_ |= kExtensibleBit;
        else   gc_metadata_ &= ~kExtensibleBit;
    }
    AETHER_ALWAYS_INLINE void PreventExtensions() noexcept { SetExtensible(false); }

    AETHER_ALWAYS_INLINE bool IsSealed() const noexcept { return (gc_metadata_ & kSealedBit) != 0; }
    AETHER_ALWAYS_INLINE void SetSealed(bool s) noexcept {
        if (s) gc_metadata_ |= kSealedBit;
        else   gc_metadata_ &= ~kSealedBit;
    }
    AETHER_ALWAYS_INLINE void Seal() noexcept {
        SetSealed(true);
        PreventExtensions();
    }

    AETHER_ALWAYS_INLINE bool IsFrozen() const noexcept { return (gc_metadata_ & kFrozenBit) != 0; }
    AETHER_ALWAYS_INLINE void SetFrozen(bool f) noexcept {
        if (f) gc_metadata_ |= kFrozenBit;
        else   gc_metadata_ &= ~kFrozenBit;
    }
    AETHER_ALWAYS_INLINE void Freeze() noexcept {
        SetFrozen(true);
        SetSealed(true);
        PreventExtensions();
    }

    AETHER_ALWAYS_INLINE bool IsMarked() const noexcept { return (gc_metadata_ & kMarkBit) != 0; }
    AETHER_ALWAYS_INLINE void SetMarked(bool m) noexcept {
        if (m) gc_metadata_ |= kMarkBit;
        else   gc_metadata_ &= ~kMarkBit;
    }

    AETHER_ALWAYS_INLINE bool AtomicSetMarked() noexcept {
        std::atomic_ref<uint16_t> ref(gc_metadata_);
        uint16_t old_val = ref.load(std::memory_order_relaxed);
        while (!(old_val & kMarkBit)) {
            if (ref.compare_exchange_weak(old_val, static_cast<uint16_t>(old_val | kMarkBit),
                                          std::memory_order_release,
                                          std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }

    AETHER_ALWAYS_INLINE bool IsForwarded() const noexcept { return (gc_metadata_ & kForwardedBit) != 0; }
    AETHER_ALWAYS_INLINE HeapObject* GetForwardedAddress() const noexcept {
        assert(IsForwarded());
        return reinterpret_cast<HeapObject*>(shape_);
    }
    AETHER_ALWAYS_INLINE void SetForwardedAddress(HeapObject* target) noexcept {
        gc_metadata_ |= kForwardedBit;
        shape_ = reinterpret_cast<Shape*>(target);
    }

    AETHER_ALWAYS_INLINE bool IsOld() const noexcept { return (gc_metadata_ & kOldGenBit) != 0; }
    AETHER_ALWAYS_INLINE bool IsYoung() const noexcept { return !IsOld(); }
    AETHER_ALWAYS_INLINE void SetOld(bool old_gen) noexcept {
        if (old_gen) gc_metadata_ |= kOldGenBit;
        else         gc_metadata_ &= ~kOldGenBit;
    }

    AETHER_ALWAYS_INLINE bool IsRemembered() const noexcept { return (gc_metadata_ & kRememberedBit) != 0; }
    AETHER_ALWAYS_INLINE void SetRemembered(bool r) noexcept {
        if (r) gc_metadata_ |= kRememberedBit;
        else   gc_metadata_ &= ~kRememberedBit;
    }

    AETHER_ALWAYS_INLINE bool IsPinned() const noexcept { return (gc_metadata_ & kPinnedBit) != 0; }
    AETHER_ALWAYS_INLINE void SetPinned(bool p) noexcept {
        if (p) gc_metadata_ |= kPinnedBit;
        else   gc_metadata_ &= ~kPinnedBit;
    }

    AETHER_ALWAYS_INLINE bool IsCharged() const noexcept { return (gc_metadata_ & kChargedBit) != 0; }
    AETHER_ALWAYS_INLINE void SetCharged(bool c) noexcept {
        if (c) gc_metadata_ |= kChargedBit;
        else   gc_metadata_ &= ~kChargedBit;
    }

    AETHER_ALWAYS_INLINE uint8_t GetAge() const noexcept {
        return static_cast<uint8_t>((gc_metadata_ & kAgeMask) >> kAgeShift);
    }
    AETHER_ALWAYS_INLINE void IncrementAge() noexcept {
        uint16_t age = (gc_metadata_ & kAgeMask) >> kAgeShift;
        if (age < 15) {
            age++;
            gc_metadata_ = (gc_metadata_ & ~kAgeMask) | (age << kAgeShift);
        }
    }

    AETHER_ALWAYS_INLINE uint32_t GetAllocatedSize() const noexcept { return allocated_size_; }
    AETHER_ALWAYS_INLINE void SetAllocatedSize(uint32_t s) noexcept { allocated_size_ = s; }

    HeapObject(HeapObject&& other) noexcept
        : shape_(other.shape_),
          type_(other.type_),
          gc_metadata_(other.gc_metadata_),
          allocated_size_(other.allocated_size_) {}

    virtual size_t ObjectSize() const { return sizeof(*this); }
    virtual void IteratePointers(SlotVisitor* visitor) { (void)visitor; }
    template <typename F, typename = std::enable_if_t<!std::is_convertible_v<std::decay_t<F>, SlotVisitor*>>>
    void IteratePointers(F&& fn) {
        auto visitor = MakeSlotVisitor(std::forward<F>(fn));
        IteratePointers(static_cast<SlotVisitor*>(&visitor));
    }
    virtual HeapObject* RelocateTo(void* dst) = 0;

private:
    Shape* shape_{nullptr};
    HeapObjectType type_;
    uint16_t gc_metadata_{0};
    uint32_t allocated_size_{0};
};

static_assert(sizeof(HeapObject) == 24, "sizeof(HeapObject) must be 24 bytes (8B vptr + 8B shape + 2B type + 2B gc_metadata + 4B allocated_size)");

struct PinnedScope {
    HeapObject* obj_{nullptr};
    bool was_stable_{false};

    explicit PinnedScope(HeapObject* obj) noexcept : obj_(obj) {
        if (obj_) {
            was_stable_ = obj_->IsStable();
            obj_->SetStable(true);
        }
    }

    ~PinnedScope() noexcept {
        if (obj_ && !was_stable_) {
            obj_->SetStable(false);
        }
    }

    PinnedScope(const PinnedScope&) = delete;
    PinnedScope& operator=(const PinnedScope&) = delete;
};

/**
 * @brief Managed JavaScript String object on the heap.
 */
enum class StringKind : uint8_t {
    FlatLatin1 = 0,
    FlatUtf16 = 1,
    Cons = 2,
    Sliced = 3
};

class ByteArray;

/**
 * @brief Managed JavaScript String object on the heap.
 *
 * Header Layout (56 bytes):
 * - Base HeapObject: 24 bytes (Header 8B, Shape* 8B, type_id 4B, flags 4B)
 * - length_: 4 bytes (UTF-16 code units)
 * - hash_: 4 bytes (cached FNV-1a hash)
 * - kind_: 1 byte (StringKind)
 * - str_flags_: 1 byte
 * - reserved_: 2 bytes
 * - slice_offset_: 4 bytes
 * - payload_/left_/parent_: 8 bytes
 * - right_: 8 bytes
 */
class JSString : public HeapObject {
public:
    static constexpr uint8_t kFlagIsLatin1 = 1 << 0;
    static constexpr uint8_t kMaxConsDepth = 32;

    explicit JSString(std::string_view str, Shape* shape = nullptr);
    JSString(const uint16_t* utf16_data, uint32_t length, Shape* shape = nullptr);
    JSString(JSString* left, JSString* right, Shape* shape = nullptr);
    JSString(JSString* parent, uint32_t offset, uint32_t length, Shape* shape = nullptr);
    JSString(ByteArray* prealloc_latin1, uint32_t length, uint32_t hash) noexcept
        : HeapObject(HeapObjectType::String, nullptr),
          length_(length),
          hash_(hash),
          kind_(StringKind::FlatLatin1),
          str_flags_(kFlagIsLatin1),
          depth_(0),
          reserved_(0),
          slice_offset_(0),
          payload_(prealloc_latin1),
          right_(nullptr) {}

    JSString(JSString&& other) noexcept = default;
    ~JSString() override = default;

    size_t Length() const noexcept { return length_; }
    uint32_t Hash() const noexcept {
        if (hash_ == 0) ComputeHash();
        return hash_;
    }

    StringKind Kind() const noexcept { return kind_; }
    uint8_t ConsDepth() const noexcept { return depth_; }
    bool IsOneByte() const noexcept { return kind_ == StringKind::FlatLatin1; }
    bool IsCons() const noexcept { return kind_ == StringKind::Cons; }
    bool IsSliced() const noexcept { return kind_ == StringKind::Sliced; }
    bool IsLatin1() const noexcept { return (str_flags_ & kFlagIsLatin1) != 0 || kind_ == StringKind::FlatLatin1; }

    uint16_t CharCodeAt(uint32_t index) const noexcept;
    JSString* CharAt(uint32_t index) const;

    bool Equals(const JSString* other) const noexcept;
    int Compare(const JSString* other) const noexcept;

    static JSString* Concat(JSString* left, JSString* right);
    static JSString* Slice(JSString* str, uint32_t offset, uint32_t length);
    void EnsureFlat() const noexcept;

    std::string ToUtf8() const;
    std::string Value() const { return ToUtf8(); }
    inline std::string_view View() const noexcept;

    size_t ObjectSize() const override { return sizeof(JSString); }
    void IteratePointers(SlotVisitor* visitor) override;

    HeapObject* RelocateTo(void* dst) override {
        return new (dst) JSString(std::move(*this));
    }

    ByteArray* GetPayload() const noexcept {
        return (kind_ == StringKind::FlatLatin1 || kind_ == StringKind::FlatUtf16) ? payload_ : nullptr;
    }

private:
    void ComputeHash() const noexcept;
    void InitializeFromUtf8(std::string_view utf8_str);
    void FlattenToLatin1(uint8_t* dst) const noexcept;
    void FlattenToUtf16(uint16_t* dst) const noexcept;

    uint32_t length_{0};
    mutable uint32_t hash_{0};
    mutable StringKind kind_{StringKind::FlatLatin1};
    mutable uint8_t str_flags_{0};
    mutable uint8_t depth_{0};
    uint8_t reserved_{0};
    uint32_t slice_offset_{0};
    union {
        mutable ByteArray* payload_{nullptr};
        mutable JSString* left_;
        mutable JSString* parent_;
    };
    mutable JSString* right_{nullptr};
};

static_assert(sizeof(JSString) == 56, "sizeof(JSString) must be 56 bytes");

/**
 * @brief Managed JavaScript Symbol primitive object on the heap.
 */
class JSSymbol : public HeapObject {
public:
    explicit JSSymbol(std::string_view description, uint32_t id, bool has_description = true, Shape* shape = nullptr)
        : HeapObject(HeapObjectType::Symbol, shape),
          has_description_(has_description),
          description_(detail::ChargedString(description, description_storage_)),
          id_(id) {
        if (!description_.empty() && description_.rfind("@@", 0) == 0) {
            key_ = detail::ChargedString(description_, key_storage_);
        } else {
            const std::string suffix = ")_" + std::to_string(id_);
            if (description_.size() > kMaxStringLength - 9 - suffix.size()) {
                throw std::length_error("Symbol key exceeds the maximum length");
            }
            key_storage_.Resize(9 + description_.size() + suffix.size() + 1);
            key_.reserve(9 + description_.size() + suffix.size());
            key_storage_.Resize(detail::StringStorageBytes(key_));
            key_.append("@@Symbol(").append(description_).append(suffix);
        }
    }
    JSSymbol(JSSymbol&& other) noexcept = default;

    bool HasDescription() const noexcept { return has_description_; }
    const std::string& Description() const noexcept { return description_; }
    const std::string& Key() const noexcept { return key_; }
    uint32_t Id() const noexcept { return id_; }

    size_t ObjectSize() const override { return sizeof(JSSymbol); }
    void IteratePointers(SlotVisitor* visitor) override { (void)visitor; }

    HeapObject* RelocateTo(void* dst) override {
        return new (dst) JSSymbol(std::move(*this));
    }

private:
    bool has_description_{true};
    MemoryCharge description_storage_;
    MemoryCharge key_storage_;
    std::string description_;
    std::string key_;
    uint32_t id_{0};
};

/**
 * @brief GC-allocated contiguous array of TaggedValue elements.
 */
class FixedArray : public HeapObject {
public:
    explicit FixedArray(uint32_t length, uint32_t capacity = 0, TaggedValue init = TaggedValue::Empty())
        : HeapObject(HeapObjectType::FixedArray, nullptr),
          length_(length),
          capacity_(capacity >= length ? capacity : length) {
        TaggedValue* elems = elements();
        for (uint32_t i = 0; i < capacity_; ++i) {
            elems[i] = init;
        }
    }

    uint32_t Length() const noexcept { return length_; }
    uint32_t Capacity() const noexcept { return capacity_; }
    void SetLength(uint32_t len) noexcept { length_ = len; }

    TaggedValue* elements() noexcept {
        return reinterpret_cast<TaggedValue*>(reinterpret_cast<char*>(this) + kHeaderSize);
    }
    const TaggedValue* elements() const noexcept {
        return reinterpret_cast<const TaggedValue*>(reinterpret_cast<const char*>(this) + kHeaderSize);
    }

    TaggedValue Get(uint32_t index) const {
        if (index >= length_) return TaggedValue::Undefined();
        return elements()[index];
    }

    void Set(uint32_t index, TaggedValue value) {
        if (index >= capacity_) throw std::length_error("FixedArray index out of bounds");
        elements()[index] = value;
        if (AETHER_UNLIKELY(IsOld() && value.IsHeapObject())) {
            RecordWriteBarrier(this, value);
        }
    }

    size_t ObjectSize() const override {
        return GetAllocatedSize() ? GetAllocatedSize() : ComputeAllocationSize(capacity_);
    }

    void IteratePointers(SlotVisitor* visitor) override {
        TaggedValue* elems = elements();
        for (uint32_t i = 0; i < capacity_; ++i) {
            if (!elems[i].IsEmpty()) {
                visitor->Visit(&elems[i]);
            }
        }
    }

    HeapObject* RelocateTo(void* dst) override {
        auto* new_arr = new (dst) FixedArray(length_, capacity_);
        std::memcpy(new_arr->elements(), elements(), capacity_ * sizeof(TaggedValue));
        new_arr->SetAllocatedSize(GetAllocatedSize());
        return new_arr;
    }

    static constexpr size_t kHeaderSize = 32;
    static constexpr size_t ComputeAllocationSize(uint32_t capacity) noexcept {
        return (kHeaderSize + capacity * sizeof(TaggedValue) + kObjectAlignment - 1) & ~(kObjectAlignment - 1);
    }

private:
    uint32_t length_{0};
    uint32_t capacity_{0};
};

static_assert(sizeof(FixedArray) == 32, "sizeof(FixedArray) must be 32 bytes");

/**
 * @brief GC-allocated contiguous array of raw bytes.
 */
class ByteArray : public HeapObject {
public:
    explicit ByteArray(uint32_t length)
        : HeapObject(HeapObjectType::ByteArray, nullptr),
          length_(length),
          reserved_(0) {
        std::memset(data(), 0, length_);
    }

    uint32_t Length() const noexcept { return length_; }

    uint8_t* data() noexcept {
        return reinterpret_cast<uint8_t*>(reinterpret_cast<char*>(this) + kHeaderSize);
    }
    const uint8_t* data() const noexcept {
        return reinterpret_cast<const uint8_t*>(reinterpret_cast<const char*>(this) + kHeaderSize);
    }

    uint8_t Get(uint32_t index) const {
        if (index >= length_) return 0;
        return data()[index];
    }

    void Set(uint32_t index, uint8_t val) {
        if (index >= length_) throw std::length_error("ByteArray index out of bounds");
        data()[index] = val;
    }

    size_t ObjectSize() const override {
        return GetAllocatedSize() ? GetAllocatedSize() : ComputeAllocationSize(length_);
    }

    void IteratePointers(SlotVisitor*) override {}

    HeapObject* RelocateTo(void* dst) override {
        auto* new_arr = new (dst) ByteArray(length_);
        std::memcpy(new_arr->data(), data(), length_);
        new_arr->SetAllocatedSize(GetAllocatedSize());
        return new_arr;
    }

    static constexpr size_t kHeaderSize = 32;
    static constexpr size_t ComputeAllocationSize(uint32_t length) noexcept {
        return (kHeaderSize + length + kObjectAlignment - 1) & ~(kObjectAlignment - 1);
    }

private:
    uint32_t length_{0};
    uint32_t reserved_{0};
};

static_assert(sizeof(ByteArray) == 32, "sizeof(ByteArray) must be 32 bytes");

inline std::string_view JSString::View() const noexcept {
    if (kind_ != StringKind::FlatLatin1 && kind_ != StringKind::FlatUtf16) {
        EnsureFlat();
    }
    if (kind_ == StringKind::FlatLatin1 && payload_ != nullptr) {
        return std::string_view(reinterpret_cast<const char*>(payload_->data()), length_);
    }
    return std::string_view("");
}

inline std::string_view GetStringViewOrUtf8(const JSString* s, std::string& fallback) {
    if (AETHER_LIKELY(s != nullptr && s->IsOneByte())) {
        return s->View();
    }
    if (s == nullptr) return std::string_view("");
    fallback = s->ToUtf8();
    return fallback;
}

using PropertyArray = FixedArray;
using ElementsArray = FixedArray;

/**
 * @brief Standard ECMAScript Object with hidden class transitions and property storage.
 */
struct AccessorDescriptor {
    TaggedValue getter{TaggedValue::Undefined()};
    TaggedValue setter{TaggedValue::Undefined()};
    PropertyAttributes attributes{PropertyAttributes::None};
};

struct ObjectExtraData {
    FixedArray* out_of_line_slots{nullptr};
    detail::StorageAllocator<char> key_allocator;
    std::unique_ptr<detail::PropertyMap<AccessorDescriptor>> accessors;
    std::unique_ptr<detail::PropertyMap<PropertyAttributes>> own_attributes;
    std::unique_ptr<detail::PropertySet> deleted_properties;
};

class JSObject : public HeapObject {
public:
    using AccessorDescriptor = aether::AccessorDescriptor;

    explicit JSObject(Shape* shape)
        : HeapObject(HeapObjectType::JSObject, shape) {
        for (size_t i = 0; i < Shape::kDefaultInObjectProperties; ++i) {
            in_object_slots_[i] = TaggedValue::Empty();
        }
    }

    JSObject(JSObject&& other) noexcept
        : HeapObject(std::move(other)),
          prototype_(other.prototype_),
          extra_bits_(other.extra_bits_) {
        other.extra_bits_ = 0;
        for (size_t i = 0; i < Shape::kDefaultInObjectProperties; ++i) {
            in_object_slots_[i] = other.in_object_slots_[i];
        }
    }

    virtual ~JSObject() {
        if (extra_bits_ != 0 && (extra_bits_ & 1ULL) == 0) {
            delete reinterpret_cast<ObjectExtraData*>(extra_bits_);
            extra_bits_ = 0;
        }
    }

    HeapObject* RelocateTo(void* dst) override {
        return new (dst) JSObject(std::move(*this));
    }

    AETHER_ALWAYS_INLINE TaggedValue GetFastSlot(uint32_t slot_index, bool in_object) const {
        if (AETHER_LIKELY(in_object)) {
            if (AETHER_UNLIKELY(slot_index >= Shape::kDefaultInObjectProperties)) {
                return TaggedValue::Empty();
            }
            return in_object_slots_[slot_index];
        }
        if (AETHER_UNLIKELY(slot_index < Shape::kDefaultInObjectProperties)) {
            return TaggedValue::Empty();
        }
        FixedArray* ool = GetOutOfLineSlots();
        if (!ool) {
            return TaggedValue::Empty();
        }
        size_t ool_idx = slot_index - Shape::kDefaultInObjectProperties;
        if (AETHER_UNLIKELY(ool_idx >= ool->Length())) {
            return TaggedValue::Empty();
        }
        return ool->Get(static_cast<uint32_t>(ool_idx));
    }

    void PrepareFastSlot(uint32_t slot_index, bool in_object);

    AETHER_ALWAYS_INLINE void SetFastSlot(uint32_t slot_index, bool in_object, TaggedValue value) {
        if (AETHER_LIKELY(in_object)) {
            if (AETHER_UNLIKELY(slot_index >= Shape::kDefaultInObjectProperties)) {
                throw std::length_error("invalid in-object property slot");
            }
            in_object_slots_[slot_index] = value;
        } else {
            PrepareFastSlot(slot_index, false);
            size_t ool_idx = slot_index - Shape::kDefaultInObjectProperties;
            GetOutOfLineSlots()->Set(static_cast<uint32_t>(ool_idx), value);
        }
        if (AETHER_UNLIKELY(IsOld() && value.IsHeapObject())) {
            RecordWriteBarrier(this, value);
        }
    }

    TaggedValue GetNamedProperty(std::string_view key) const;
    TaggedValue GetNamedPropertyWithReceiver(std::string_view key, TaggedValue receiver) const;
    void SetNamedProperty(std::string_view key, TaggedValue value, uint32_t& next_shape_id);
    bool HasNamedProperty(std::string_view key) const;
    bool HasOwnProperty(std::string_view key) const;
    bool DeleteNamedProperty(std::string_view key);
    std::vector<std::string> GetOwnPropertyNames() const;
    PropertyAttributes GetOwnPropertyAttributes(std::string_view key) const;
    void SetOwnPropertyAttributes(std::string_view key, PropertyAttributes attributes);

    JSObject* GetPrototype() const noexcept { return prototype_; }
    bool SetPrototypeSafe(JSObject* proto) noexcept {
        if (proto == prototype_) return true;
        if (!IsExtensible()) return false;
        if (proto == this) return false;
        JSObject* cursor = proto;
        size_t depth = 0;
        while (cursor != nullptr) {
            if (cursor == this) return false;
            if (++depth > kMaxPrototypeChainDepth) return false;
            if (cursor->prototype_) {
                cursor = cursor->prototype_;
            } else {
                const auto* shape = cursor->GetShape();
                TaggedValue inherited = shape ? shape->Prototype() : TaggedValue::Null();
                cursor = inherited.IsHeapObject() && inherited.AsHeapObject()->IsJSObject()
                    ? inherited.As<JSObject>() : nullptr;
            }
        }
        prototype_ = proto;
        if (AETHER_UNLIKELY(IsOld() && proto != nullptr)) {
            RecordWriteBarrier(this, TaggedValue::FromHeapObject(proto));
        }
        return true;
    }
    bool SetPrototype(JSObject* proto) noexcept {
        return SetPrototypeSafe(proto);
    }

    // Fast path strictly for freshly allocated objects not yet reachable by JS.
    void SetInitialPrototype(JSObject* proto) noexcept {
        prototype_ = proto;
        if (AETHER_UNLIKELY(IsOld() && proto != nullptr)) {
            RecordWriteBarrier(this, TaggedValue::FromHeapObject(proto));
        }
    }

    bool IsDeletedProperty(std::string_view key) const {
        ObjectExtraData* extra = GetExtraData();
        if (!extra || !extra->deleted_properties) return false;
        return extra->deleted_properties->count(key) > 0;
    }
    void ClearDeletedProperty(std::string_view key) {
        ObjectExtraData* extra = GetExtraData();
        if (extra && extra->deleted_properties) {
            auto it = extra->deleted_properties->find(key);
            if (it != extra->deleted_properties->end()) extra->deleted_properties->erase(it);
        }
    }
    void MarkDeletedProperty(std::string_view key) {
        auto& extra = EnsureExtra();
        if (!extra.deleted_properties) {
            extra.deleted_properties = std::make_unique<detail::PropertySet>();
        }
        if (!extra.deleted_properties->contains(key)) {
            if (extra.deleted_properties->size() >= kMaxObjectProperties) {
                throw std::length_error("object property limit exceeded");
            }
            extra.deleted_properties->insert(detail::MakePropertyKey(key, extra.key_allocator));
        }
    }
    const auto& GetDeletedProperties() const noexcept {
        static const detail::PropertySet kEmptySet;
        ObjectExtraData* extra = GetExtraData();
        if (!extra || !extra->deleted_properties) return kEmptySet.Get();
        return extra->deleted_properties->Get();
    }

    void SetAccessor(std::string_view key, TaggedValue getter, TaggedValue setter,
                     PropertyAttributes attributes = PropertyAttributes::None) {
        CheckPropertyGrowth(key);
        auto& extra = EnsureExtra();
        if (!extra.accessors) {
            extra.accessors = std::make_unique<detail::PropertyMap<AccessorDescriptor>>();
        }
        auto [it, inserted] = extra.accessors->try_emplace(detail::MakePropertyKey(key, extra.key_allocator));
        try {
            SetOwnPropertyAttributes(key, attributes);
        } catch (...) {
            if (inserted) extra.accessors->erase(it);
            throw;
        }
        it->second = AccessorDescriptor{getter, setter, attributes};
        ClearDeletedProperty(key);
        if (AETHER_UNLIKELY(IsOld())) {
            if (getter.IsHeapObject()) RecordWriteBarrier(this, getter);
            if (setter.IsHeapObject()) RecordWriteBarrier(this, setter);
        }
    }
    const AccessorDescriptor* GetAccessor(std::string_view key) const {
        ObjectExtraData* extra = GetExtraData();
        if (!extra || !extra->accessors) return nullptr;
        auto it = extra->accessors->find(key);
        if (it != extra->accessors->end()) return &it->second;
        return nullptr;
    }
    bool HasAccessor(std::string_view key) const {
        ObjectExtraData* extra = GetExtraData();
        if (!extra || !extra->accessors) return false;
        return extra->accessors->count(key) > 0;
    }
    bool RemoveAccessor(std::string_view key) {
        ObjectExtraData* extra = GetExtraData();
        if (!extra || !extra->accessors) return false;
        auto it = extra->accessors->find(key);
        if (it != extra->accessors->end()) {
            extra->accessors->erase(it);
            return true;
        }
        return false;
    }
    size_t AccessorCount() const noexcept {
        ObjectExtraData* extra = GetExtraData();
        if (!extra || !extra->accessors) return 0;
        return extra->accessors->size();
    }
    const auto& GetAccessors() const {
        static const detail::PropertyMap<AccessorDescriptor> kEmptyMap;
        ObjectExtraData* extra = GetExtraData();
        if (!extra || !extra->accessors) return kEmptyMap.Get();
        return extra->accessors->Get();
    }

    bool HasOwnAttributeOverride(std::string_view key) const {
        ObjectExtraData* extra = GetExtraData();
        if (!extra || !extra->own_attributes) return false;
        return extra->own_attributes->count(key) > 0;
    }
    PropertyAttributes GetOwnAttributeOverride(std::string_view key) const {
        ObjectExtraData* extra = GetExtraData();
        if (!extra || !extra->own_attributes) return PropertyAttributes::None;
        auto it = extra->own_attributes->find(key);
        if (it != extra->own_attributes->end()) return it->second;
        return PropertyAttributes::None;
    }
    void SetOwnAttributeOverride(std::string_view key, PropertyAttributes attr) {
        auto& extra = EnsureExtra();
        if (!extra.own_attributes) {
            extra.own_attributes = std::make_unique<detail::PropertyMap<PropertyAttributes>>();
        }
        if (!extra.own_attributes->contains(key) && extra.own_attributes->size() >= kMaxObjectProperties) {
            throw std::length_error("object property limit exceeded");
        }
        extra.own_attributes->insert_or_assign(detail::MakePropertyKey(key, extra.key_allocator), attr);
        if (extra.accessors) {
            auto accessor = extra.accessors->find(key);
            if (accessor != extra.accessors->end()) accessor->second.attributes = attr;
        }
    }
    void RemoveOwnAttributeOverride(std::string_view key) {
        ObjectExtraData* extra = GetExtraData();
        if (extra && extra->own_attributes) {
            auto it = extra->own_attributes->find(key);
            if (it != extra->own_attributes->end()) extra->own_attributes->erase(it);
        }
    }
    size_t OwnAttributeOverrideCount() const {
        ObjectExtraData* extra = GetExtraData();
        if (!extra || !extra->own_attributes) return 0;
        return extra->own_attributes->size();
    }

    AETHER_ALWAYS_INLINE FixedArray* GetOutOfLineSlots() const noexcept {
        if (extra_bits_ == 0) return nullptr;
        if (AETHER_LIKELY((extra_bits_ & 1ULL) != 0)) {
            return reinterpret_cast<FixedArray*>(extra_bits_ & ~1ULL);
        }
        return reinterpret_cast<ObjectExtraData*>(extra_bits_)->out_of_line_slots;
    }
    AETHER_ALWAYS_INLINE void SetOutOfLineSlots(FixedArray* ool) noexcept {
        if (extra_bits_ == 0 || (extra_bits_ & 1ULL) != 0) {
            extra_bits_ = ool ? (reinterpret_cast<uintptr_t>(ool) | 1ULL) : 0;
        } else {
            reinterpret_cast<ObjectExtraData*>(extra_bits_)->out_of_line_slots = ool;
        }
    }
    AETHER_ALWAYS_INLINE ObjectExtraData* GetExtraData() const noexcept {
        if (extra_bits_ == 0 || (extra_bits_ & 1ULL) != 0) return nullptr;
        return reinterpret_cast<ObjectExtraData*>(extra_bits_);
    }
    int32_t InObjectSlotsByteOffset() const noexcept {
        return static_cast<int32_t>(reinterpret_cast<const char*>(&in_object_slots_[0]) - reinterpret_cast<const char*>(this));
    }
    int32_t ExtraBitsByteOffset() const noexcept {
        return static_cast<int32_t>(reinterpret_cast<const char*>(&extra_bits_) - reinterpret_cast<const char*>(this));
    }
    int32_t PrototypeByteOffset() const noexcept {
        return static_cast<int32_t>(reinterpret_cast<const char*>(&prototype_) - reinterpret_cast<const char*>(this));
    }
    AETHER_ALWAYS_INLINE bool HasAnyAccessorsOrDeleted() const noexcept {
        ObjectExtraData* extra = GetExtraData();
        if (AETHER_LIKELY(!extra)) return false;
        return (extra->accessors && extra->accessors->size() > 0) ||
               (extra->deleted_properties && extra->deleted_properties->size() > 0);
    }
    ObjectExtraData& EnsureExtra() {
        if (extra_bits_ == 0) {
            extra_bits_ = reinterpret_cast<uintptr_t>(new ObjectExtraData());
        } else if ((extra_bits_ & 1ULL) != 0) {
            FixedArray* existing_ool = reinterpret_cast<FixedArray*>(extra_bits_ & ~1ULL);
            auto* extra = new ObjectExtraData();
            extra->out_of_line_slots = existing_ool;
            extra_bits_ = reinterpret_cast<uintptr_t>(extra);
        }
        return *reinterpret_cast<ObjectExtraData*>(extra_bits_);
    }

    size_t ObjectSize() const override { return sizeof(JSObject); }
    void IteratePointers(SlotVisitor* visitor) override {
        if (prototype_ != nullptr) {
            TaggedValue proto_val = TaggedValue::FromHeapObject(prototype_);
            visitor->Visit(&proto_val);
            if (proto_val.IsHeapObject()) {
                prototype_ = proto_val.As<JSObject>();
            }
        }
        for (size_t i = 0; i < Shape::kDefaultInObjectProperties; ++i) {
            if (!in_object_slots_[i].IsEmpty()) {
                visitor->Visit(&in_object_slots_[i]);
            }
        }
        if (extra_bits_ != 0) {
            if ((extra_bits_ & 1ULL) != 0) {
                FixedArray* ool = reinterpret_cast<FixedArray*>(extra_bits_ & ~1ULL);
                TaggedValue ool_val = TaggedValue::FromHeapObject(ool);
                visitor->Visit(&ool_val);
                if (ool_val.IsHeapObject()) {
                    extra_bits_ = reinterpret_cast<uintptr_t>(ool_val.As<FixedArray>()) | 1ULL;
                }
            } else {
                auto* extra = reinterpret_cast<ObjectExtraData*>(extra_bits_);
                if (extra->out_of_line_slots) {
                    TaggedValue ool_val = TaggedValue::FromHeapObject(extra->out_of_line_slots);
                    visitor->Visit(&ool_val);
                    if (ool_val.IsHeapObject()) {
                        extra->out_of_line_slots = ool_val.As<FixedArray>();
                    }
                }
                if (extra->accessors) {
                    for (auto& [k, acc] : *extra->accessors) {
                        if (!acc.getter.IsEmpty()) visitor->Visit(&acc.getter);
                        if (!acc.setter.IsEmpty()) visitor->Visit(&acc.setter);
                    }
                }
            }
        }
    }

protected:
    JSObject(HeapObjectType type, Shape* shape)
        : HeapObject(type, shape) {
        for (size_t i = 0; i < Shape::kDefaultInObjectProperties; ++i) {
            in_object_slots_[i] = TaggedValue::Empty();
        }
    }

private:
    void CheckPropertyGrowth(std::string_view key) const;

    JSObject* prototype_{nullptr};
    TaggedValue in_object_slots_[Shape::kDefaultInObjectProperties];
    // Bit 0 == 1: tagged GC-managed FixedArray* (zero C++ malloc/free for normal objects).
    // Bit 0 == 0 && non-zero: owned ObjectExtraData* (accessors/overrides/deleted props).
    uintptr_t extra_bits_{0};
};

static_assert(sizeof(JSObject) == 56, "sizeof(JSObject) must be 56 bytes");

class JSArray : public JSObject {
public:
    explicit JSArray(Shape* shape, size_t initial_capacity = 0);
    explicit JSArray(Shape* shape, const std::vector<TaggedValue>& elements);
    explicit JSArray(Shape* shape, std::vector<TaggedValue>&& elements);

    JSArray(JSArray&& other) noexcept
        : JSObject(std::move(other)),
          elements_(other.elements_) {
        other.elements_ = nullptr;
    }

    ~JSArray() override = default;

    size_t Length() const noexcept { return elements_ ? elements_->Length() : 0; }
    size_t Capacity() const noexcept { return elements_ ? elements_->Capacity() : 0; }
    FixedArray* ElementsArray() const noexcept { return elements_; }
    int32_t ElementsByteOffset() const noexcept {
        return static_cast<int32_t>(reinterpret_cast<const char*>(&elements_) - reinterpret_cast<const char*>(this));
    }
    TaggedValue* Data() noexcept { return elements_ ? elements_->elements() : nullptr; }
    const TaggedValue* Data() const noexcept { return elements_ ? elements_->elements() : nullptr; }

    bool HasElement(size_t index) const noexcept {
        return elements_ && index < elements_->Length() && !elements_->elements()[index].IsEmpty();
    }

    TaggedValue GetElement(size_t index) const {
        if (elements_ && index < elements_->Length() && !elements_->elements()[index].IsEmpty()) {
            return elements_->elements()[index];
        }
        return TaggedValue::Undefined();
    }

    void SetElement(size_t index, TaggedValue val);
    void SetLength(size_t len);
    void Push(TaggedValue val);
    TaggedValue Pop();
    TaggedValue Shift();
    void Unshift(const TaggedValue* items, size_t count);
    void Reverse();
    void Splice(size_t start, size_t delete_count, const TaggedValue* items, size_t insert_count);
    void ReserveElements(size_t length);
    void PrepareElementStorage(size_t new_size) { ReserveElements(new_size); }
    void ReplaceElements(const std::vector<TaggedValue>& elements);
    void ReplaceElements(std::vector<TaggedValue>&& elements) { ReplaceElements(elements); }

    size_t ObjectSize() const override { return sizeof(JSArray); }

    void IteratePointers(SlotVisitor* visitor) override {
        JSObject::IteratePointers(visitor);
        if (elements_) {
            TaggedValue el_val = TaggedValue::FromHeapObject(elements_);
            visitor->Visit(&el_val);
            if (el_val.IsHeapObject()) {
                elements_ = el_val.As<FixedArray>();
            }
        }
    }

    HeapObject* RelocateTo(void* dst) override {
        return new (dst) JSArray(std::move(*this));
    }

private:
    FixedArray* elements_{nullptr};
};

static_assert(sizeof(JSArray) == 64, "sizeof(JSArray) must be 64 bytes");

class JSMap : public JSObject {
public:
    explicit JSMap(Shape* shape)
        : JSObject(HeapObjectType::JSMap, shape) {}

    JSMap(JSMap&& other) noexcept
        : JSObject(std::move(other)),
          table_(other.table_) {
        other.table_ = nullptr;
    }

    ~JSMap() override = default;

    size_t Size() const noexcept { return table_ ? (table_->Length() / 2) : 0; }
    FixedArray* Table() const noexcept { return table_; }

    void Set(TaggedValue key, TaggedValue val);
    TaggedValue Get(TaggedValue key) const;
    bool Has(TaggedValue key) const;
    bool Delete(TaggedValue key);
    void Clear() {
        table_ = nullptr;
    }

    std::vector<std::pair<TaggedValue, TaggedValue>> Entries() const;

    size_t ObjectSize() const override { return sizeof(JSMap); }

    void IteratePointers(SlotVisitor* visitor) override {
        JSObject::IteratePointers(visitor);
        if (table_ != nullptr) {
            TaggedValue tbl_val = TaggedValue::FromHeapObject(table_);
            visitor->Visit(&tbl_val);
            if (tbl_val.IsHeapObject()) {
                table_ = tbl_val.As<FixedArray>();
            }
        }
    }

    HeapObject* RelocateTo(void* dst) override {
        return new (dst) JSMap(std::move(*this));
    }

private:
    FixedArray* table_{nullptr};
};

static_assert(sizeof(JSMap) == 64, "sizeof(JSMap) must be 64 bytes");

/**
 * @brief Managed ECMAScript Set collection preserving insertion order.
 */
class JSSet : public JSObject {
public:
    explicit JSSet(Shape* shape)
        : JSObject(HeapObjectType::JSSet, shape) {}

    JSSet(JSSet&& other) noexcept
        : JSObject(std::move(other)),
          table_(other.table_) {
        other.table_ = nullptr;
    }

    ~JSSet() override = default;

    size_t Size() const noexcept { return table_ ? table_->Length() : 0; }
    FixedArray* Table() const noexcept { return table_; }

    void Add(TaggedValue val);
    bool Has(TaggedValue val) const;
    bool Delete(TaggedValue val);
    void Clear() {
        table_ = nullptr;
    }

    std::vector<TaggedValue> Values() const;

    size_t ObjectSize() const override { return sizeof(JSSet); }

    void IteratePointers(SlotVisitor* visitor) override {
        JSObject::IteratePointers(visitor);
        if (table_ != nullptr) {
            TaggedValue tbl_val = TaggedValue::FromHeapObject(table_);
            visitor->Visit(&tbl_val);
            if (tbl_val.IsHeapObject()) {
                table_ = tbl_val.As<FixedArray>();
            }
        }
    }

    HeapObject* RelocateTo(void* dst) override {
        return new (dst) JSSet(std::move(*this));
    }

private:
    FixedArray* table_{nullptr};
};

static_assert(sizeof(JSSet) == 64, "sizeof(JSSet) must be 64 bytes");

enum class PromiseState : uint8_t {
    Pending   = 0,
    Fulfilled = 1,
    Rejected  = 2
};

class MicrotaskQueue;

struct PromiseReaction {
    TaggedValue on_fulfilled;
    TaggedValue on_rejected;
    class JSPromise* downstream_promise{nullptr};
};

/**
 * @brief Managed ECMAScript Promise conforming to Promise/A+.
 */
class JSPromise : public JSObject {
public:
    explicit JSPromise(Shape* shape)
        : JSObject(HeapObjectType::JSPromise, shape) {}

    JSPromise(JSPromise&& other) noexcept
        : JSObject(std::move(other)),
          result_(other.result_),
          reactions_(other.reactions_),
          state_(other.state_) {
        other.reactions_ = nullptr;
    }

    ~JSPromise() override = default;

    PromiseState State() const noexcept { return state_; }
    TaggedValue Result() const noexcept { return result_; }

    size_t ReactionCount() const noexcept {
        return reactions_ ? (reactions_->Length() / 3) : 0;
    }
    FixedArray* ReactionsArray() const noexcept {
        return reactions_;
    }
    bool HasReactions() const noexcept {
        return reactions_ && reactions_->Length() > 0;
    }

    void Fulfill(TaggedValue val, MicrotaskQueue& queue);
    void Reject(TaggedValue reason, MicrotaskQueue& queue);
    void AddReaction(TaggedValue on_fulfilled, TaggedValue on_rejected, JSPromise* downstream, MicrotaskQueue& queue);

    size_t ObjectSize() const override { return sizeof(JSPromise); }

    void IteratePointers(SlotVisitor* visitor) override {
        JSObject::IteratePointers(visitor);
        if (!result_.IsEmpty()) visitor->Visit(&result_);
        if (reactions_ != nullptr) {
            TaggedValue rx_val = TaggedValue::FromHeapObject(reactions_);
            visitor->Visit(&rx_val);
            if (rx_val.IsHeapObject()) {
                reactions_ = rx_val.As<FixedArray>();
            }
        }
    }

    HeapObject* RelocateTo(void* dst) override {
        return new (dst) JSPromise(std::move(*this));
    }

private:
    TaggedValue result_{TaggedValue::Undefined()};
    FixedArray* reactions_{nullptr};
    PromiseState state_{PromiseState::Pending};
};

static_assert(sizeof(JSPromise) == 80, "sizeof(JSPromise) must be 80 bytes");

/**
 * @brief Managed ECMAScript RegExp object.
 */
class JSRegExp : public JSObject {
public:
    JSRegExp(std::string_view pattern, std::string_view flags, Shape* shape = nullptr)
        : JSObject(HeapObjectType::JSRegExp, shape),
          pattern_(detail::ChargedString(pattern, pattern_storage_)),
          flags_(detail::ChargedString(flags, flags_storage_)) {}

    JSRegExp(JSRegExp&& other) noexcept
        : JSObject(std::move(other)),
          pattern_storage_(std::move(other.pattern_storage_)),
          flags_storage_(std::move(other.flags_storage_)),
          pattern_(std::move(other.pattern_)),
          flags_(std::move(other.flags_)) {}

    const std::string& Pattern() const noexcept { return pattern_; }
    const std::string& Flags() const noexcept { return flags_; }

    bool Test(std::string_view str) const;

    size_t ObjectSize() const override { return sizeof(JSRegExp); }
    void IteratePointers(SlotVisitor* visitor) override {
        JSObject::IteratePointers(visitor);
    }

    HeapObject* RelocateTo(void* dst) override {
        return new (dst) JSRegExp(std::move(*this));
    }

private:
    MemoryCharge pattern_storage_;
    MemoryCharge flags_storage_;
    std::string pattern_;
    std::string flags_;
};

/**
 * @brief Heap-allocated Lexical Scope Environment for closures and captured variables.
 */
class LexicalEnvironment : public HeapObject {
public:
    LexicalEnvironment(LexicalEnvironment* outer, size_t slot_count);

    LexicalEnvironment* Outer() const noexcept { return outer_; }
    size_t SlotCount() const noexcept { return slots_ ? slots_->Length() : 0; }
    FixedArray* SlotsArray() const noexcept { return slots_; }
    int32_t SlotsByteOffset() const noexcept {
        return static_cast<int32_t>(reinterpret_cast<const char*>(&slots_) - reinterpret_cast<const char*>(this));
    }

    TaggedValue GetSlot(size_t index) const {
        if (AETHER_UNLIKELY(!slots_ || index >= slots_->Length())) {
            return TaggedValue::Undefined();
        }
        return slots_->elements()[index];
    }

    void SetSlot(size_t index, TaggedValue val) {
        if (AETHER_UNLIKELY(!slots_ || index >= slots_->Length())) {
            throw std::out_of_range("lexical environment slot index out of bounds");
        }
        slots_->elements()[index] = val;
        if (AETHER_UNLIKELY(slots_->IsOld() && val.IsHeapObject())) {
            RecordWriteBarrier(slots_, val);
        }
    }

    TaggedValue Get(uint8_t depth, uint16_t index) const {
        const LexicalEnvironment* curr = this;
        for (uint8_t d = 0; d < depth && curr; ++d) {
            curr = curr->outer_;
        }
        if (curr && curr->slots_ && index < curr->slots_->Length()) {
            return curr->slots_->elements()[index];
        }
        return TaggedValue::Undefined();
    }

    void Set(uint8_t depth, uint16_t index, TaggedValue val) {
        LexicalEnvironment* curr = this;
        for (uint8_t d = 0; d < depth && curr; ++d) {
            curr = curr->outer_;
        }
        if (curr && curr->slots_ && index < curr->slots_->Length()) {
            curr->slots_->elements()[index] = val;
            if (AETHER_UNLIKELY(curr->slots_->IsOld() && val.IsHeapObject())) {
                RecordWriteBarrier(curr->slots_, val);
            }
        }
    }

    LexicalEnvironment(LexicalEnvironment&& other) noexcept = default;
    LexicalEnvironment& operator=(LexicalEnvironment&& other) noexcept = default;

    size_t ObjectSize() const override { return sizeof(LexicalEnvironment); }

    void IteratePointers(SlotVisitor* visitor) override {
        if (outer_ != nullptr) {
            TaggedValue outer_val = TaggedValue::FromHeapObject(outer_);
            visitor->Visit(&outer_val);
            if (outer_val.IsHeapObject()) {
                outer_ = outer_val.As<LexicalEnvironment>();
            }
        }
        if (slots_ != nullptr) {
            TaggedValue slots_val = TaggedValue::FromHeapObject(slots_);
            visitor->Visit(&slots_val);
            if (slots_val.IsHeapObject()) {
                slots_ = slots_val.As<FixedArray>();
            }
        }
    }

    HeapObject* RelocateTo(void* dst) override {
        return new (dst) LexicalEnvironment(std::move(*this));
    }

private:
    LexicalEnvironment* outer_{nullptr};
    FixedArray* slots_{nullptr};
};

/**
 * @brief Managed JavaScript Function object holding compiled bytecode and lexical closure scope.
 */
class JSFunction : public JSObject {
public:
    struct InstanceField {
        std::string name;
        TaggedValue initial_value{TaggedValue::Undefined()};
        bool is_method{false};

        InstanceField() = default;
        InstanceField(std::string_view field_name, TaggedValue value, bool method = false)
            : name(field_name), initial_value(value), is_method(method) {}
    };

    struct FunctionData {
        MemoryCharge name_storage;
        std::string name;
        std::shared_ptr<const BytecodeArray> bytecode_shared{nullptr};
        const BytecodeArray* bytecode{nullptr};
        LexicalEnvironment* environment{nullptr};
        TaggedValue ctor_prototype{TaggedValue::Empty()};
        FixedArray* instance_fields{nullptr};
        bool is_generator{false};
        bool is_async{false};
        bool is_arrow{false};
        bool is_method{false};
        TaggedValue lexical_this{TaggedValue::Undefined()};
        TaggedValue lexical_new_target{TaggedValue::Undefined()};
        FixedArray* with_stack{nullptr};
    };

    JSFunction(std::string_view name, std::shared_ptr<const BytecodeArray> bytecode, LexicalEnvironment* env = nullptr, Shape* shape = nullptr);
    JSFunction(std::string_view name, const BytecodeArray* bytecode, LexicalEnvironment* env = nullptr, Shape* shape = nullptr);

    JSFunction(JSFunction&& other) noexcept
        : JSObject(std::move(other)),
          fn_data_(std::move(other.fn_data_)) {}

    const std::string& Name() const noexcept;
    const BytecodeArray* GetBytecode() const noexcept { return fn_data_ ? fn_data_->bytecode : nullptr; }
    int32_t FnDataByteOffset() const noexcept {
        return static_cast<int32_t>(reinterpret_cast<const char*>(&fn_data_) - reinterpret_cast<const char*>(this));
    }
    static int32_t FunctionDataBytecodeOffset() noexcept {
        alignas(FunctionData) char storage[sizeof(FunctionData)]{};
        const auto* p = reinterpret_cast<const FunctionData*>(storage);
        return static_cast<int32_t>(reinterpret_cast<const char*>(&p->bytecode) - storage);
    }
    static int32_t FunctionDataCtorPrototypeOffset() noexcept {
        alignas(FunctionData) char storage[sizeof(FunctionData)]{};
        const auto* p = reinterpret_cast<const FunctionData*>(storage);
        return static_cast<int32_t>(reinterpret_cast<const char*>(&p->ctor_prototype) - storage);
    }
    static int32_t FunctionDataInstanceFieldsOffset() noexcept {
        alignas(FunctionData) char storage[sizeof(FunctionData)]{};
        const auto* p = reinterpret_cast<const FunctionData*>(storage);
        return static_cast<int32_t>(reinterpret_cast<const char*>(&p->instance_fields) - storage);
    }
    static int32_t FunctionDataIsGeneratorOffset() noexcept {
        alignas(FunctionData) char storage[sizeof(FunctionData)]{};
        const auto* p = reinterpret_cast<const FunctionData*>(storage);
        return static_cast<int32_t>(reinterpret_cast<const char*>(&p->is_generator) - storage);
    }
    static int32_t FunctionDataIsAsyncOffset() noexcept {
        alignas(FunctionData) char storage[sizeof(FunctionData)]{};
        const auto* p = reinterpret_cast<const FunctionData*>(storage);
        return static_cast<int32_t>(reinterpret_cast<const char*>(&p->is_async) - storage);
    }
    static int32_t FunctionDataIsArrowOffset() noexcept {
        alignas(FunctionData) char storage[sizeof(FunctionData)]{};
        const auto* p = reinterpret_cast<const FunctionData*>(storage);
        return static_cast<int32_t>(reinterpret_cast<const char*>(&p->is_arrow) - storage);
    }
    void SetBytecode(const BytecodeArray* bytecode) noexcept { 
        auto& d = EnsureFnData();
        d.bytecode = bytecode; 
        d.bytecode_shared.reset();
    }
    void SetBytecode(std::shared_ptr<const BytecodeArray> bytecode) noexcept {
        auto& d = EnsureFnData();
        d.bytecode_shared = std::move(bytecode);
        d.bytecode = d.bytecode_shared.get();
    }
    std::shared_ptr<const BytecodeArray> GetSharedBytecode() const noexcept {
        return fn_data_ ? fn_data_->bytecode_shared : nullptr;
    }

    LexicalEnvironment* GetEnvironment() const noexcept { return fn_data_ ? fn_data_->environment : nullptr; }
    void SetEnvironment(LexicalEnvironment* env) noexcept {
        EnsureFnData().environment = env;
        if (env) RecordWriteBarrier(this, TaggedValue::FromHeapObject(env));
    }

    bool IsGenerator() const noexcept { return fn_data_ && fn_data_->is_generator; }
    void SetGenerator(bool g) noexcept { EnsureFnData().is_generator = g; }

    bool IsAsync() const noexcept { return fn_data_ && fn_data_->is_async; }
    void SetAsync(bool a) noexcept { EnsureFnData().is_async = a; }

    bool IsAsyncGenerator() const noexcept { return IsAsync() && IsGenerator(); }

    bool IsArrow() const noexcept { return fn_data_ && fn_data_->is_arrow; }
    void SetArrow(bool a) noexcept { EnsureFnData().is_arrow = a; }

    bool IsMethod() const noexcept { return fn_data_ && fn_data_->is_method; }
    void SetMethod(bool m) noexcept { EnsureFnData().is_method = m; }
    void SetIsMethod(bool m) noexcept { SetMethod(m); }

    TaggedValue LexicalThis() const noexcept { return fn_data_ ? fn_data_->lexical_this : TaggedValue::Undefined(); }
    TaggedValue GetLexicalThis() const noexcept { return LexicalThis(); }
    void SetLexicalThis(TaggedValue t) noexcept {
        EnsureFnData().lexical_this = t;
        if (AETHER_UNLIKELY(IsOld() && t.IsHeapObject())) {
            RecordWriteBarrier(this, t);
        }
    }

    TaggedValue LexicalNewTarget() const noexcept { return fn_data_ ? fn_data_->lexical_new_target : TaggedValue::Undefined(); }
    TaggedValue GetLexicalNewTarget() const noexcept { return LexicalNewTarget(); }
    void SetLexicalNewTarget(TaggedValue nt) noexcept {
        EnsureFnData().lexical_new_target = nt;
        if (AETHER_UNLIKELY(IsOld() && nt.IsHeapObject())) {
            RecordWriteBarrier(this, nt);
        }
    }

    TaggedValue ConstructorPrototype() const noexcept { return fn_data_ ? fn_data_->ctor_prototype : TaggedValue::Empty(); }
    TaggedValue GetConstructorPrototype() const noexcept { return ConstructorPrototype(); }
    void SetConstructorPrototype(TaggedValue proto) noexcept {
        EnsureFnData().ctor_prototype = proto;
        if (AETHER_UNLIKELY(IsOld() && proto.IsHeapObject())) {
            RecordWriteBarrier(this, proto);
        }
    }

    JSObject* GetOrCreateConstructorPrototype();

    void AddInstanceField(std::string_view name, TaggedValue initial_val = TaggedValue::Undefined(), bool is_method = false);
    std::vector<InstanceField> InstanceFields() const noexcept;
    FixedArray* InstanceFieldsArray() const noexcept { return fn_data_ ? fn_data_->instance_fields : nullptr; }
    bool HasInstanceFields() const noexcept {
        return fn_data_ && fn_data_->instance_fields && fn_data_->instance_fields->Length() > 0;
    }

    std::vector<JSObject*> GetWithStack() const;
    FixedArray* GetWithStackArray() const noexcept { return fn_data_ ? fn_data_->with_stack : nullptr; }
    void SetWithStack(const std::vector<JSObject*>& ws);
    void SetWithStack(FixedArray* ws);
    bool HasWithStack() const noexcept {
        return fn_data_ && fn_data_->with_stack && fn_data_->with_stack->Length() > 0;
    }

    size_t ObjectSize() const override { return sizeof(JSFunction); }
    void IteratePointers(SlotVisitor* visitor) override;

    HeapObject* RelocateTo(void* dst) override {
        return new (dst) JSFunction(std::move(*this));
    }

    FunctionData* GetFunctionData() const noexcept { return fn_data_.get(); }
    FunctionData& EnsureFnData() {
        if (!fn_data_) {
            fn_data_ = std::make_unique<FunctionData>();
        }
        return *fn_data_;
    }

private:
    std::unique_ptr<FunctionData> fn_data_{nullptr};
};

static_assert(sizeof(JSFunction) == 64, "sizeof(JSFunction) must be 64 bytes");

class JSGeneratorObject : public JSObject {
public:
    enum class State : uint8_t {
        SuspendedStart,
        SuspendedYield,
        Executing,
        Completed
    };

    struct SavedHandler {
        uint32_t target_offset{0};
        LexicalEnvironment* env{nullptr};
    };

    struct AsyncRequest {
        enum class Type : uint8_t { Next, Return, Throw };
        Type type{Type::Next};
        TaggedValue value{TaggedValue::Undefined()};
        JSPromise* promise{nullptr};
    };

    JSGeneratorObject(JSFunction* fn, std::vector<TaggedValue> args, TaggedValue this_val, LexicalEnvironment* env, Shape* shape = nullptr)
        : JSObject(HeapObjectType::JSGenerator, shape),
          function_(fn),
          args_storage_(CheckedStorageBytes(args.capacity(), sizeof(TaggedValue))),
          args_(std::move(args)),
          this_val_(this_val),
          environment_(env),
          state_(State::SuspendedStart) {}

    JSGeneratorObject(JSGeneratorObject&& other) noexcept = default;

    JSFunction* Function() const noexcept { return function_; }
    State GetState() const noexcept { return state_; }
    void SetState(State s) noexcept { state_ = s; }
    uint32_t PCOffset() const noexcept { return pc_offset_; }
    void SetPCOffset(uint32_t pc) noexcept { pc_offset_ = pc; }
    std::vector<TaggedValue>& SavedRegisters() noexcept { return saved_registers_; }
    void SaveRegisters(const std::vector<TaggedValue>& regs) {
        saved_registers_ = regs;
        if (IsOld()) {
            for (const auto& r : saved_registers_) {
                if (r.IsHeapObject()) RecordWriteBarrier(this, r);
            }
        }
    }
    const std::vector<TaggedValue>& Args() const noexcept { return args_; }
    TaggedValue ThisVal() const noexcept { return this_val_; }
    LexicalEnvironment* Environment() const noexcept { return environment_; }
    void SetEnvironment(LexicalEnvironment* env) noexcept {
        environment_ = env;
        if (env) RecordWriteBarrier(this, TaggedValue::FromHeapObject(env));
    }

    bool IsAsync() const noexcept { return function_ && function_->IsAsync(); }
    bool IsGenerator() const noexcept { return function_ && function_->IsGenerator(); }
    bool IsAsyncGenerator() const noexcept { return function_ && function_->IsAsync() && function_->IsGenerator(); }

    JSPromise* AsyncPromise() const noexcept { return async_promise_; }
    void SetAsyncPromise(JSPromise* p) noexcept {
        async_promise_ = p;
        if (p) RecordWriteBarrier(this, TaggedValue::FromHeapObject(p));
    }
    std::vector<SavedHandler>& SavedHandlers() noexcept { return saved_handlers_; }
    const std::vector<SavedHandler>& SavedHandlers() const noexcept { return saved_handlers_; }

    std::vector<AsyncRequest>& AsyncQueue() noexcept { return async_queue_; }
    const std::vector<AsyncRequest>& AsyncQueue() const noexcept { return async_queue_; }
    void EnqueueAsyncRequest(AsyncRequest::Type type, TaggedValue val, JSPromise* p) {
        async_queue_.push_back({type, val, p});
        if (IsOld()) {
            if (val.IsHeapObject()) RecordWriteBarrier(this, val);
            if (p) RecordWriteBarrier(this, TaggedValue::FromHeapObject(p));
        }
    }

    bool IsRunningAsync() const noexcept { return is_running_async_; }
    void SetRunningAsync(bool r) noexcept { is_running_async_ = r; }

    size_t ObjectSize() const override { return sizeof(JSGeneratorObject); }

    void IteratePointers(SlotVisitor* visitor) override {
        JSObject::IteratePointers(visitor);
        if (function_ != nullptr) {
            TaggedValue fn_val = TaggedValue::FromHeapObject(function_);
            visitor->Visit(&fn_val);
            if (fn_val.IsHeapObject()) function_ = static_cast<JSFunction*>(fn_val.AsHeapObject());
        }
        if (environment_ != nullptr) {
            TaggedValue env_val = TaggedValue::FromHeapObject(environment_);
            visitor->Visit(&env_val);
            if (env_val.IsHeapObject()) environment_ = static_cast<LexicalEnvironment*>(env_val.AsHeapObject());
        }
        if (async_promise_ != nullptr) {
            TaggedValue prom_val = TaggedValue::FromHeapObject(async_promise_);
            visitor->Visit(&prom_val);
            if (prom_val.IsHeapObject()) async_promise_ = static_cast<JSPromise*>(prom_val.AsHeapObject());
        }
        for (auto& sh : saved_handlers_) {
            if (sh.env != nullptr) {
                TaggedValue env_val = TaggedValue::FromHeapObject(sh.env);
                visitor->Visit(&env_val);
                if (env_val.IsHeapObject()) sh.env = static_cast<LexicalEnvironment*>(env_val.AsHeapObject());
            }
        }
        for (auto& req : async_queue_) {
            if (!req.value.IsEmpty()) visitor->Visit(&req.value);
            if (req.promise != nullptr) {
                TaggedValue prom_val = TaggedValue::FromHeapObject(req.promise);
                visitor->Visit(&prom_val);
                if (prom_val.IsHeapObject()) req.promise = static_cast<JSPromise*>(prom_val.AsHeapObject());
            }
        }
        if (!this_val_.IsEmpty()) visitor->Visit(&this_val_);
        for (auto& r : saved_registers_) {
            if (!r.IsEmpty()) visitor->Visit(&r);
        }
        for (auto& a : args_) {
            if (!a.IsEmpty()) visitor->Visit(&a);
        }
    }

    HeapObject* RelocateTo(void* dst) override {
        return new (dst) JSGeneratorObject(std::move(*this));
    }

private:
    JSFunction* function_{nullptr};
    MemoryCharge args_storage_;
    std::vector<TaggedValue> args_;
    TaggedValue this_val_{TaggedValue::Undefined()};
    LexicalEnvironment* environment_{nullptr};
    std::vector<TaggedValue> saved_registers_;
    uint32_t pc_offset_{0};
    State state_{State::SuspendedStart};
    JSPromise* async_promise_{nullptr};
    std::vector<SavedHandler> saved_handlers_;
    std::vector<AsyncRequest> async_queue_;
    bool is_running_async_{false};
};

/**
 * @brief Standard ECMAScript Error Object.
 */
class JSError : public JSObject {
public:
    JSError(std::string_view name, std::string_view message, Shape* shape = nullptr);
    JSError(JSError&& other) noexcept = default;

    const std::string& Name() const noexcept { return name_; }
    const std::string& Message() const noexcept { return message_; }

    size_t ObjectSize() const override { return sizeof(JSError); }
    void IteratePointers(SlotVisitor* visitor) override {
        JSObject::IteratePointers(visitor);
    }

    HeapObject* RelocateTo(void* dst) override {
        return new (dst) JSError(std::move(*this));
    }

private:
    MemoryCharge name_storage_;
    MemoryCharge message_storage_;
    std::string name_;
    std::string message_;
};

/**
 * @brief Standard ECMAScript Proxy Object implementing Meta-Object Protocol (MOP).
 */
class JSProxy : public JSObject {
public:
    JSProxy(TaggedValue target, TaggedValue handler, Shape* shape = nullptr)
        : JSObject(HeapObjectType::JSProxy, shape),
          target_(target),
          handler_(handler),
          is_revoked_(false),
          is_callable_(false) {
        if (target.IsHeapObject()) {
            auto* h = target.AsHeapObject();
            if (h->IsFunction() || h->IsNativeFunction()) {
                is_callable_ = true;
            } else if (h->IsProxy()) {
                is_callable_ = static_cast<JSProxy*>(h)->IsCallable();
            }
        }
    }
    JSProxy(JSProxy&& other) noexcept = default;

    AETHER_ALWAYS_INLINE TaggedValue GetTarget() const noexcept { return target_; }
    AETHER_ALWAYS_INLINE void SetTarget(TaggedValue t) noexcept {
        target_ = t;
        if (t.IsHeapObject()) RecordWriteBarrier(this, t);
    }

    AETHER_ALWAYS_INLINE TaggedValue GetHandler() const noexcept { return handler_; }
    AETHER_ALWAYS_INLINE void SetHandler(TaggedValue h) noexcept {
        handler_ = h;
        if (h.IsHeapObject()) RecordWriteBarrier(this, h);
    }

    AETHER_ALWAYS_INLINE bool IsRevoked() const noexcept { return is_revoked_; }
    AETHER_ALWAYS_INLINE bool IsCallable() const noexcept { return is_callable_; }
    void Revoke() noexcept {
        is_revoked_ = true;
        target_ = TaggedValue::Null();
        handler_ = TaggedValue::Null();
    }

    size_t ObjectSize() const override { return sizeof(JSProxy); }
    void IteratePointers(SlotVisitor* visitor) override {
        JSObject::IteratePointers(visitor);
        if (!target_.IsEmpty()) visitor->Visit(&target_);
        if (!handler_.IsEmpty()) visitor->Visit(&handler_);
    }

    HeapObject* RelocateTo(void* dst) override {
        return new (dst) JSProxy(std::move(*this));
    }

private:
    TaggedValue target_{TaggedValue::Null()};
    TaggedValue handler_{TaggedValue::Null()};
    bool is_revoked_{false};
    bool is_callable_{false};
};

/**
 * @brief Standard ECMAScript BigInt Object with arbitrary-precision limbs.
 */
class JSBigInt : public HeapObject {
public:
    explicit JSBigInt(int64_t val, Shape* shape = nullptr)
        : HeapObject(HeapObjectType::JSBigInt, shape), is_negative_(val < 0) {
        uint64_t mag = (val < 0) ? (val == INT64_MIN ? (static_cast<uint64_t>(INT64_MAX) + 1ULL) : static_cast<uint64_t>(-val)) : static_cast<uint64_t>(val);
        if (mag > 0) {
            detail::ReserveStorage(limbs_, limbs_storage_, (mag >> 32) ? 2 : 1);
            limbs_.push_back(static_cast<uint32_t>(mag & 0xFFFFFFFFULL));
            if (mag >> 32) {
                limbs_.push_back(static_cast<uint32_t>(mag >> 32));
            }
        }
        Normalize();
    }

    explicit JSBigInt(uint64_t val, Shape* shape = nullptr)
        : HeapObject(HeapObjectType::JSBigInt, shape), is_negative_(false) {
        if (val > 0) {
            detail::ReserveStorage(limbs_, limbs_storage_, (val >> 32) ? 2 : 1);
            limbs_.push_back(static_cast<uint32_t>(val & 0xFFFFFFFFULL));
            if (val >> 32) {
                limbs_.push_back(static_cast<uint32_t>(val >> 32));
            }
        }
        Normalize();
    }

    explicit JSBigInt(int val, Shape* shape = nullptr)
        : JSBigInt(static_cast<int64_t>(val), shape) {}

    explicit JSBigInt(std::string_view s, Shape* shape = nullptr)
        : HeapObject(HeapObjectType::JSBigInt, shape) {
        FromString(s);
    }

    explicit JSBigInt(bool is_neg, const std::vector<uint32_t>& limbs, Shape* shape = nullptr)
        : HeapObject(HeapObjectType::JSBigInt, shape), is_negative_(is_neg),
          limbs_storage_(CheckedStorageBytes(limbs.size(), sizeof(uint32_t))), limbs_(limbs) {
        limbs_storage_.Resize(CheckedStorageBytes(limbs_.capacity(), sizeof(uint32_t)));
        Normalize();
    }

    explicit JSBigInt(bool is_neg, std::vector<uint32_t>&& limbs, Shape* shape = nullptr)
        : HeapObject(HeapObjectType::JSBigInt, shape), is_negative_(is_neg),
          limbs_storage_(CheckedStorageBytes(limbs.capacity(), sizeof(uint32_t))), limbs_(std::move(limbs)) {
        Normalize();
    }

    JSBigInt(JSBigInt&& other) noexcept = default;

    AETHER_ALWAYS_INLINE bool IsZero() const noexcept { return limbs_.empty(); }
    AETHER_ALWAYS_INLINE bool IsNegative() const noexcept { return is_negative_; }
    AETHER_ALWAYS_INLINE const std::vector<uint32_t>& Limbs() const noexcept { return limbs_; }

    int64_t Value() const noexcept {
        return ToInt64();
    }

    uint64_t ToUint64() const noexcept {
        if (limbs_.empty()) return 0;
        uint64_t mag = limbs_[0];
        if (limbs_.size() > 1) {
            mag |= (static_cast<uint64_t>(limbs_[1]) << 32);
        }
        return is_negative_ ? (~mag + 1ULL) : mag;
    }

    int64_t ToInt64() const noexcept {
        return static_cast<int64_t>(ToUint64());
    }

    bool Equals(const JSBigInt& other) const noexcept {
        if (limbs_.empty() && other.limbs_.empty()) return true;
        if (is_negative_ != other.is_negative_) return false;
        return limbs_ == other.limbs_;
    }

    int CompareMagnitude(const JSBigInt& other) const noexcept {
        if (limbs_.size() != other.limbs_.size()) {
            return limbs_.size() > other.limbs_.size() ? 1 : -1;
        }
        for (size_t i = limbs_.size(); i-- > 0; ) {
            if (limbs_[i] != other.limbs_[i]) {
                return limbs_[i] > other.limbs_[i] ? 1 : -1;
            }
        }
        return 0;
    }

    JSBigInt* Add(const JSBigInt& other) const {
        if (limbs_.empty()) return Create(other.is_negative_, other.limbs_);
        if (other.limbs_.empty()) return Create(is_negative_, limbs_);

        if (is_negative_ == other.is_negative_) {
            MemoryCharge result_storage;
            std::vector<uint32_t> res_limbs;
            size_t max_len = std::max(limbs_.size(), other.limbs_.size());
            detail::ReserveStorage(res_limbs, result_storage, max_len + 1);
            uint64_t carry = 0;
            for (size_t i = 0; i < max_len || carry; ++i) {
                uint64_t a = (i < limbs_.size()) ? limbs_[i] : 0;
                uint64_t b = (i < other.limbs_.size()) ? other.limbs_[i] : 0;
                uint64_t sum = a + b + carry;
                res_limbs.push_back(static_cast<uint32_t>(sum & 0xFFFFFFFFULL));
                carry = sum >> 32;
            }
            return Create(is_negative_, std::move(res_limbs), std::move(result_storage));
        }

        int cmp = CompareMagnitude(other);
        if (cmp == 0) {
            return Create(0);
        }

        const auto& larger = (cmp > 0) ? limbs_ : other.limbs_;
        const auto& smaller = (cmp > 0) ? other.limbs_ : limbs_;
        bool result_neg = (cmp > 0) ? is_negative_ : other.is_negative_;

        MemoryCharge result_storage;
        std::vector<uint32_t> res_limbs;
        detail::ReserveStorage(res_limbs, result_storage, larger.size());
        uint64_t borrow = 0;
        for (size_t i = 0; i < larger.size(); ++i) {
            uint64_t a = larger[i];
            uint64_t b = (i < smaller.size()) ? smaller[i] : 0;
            if (a >= b + borrow) {
                res_limbs.push_back(static_cast<uint32_t>(a - b - borrow));
                borrow = 0;
            } else {
                res_limbs.push_back(static_cast<uint32_t>((a + (1ULL << 32)) - b - borrow));
                borrow = 1;
            }
        }
        return Create(result_neg, std::move(res_limbs), std::move(result_storage));
    }

    JSBigInt* Subtract(const JSBigInt& other) const {
        JSBigInt negated_other(!other.is_negative_, other.limbs_);
        return Add(negated_other);
    }

    JSBigInt* Multiply(const JSBigInt& other) const {
        return Create(MultiplyValue(other));
    }

    static void DivRemInternal(const std::vector<uint32_t>& u, const std::vector<uint32_t>& v,
                               std::vector<uint32_t>& q, std::vector<uint32_t>& r) {
        if (v.empty()) return;
        if (u.empty()) {
            q.clear();
            r.clear();
            return;
        }
        if (u.size() < v.size()) {
            q.clear();
            r = u;
            return;
        }
        if (u.size() == v.size()) {
            bool u_smaller = false;
            for (size_t i = u.size(); i-- > 0; ) {
                if (u[i] != v[i]) {
                    if (u[i] < v[i]) u_smaller = true;
                    break;
                }
            }
            if (u_smaller) {
                q.clear();
                r = u;
                return;
            }
        }
        if (v.size() == 1) {
            uint64_t divisor = v[0];
            uint64_t rem = 0;
            q.resize(u.size(), 0);
            for (size_t i = u.size(); i-- > 0; ) {
                uint64_t cur = (rem << 32) | u[i];
                q[i] = static_cast<uint32_t>(cur / divisor);
                rem = cur % divisor;
            }
            while (!q.empty() && q.back() == 0) q.pop_back();
            if (rem > 0) r.push_back(static_cast<uint32_t>(rem));
            return;
        }
        r.clear();
        q.resize(u.size(), 0);
        size_t top_bits = 0;
        for (uint32_t t = u.back(); t; t >>= 1) top_bits++;
        size_t total_bits = (u.size() - 1) * 32 + top_bits;

        for (size_t bit = total_bits; bit-- > 0; ) {
            uint32_t carry = 0;
            for (size_t i = 0; i < r.size(); ++i) {
                uint64_t shifted = (static_cast<uint64_t>(r[i]) << 1) | carry;
                r[i] = static_cast<uint32_t>(shifted & 0xFFFFFFFFULL);
                carry = static_cast<uint32_t>(shifted >> 32);
            }
            if (carry) r.push_back(carry);

            size_t u_limb_idx = bit / 32;
            size_t u_bit_idx = bit % 32;
            uint32_t in_bit = (u[u_limb_idx] >> u_bit_idx) & 1;
            if (in_bit) {
                if (r.empty()) r.push_back(1);
                else r[0] |= 1;
            }
            while (!r.empty() && r.back() == 0) r.pop_back();

            bool r_ge_v = false;
            if (r.size() > v.size()) {
                r_ge_v = true;
            } else if (r.size() == v.size()) {
                r_ge_v = true;
                for (size_t i = r.size(); i-- > 0; ) {
                    if (r[i] != v[i]) {
                        r_ge_v = (r[i] > v[i]);
                        break;
                    }
                }
            }

            if (r_ge_v) {
                uint64_t borrow = 0;
                for (size_t i = 0; i < r.size(); ++i) {
                    uint64_t a = r[i];
                    uint64_t b = (i < v.size()) ? v[i] : 0;
                    if (a >= b + borrow) {
                        r[i] = static_cast<uint32_t>(a - b - borrow);
                        borrow = 0;
                    } else {
                        r[i] = static_cast<uint32_t>((a + (1ULL << 32)) - b - borrow);
                        borrow = 1;
                    }
                }
                while (!r.empty() && r.back() == 0) r.pop_back();
                q[bit / 32] |= (1U << (bit % 32));
            }
        }
        while (!q.empty() && q.back() == 0) q.pop_back();
    }

    JSBigInt* Divide(const JSBigInt& other) const {
        if (other.limbs_.empty()) return nullptr; // Signal division by zero (RangeError)
        if (limbs_.empty()) return Create(0);
        MemoryCharge q_storage, r_storage;
        std::vector<uint32_t> q, r;
        detail::ReserveStorage(q, q_storage, limbs_.size());
        detail::ReserveStorage(r, r_storage, std::min(limbs_.size(), other.limbs_.size() + 1));
        DivRemInternal(limbs_, other.limbs_, q, r);
        return Create(is_negative_ != other.is_negative_, std::move(q), std::move(q_storage));
    }

    JSBigInt* Remainder(const JSBigInt& other) const {
        if (other.limbs_.empty()) return nullptr; // Signal division by zero (RangeError)
        if (limbs_.empty()) return Create(0);
        MemoryCharge q_storage, r_storage;
        std::vector<uint32_t> q, r;
        detail::ReserveStorage(q, q_storage, limbs_.size());
        detail::ReserveStorage(r, r_storage, std::min(limbs_.size(), other.limbs_.size() + 1));
        DivRemInternal(limbs_, other.limbs_, q, r);
        return Create(is_negative_, std::move(r), std::move(r_storage));
    }

    JSBigInt* Exponentiate(const JSBigInt& other) const {
        if (other.is_negative_) return nullptr; // Signal negative exponent (RangeError)
        if (other.limbs_.empty()) return Create(1);
        if (limbs_.empty()) return Create(0);

        // Arithmetic intermediates are stack-owned values. Only the returned
        // result enters the managed heap; no managed object is ever deleted.
        JSBigInt base(is_negative_, limbs_);
        JSBigInt result(1);

        const auto& exp_limbs = other.limbs_;
        size_t top_bits = 0;
        for (uint32_t t = exp_limbs.back(); t; t >>= 1) top_bits++;
        size_t total_bits = (exp_limbs.size() - 1) * 32 + top_bits;

        for (size_t bit = 0; bit < total_bits; ++bit) {
            uint32_t bit_val = (exp_limbs[bit / 32] >> (bit % 32)) & 1;
            if (bit_val) {
                JSBigInt next = result.MultiplyValue(base);
                result.SwapValue(next);
            }
            if (bit + 1 < total_bits) {
                JSBigInt next_base = base.MultiplyValue(base);
                base.SwapValue(next_base);
            }
        }
        return Create(std::move(result));
    }

    bool LessThan(const JSBigInt& other) const noexcept {
        if (is_negative_ != other.is_negative_) {
            return is_negative_;
        }
        if (limbs_.size() != other.limbs_.size()) {
            return is_negative_ ? (limbs_.size() > other.limbs_.size()) : (limbs_.size() < other.limbs_.size());
        }
        for (size_t i = limbs_.size(); i-- > 0; ) {
            if (limbs_[i] != other.limbs_[i]) {
                return is_negative_ ? (limbs_[i] > other.limbs_[i]) : (limbs_[i] < other.limbs_[i]);
            }
        }
        return false;
    }

    JSBigInt* Negate() const {
        if (limbs_.empty()) return Create(0);
        return Create(!is_negative_, limbs_);
    }

    JSBigInt* BitwiseNot() const {
        // ~x == -x - 1
        if (limbs_.empty()) {
            // ~0n == -1n
            return Create(-1);
        }
        if (!is_negative_) {
            // x > 0 => -(x + 1)
            auto new_limbs = limbs_;
            uint64_t carry = 1;
            for (size_t i = 0; i < new_limbs.size() && carry; ++i) {
                uint64_t sum = static_cast<uint64_t>(new_limbs[i]) + carry;
                new_limbs[i] = static_cast<uint32_t>(sum & 0xFFFFFFFFULL);
                carry = sum >> 32;
            }
            if (carry) new_limbs.push_back(static_cast<uint32_t>(carry));
            return Create(true, std::move(new_limbs));
        } else {
            // x < 0 => +(|x| - 1)
            auto new_limbs = limbs_;
            uint64_t borrow = 1;
            for (size_t i = 0; i < new_limbs.size() && borrow; ++i) {
                if (new_limbs[i] >= borrow) {
                    new_limbs[i] -= static_cast<uint32_t>(borrow);
                    borrow = 0;
                } else {
                    new_limbs[i] = 0xFFFFFFFFU;
                    borrow = 1;
                }
            }
            while (!new_limbs.empty() && new_limbs.back() == 0) new_limbs.pop_back();
            return Create(false, std::move(new_limbs));
        }
    }

    enum class BitwiseOp { And, Or, Xor };

    JSBigInt* BitwiseBinary(const JSBigInt& other, BitwiseOp op) const {
        bool x_is_neg = is_negative_ && !limbs_.empty();
        bool y_is_neg = other.is_negative_ && !other.limbs_.empty();

        bool res_is_neg = false;
        if (op == BitwiseOp::And) res_is_neg = (x_is_neg && y_is_neg);
        else if (op == BitwiseOp::Or) res_is_neg = (x_is_neg || y_is_neg);
        else if (op == BitwiseOp::Xor) res_is_neg = (x_is_neg != y_is_neg);

        auto get_mag_m1 = [](const JSBigInt& bi) {
            auto res = bi.limbs_;
            uint64_t borrow = 1;
            for (size_t i = 0; i < res.size() && borrow; ++i) {
                if (res[i] >= borrow) {
                    res[i] -= static_cast<uint32_t>(borrow);
                    borrow = 0;
                } else {
                    res[i] = 0xFFFFFFFFU;
                    borrow = 1;
                }
            }
            while (!res.empty() && res.back() == 0) res.pop_back();
            return res;
        };

        std::vector<uint32_t> x_m1 = x_is_neg ? get_mag_m1(*this) : std::vector<uint32_t>{};
        std::vector<uint32_t> y_m1 = y_is_neg ? get_mag_m1(other) : std::vector<uint32_t>{};

        size_t max_len = std::max(limbs_.size(), other.limbs_.size());
        if (x_is_neg) max_len = std::max(max_len, x_m1.size());
        if (y_is_neg) max_len = std::max(max_len, y_m1.size());
        if (max_len == 0) {
            return Create(res_is_neg ? -1 : 0);
        }

        std::vector<uint32_t> c(max_len);
        for (size_t i = 0; i < max_len; ++i) {
            uint32_t a = x_is_neg ? ~((i < x_m1.size()) ? x_m1[i] : 0U)
                                  : ((i < limbs_.size()) ? limbs_[i] : 0U);
            uint32_t b = y_is_neg ? ~((i < y_m1.size()) ? y_m1[i] : 0U)
                                  : ((i < other.limbs_.size()) ? other.limbs_[i] : 0U);
            if (op == BitwiseOp::And) c[i] = a & b;
            else if (op == BitwiseOp::Or) c[i] = a | b;
            else if (op == BitwiseOp::Xor) c[i] = a ^ b;
        }

        if (!res_is_neg) {
            while (!c.empty() && c.back() == 0) c.pop_back();
            return Create(false, std::move(c));
        } else {
            uint64_t carry = 1;
            for (size_t i = 0; i < c.size(); ++i) {
                uint64_t sum = static_cast<uint64_t>(static_cast<uint32_t>(~c[i])) + carry;
                c[i] = static_cast<uint32_t>(sum & 0xFFFFFFFFULL);
                carry = sum >> 32;
            }
            if (carry) c.push_back(static_cast<uint32_t>(carry));
            while (!c.empty() && c.back() == 0) c.pop_back();
            return Create(true, std::move(c));
        }
    }

    JSBigInt* BitwiseAnd(const JSBigInt& other) const {
        return BitwiseBinary(other, BitwiseOp::And);
    }

    JSBigInt* BitwiseOr(const JSBigInt& other) const {
        return BitwiseBinary(other, BitwiseOp::Or);
    }

    JSBigInt* BitwiseXor(const JSBigInt& other) const {
        return BitwiseBinary(other, BitwiseOp::Xor);
    }

    JSBigInt* ShiftLeft(const JSBigInt& other) const {
        if (other.is_negative_ && !other.limbs_.empty()) {
            JSBigInt neg_other(false, other.limbs_);
            return ShiftRight(neg_other);
        }
        if (other.limbs_.empty() || limbs_.empty()) {
            return Create(is_negative_, limbs_);
        }
        if (other.limbs_.size() > 1 || other.limbs_[0] > 1000000) {
            return nullptr;
        }
        uint32_t shift = other.limbs_[0];
        uint32_t word_shift = shift / 32;
        uint32_t bit_shift = shift % 32;
        std::vector<uint32_t> res(word_shift, 0);
        uint64_t carry = 0;
        for (uint32_t l : limbs_) {
            uint64_t val = (static_cast<uint64_t>(l) << bit_shift) | carry;
            res.push_back(static_cast<uint32_t>(val & 0xFFFFFFFFULL));
            carry = val >> 32;
        }
        if (carry) res.push_back(static_cast<uint32_t>(carry));
        return Create(is_negative_, std::move(res));
    }

    JSBigInt* ShiftRight(const JSBigInt& other) const {
        if (other.is_negative_ && !other.limbs_.empty()) {
            JSBigInt neg_other(false, other.limbs_);
            return ShiftLeft(neg_other);
        }
        if (other.limbs_.empty() || limbs_.empty()) {
            return Create(is_negative_, limbs_);
        }
        if (other.limbs_.size() > 1 || other.limbs_[0] >= limbs_.size() * 32) {
            if (is_negative_) return Create(-1);
            else return Create(0);
        }
        uint32_t shift = other.limbs_[0];
        uint32_t word_shift = shift / 32;
        uint32_t bit_shift = shift % 32;
        bool has_lost_bits = false;
        for (uint32_t i = 0; i < word_shift && i < limbs_.size(); ++i) {
            if (limbs_[i] != 0) has_lost_bits = true;
        }
        if (bit_shift > 0 && word_shift < limbs_.size()) {
            if ((limbs_[word_shift] & ((1U << bit_shift) - 1)) != 0) {
                has_lost_bits = true;
            }
        }
        std::vector<uint32_t> res;
        for (size_t i = word_shift; i < limbs_.size(); ++i) {
            uint64_t val = (static_cast<uint64_t>(limbs_[i]) >> bit_shift);
            if (i + 1 < limbs_.size() && bit_shift > 0) {
                val |= (static_cast<uint64_t>(limbs_[i + 1]) << (32 - bit_shift)) & 0xFFFFFFFFULL;
            }
            res.push_back(static_cast<uint32_t>(val));
        }
        while (!res.empty() && res.back() == 0) res.pop_back();
        if (is_negative_ && has_lost_bits) {
            uint64_t carry = 1;
            for (size_t i = 0; i < res.size() && carry; ++i) {
                uint64_t sum = static_cast<uint64_t>(res[i]) + carry;
                res[i] = static_cast<uint32_t>(sum & 0xFFFFFFFFULL);
                carry = sum >> 32;
            }
            if (carry) res.push_back(static_cast<uint32_t>(carry));
        }
        return Create(is_negative_, std::move(res));
    }

    std::string StringValue() const {
        if (limbs_.empty()) return "0";
        std::vector<uint32_t> copy = limbs_;
        std::string res;
        while (!copy.empty()) {
            uint64_t rem = 0;
            for (size_t i = copy.size(); i-- > 0; ) {
                uint64_t cur = (rem << 32) | copy[i];
                copy[i] = static_cast<uint32_t>(cur / 10);
                rem = cur % 10;
            }
            while (!copy.empty() && copy.back() == 0) copy.pop_back();
            res.push_back('0' + static_cast<char>(rem));
        }
        if (is_negative_) res.push_back('-');
        std::reverse(res.begin(), res.end());
        return res;
    }

    size_t ObjectSize() const override { return sizeof(JSBigInt); }
    void IteratePointers(SlotVisitor*) override {}
    HeapObject* RelocateTo(void* dst) override {
        return new (dst) JSBigInt(std::move(*this));
    }

    static JSBigInt* Create(int64_t value);
    static JSBigInt* Create(uint64_t value);
    static JSBigInt* Create(int value) { return Create(static_cast<int64_t>(value)); }

private:
    // Implemented in heap_object.cpp with heap.h's allocation facade visible.
    // Materialize an owned value before managed allocation can move operands.
    static JSBigInt* Create(bool negative, const std::vector<uint32_t>& limbs);
    static JSBigInt* Create(bool negative, std::vector<uint32_t>&& limbs);
    static JSBigInt* Create(bool negative, std::vector<uint32_t>&& limbs, MemoryCharge&& charge);
    static JSBigInt* Create(JSBigInt&& value);

    void SwapValue(JSBigInt& other) noexcept {
        std::swap(is_negative_, other.is_negative_);
        std::swap(limbs_storage_, other.limbs_storage_);
        limbs_.swap(other.limbs_);
    }

    JSBigInt MultiplyValue(const JSBigInt& other) const {
        JSBigInt result(0);
        if (limbs_.empty() || other.limbs_.empty()) return result;
        if (other.limbs_.size() > kMaxArrayLength - limbs_.size()) {
            throw std::length_error("BigInt size limit exceeded");
        }
        const size_t size = limbs_.size() + other.limbs_.size();
        detail::ReserveStorage(result.limbs_, result.limbs_storage_, size);
        result.limbs_.resize(size, 0);
        result.is_negative_ = is_negative_ != other.is_negative_;
        for (size_t i = 0; i < limbs_.size(); ++i) {
            uint64_t carry = 0;
            for (size_t j = 0; j < other.limbs_.size() || carry; ++j) {
                uint64_t cur = result.limbs_[i + j] + carry;
                if (j < other.limbs_.size()) cur += static_cast<uint64_t>(limbs_[i]) * other.limbs_[j];
                result.limbs_[i + j] = static_cast<uint32_t>(cur);
                carry = cur >> 32;
            }
        }
        result.Normalize();
        return result;
    }

    void Normalize() {
        while (!limbs_.empty() && limbs_.back() == 0) {
            limbs_.pop_back();
        }
        if (limbs_.empty()) {
            is_negative_ = false;
        }
    }

    void FromString(std::string_view s) {
        if (s.size() > kMaxStringLength) throw std::length_error("BigInt input is too long");
        limbs_.clear();
        is_negative_ = false;
        if (s.empty()) return;
        size_t idx = 0;
        if (s[idx] == '-') {
            is_negative_ = true;
            idx++;
        } else if (s[idx] == '+') {
            idx++;
        }
        if (idx >= s.size()) return;

        int base = 10;
        if (s.size() - idx >= 2 && s[idx] == '0') {
            char p = s[idx + 1];
            if (p == 'x' || p == 'X') {
                base = 16;
                idx += 2;
            } else if (p == 'b' || p == 'B') {
                base = 2;
                idx += 2;
            } else if (p == 'o' || p == 'O') {
                base = 8;
                idx += 2;
            }
        }

        for (; idx < s.size(); ++idx) {
            char c = s[idx];
            if (c == 'n' || c == 'N') break;
            uint32_t d = 0;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else break;

            if (d >= static_cast<uint32_t>(base)) break;

            uint64_t carry = d;
            for (size_t i = 0; i < limbs_.size(); ++i) {
                uint64_t prod = static_cast<uint64_t>(limbs_[i]) * base + carry;
                limbs_[i] = static_cast<uint32_t>(prod & 0xFFFFFFFFULL);
                carry = prod >> 32;
            }
            if (carry) {
                detail::ReserveStorage(limbs_, limbs_storage_, limbs_.size() + 1);
                limbs_.push_back(static_cast<uint32_t>(carry));
            }
        }
        Normalize();
    }

    bool is_negative_{false};
    MemoryCharge limbs_storage_;
    std::vector<uint32_t> limbs_;
};

} // namespace aether

#endif // AETHER_HEAP_OBJECT_H
