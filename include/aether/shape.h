#ifndef AETHER_SHAPE_H
#define AETHER_SHAPE_H

#include "aether/common.h"
#include "aether/value.h"
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <string>
#include <string_view>
#include <memory>
#include <functional>

namespace aether {

class Shape;

enum class PropertyAttributes : uint8_t {
    None         = 0,
    Writable     = 1 << 0,
    Enumerable   = 1 << 1,
    Configurable = 1 << 2,
    Default      = Writable | Enumerable | Configurable
};

inline constexpr PropertyAttributes operator|(PropertyAttributes a, PropertyAttributes b) {
    return static_cast<PropertyAttributes>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

inline constexpr bool operator&(PropertyAttributes a, PropertyAttributes b) {
    return (static_cast<uint8_t>(a) & static_cast<uint8_t>(b)) != 0;
}

/**
 * @brief Property descriptor defining layout position and attributes within JSObject.
 */
struct PropertyDescriptor {
    uint32_t slot_index;
    PropertyAttributes attributes;
    bool is_in_object;
};

namespace detail {

inline uint64_t HashStringView(std::string_view sv) noexcept {
    // FNV-1a 64-bit
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : sv) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
        return static_cast<size_t>(HashStringView(sv));
    }
    size_t operator()(const std::string& s) const noexcept {
        return static_cast<size_t>(HashStringView(s));
    }
};

struct TransparentStringEqual {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept {
        return a == b;
    }
};

struct DescriptorEntry {
    std::string key;
    uint64_t hash;
    PropertyDescriptor desc;
};

struct SharedDescriptorArray {
    std::vector<DescriptorEntry> entries;
    std::unique_ptr<std::unordered_map<std::string, uint32_t, TransparentStringHash, TransparentStringEqual>> index_map;

    static constexpr size_t kLinearLookupThreshold = 16;

    void Append(std::string_view key, uint64_t hash, PropertyDescriptor desc) {
        uint32_t idx = static_cast<uint32_t>(entries.size());
        entries.push_back(DescriptorEntry{std::string(key), hash, desc});
        if (entries.size() > kLinearLookupThreshold) {
            if (!index_map) {
                index_map = std::make_unique<std::unordered_map<std::string, uint32_t, TransparentStringHash, TransparentStringEqual>>();
                index_map->reserve(entries.size() * 2);
                for (uint32_t i = 0; i < entries.size(); ++i) {
                    (*index_map)[entries[i].key] = i;
                }
            } else {
                (*index_map)[entries[idx].key] = idx;
            }
        }
    }
};

} // namespace detail

/**
 * @brief Shape (Hidden Class / Map) representing immutable object topology.
 *
 * Uses a shared DescriptorArray (O(1) linear-chain transitions, zero-allocation
 * string_view lookups) and an inline single-transition slot to avoid allocating
 * hash maps for non-branching shape chains.
 */
class Shape {
public:
    Shape(uint32_t id, Shape* parent, std::string_view transition_key, TaggedValue prototype)
        : id_(id),
          parent_(parent),
          transition_key_(transition_key),
          transition_hash_(parent ? detail::HashStringView(transition_key) : 0),
          prototype_(prototype),
          num_properties_(parent ? parent->num_properties_ + 1 : 0) {
        if (!parent) {
            descriptors_ = std::make_shared<detail::SharedDescriptorArray>();
        } else {
            if (parent->descriptors_ && parent->descriptors_->entries.size() == parent->num_properties_) {
                // Fast path: extend shared DescriptorArray in O(1) with zero map copy.
                descriptors_ = parent->descriptors_;
            } else {
                // Branch path: fork only the parent's live prefix.
                descriptors_ = std::make_shared<detail::SharedDescriptorArray>();
                descriptors_->entries.reserve(parent->num_properties_ + 1);
                for (uint32_t i = 0; i < parent->num_properties_; ++i) {
                    const auto& e = parent->descriptors_->entries[i];
                    descriptors_->Append(e.key, e.hash, e.desc);
                }
            }
            PropertyDescriptor desc{
                .slot_index = num_properties_ - 1,
                .attributes = PropertyAttributes::Default,
                .is_in_object = (num_properties_ - 1) < kDefaultInObjectProperties
            };
            descriptors_->Append(transition_key, transition_hash_, desc);
        }
    }

    uint32_t Id() const noexcept { return id_; }
    Shape* Parent() const noexcept { return parent_; }
    uint32_t PropertyCount() const noexcept { return num_properties_; }
    TaggedValue Prototype() const noexcept { return prototype_; }
    const std::string& TransitionKey() const noexcept { return transition_key_; }

