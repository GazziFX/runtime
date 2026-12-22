// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Fixed Win64 frames only. Refuse an unfamiliar record rather than claiming
// that the corresponding return PC is covered.
#include "llvm/Object/COFF.h"
#include "llvm/Support/Endian.h"
#include "llvm-c/Disassembler.h"
#include "llvm-c/Target.h"

using namespace llvm::object;

struct Bytes
{
    StringRef data;
    void need(uint64_t at, uint64_t count) const
    {
        if (at > data.size() || count > data.size() - at)
            fail("truncated section or invalid offset");
    }
    unsigned u8(uint64_t at) const { need(at, 1); return (uint8_t)data[at]; }
    unsigned u16(uint64_t at) const { need(at, 2); return support::endian::read16le(data.data() + at); }
    unsigned u32(uint64_t at) const { need(at, 4); return support::endian::read32le(data.data() + at); }
    uint64_t u64(uint64_t at) const { need(at, 8); return support::endian::read64le(data.data() + at); }
};

struct Image
{
    std::unique_ptr<MemoryBuffer> buffer;
    std::unique_ptr<COFFObjectFile> coff;
    std::map<std::string, SectionRef> sections;
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> ranges;

    // Only the function VA fields may be rebased by the Windows loader.
    std::set<uint64_t> rebased;

    explicit Image(StringRef path, bool pe)
    {
        buffer = check(errorOrToExpected(MemoryBuffer::getFile(path)));
        coff = check(COFFObjectFile::create(buffer->getMemBufferRef()));
        if (coff->getMachine() != COFF::IMAGE_FILE_MACHINE_AMD64 || !!coff->getPE32PlusHeader() != pe)
            fail("expected AMD64 COFF or PE32+");
        for (auto section : coff->sections())
        {
            StringRef name = check(section.getName());
            if (name == ".pdata" || name == ".text" || name == ".xdata" ||
                name == ".llvm_stackmaps" || name == ".llvm_st")
            {
                if (!sections.emplace(name.str(), section).second)
                    fail("multiple sections not supported: " + name);
            }
        }
        if (!pe && !sections.count(".llvm_stackmaps"))
            return;
        Bytes pdata = bytes(".pdata");
        if (pe)
        {
            auto* dir = coff->getDataDirectory(COFF::EXCEPTION_TABLE);
            if (!dir || dir->Size != pdata.data.size() ||
                dir->RelativeVirtualAddress != coff->getCOFFSection(sections.at(".pdata"))->VirtualAddress)
                fail("PE exception directory does not cover .pdata");
            uint64_t size = bytes(".llvm_st").data.size();
            uint64_t start = coff->getCOFFSection(sections.at(".llvm_st"))->VirtualAddress;
            for (auto r : coff->base_relocs())
            {
                uint32_t address;
                uint8_t type;
                check(r.getRVA(address));
                check(r.getType(type));
                if (type == COFF::IMAGE_REL_BASED_ABSOLUTE || address < start || address >= start + size)
                    continue;
                if (type != COFF::IMAGE_REL_BASED_DIR64 || !rebased.insert(address - start).second)
                    fail("unexpected PE stack map relocation");
            }
        }
        else
        {
            // The object offsets used below are valid only for relocations
            // against the start of the corresponding section.
            std::set<uint64_t> seen;
            for (auto r : sections.at(".pdata").relocations())
            {
                auto sym = r.getSymbol();
                StringRef target = r.getOffset() % 12 == 8 ? ".xdata" : ".text";
                if (r.getType() != COFF::IMAGE_REL_AMD64_ADDR32NB || sym == coff->symbol_end() ||
                    r.getOffset() % 4 || r.getOffset() >= pdata.data.size() || !seen.insert(r.getOffset()).second ||
                    check(sym->getName()) != target || check(sym->getValue()) != 0)
                    fail("unexpected .pdata relocation");
            }
            if (seen.size() * 4 != pdata.data.size())
                fail("incomplete .pdata relocations");
        }
        if (pdata.data.size() % 12)
            fail("invalid .pdata size");
        for (size_t i = 0; i < pdata.data.size(); i += 12)
        {
            if (!ranges.emplace(pdata.u32(i), std::make_pair(pdata.u32(i+4), pdata.u32(i+8))).second)
                fail("duplicate .pdata entry");
        }
    }

