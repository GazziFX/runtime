// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Reader for the compressed intrinsic recipe tables that eng/pipelines/runtimelab/llvm_recipe_pack.py writes.
// The tables are LZMA compressed in blocks. A block is expanded the first time one of its recipes is used.
// This header depends only on the standard library.

#ifndef LLVM_RECIPE_PACK_H
#define LLVM_RECIPE_PACK_H

#include <cstdint>
#include <cstdlib>
#include <memory>
// The PAL's sal.h defines __valid as an empty macro, which breaks <chrono> in older libstdc++ versions.
#pragma push_macro("__valid")
#undef __valid
#include <mutex>
#pragma pop_macro("__valid")
#include <string_view>
#include <vector>

struct IntrinsicRecipeBlock
{
    const char* const* pieces; // The base64 text of the compressed block, ending with a null pointer.
    unsigned           size;   // The size of the block after decompression.
};

namespace recipepack
{
inline bool decodeBase64(const char* const* pieces, std::vector<uint8_t>& bytes)
{
    uint32_t accumulator = 0;
    int      bits        = 0;
    for (; *pieces != nullptr; pieces++)
    {
        for (const char* p = *pieces; *p != '\0' && *p != '='; p++)
        {
            char c = *p;
            uint32_t value = (c >= 'A' && c <= 'Z') ? c - 'A'
                           : (c >= 'a' && c <= 'z') ? c - 'a' + 26
                           : (c >= '0' && c <= '9') ? c - '0' + 52
                           : (c == '+')             ? 62
                           : (c == '/')             ? 63
                                                    : 64;
            if (value == 64)
            {
                return false;
            }
            accumulator = (accumulator << 6) | value;
            bits += 6;
            if (bits >= 8)
            {
                bits -= 8;
                bytes.push_back((uint8_t)(accumulator >> bits));
            }
        }
    }
    return true;
}

// A decoder for raw LZMA data that is preceded by its properties byte. The size of the output is known.
class LzmaDecoder
{
    static const int kNumBitModelTotalBits = 11;
    static const unsigned kBitModelTotal = 1u << kNumBitModelTotalBits;
    static const int kNumMoveBits = 5;
    static const unsigned kProbInit = kBitModelTotal / 2;
    static const unsigned kTopValue = 1u << 24;
    static const unsigned kNumStates = 12;
    static const unsigned kNumPosBitsMax = 4;
    static const unsigned kNumLenToPosStates = 4;
    static const unsigned kNumAlignBits = 4;
    static const unsigned kEndPosModelIndex = 14;
    static const unsigned kNumFullDistances = 1u << (kEndPosModelIndex >> 1);
    static const unsigned kMatchMinLen = 2;

    struct LenDecoder
    {
        uint16_t choice;
        uint16_t choice2;
        uint16_t low[1 << kNumPosBitsMax][8];
        uint16_t mid[1 << kNumPosBitsMax][8];
        uint16_t high[256];
    };

    const uint8_t* m_in;
    const uint8_t* m_inEnd;
    uint32_t       m_range = 0xFFFFFFFFu;
    uint32_t       m_code  = 0;
    bool           m_failed = false;

    void normalize()
    {
        if (m_range < kTopValue)
        {
            m_range <<= 8;
            m_code = (m_code << 8) | (m_in < m_inEnd ? *m_in++ : (m_failed = true, 0));
        }
    }

    unsigned bit(uint16_t& prob)
    {
        uint32_t bound = (m_range >> kNumBitModelTotalBits) * prob;
        unsigned result;
        if (m_code < bound)
        {
            m_range = bound;
            prob = (uint16_t)(prob + ((kBitModelTotal - prob) >> kNumMoveBits));
            result = 0;
        }
        else
        {
            m_range -= bound;
            m_code -= bound;
            prob = (uint16_t)(prob - (prob >> kNumMoveBits));
            result = 1;
        }
        normalize();
        return result;
    }

    unsigned directBits(unsigned count)
    {
        unsigned result = 0;
        do
        {
            m_range >>= 1;
            m_code -= m_range;
            uint32_t mask = 0u - (m_code >> 31);
            m_code += m_range & mask;
            normalize();
            result = (result << 1) + mask + 1;
        } while (--count != 0);
        return result;
    }

    unsigned bitTree(uint16_t* probs, unsigned count)
    {
        unsigned m = 1;
        for (unsigned i = 0; i < count; i++)
        {
            m = (m << 1) + bit(probs[m]);
        }
        return m - (1u << count);
    }

    unsigned bitTreeReverse(uint16_t* probs, unsigned count)
    {
        unsigned m = 1;
        unsigned symbol = 0;
        for (unsigned i = 0; i < count; i++)
        {
            unsigned b = bit(probs[m]);
            m = (m << 1) + b;
            symbol |= b << i;
        }
        return symbol;
    }

