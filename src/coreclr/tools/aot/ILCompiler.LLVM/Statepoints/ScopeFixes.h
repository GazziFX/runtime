// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// LLVM's WinEH streamer can coalesce two SEH ranges across a plain
// statepoint call. In particular a throwing finally must not re-enter
// the catch for an earlier invoke. Split only these over-wide ranges,
// keeping all original filters, jump targets, and unwind codes intact.
struct ScopeFixes
{
    std::map<uint32_t, std::map<uint32_t, uint32_t>> exclude;

    void apply(Image& obj, std::fstream& file)
    {
        if (exclude.empty())
            return;
        auto& section = obj.sections.at(".xdata");
        auto* header = obj.coff->getCOFFSection(section);
        if (header->hasExtendedRelocations() || (header->Characteristics & COFF::IMAGE_SCN_LNK_COMDAT))
            fail("unsupported WinEH .xdata layout");

        // Extend the section at EOF. Existing offsets (including those of
        // unrelated shadow-only functions) and symbol indices stay valid.
        auto data = obj.bytes(".xdata");
        auto pdata = obj.bytes(".pdata");
        auto offset = [&](const void* ptr) {
            return static_cast<const char*>(ptr) - obj.buffer->getBufferStart();
        };
        auto patch = [&](const void* dst, const auto& value) {
            file.seekp(offset(dst));
            file.write(reinterpret_cast<const char*>(&value), sizeof(value));
        };
        std::string bytes = data.data.str();
        std::vector<coff_relocation> relocs;
        std::map<uint32_t, coff_relocation> source;
        for (auto r : section.relocations())
        {
            auto reloc = *obj.coff->getCOFFRelocation(r);
            source.emplace(reloc.VirtualAddress, reloc);
            relocs.push_back(reloc);
        }
        auto append = [&](uint32_t value, uint32_t from) {
            auto it = source.find(from);
            if (it == source.end() || it->second.Type != COFF::IMAGE_REL_AMD64_ADDR32NB)
                fail("missing WinEH relocation");
            auto reloc = it->second;
            reloc.VirtualAddress = static_cast<uint32_t>(bytes.size());
            relocs.push_back(reloc);
            bytes.append(reinterpret_cast<const char*>(&value), 4);
        };
        for (size_t p = 0; p < pdata.data.size(); p += 12)
        {
            auto it = exclude.find(pdata.u32(p));
            if (it == exclude.end())
                continue;
            uint32_t old = pdata.u32(p+8);
            uint32_t handler = old + 4 + alignTo(2 * data.u8(old+2), 4);
            uint32_t count = data.u32(handler+4);
            uint32_t replacement = static_cast<uint32_t>(bytes.size());
            bytes.append(data.data.data() + old, handler - old);
            append(data.u32(handler), handler);
            size_t countAt = bytes.size();
            bytes.append(4, '\0');
            uint32_t written = 0;
            for (unsigned i = 0; i < count; ++i)
            {
                uint32_t entry = handler + 8 + 16*i;
                uint32_t begin = data.u32(entry);
                uint32_t end = data.u32(entry+4);
                auto emit = [&](uint32_t until) {
                    if (until <= begin)
                        return;
                    append(begin, entry);
                    append(until, entry+4);
                    append(data.u32(entry+8), entry+8);
                    append(data.u32(entry+12), entry+12);
                    ++written;
                };
                for (auto [pc, call] : it->second)
                {
                    if (pc >= begin && pc < end)
                    {
                        emit(call);
                        begin = pc + 1;
                    }
                }
                emit(end);
            }
            support::endian::write32le(bytes.data()+countAt, written);
            patch(pdata.data.data()+p+8, replacement);
        }
        file.seekp(0, std::ios::end);
        uint64_t start = file.tellp();
        uint64_t end = start + bytes.size();
        if (relocs.size() >= UINT16_MAX || end + relocs.size()*sizeof(coff_relocation) > UINT32_MAX)
            fail("WinEH scope table too large");
        file.write(bytes.data(), bytes.size());
        file.write(reinterpret_cast<const char*>(relocs.data()), relocs.size()*sizeof(coff_relocation));
        auto revised = *header;
        revised.PointerToRawData = static_cast<uint32_t>(start);
        revised.SizeOfRawData = static_cast<uint32_t>(bytes.size());
        revised.PointerToRelocations = static_cast<uint32_t>(end);
        revised.NumberOfRelocations = static_cast<uint16_t>(relocs.size());
        patch(header, revised);
        for (auto sym : obj.coff->symbols())
        {
            if (check(sym.getName()) != ".xdata")
                continue;
            auto* aux = obj.coff->getCOFFSymbol(sym).getSectionDefinition();
            if (aux)
            {
                auto copy = *aux;
                copy.Length = revised.SizeOfRawData;
                copy.NumberOfRelocations = revised.NumberOfRelocations;
                copy.CheckSum = 0;
                patch(aux, copy);
            }
        }
    }
};
