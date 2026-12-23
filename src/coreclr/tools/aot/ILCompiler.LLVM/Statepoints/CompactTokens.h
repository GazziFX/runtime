// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// The ILC token belongs to a separate data module. It can be an inline
// stack trace record. Never change its length or move its relocations.
struct CompactTokens
{
    struct Change { unsigned before, after; };
    std::map<std::string, Change> changes;
    std::vector<std::string> objects;

    void request(Function& f)
    {
        unsigned old, count;
        auto source = f.hasFnAttribute("dotnet.shared-from") ? "dotnet.shared-from" : "dotnet.dedup-from";
        if (f.getFnAttribute(source).getValueAsString().getAsInteger(10, old) ||
            f.getFnAttribute("dotnet.gc-prefix").getValueAsString().getAsInteger(10, count) ||
            old > 32 || count >= old || old/8 != count/8 ||
            !changes.emplace(("__unwind_info_" + f.getName()).str(), Change{old,count}).second)
            fail("invalid compact token request: " + f.getName());
    }

    static std::string bitmap(unsigned count)
    {
        std::string bits(1 + count/8, char(255));
        bits.back() = char((1u << (count & 7)) - 1);
        return bits;
    }

    void apply()
    {
        if (changes.empty()) return;
        std::set<std::string> seen;
        for (auto& object : objects)
        {
            Image obj(object, false);
            // Only write the linker's private copy, after checking the COFF
            // symbol, original header, bitmap and relocation boundaries.
            std::map<uint64_t, std::string> edits;
            for (auto symbol : obj.coff->symbols())
            {
                auto name = check(symbol.getName());
                if (!name.starts_with("__unwind_info_")) continue;
                auto sec = check(symbol.getSection());
                if (sec == obj.coff->section_end()) continue;
                auto it = changes.find(name.str());
                if (it == changes.end()) continue;
                if (!seen.insert(it->first).second || check(sec->getName()) != ".rdata")
                    fail("ambiguous ILC token: " + name);
                auto [old, count] = it->second;
                auto offset = check(symbol.getValue());
                auto* header = obj.coff->getCOFFSection(*sec);
                Bytes data{check(sec->getContents())};
                auto bits = bitmap(old);
                data.need(offset, 1 + bits.size());
                if ((data.u8(offset) & 63) != old + 1 || data.data.substr(offset + 1, bits.size()) != bits)
                    fail("unexpected original ILC bitmap: " + name);
                std::string value(1, char((data.u8(offset) & 192) | (count + 1)));
                value += bitmap(count);
                if (!edits.emplace(uint64_t(header->PointerToRawData) + offset, value).second)
                    fail("overlapping compact token: " + name);
            }
            if (edits.empty()) continue;
            for (auto section : obj.coff->sections())
            {
                auto* header = obj.coff->getCOFFSection(section);
                if (check(section.getName()) != ".rdata") continue;
                for (auto reloc : section.relocations())
                {
                    uint64_t start = uint64_t(header->PointerToRawData) + reloc.getOffset();
                    auto next = edits.lower_bound(start);
                    if ((next != edits.end() && next->first < start + 8) ||
                        (next != edits.begin() && std::prev(next)->first + std::prev(next)->second.size() > start))
                        fail("relocation overlaps ILC bitmap in " + object);
                }
            }
            std::fstream file(object + ".gc.obj", std::ios::binary | std::ios::in | std::ios::out);
            uint64_t limit = 0;
            for (auto& [pos, value] : edits)
            {
                std::string actual(value.size(), 0);
                file.seekg(pos);
                file.read(actual.data(), actual.size());
                if (!file || pos < limit || obj.buffer->getBuffer().substr(pos, actual.size()) != actual)
                    fail("invalid packed token offset in " + object);
                limit = pos + value.size();
                file.seekp(pos);
                file.write(value.data(), value.size());
            }
            file.close();
            if (!file) fail("cannot update packed token in " + object);
        }
        if (seen.size() != changes.size())
            fail("missing original ILC unwind token definition");
    }
};