    unsigned length(LenDecoder& decoder, unsigned posState)
    {
        if (bit(decoder.choice) == 0)
        {
            return bitTree(decoder.low[posState], 3);
        }
        if (bit(decoder.choice2) == 0)
        {
            return 8 + bitTree(decoder.mid[posState], 3);
        }
        return 16 + bitTree(decoder.high, 8);
    }

public:
    // Decodes input into exactly outSize bytes. Returns false for corrupt data.
    bool decode(const uint8_t* input, size_t inputSize, uint8_t* out, size_t outSize)
    {
        if (inputSize < 6 || input[1] != 0)
        {
            return false;
        }
        unsigned properties = input[0];
        if (properties >= 9 * 5 * 5)
        {
            return false;
        }
        unsigned lc = properties % 9;
        properties /= 9;
        unsigned lp = properties % 5;
        unsigned pb = properties / 5;

        m_in = input + 2;
        m_inEnd = input + inputSize;
        m_code = 0;
        for (int i = 0; i < 4; i++)
        {
            m_code = (m_code << 8) | *m_in++;
        }

        std::vector<uint16_t> literal(0x300u << (lc + lp), (uint16_t)kProbInit);
        uint16_t isMatch[kNumStates << kNumPosBitsMax];
        uint16_t isRep[kNumStates], isRepG0[kNumStates], isRepG1[kNumStates], isRepG2[kNumStates];
        uint16_t isRep0Long[kNumStates << kNumPosBitsMax];
        uint16_t posSlot[kNumLenToPosStates][1 << 6];
        uint16_t posDecoders[1 + kNumFullDistances - kEndPosModelIndex];
        uint16_t align[1 << kNumAlignBits];
        LenDecoder lenDecoder, repLenDecoder;
        for (uint16_t& p : isMatch) p = kProbInit;
        for (uint16_t& p : isRep) p = kProbInit;
        for (uint16_t& p : isRepG0) p = kProbInit;
        for (uint16_t& p : isRepG1) p = kProbInit;
        for (uint16_t& p : isRepG2) p = kProbInit;
        for (uint16_t& p : isRep0Long) p = kProbInit;
        for (auto& row : posSlot) for (uint16_t& p : row) p = kProbInit;
        for (uint16_t& p : posDecoders) p = kProbInit;
        for (uint16_t& p : align) p = kProbInit;
        for (LenDecoder* d : {&lenDecoder, &repLenDecoder})
        {
            d->choice = d->choice2 = kProbInit;
            for (auto& row : d->low) for (uint16_t& p : row) p = kProbInit;
            for (auto& row : d->mid) for (uint16_t& p : row) p = kProbInit;
            for (uint16_t& p : d->high) p = kProbInit;
        }

        unsigned state = 0;
        uint32_t rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0;
        size_t pos = 0;
        while (pos < outSize)
        {
            if (m_failed)
            {
                return false;
            }
            unsigned posState = (unsigned)pos & ((1u << pb) - 1);
            if (bit(isMatch[(state << kNumPosBitsMax) + posState]) == 0)
            {
                unsigned prev = pos > 0 ? out[pos - 1] : 0;
                uint16_t* probs = &literal[0x300u * ((((unsigned)pos & ((1u << lp) - 1)) << lc) + (prev >> (8 - lc)))];
                unsigned symbol = 1;
                if (state >= 7)
                {
                    if (rep0 >= pos)
                    {
                        return false;
                    }
                    unsigned matchByte = out[pos - rep0 - 1];
                    do
                    {
                        unsigned matchBit = (matchByte >> 7) & 1;
                        matchByte <<= 1;
                        unsigned b = bit(probs[((1 + matchBit) << 8) + symbol]);
                        symbol = (symbol << 1) | b;
                        if (matchBit != b)
                        {
                            break;
                        }
                    } while (symbol < 0x100);
                }
                while (symbol < 0x100)
                {
                    symbol = (symbol << 1) | bit(probs[symbol]);
                }
                out[pos++] = (uint8_t)symbol;
                state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
                continue;
            }

            unsigned len;
            if (bit(isRep[state]) == 0)
            {
                rep3 = rep2;
                rep2 = rep1;
                rep1 = rep0;
                len = length(lenDecoder, posState);
                state = state < 7 ? 7 : 10;

                unsigned slot = bitTree(posSlot[len < kNumLenToPosStates ? len : kNumLenToPosStates - 1], 6);
                if (slot < 4)
                {
                    rep0 = slot;
                }
                else
                {
                    unsigned directCount = (slot >> 1) - 1;
                    uint32_t distance = (2 | (slot & 1)) << directCount;
                    if (slot < kEndPosModelIndex)
                    {
                        distance += bitTreeReverse(posDecoders + distance - slot, directCount);
                    }
                    else
                    {
                        distance += directBits(directCount - kNumAlignBits) << kNumAlignBits;
                        distance += bitTreeReverse(align, kNumAlignBits);
                    }
                    rep0 = distance;
                    if (rep0 == 0xFFFFFFFFu)
                    {
                        return false; // The end marker before the expected size.
                    }
                }
            }
            else
            {
                if (pos == 0)
                {
                    return false;
                }
                if (bit(isRepG0[state]) == 0)
                {
                    if (bit(isRep0Long[(state << kNumPosBitsMax) + posState]) == 0)
                    {
                        if (rep0 >= pos)
                        {
                            return false;
                        }
                        state = state < 7 ? 9 : 11;
                        out[pos] = out[pos - rep0 - 1];
                        pos++;
                        continue;
                    }
                }
                else
                {
                    uint32_t distance;
                    if (bit(isRepG1[state]) == 0)
                    {
                        distance = rep1;
                    }
                    else
                    {
                        if (bit(isRepG2[state]) == 0)
                        {
                            distance = rep2;
                        }
                        else
                        {
                            distance = rep3;
                            rep3 = rep2;
                        }
                        rep2 = rep1;
                    }
                    rep1 = rep0;
                    rep0 = distance;
                }
                len = length(repLenDecoder, posState);
                state = state < 7 ? 8 : 11;
            }

            len += kMatchMinLen;
            if (rep0 >= pos || len > outSize - pos)
            {
                return false;
            }
            for (unsigned i = 0; i < len; i++, pos++)
            {
                out[pos] = out[pos - rep0 - 1];
            }
        }
        return !m_failed;
    }
};
} // namespace recipepack

