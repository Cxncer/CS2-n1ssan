#pragma once

#include <cstdint>

namespace GloveAttributeManager
{
    bool Create(std::uintptr_t item, int paintKit, float wear, int seed);
    void Remove(std::uintptr_t item);

    // Forget every recorded view. Called from the glove state reset (round /
    // match transition): a record whose item address was recycled by CS2 would
    // otherwise make Create() refuse for an address that is no longer ours.
    void Reset();
}
