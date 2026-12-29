#pragma once

#include "SceneObject.h"

#include <cstddef>
#include <iterator>

// The objects of a scene as the renderer draws them. A model with several material slots is drawn
// through one render-only stand-in per slot (see Renderer::renderables), each an ordinary
// one-mesh, one-material object. They follow the scene's own objects, so indices below
// sceneCount() are the scene's.
class RenderableList {
public:
    RenderableList() = default;
    RenderableList(const SceneObject* objects, size_t objectCount, const SceneObject* slotObjects, size_t slotCount)
        : scene(objects), sceneSize(objectCount), slots(slotObjects), slotSize(slotCount) {}

    size_t size() const { return sceneSize + slotSize; }
    size_t sceneCount() const { return sceneSize; }
    bool empty() const { return size() == 0; }
    const SceneObject& operator[](size_t index) const {
        return index < sceneSize ? scene[index] : slots[index - sceneSize];
    }
    const SceneObject& front() const { return (*this)[0]; }
    // Address of the scene's object array: which scene this is, not a way to reach the slots.
    const SceneObject* data() const { return scene; }
    size_t indexOf(const SceneObject* object) const {
        if (slotSize > 0 && object >= slots && object < slots + slotSize) {
            return sceneSize + static_cast<size_t>(object - slots);
        }
        return static_cast<size_t>(object - scene);
    }

    class iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = SceneObject;
        using difference_type = std::ptrdiff_t;
        using pointer = const SceneObject*;
        using reference = const SceneObject&;

        iterator(const RenderableList* owner, size_t at) : list(owner), index(at) {}
        reference operator*() const { return (*list)[index]; }
        pointer operator->() const { return &(*list)[index]; }
        iterator& operator++() { ++index; return *this; }
        iterator operator++(int) { iterator before = *this; ++index; return before; }
        bool operator==(const iterator& other) const { return index == other.index; }
        bool operator!=(const iterator& other) const { return index != other.index; }

    private:
        const RenderableList* list;
        size_t index;
    };
    iterator begin() const { return iterator(this, 0); }
    iterator end() const { return iterator(this, size()); }

private:
    const SceneObject* scene = nullptr;
    size_t sceneSize = 0;
    const SceneObject* slots = nullptr;
    size_t slotSize = 0;
};

// Whether a mesh is drawn for this very object. False for a model with several material slots:
// its slot objects draw it.
inline bool DrawsOwnMesh(const SceneObject& obj) {
    return HasRendererComponent(obj) && !IsMultiMaterialModel(obj);
}

// Slot objects have ids of their own, stable for as long as the object exists.
constexpr int kMaxMaterialSlots = 256;
constexpr int kFirstSlotObjectId = 1000;
inline int SlotObjectId(int ownerId, int slot) {
    return -(kFirstSlotObjectId + ownerId * kMaxMaterialSlots + slot);
}
// The scene object a renderable belongs to: itself, or the owner of a slot object.
inline int RenderOwnerId(const SceneObject& obj) {
    return obj.id <= -kFirstSlotObjectId ? (-obj.id - kFirstSlotObjectId) / kMaxMaterialSlots : obj.id;
}