// The recipes and the names of the operations that they implement. Every method is thread-safe.
class IntrinsicRecipePack
{
    struct Name
    {
        std::string_view name;
        std::string_view value; // The target of an alias, or empty.
        unsigned         recipe;
    };

    struct Location
    {
        unsigned block;
        unsigned offset;
        unsigned length;
    };

    const IntrinsicRecipeBlock* const m_blocks;
    const unsigned                    m_blockCount;
    std::mutex                        m_lock;
    std::vector<std::unique_ptr<uint8_t[]>> m_data;
    std::vector<Location>             m_recipes;
    std::vector<Name>                 m_names;
    std::vector<Name>                 m_aliases;
    bool                              m_loaded = false;

    const uint8_t* blockData(unsigned block)
    {
        if (m_data[block] == nullptr)
        {
            std::vector<uint8_t> compressed;
            std::unique_ptr<uint8_t[]> data(new uint8_t[m_blocks[block].size]);
            if (!recipepack::decodeBase64(m_blocks[block].pieces, compressed) ||
                !recipepack::LzmaDecoder().decode(compressed.data(), compressed.size(), data.get(), m_blocks[block].size))
            {
                std::abort(); // The tables are part of the binary.
            }
            m_data[block] = std::move(data);
        }
        return m_data[block].get();
    }

    static std::string_view nextToken(std::string_view& line)
    {
        size_t end = line.find(' ');
        std::string_view token = line.substr(0, end);
        line = end == std::string_view::npos ? std::string_view() : line.substr(end + 1);
        return token;
    }

    static unsigned number(std::string_view token)
    {
        unsigned value = 0;
        for (char c : token)
        {
            value = value * 10 + (unsigned)(c - '0');
        }
        return value;
    }

    void load()
    {
        m_data.resize(m_blockCount);
        std::string_view index((const char*)blockData(0), m_blocks[0].size);
        while (!index.empty())
        {
            size_t end = index.find('\n');
            std::string_view line = index.substr(0, end);
            index = index.substr(end + 1);
            char kind = line[0];
            line.remove_prefix(2);
            if (kind == 'R')
            {
                unsigned block = number(nextToken(line));
                unsigned offset = number(nextToken(line));
                m_recipes.push_back({block, offset, number(line)});
            }
            else
            {
                std::string_view name = nextToken(line);
                (kind == 'N' ? m_names : m_aliases).push_back({name, kind == 'A' ? line : std::string_view(), kind == 'N' ? number(line) : 0});
            }
        }
        m_loaded = true;
    }

    static const Name* find(const std::vector<Name>& names, std::string_view op)
    {
        size_t low = 0, high = names.size();
        while (low < high)
        {
            size_t middle = low + (high - low) / 2;
            if (names[middle].name < op)
            {
                low = middle + 1;
            }
            else
            {
                high = middle;
            }
        }
        return low < names.size() && names[low].name == op ? &names[low] : nullptr;
    }

public:
    IntrinsicRecipePack(const IntrinsicRecipeBlock* blocks, unsigned blockCount)
        : m_blocks(blocks), m_blockCount(blockCount)
    {
    }

    // Finds the IR of the recipe for an operation, which is null terminated and stays valid for the life of the
    // process. An operation can instead be an alias for an operation of another table: the target is returned.
    bool find(std::string_view op, std::string_view& ir, std::string_view& alias)
    {
        std::lock_guard<std::mutex> lock(m_lock);
        if (!m_loaded)
        {
            load();
        }
        if (const Name* entry = find(m_names, op))
        {
            const Location& location = m_recipes[entry->recipe];
            ir = std::string_view((const char*)blockData(location.block) + location.offset, location.length);
            alias = std::string_view();
            return true;
        }
        if (const Name* entry = find(m_aliases, op))
        {
            ir = std::string_view();
            alias = entry->value;
            return true;
        }
        return false;
    }
};

#endif // LLVM_RECIPE_PACK_H
