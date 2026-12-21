/*****************************************************************************
 * Copyright (c) 2014-2026 OpenRCT2 developers
 *
 * For a complete list of all authors, please refer to contributors.md
 * Interested in contributing? Visit https://github.com/OpenRCT2/OpenRCT2
 *
 * OpenRCT2 is licensed under the GNU General Public License version 3.
 *****************************************************************************/

#pragma once

#include "Location.hpp"

#include <cstdint>
#include <vector>

template<typename T>
class TilePointerIndex
{
    std::vector<T*> TilePointers;
    uint16_t MapSize{};

public:
    TilePointerIndex() = default;

    explicit TilePointerIndex(const uint16_t mapSize, T* tileElements, size_t count)
    {
        MapSize = mapSize;
        TilePointers.resize(static_cast<size_t>(MapSize) * MapSize, nullptr);

        size_t index = 0;
        size_t tileIndex = 0;
        for (size_t y = 0; y < MapSize; y++)
        {
            for (size_t x = 0; x < MapSize; x++)
            {
                if (index >= count)
                    return;

                const auto firstElementIndex = index;
                while (index < count && !tileElements[index].isLastForTile())
                {
                    index++;
                }

                // A truncated or corrupt element list may not contain a tile terminator.
                // Leave this and subsequent tiles empty instead of reading past the buffer.
                if (index >= count)
                    return;

                TilePointers[tileIndex++] = &tileElements[firstElementIndex];
                index++;
            }
        }
    }

    T* GetFirstElementAt(TileCoordsXY coords)
    {
        return TilePointers[coords.x + (coords.y * MapSize)];
    }

    void SetTile(TileCoordsXY coords, T* tileElement)
    {
        TilePointers[coords.x + (coords.y * MapSize)] = tileElement;
    }
};