    Bytes bytes(const std::string& name)
    {
        auto it = sections.find(name);
        if (it == sections.end())
            fail("missing " + name);
        return {check(it->second.getContents())};
    }

    Bytes rva(uint32_t address, uint32_t length)
    {
        ArrayRef<uint8_t> bytes;
        check(coff->getRvaAndSizeAsBytes(address, length, bytes));
        return {StringRef(reinterpret_cast<const char*>(bytes.data()), bytes.size())};
    }

    unsigned frame(uint32_t start, uint32_t& length, bool pe)
    {
        auto where = ranges.find(start);
        if (where == ranges.end() || where->second.first <= start)
            fail("no Win64 unwind range for mapped function at " + Twine(start));
        length = where->second.first - start;
        uint32_t addr = where->second.second;
        Bytes xdata = pe ? rva(addr, 4) : bytes(".xdata");
        uint64_t offset = pe ? 0 : addr;
        unsigned n = xdata.u8(offset+2);
        if (pe)
            xdata = rva(addr, 4 + 2*n);
        if ((xdata.u8(offset) & 7) != 1 || (xdata.u8(offset) >> 3) != 0 || xdata.u8(offset+3) != 0)
            fail("expected fixed Win64 v1 unwind record without handler");
        uint64_t size = 0;
        for (unsigned j = 0; j < n; j++)
        {
            size_t p = offset + 4 + j*2;
            unsigned op = xdata.u8(p+1);
            unsigned info = op >> 4;
            switch (op & 15)
            {
                case 0: size += 8; break; // PUSH_NONVOL
                case 1:
                    if (info > 1)
                        fail("invalid ALLOC_LARGE");
                    size += info ? xdata.u32(p+2) : xdata.u16(p+2)*8;
                    j += 1 + info;
                    break;
                case 2: size += 8 + info*8; break;
                case 4: case 8: j++; break;
                case 5: case 9: j+=2; break;
                default: fail("unsupported Win64 unwind opcode");
            }
            if (j >= n)
                fail("truncated unwind operation");
        }
        if (size > UINT32_MAX || (size & 15) != 8)
            fail("unaligned or invalid Win64 call frame");
        return static_cast<unsigned>(size);
    }
};

// /OPT:NOICF and a single .text contribution let us check the identity
// of the mapped functions without a PDB or public linker symbols.
static void verifyLinkedText(Image& obj, Image& pe, uint32_t base)
{
    auto text = obj.bytes(".text").data;
    auto linked = pe.rva(base, static_cast<uint32_t>(text.size())).data;
    std::map<uint64_t, unsigned> relocations;
    for (auto r : obj.sections.at(".text").relocations())
    {
        unsigned kind = r.getType();
        if (kind != COFF::IMAGE_REL_AMD64_ADDR64 && kind != COFF::IMAGE_REL_AMD64_SECREL &&
            kind != COFF::IMAGE_REL_AMD64_ADDR32NB &&
            (kind < COFF::IMAGE_REL_AMD64_REL32 || kind > COFF::IMAGE_REL_AMD64_REL32_5))
            fail("unsupported .text relocation");
        relocations.emplace(r.getOffset(), kind == COFF::IMAGE_REL_AMD64_ADDR64 ? 8 : 4);
    }
    size_t pos = 0;
    for (auto [off, width] : relocations)
    {
        if (off < pos || off + width > text.size() || text.slice(pos, off) != linked.slice(pos, off))
            fail("linked code differs from COFF");
        pos = off + width;
    }
    if (text.substr(pos) != linked.substr(pos))
        fail("linked code differs from COFF");
}

static std::set<unsigned> returnPCs(StringRef code)
{
    static LLVMDisasmContextRef decoder = [] {
        LLVMInitializeX86TargetInfo();
        LLVMInitializeX86TargetMC();
        LLVMInitializeX86Disassembler();
        return LLVMCreateDisasm("x86_64-pc-windows-msvc", nullptr, 0, nullptr, nullptr);
    }();
    if (!decoder)
        fail("missing LLVM X86 decoder");
    std::set<unsigned> result;
    for (size_t pos = 0; pos < code.size();)
    {
        char text[512];
        size_t len = LLVMDisasmInstruction(decoder, (uint8_t*)code.data()+pos, code.size()-pos, pos, text, sizeof(text));
        if (!len)
            fail("cannot decode mapped function");
        pos += len;
        if (StringRef(text).trim().starts_with("call"))
            result.insert(static_cast<unsigned>(pos));
    }
    return result;
}

