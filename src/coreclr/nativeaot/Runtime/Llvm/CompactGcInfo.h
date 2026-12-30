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
    constexpr uint32_t RegisterMagic = 0x5243474c; // LGCR
    constexpr uint32_t Register = 0x80000000u;
    constexpr uint32_t Gpr[] = {3,4,5,6,12,13,14,15};

    inline bool Encode(uint32_t slot, uint32_t& word)
    {
        if (!(slot & Register))
        {
            if (slot < 32 || (slot & 7)) return false;
            word = (slot >> 3) + 4;
            return true;
        }
        for (unsigned i = 0; i < 8; ++i)
            if (slot == (Register | Gpr[i]))
            {
                word = i;
                return true;
            }
        return false;
    }

    inline bool Decode(uint32_t& word, uint32_t frame)
    {
        if (word < 8)
            word = Register | Gpr[word];
        else
        {
            if (frame >= Register || word - 4 >= frame / 8) return false;
            word = (word - 4) * 8;
        }
        return true;
    }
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
        bool registers = false;

        // A single word encodes base == derived. Low bit set introduces
        // a second location. Either endpoint can name a nonvolatile GPR.
        bool Pair(uint32_t& base, uint32_t& derived)
        {
            uint32_t code;
            if (!slots.Read(code))
                return false;
            base = code >> 1;
            derived = base;
            if ((code & 1) && (!slots.Read(derived) || derived == base))
                return false;
            if (!registers)
            {
                if (base < 4 || derived < 4 || base >= frameSize / 8 || derived >= frameSize / 8)
                    return false;
                base *= 8;
                derived *= 8;
                return true;
            }
            return Decode(base, frameSize) && Decode(derived, frameSize);
        }
    };

    struct Table
    {
        const uint8_t* data;
        uint32_t size, textRva, textSize, groups, sites;

        bool Open(const uint8_t* src, size_t remaining)
        {
            if (remaining < Header)
                return false;
#if defined(LLVM_REGISTER_ROOTS) || defined(LLVM_GCINFO_WRITER)
            if (U32(src) != Magic && U32(src) != RegisterMagic)
#else
            if (U32(src) != Magic)
#endif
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
                !in.Read(words) || words < 5 || !(words & 1) || words >= Register / 8 ||
                !in.Read(count) || count == 0 || count > MaxSites)
                return false;
            out.registers = U32(data) == RegisterMagic;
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

    // Per-walk sparse index into immutable LGC1 tables. Arbitrary link
    // order, overlaps, truncated sections and excess tables retain the
    // original first-match semantics. No global cache or lazy allocation.
    struct ModuleIndex
    {
        static constexpr unsigned Stride = 4;
        static constexpr unsigned Capacity = 16;
        struct Entry { uint32_t start, offset; };
        Entry entries[Capacity];
        unsigned count;
        uint32_t cursor, end;
        const uint8_t* data;
        size_t size;

        void Init(const uint8_t* src, size_t length)
        {
            data = src;
            size = length;
            count = size < 256 * 1024 || size > UINT32_MAX ? UINT32_MAX : 0;
            cursor = end = 0;
        }

        bool Find(uint32_t pc, Record& out)
        {
            if (count == UINT32_MAX) return LlvmGcInfo::Lookup(data, size, pc, out);
            if (pc < end)
            {
                unsigned blocks = (count + Stride - 1) / Stride;
                unsigned lo = 0, hi = blocks;
                while (lo < hi)
                {
                    unsigned mid = lo + (hi - lo) / 2;
                    if (entries[mid].start <= pc) lo = mid + 1;
                    else hi = mid;
                }
                if (lo)
                {
                    size_t pos = entries[lo - 1].offset;
                    size_t limit = lo == blocks ? cursor : entries[lo].offset;
                    while (pos < limit)
                    {
                        Table table;
                        if (!table.Open(data + pos, limit - pos)) return false;
                        if (pc - table.textRva < table.textSize) return table.Lookup(pc, out);
                        pos += table.size;
                    }
                }
            }
            // Index only the prefix actually traversed. On a range gap
            // the unexamined suffix might still be out of order. Never
            // search it after a matching range with a missing exact PC.
            while (cursor < size)
            {
                Table table;
                if (count == Capacity * Stride || !table.Open(data + cursor, size - cursor) ||
                    table.textRva < end)
                {
                    count = UINT32_MAX;
                    return LlvmGcInfo::Lookup(data, size, pc, out);
                }
                if (count % Stride == 0) entries[count / Stride] = {table.textRva, cursor};
                ++count;
                end = table.textRva + table.textSize;
                cursor += table.size;
                if (pc - table.textRva < table.textSize) return table.Lookup(pc, out);
            }
            return false;
        }
    };
}
