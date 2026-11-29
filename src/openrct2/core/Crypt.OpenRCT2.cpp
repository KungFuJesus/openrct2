/*****************************************************************************
 * Copyright (c) 2014-2026 OpenRCT2 developers
 *
 * For a complete list of all authors, please refer to contributors.md
 * Interested in contributing? Visit https://github.com/OpenRCT2/OpenRCT2
 *
 * OpenRCT2 is licensed under the GNU General Public License version 3.
 *****************************************************************************/

#include "Crypt.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>

using namespace OpenRCT2::Crypt;

class OpenRCT2FNV1aAlgorithm final : public FNV1aAlgorithm
{
private:
    static constexpr uint64_t kOffset = 0xCBF29CE484222325ULL;
    static constexpr uint64_t kPrime = 0x00000100000001B3ULL;

    uint64_t _data = kOffset;
    uint8_t _rem[8]{};
    size_t _remLen{};

    void ProcessRemainder()
    {
        if (_remLen > 0)
        {
            uint64_t temp{};
            for (size_t i = 0; i < _remLen; i++)
            {
                temp |= static_cast<uint64_t>(_rem[i]) << (i * 8);
            }
            _data ^= temp;
            _data *= kPrime;
            _remLen = 0;
        }
    }

public:
    HashAlgorithm* Clear() override
    {
        _data = kOffset;
        return this;
    }

    HashAlgorithm* Update(const void* data, size_t dataLen) override
    {
        if (dataLen == 0)
            return this;

        auto src = static_cast<const uint8_t*>(data);
        if (_remLen > 0)
        {
            // We have remainder, so fill rest of it with bytes from src
            auto fillLen = std::min(sizeof(_rem) - _remLen, dataLen);
            assert(_remLen + fillLen <= sizeof(uint64_t));
            std::memcpy(_rem + _remLen, src, fillLen);
            src += fillLen;
            _remLen += fillLen;
            dataLen -= fillLen;
            if (_remLen == sizeof(_rem))
                ProcessRemainder();
        }

        // Process every block of 8 bytes
        while (dataLen >= sizeof(uint64_t))
        {
            uint64_t temp{};
            for (size_t i = 0; i < sizeof(uint64_t); i++)
            {
                temp |= static_cast<uint64_t>(src[i]) << (i * 8);
            }
            _data ^= temp;
            _data *= kPrime;
            src += sizeof(uint64_t);
            dataLen -= sizeof(uint64_t);
        }

        // Store the remaining data (< 8 bytes)
        if (dataLen > 0)
        {
            _remLen = dataLen;
            std::memcpy(&_rem, src, dataLen);
        }
        return this;
    }

    Result Finish() override
    {
        ProcessRemainder();

        Result res;
        for (size_t i = 0; i < sizeof(_data); i++)
        {
            res[i] = static_cast<uint8_t>(_data >> (i * 8));
        }
        return res;
    }
};

namespace OpenRCT2::Crypt
{
    std::unique_ptr<FNV1aAlgorithm> CreateFNV1a()
    {
        return std::make_unique<OpenRCT2FNV1aAlgorithm>();
    }
} // namespace OpenRCT2::Crypt
