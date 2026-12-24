#include "skin/glove_attribute_manager.h"

#include <windows.h>

#include "config/offsets.h"
#include "diagnostics/log.h"
#include "sdk/functions.h"
#include "sdk/item_view.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace
{
    constexpr std::uint16_t GLOVE_ATTR_PAINT = 6;
    constexpr std::uint16_t GLOVE_ATTR_SEED = 7;
    constexpr std::uint16_t GLOVE_ATTR_WEAR = 8;
    constexpr std::size_t ATTRIBUTE_COUNT = 3;
    constexpr std::size_t EXTRA_CAPACITY = 8;

    std::unordered_map<std::uintptr_t, EconItemAttribute_t*> g_owned;
    std::mutex g_mutex;

    void SetFloat(EconItemAttribute_t& attribute, std::uint16_t definition, float value)
    {
        attribute.defIndex = definition;
        attribute.value = value;
        attribute.initialValue = value;
    }
}

namespace GloveAttributeManager
{
    bool Create(std::uintptr_t item, int paintKit, float wear, int seed)
    {
        if (!item || paintKit <= 0 || !pMemAlloc || !pMemFree ||
            !g_off.AttributeList_Attributes)
            return false;

        AttributeVector_t* vector = GetAttributeVector(item);
        if (!vector)
            return false;

        std::lock_guard<std::mutex> lock(g_mutex);

        // A record left behind by a view CS2 has since replaced is stale, and
        // acting on it was the "CT gloves stay default for the rest of the
        // round" lockout: Remove() gave up on the pointer mismatch without
        // dropping the record, and Create() then refused forever for an address
        // that no longer holds our attributes.
        const auto recorded = g_owned.find(item);

        if (recorded != g_owned.end())
        {
            const bool live =
                reinterpret_cast<EconItemAttribute_t*>(vector->data) ==
                    recorded->second &&
                vector->size > 0;

            g_owned.erase(recorded);

            if (live)
            {
                // Genuinely ours and in use: let the caller decide.
                return false;
            }
        }

        // A list CS2 populated itself stands in the way. Clearing it here rather
        // than refusing is what keeps a rebuilt view from blocking the apply: the
        // header is validated and freed the same way the weapon path does it.
        if ((vector->size != 0 || vector->data != 0) && !EconAttr_Remove(item))
            return false;

        constexpr std::size_t capacity = ATTRIBUTE_COUNT + EXTRA_CAPACITY;
        const std::size_t bytes = capacity * sizeof(EconItemAttribute_t);
        auto* attributes = static_cast<EconItemAttribute_t*>(MemAlloc(bytes));
        if (!attributes)
            return false;

        std::memset(attributes, 0, bytes);
        SetFloat(attributes[0], GLOVE_ATTR_PAINT, static_cast<float>(paintKit));
        SetFloat(attributes[1], GLOVE_ATTR_SEED, static_cast<float>((std::max)(0, seed)));
        SetFloat(attributes[2], GLOVE_ATTR_WEAR, (std::clamp)(wear, 0.0001f, 1.0f));

        try
        {
            if (!g_owned.emplace(item, attributes).second)
            {
                MemFree(attributes);
                return false;
            }
        }
        catch (...)
        {
            MemFree(attributes);
            return false;
        }

        vector->size = static_cast<std::int32_t>(ATTRIBUTE_COUNT);
        vector->pad = 0;
        vector->data = reinterpret_cast<std::uintptr_t>(attributes);
        vector->allocationCount = static_cast<std::int32_t>(capacity);
        vector->growSizeAndFlags = UTL_VECTOR_FIXED_FLAGS;
        return true;
    }

    // Detaches one recorded buffer from its view and frees it. The record must
    // already be out of the map.
    //
    // A view that no longer points at the buffer had it orphaned by a rebuild:
    // the buffer is still ours, and freeing it cannot reach the game. A view that
    // does point at it has it detached first, so the game is never left holding a
    // pointer to memory freed under it.
    void Release(std::uintptr_t item, EconItemAttribute_t* owned)
    {
        if (!owned)
            return;

        // A record can outlive its view: CS2 frees the glove item view when the
        // match or the pawn goes away, and Reset() used to dereference that
        // freed memory (GloveAttributeManager::Release faulted in ResetGloves).
        // Probe the view here; if it is gone, drop the record without touching
        // or freeing the buffer the view may already have released.
        bool live = false;

        __try
        {
            AttributeVector_t* vector = GetAttributeVector(item);

            if (vector &&
                vector->data == reinterpret_cast<std::uintptr_t>(owned))
            {
                vector->size = 0;
                vector->pad = 0;
                vector->data = 0;
                vector->allocationCount = 0;
                vector->growSizeAndFlags = 0;
            }

            live = true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            live = false;
        }

        if (!live)
        {
            static uint64_t staleDrops = 0;
            ++staleDrops;

            if (staleDrops <= 4 || (staleDrops % 32) == 0)
            {
                Log("[gloves] dropped a stale glove attribute record (item view is gone): item=%p",
                    reinterpret_cast<void*>(item));
            }

            return;
        }

        if (pMemFree)
            MemFree(owned);
    }

    void Remove(std::uintptr_t item)
    {
        if (!item)
            return;

        std::lock_guard<std::mutex> lock(g_mutex);

        const auto it = g_owned.find(item);
        if (it == g_owned.end())
            return;

        EconItemAttribute_t* owned = it->second;
        g_owned.erase(it);

        Release(item, owned);
    }

    void Reset()
    {
        std::lock_guard<std::mutex> lock(g_mutex);

        for (const auto& entry : g_owned)
            Release(entry.first, entry.second);

        g_owned.clear();
    }
}