// Compare relationships, not numeric slot order. LLVM may reorder the
// relocates, but a distinct interior pointer needs a separate slot and
// interior pointers sharing a base must still share it after lowering.
using RootPairs = std::set<std::pair<unsigned, unsigned>>;
using RootShape = std::multiset<std::pair<unsigned, bool>>;

static RootShape shape(const RootPairs& pairs)
{
    std::map<unsigned, unsigned> bases;
    std::set<unsigned> derived;
    for (auto [base, value] : pairs)
    {
        ++bases[base];
        if (!derived.insert(value).second)
            fail("ambiguous derived root");
    }
    RootShape result;
    for (auto [base, count] : bases)
    {
        bool self = pairs.count({base, base}) != 0;
        if (!self && derived.count(base))
            fail("derived slot used as another base");
        result.emplace(count, self);
    }
    return result;
}

struct ExpectedSite
{
    std::string name;
    unsigned pairs;
    RootShape roots;
};

using Sites = std::map<uint64_t, ExpectedSite>;

static Sites expectedSites(Module& m)
{
    Sites expected;
    for (Function& f : m)
    {
        for (Instruction& i : instructions(f))
        {
            if (auto* sp = dyn_cast<GCStatepointInst>(&i))
            {
                RootPairs pairs;
                for (auto* reloc : sp->getGCRelocates())
                    pairs.emplace(reloc->getBasePtrIndex(), reloc->getDerivedPtrIndex());
                ExpectedSite item{f.getName().str(), static_cast<unsigned>(pairs.size()), shape(pairs)};
                if (!expected.emplace(sp->getID(), item).second)
                    fail("duplicate site ID");
            }
        }
    }
    return expected;
}