    // Returned pointer is valid until the next transition on this shape tree.
    const PropertyDescriptor* LookupProperty(std::string_view key) const noexcept {
        if (AETHER_UNLIKELY(num_properties_ == 0 || !descriptors_)) return nullptr;
        const auto& entries = descriptors_->entries;
        if (AETHER_LIKELY(num_properties_ <= detail::SharedDescriptorArray::kLinearLookupThreshold || !descriptors_->index_map)) {
            const uint64_t h = detail::HashStringView(key);
            for (uint32_t i = num_properties_; i-- > 0;) {
                const auto& e = entries[i];
                if (e.hash == h && e.key == key) {
                    return &e.desc;
                }
            }
            return nullptr;
        }
        auto it = descriptors_->index_map->find(key);
        if (it != descriptors_->index_map->end() && it->second < num_properties_) {
            return &entries[it->second].desc;
        }
        return nullptr;
    }

    // Iterates properties strictly in creation (slot_index) order.
    template <typename Fn>
    void ForEachDescriptor(Fn&& fn) const {
        if (!descriptors_) return;
        const auto& entries = descriptors_->entries;
        for (uint32_t i = 0; i < num_properties_; ++i) {
            fn(entries[i].key, entries[i].desc);
        }
    }

    Shape* FindOrCreateTransition(std::string_view key, uint32_t next_id, TaggedValue proto) {
        const uint64_t h = detail::HashStringView(key);
        // Fast path: inline single transition (zero hash-map allocation)
        if (single_child_) {
            if (single_hash_ == h && single_child_->transition_key_ == key) {
                return single_child_.get();
            }
        } else if (!transitions_) {
            single_child_ = std::make_unique<Shape>(next_id, this, key, proto);
            single_hash_ = h;
            return single_child_.get();
        }
        // Promote inline child to hash map on first branch
        if (!transitions_) {
            transitions_ = std::make_unique<TransitionMap>();
            if (single_child_) {
                (*transitions_)[single_child_->transition_key_] = std::move(single_child_);
                single_hash_ = 0;
            }
        }
        auto it = transitions_->find(key);
        if (it != transitions_->end()) {
            return it->second.get();
        }
        auto child = std::make_unique<Shape>(next_id, this, key, proto);
        Shape* raw_ptr = child.get();
        (*transitions_)[child->transition_key_] = std::move(child);
        return raw_ptr;
    }

    size_t TransitionCount() const noexcept {
        return (single_child_ ? 1 : 0) + (transitions_ ? transitions_->size() : 0);
    }

    size_t TotalTreeShapeCount() const noexcept {
        size_t count = 1;
        if (single_child_) count += single_child_->TotalTreeShapeCount();
        if (transitions_) {
            for (const auto& pair : *transitions_) {
                if (pair.second) count += pair.second->TotalTreeShapeCount();
            }
        }
        return count;
    }

    void PruneDeadTransitions(const std::unordered_set<Shape*>& live_shapes) {
        if (single_child_) {
            if (live_shapes.find(single_child_.get()) == live_shapes.end()) {
                single_child_.reset();
                single_hash_ = 0;
            } else {
                single_child_->PruneDeadTransitions(live_shapes);
            }
        }
        if (transitions_) {
            for (auto it = transitions_->begin(); it != transitions_->end(); ) {
                Shape* child = it->second.get();
                if (live_shapes.find(child) == live_shapes.end()) {
                    it = transitions_->erase(it);
                } else {
                    child->PruneDeadTransitions(live_shapes);
                    ++it;
                }
            }
            if (transitions_->empty()) {
                transitions_.reset();
            }
        }
    }

    void UpdatePointers(const std::function<HeapObject*(HeapObject*)>& relocator) {
        if (prototype_.IsHeapObject()) {
            HeapObject* p = prototype_.AsHeapObject();
            if (p) {
                HeapObject* new_p = relocator(p);
                if (new_p != p) {
                    prototype_ = TaggedValue::FromHeapObject(new_p);
                }
            }
        }
        if (single_child_) single_child_->UpdatePointers(relocator);
        if (transitions_) {
            for (auto& pair : *transitions_) {
                if (pair.second) pair.second->UpdatePointers(relocator);
            }
        }
    }

    static constexpr uint32_t kDefaultInObjectProperties = 2;

private:
    using TransitionMap = std::unordered_map<
        std::string, std::unique_ptr<Shape>,
        detail::TransparentStringHash, detail::TransparentStringEqual>;

    uint32_t id_;
    Shape* parent_{nullptr};
    std::string transition_key_{};
    uint64_t transition_hash_{0};
    TaggedValue prototype_{TaggedValue::Null()};
    uint32_t num_properties_{0};

    std::shared_ptr<detail::SharedDescriptorArray> descriptors_;

    // Inline single transition for non-branching chains; hash map only on branches
    std::unique_ptr<Shape> single_child_;
    uint64_t single_hash_{0};
    std::unique_ptr<TransitionMap> transitions_;
};

} // namespace aether

#endif // AETHER_SHAPE_H
