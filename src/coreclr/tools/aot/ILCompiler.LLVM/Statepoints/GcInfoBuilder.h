// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#define LLVM_GCINFO_WRITER
#include "../../../../nativeaot/Runtime/Llvm/CompactGcInfo.h"
#undef LLVM_GCINFO_WRITER

// Keep the original .obj and its StackMaps as the independent oracle. Only
// the linker's private copy uses .llvgc, one text-relative table per module.
struct GcInfoBuilder
{
    struct Site
    {
        uint32_t method, frame, pc;
        std::vector<unsigned> slots;
    };
    bool registers = false;
    std::vector<Site> records;
    std::vector<uint8_t> bytes;

    void put(size_t at, uint32_t value)
    {
        support::endian::write32le(bytes.data() + at, value);
    }

    void var(uint32_t value)
    {
        while (value >= 128)
        {
            bytes.push_back(static_cast<uint8_t>(value | 128));
            value >>= 7;
        }
        bytes.push_back(static_cast<uint8_t>(value));
    }

    void encode(size_t textSize)
    {
        if (records.empty() || textSize > UINT32_MAX)
            fail("empty or oversized GCInfo contribution");
        llvm::sort(records, [](const Site& a, const Site& b) { return a.pc < b.pc; });
        std::vector<size_t> blocks;
        for (size_t i = 0; i < records.size(); ++i)
        {
            auto& site = records[i];
            if (i && site.pc == records[i-1].pc)
                fail("duplicate GCInfo PC");
            if (!i || records[i-1].method != site.method || i - blocks.back() == LlvmGcInfo::MaxSites)
                blocks.push_back(i);
        }
        bytes.resize(LlvmGcInfo::Header + 8 * blocks.size());
        put(0, registers ? LlvmGcInfo::RegisterMagic : LlvmGcInfo::Magic);
        // Offset 8 receives the RVA of this object's .text at link time.
        put(12, static_cast<uint32_t>(textSize));
        put(16, static_cast<uint32_t>(blocks.size()));
        put(20, static_cast<uint32_t>(records.size()));
        blocks.push_back(records.size());
        for (size_t b = 0; b + 1 < blocks.size(); ++b)
        {
            size_t begin = blocks[b], end = blocks[b+1];
            auto& first = records[begin];
            put(LlvmGcInfo::Header + b*8, first.pc);
            put(LlvmGcInfo::Header + b*8 + 4, static_cast<uint32_t>(bytes.size()));
            var(first.pc - first.method);
            var(first.frame / 8);
            var(static_cast<uint32_t>(end - begin));
            for (size_t k = begin; k < end; ++k)
            {
                auto& s = records[k];
                if (k != begin)
                    var(s.pc - records[k-1].pc);
                var(static_cast<uint32_t>(s.slots.size() / 2));
                for (size_t j = 0; j < s.slots.size(); j += 2)
                {
                    uint32_t base, derived;
                    if (!registers)
                    {
                        base = s.slots[j] / 8;
                        derived = s.slots[j+1] / 8;
                    }
                    else if (!LlvmGcInfo::Encode(s.slots[j], base) || !LlvmGcInfo::Encode(s.slots[j+1], derived))
                        fail("invalid LGCR location");
                    var((base << 1) | (derived != base));
                    if (derived != base)
                        var(derived);
                }
            }
        }
        bytes.resize(alignTo(bytes.size(), 8));
        if (bytes.size() > UINT32_MAX)
            fail("oversized GCInfo");
        put(4, static_cast<uint32_t>(bytes.size()));
    }

    // Decode using the actual runtime lookup, including table selection.
    // Compare every endpoint in the original order, including duplicates.
    void compare(Bytes section, uint32_t rva)
    {
        auto* data = reinterpret_cast<const uint8_t*>(section.data.data());
        size_t length = section.data.size();
        for (auto& site : records)
        {
            LlvmGcInfo::Record row;
            if (!LlvmGcInfo::Lookup(data, length, rva + site.pc, row) ||
                row.method != rva + site.method || row.frameSize != site.frame ||
                row.pairs != site.slots.size() / 2)
                fail("GCInfo site mismatch at RVA " + Twine(rva + site.pc));
            // A Win64 call is at least two bytes long. Neither adjacent
            // byte may borrow this (or the next) return address's map.
            LlvmGcInfo::Record gap;
            if (LlvmGcInfo::Lookup(data, length, rva + site.pc - 1, gap) ||
                LlvmGcInfo::Lookup(data, length, rva + site.pc + 1, gap))
                fail("GCInfo accepted a non-return PC");
            for (size_t j = 0; j < site.slots.size(); j += 2)
            {
                uint32_t base, derived;
                if (!row.Pair(base, derived) || base != site.slots[j] || derived != site.slots[j+1])
                    fail("GCInfo base/derived mismatch at RVA " + Twine(rva + site.pc));
            }
        }
    }

    void write(Image& obj, StringRef object)
    {
        std::string copy = obj.buffer->getBuffer().str();
        if (!records.empty())
        {
            auto section = obj.sections.at(".llvm_stackmaps");
            auto* old = obj.coff->getCOFFSection(section);
            if (old->getAlignment() != 8 || bytes.size() > old->SizeOfRawData || !old->NumberOfRelocations)
                fail("unsupported GCInfo COFF layout");
            auto locate = [&](const void* at) {
                return copy.data() + (static_cast<const char*>(at) - obj.buffer->getBufferStart());
            };
            coff_section header = *old;
            constexpr char sectionName[8] = ".llvgc";
            memcpy(header.Name, sectionName, sizeof(header.Name));
            header.SizeOfRawData = static_cast<uint32_t>(bytes.size());
            header.NumberOfRelocations = 1;
            header.Characteristics &= ~COFF::IMAGE_SCN_LNK_NRELOC_OVFL;
            memcpy(locate(old), &header, sizeof(header));
            memcpy(copy.data() + header.PointerToRawData, bytes.data(), bytes.size());

            // .pdata already has an audited ADDR32NB to the .text section.
            auto pdata = obj.sections.at(".pdata");
            auto reloc = pdata.relocation_begin();
            if (reloc == pdata.relocation_end() || reloc->getOffset() != 0)
                fail("missing .text relocation");
            coff_relocation fix = *obj.coff->getCOFFRelocation(*reloc);
            fix.VirtualAddress = 8;
            memcpy(copy.data() + header.PointerToRelocations, &fix, sizeof(fix));
            bool updated = false;
            for (auto symbol : obj.coff->symbols())
            {
                if (check(symbol.getName()) != ".llvm_stackmaps")
                    continue;
                auto sym = obj.coff->getCOFFSymbol(symbol);
                auto* aux = sym.getSectionDefinition();
                auto definedIn = check(symbol.getSection());
                if (updated || !aux || definedIn == obj.coff->section_end() || *definedIn != section)
                    fail("invalid stack map section symbol");
                memcpy(locate(sym.getRawPtr()), header.Name, 8);
                coff_aux_section_definition def = *aux;
                def.Length = header.SizeOfRawData;
                def.NumberOfRelocations = 1;
                def.CheckSum = 0;
                memcpy(locate(aux), &def, sizeof(def));
                updated = true;
            }
            if (!updated)
                fail("missing stack map section symbol");
        }
        std::ofstream out(object.str() + ".gc.obj", std::ios::binary);
        out.write(copy.data(), copy.size());
        out.close();
        if (!out)
            fail("cannot write GCInfo object for " + object);
    }
};