struct Audit
{
    uint64_t functions = 0, sites = 0, pairs = 0, derived = 0;
    std::set<uint64_t> pcs;
    size_t cursor = 0;
    std::map<uint64_t, uint32_t> fixes;
    void verify(StringRef object, Sites expected, Image* pe)
    {
        Image obj(object, false);
        if (!obj.sections.count(".llvm_stackmaps"))
        {
            if (!expected.empty())
                fail("missing .llvm_stackmaps in " + object);
            return;
        }
        Bytes raw = obj.bytes(".llvm_stackmaps");
        unsigned nf = raw.u32(4);
        unsigned nr = raw.u32(12);
        if (raw.u32(0) != 3 || raw.u32(8) != 0 || nr != expected.size() || nf > nr)
            fail("invalid stack map header or missing record in " + object);
        Bytes linked;
        if (pe)
        {
            linked = pe->bytes(".llvm_st");
            linked.need(cursor, raw.data.size());
            linked.data = linked.data.substr(cursor, raw.data.size());
            cursor += raw.data.size();
        }
        std::map<uint64_t, SymbolRef> symbols;
        for (auto r : obj.sections.at(".llvm_stackmaps").relocations())
        {
            if (r.getType() != COFF::IMAGE_REL_AMD64_ADDR64 || r.getSymbol() == obj.coff->symbol_end() ||
                !symbols.emplace(r.getOffset(), *r.getSymbol()).second)
                fail("invalid stack map relocation");
        }
        if (symbols.size() != nf)
            fail("incorrect stack map relocation count");
        uint64_t next = 16 + 24ull*nf;
        size_t compared = 0;
        Bytes text = obj.bytes(".text");
        uint32_t linkedBase = 0;
        for (unsigned i = 0; i < nf; i++)
        {
            size_t p = 16 + 24ull*i;
            if (symbols.count(p) != 1 || raw.u64(p) != 0)
                fail("missing function relocation");
            SymbolRef symbol = symbols.at(p);
            auto name = check(symbol.getName());
            auto sec = check(symbol.getSection());
            if (sec == obj.coff->section_end() || check(sec->getName()) != ".text")
                fail("stack map does not point to .text");
            unsigned start = static_cast<unsigned>(check(symbol.getValue()));
            unsigned length = 0;
            uint64_t frameSize = raw.u64(p+8);
            if (obj.frame(start, length, false) != frameSize)
                fail("COFF frame size mismatch in " + name);
            text.need(start, length);
            auto calls = returnPCs(text.data.substr(start, length));
            uint64_t va = 0;
            if (pe)
            {
                if (linked.data.slice(compared, p) != raw.data.slice(compared, p))
                    fail("changed linked record");
                compared = p+8;
                if (!pe->rebased.erase(cursor - raw.data.size() + p))
                    fail("missing DIR64 relocation in " + name);
                va = linked.u64(p);
                uint64_t addr = va - pe->coff->getImageBase();
                if (addr < start || addr > UINT32_MAX)
                    fail("invalid relocated address in " + name);
                if (i == 0)
                {
                    linkedBase = static_cast<uint32_t>(addr - start);
                    verifyLinkedText(obj, *pe, linkedBase);
                }
                if (addr - start != linkedBase)
                    fail("wrong physical function address in " + name);
                uint32_t linkedLength;
                if (pe->frame(static_cast<uint32_t>(addr), linkedLength, true) != frameSize ||
                    linkedLength != length || returnPCs(pe->rva(static_cast<uint32_t>(addr), length).data) != calls)
                    fail("linked code or unwind mismatch in " + name);
            }
            uint64_t count = raw.u64(p+16);
            if (count > expected.size() || count == 0)
                fail("invalid site count");
            functions++;
            for (uint64_t j = 0; j < count; j++)
            {
                auto where = expected.find(raw.u64(next));
                if (where == expected.end() || where->second.name != name)
                    fail("incorrect statepoint ID or symbol in " + name);
                unsigned pc = raw.u32(next+8);
                // Win64 may insert a one-byte NOP immediately after CALL to
                // keep its return address outside an epilogue. LLVM places
                // the stackmap label after that NOP. The saved RIP points
                // at the NOP itself. Fix only this exact, decoded case.
                if (!pe && pc > 0 && pc < length && calls.count(pc-1) && text.u8(start+pc-1) == 0x90)
                {
                    uint64_t fileOffset = raw.data.data() - obj.buffer->getBufferStart() + next + 8;
                    fixes.emplace(fileOffset, --pc);
                }
                if (pc >= length || !calls.count(pc) || (pe && !pcs.insert(va+pc).second))
                    fail("bad or duplicate return PC in " + name);
                unsigned num = raw.u16(next+14);
                if (num != 3 + 2*where->second.pairs)
                    fail("relocation pair count mismatch in " + name + " locations=" + Twine(num) +
                         " pairs=" + Twine(where->second.pairs));
                RootPairs slots;
                next += 16;
                for (unsigned k = 0; k < num; k++, next += 12)
                {
                    if (k < 3)
                    {
                        if (raw.u8(next) != 4 || (k > 0 && raw.u32(next+8) != 0))
                            fail("unexpected statepoint prefix");
                        continue;
                    }
                    uint64_t offset = raw.u32(next+8);
                    if (raw.u8(next) != 3 || raw.u16(next+2) != 8 || raw.u16(next+4) != 7 ||
                        offset < 32 || (offset % 8) || offset + 8 > frameSize)
                        fail("invalid RSP root slot in " + name);
                    if (k % 2 == 0)
                    {
                        unsigned base = raw.u32(next - 12 + 8);
                        if (!slots.emplace(base, static_cast<unsigned>(offset)).second)
                            fail("duplicate physical pair in " + name);
                        derived += base != offset;
                    }
                }
                if (shape(slots) != where->second.roots)
                    fail("base/derived mismatch in " + name);
                expected.erase(where);
                next = alignTo(next, 8);
                if (raw.u32(next))
                    fail("unexpected live-outs");
                next += 8;
                sites++;
                pairs += (num-3)/2;
            }
        }
        if (!expected.empty() || next != raw.data.size())
            fail("unmatched sites or trailing bytes");
        if (pe && linked.data.substr(compared) != raw.data.substr(compared))
            fail("linked stack map differs from COFF");
    }
};
