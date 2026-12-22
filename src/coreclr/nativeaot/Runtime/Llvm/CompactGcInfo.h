// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

// Shared by the Win64 root walker and the post-link audit. All offsets are
// little endian. There are no pointers, loader relocations or heap allocations.
namespace LlvmGcInfo
{
    constexpr uint32_t Magic = 0x3143474c; // LGC1
    constexpr unsigned Header = 24;
    constexpr unsigned MaxSites = 16;

    inline uint32_t U32(const uint8_t* src)
    {
        uint32_t value;
        memcpy(&value, src, sizeof(value));
        return value;
    }

    struct Stream
    {
        const uint8_t* pos = nullptr;
        const uint8_t* end = nullptr;

        bool Read(uint32_t& result)
        {
            result = 0;
            for (unsigned shift = 0; shift <= 28 && pos < end; shift += 7)
            {
                uint32_t b = *pos++;
                if (shift == 28 && b > 15)
                    return false;
                result |= (b & 127) << shift;
                if (b < 128)
                    return !shift || b != 0;
            }
            return false;
        }
    };

    struct Record
    {
        uint32_t method, frameSize, pairs;
        Stream slots;

        // A single word encodes base == derived. Low bit set introduces
        // a second, independent RSP slot for a derived pointer.
        bool Pair(uint32_t& base, uint32_t& derived)
        {
            uint32_t code;
            if (!slots.Read(code))
                return false;
            base = code >> 1;
            derived = base;
            if ((code & 1) && (!slots.Read(derived) || derived == base))
                return false;
            if (base < 4 || derived < 4 || base >= frameSize / 8 || derived >= frameSize / 8)
                return false;
            base *= 8;
            derived *= 8;
            return true;
        }
    };

    struct Table
    {
        const uint8_t* data;
        uint32_t size, textRva, textSize, groups, sites;

        bool Open(const uint8_t* src, size_t remaining)
        {
            if (remaining < Header || U32(src) != Magic)
                return false;
            data = src;
            size = U32(src + 4);
            textRva = U32(src + 8);
            textSize = U32(src + 12);
            groups = U32(src + 16);
            sites = U32(src + 20);
            return size <= remaining && size >= Header && !(size & 7) &&
                   groups && groups <= (size - Header) / 8 && groups <= sites &&
                   sites <= uint64_t(groups) * MaxSites && textSize && textRva <= UINT32_MAX - textSize;
        }

        bool Lookup(uint32_t pc, Record& out) const
        {
            // Search by exact saved RIP. Never use a preceding site's roots
            // for a gap, epilogue, or an uninstrumented call.
            uint32_t offset = pc - textRva;
            if (offset >= textSize)
                return false;
            const uint8_t* index = data + Header;
            uint32_t lo = 0, hi = groups;
            while (lo < hi)
            {
                uint32_t mid = lo + (hi - lo) / 2;
                if (U32(index + mid * 8) <= offset)
                    lo = mid + 1;
                else
                    hi = mid;
            }
            if (!lo)
                return false;
            const uint8_t* entry = index + (lo - 1) * 8;
            uint32_t current = U32(entry), begin = U32(entry + 4);
            uint32_t end = lo == groups ? size : U32(entry + 12);
            if (begin < Header + groups * 8 || begin >= end || end > size)
                return false;

            Stream in{data + begin, data + end};
            uint32_t distance, words, count;
            if (!in.Read(distance) || !distance || distance > current ||
                !in.Read(words) || words < 5 || !(words & 1) || words > UINT32_MAX / 8 ||
                !in.Read(count) || count == 0 || count > MaxSites)
                return false;
            out.method = textRva + current - distance;
            out.frameSize = words * 8;
            for (uint32_t i = 0; i < count; ++i)
            {
                uint32_t delta;
                if (i)
                {
                    if (!in.Read(delta) || !delta || delta >= textSize - current)
                        return false;
                    current += delta;
                }
                if (current > offset || !in.Read(out.pairs) || out.pairs > 32766)
                    return false;
                out.slots = in;
                if (current == offset)
                    return true;
                for (uint32_t j = 0; j < out.pairs; ++j)
                {
                    uint32_t base, derived;
                    if (!out.Pair(base, derived))
                        return false;
                }
                in = out.slots;
            }
            return false;
        }
    };

    inline bool Lookup(const uint8_t* data, size_t size, uint32_t pc, Record& out)
    {
        while (size)
        {
            Table table;
            if (!table.Open(data, size))
                return false;
            if (pc - table.textRva < table.textSize)
                return table.Lookup(pc, out);
            data += table.size;
            size -= table.size;
        }
        return false;
    }
}
