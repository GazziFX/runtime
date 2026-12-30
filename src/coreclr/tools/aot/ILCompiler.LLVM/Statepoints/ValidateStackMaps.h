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
                name == ".llvm_stackmaps" || name == ".llvm_st" || name == ".llvgc" ||
                name == ".llvmbg" || name == ".llvmpc" || name == ".llvmpi" ||
                name == ".llvmpp" || name == ".llvmps" || name == ".llvmpv" ||
                name == ".llvmpq" || name == ".llvmpn" || name == ".llvmdx" || name == ".llvmlt" ||
                (pe && (name == ".llvmpf" || name == ".llvmds")))
            {
                if (!sections.emplace(name.str(), section).second)
                    fail("multiple sections not supported: " + name);
            }
        }
        if (!pe && !sections.count(".llvm_stackmaps") && !sections.count(".llvmpc") &&
            !sections.count(".llvmpi") && !sections.count(".llvmpp") && !sections.count(".llvmps") &&
            !sections.count(".llvmpv") && !sections.count(".llvmpq") && !sections.count(".llvmpn"))
            return;
        Bytes pdata = bytes(".pdata");
        if (pe)
        {
            auto* dir = coff->getDataDirectory(COFF::EXCEPTION_TABLE);
            if (!dir || dir->Size != pdata.data.size() ||
                dir->RelativeVirtualAddress != coff->getCOFFSection(sections.at(".pdata"))->VirtualAddress)
                fail("PE exception directory does not cover .pdata");
            const char* maps = sections.count(".llvgc") ? ".llvgc" : ".llvm_st";
            if (sections.count(".llvgc") && sections.count(".llvm_st"))
                fail("mixed GCInfo and StackMaps");
            uint64_t size = bytes(maps).data.size();
            uint64_t start = coff->getCOFFSection(sections.at(maps))->VirtualAddress;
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

    using Scope = std::tuple<uint32_t, uint32_t, uint32_t>;
    using Scopes = std::vector<Scope>;
    std::map<uint64_t, std::string> unwindSymbols;
    uint32_t personality = 0, filter = 0;

    void verifyHandler(uint32_t address, uint32_t& previous)
    {
        auto* text = coff->getCOFFSection(sections.at(".text"));
        if (address < text->VirtualAddress || address - text->VirtualAddress >= text->VirtualSize ||
            (previous && address != previous))
            fail("unexpected WinEH handler address");
        previous = address;
    }

    Scopes scopes(uint32_t start, uint32_t length, bool pe)
    {
        uint32_t address = ranges.at(start).second;
        Bytes data = pe ? rva(address, 4) : bytes(".xdata");
        uint64_t off = pe ? 0 : address;
        if ((data.u8(off) >> 3) == 0)
            return {};
        uint32_t handler = 4 + alignTo(2 * data.u8(off+2), 4);
        if (pe)
            data = rva(address, handler + 8);
        unsigned count = data.u32(off + handler + 4);
        if (count > length)
            fail("bad SEH scope count");
        if (pe)
        {
            data = rva(address, handler + 8 + count * 16);
            verifyHandler(data.u32(handler), personality);
        }
        else
        {
            if (unwindSymbols.empty())
                for (auto r : sections.at(".xdata").relocations())
                    if (r.getType() == COFF::IMAGE_REL_AMD64_ADDR32NB && r.getSymbol() != coff->symbol_end())
                        unwindSymbols.emplace(r.getOffset(), check(r.getSymbol()->getName()).str());
            if (unwindSymbols[off + handler] != "__C_specific_handler")
                fail("bad SEH personality");
        }
        Scopes result;
        for (unsigned i = 0; i < count; ++i)
        {
            uint64_t p = off + handler + 8 + 16*i;
            uint32_t begin = data.u32(p) - start;
            uint32_t end = data.u32(p+4) - start;
            uint32_t dest = data.u32(p+12) - start;
            if (begin >= end || end > length || dest >= length)
                fail("bad SEH scope range");
            if (pe)
                verifyHandler(data.u32(p+8), filter);
            else if (unwindSymbols[p] != ".text" || unwindSymbols[p+4] != ".text" ||
                     unwindSymbols[p+8] != "RhpLlvmExceptionFilter" || unwindSymbols[p+12] != ".text")
                fail("bad SEH scope relocations");
            result.emplace_back(begin, end, dest);
        }
        return result;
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
        unsigned flags = xdata.u8(offset) >> 3;
        unsigned reg = xdata.u8(offset+3);
        if ((xdata.u8(offset) & 7) != 1 || (flags && flags != 3) || (reg && (reg & 15) != 5))
            fail("unsupported Win64 unwind record");
        bool setFrame = false;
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
                case 3: // UWOP_SET_FPREG. The establisher is RBP minus FrameOffset.
                    if (!reg || info || setFrame)
                        fail("invalid Win64 frame register");
                    setFrame = true;
                    break;
                case 4: case 8: j++; break;
                case 5: case 9: j+=2; break;
                default: fail("unsupported Win64 unwind opcode");
            }
            if (j >= n)
                fail("truncated unwind operation");
        }
        if (setFrame != (reg != 0) || (reg & 0xf0) > size)
            fail("invalid Win64 frame offset");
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

#include "ScopeFixes.h"

static std::map<unsigned, unsigned> returnPCs(StringRef code)
{
    static LLVMDisasmContextRef decoder = [] {
        LLVMInitializeX86TargetInfo();
        LLVMInitializeX86TargetMC();
        LLVMInitializeX86Disassembler();
        return LLVMCreateDisasm("x86_64-pc-windows-msvc", nullptr, 0, nullptr, nullptr);
    }();
    if (!decoder)
        fail("missing LLVM X86 decoder");
    std::map<unsigned, unsigned> result;
    for (size_t pos = 0; pos < code.size();)
    {
        char text[512];
        size_t len = LLVMDisasmInstruction(decoder, (uint8_t*)code.data()+pos, code.size()-pos, pos, text, sizeof(text));
        if (!len)
            fail("cannot decode mapped function");
        pos += len;
        if (StringRef(text).trim().starts_with("call"))
            result.emplace(static_cast<unsigned>(pos), static_cast<unsigned>(pos - len));
    }
    return result;
}

// Compare relationships, not numeric slot order. LLVM may reorder the
// relocates, but a distinct interior pointer needs a separate slot and
// interior pointers sharing a base must still share it after lowering.
using RootPairs = std::set<std::pair<unsigned, unsigned>>;
using Widths = std::map<unsigned, unsigned>;
using RootShape = std::multiset<std::tuple<unsigned, bool, unsigned>>;

// SLP can combine live GC pointers. Only accept two full pointer lanes
// proven by gc.relocate, never infer a vector from padding in a spill.
static unsigned rootWidth(Type* ty)
{
    if (ty->isPointerTy())
        return 8;
    if (auto* vector = dyn_cast<FixedVectorType>(ty))
        if (vector->getNumElements() == 2 && vector->getElementType()->isPointerTy())
            return 16;
    fail("unsupported GC root type");
}

static RootShape shape(const RootPairs& pairs, const Widths& widths)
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
        result.emplace(count, self, widths.at(base));
    }
    return result;
}

struct ExpectedSite
{
    std::string name;
    unsigned pairs;
    RootShape roots;
    unsigned exceptional;
    unsigned homes;
    bool independent;
    bool invoke;
    bool entry, native, joined;
};

struct Sites : std::map<uint64_t, ExpectedSite>
{
    bool registers = false;
};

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
                Widths widths;
                for (auto* user : sp->users())
                    if (auto* reloc = dyn_cast<GCRelocateInst>(user))
                    {
                        unsigned width = rootWidth(reloc->getBasePtr()->getType());
                        if (width != rootWidth(reloc->getDerivedPtr()->getType()))
                            fail("inconsistent gc.relocate vector width");
                        widths.emplace(reloc->getBasePtrIndex(), width);
                        pairs.emplace(reloc->getBasePtrIndex(), reloc->getDerivedPtrIndex());
                    }
                // The driver reserves deopt for pairs of SEH spill addresses.
                // Keep spill slots distinct from normal gc.relocate indices.
                DenseMap<Value*, unsigned> indices;
                unsigned next = std::distance(sp->gc_live_begin(), sp->gc_live_end());
                unsigned exceptional = 0, base = 0, homes = 0;
                auto attr = f.getFnAttribute("dotnet.physical-locals");
                bool entry = f.hasFnAttribute("dotnet.legacy-entry");
                if (attr.isValid() || entry)
                {
                    if (entry)
                        homes = 1;
                    if ((!entry && attr.getValueAsString().getAsInteger(10, homes)) || !homes || homes > 32 ||
                        !isa<CallInst>(i) || std::distance(sp->deopt_begin(), sp->deopt_end()) != 2 * homes)
                        fail("invalid local descriptor in " + f.getName());
                    Value* first = sp->deopt_begin()->get();
                    auto* block = dyn_cast<AllocaInst>(first);
                    auto* array = PhysicalLocals::localArray(block);
                    if (!array || array->getNumElements() != homes || !array->getElementType()->isPointerTy() ||
                        array->getElementType()->getPointerAddressSpace() != 1)
                        fail("invalid local array in " + f.getName());
                    for (auto& arg : sp->deopt_operands())
                        if (arg.get() != first)
                            fail("inconsistent local block addresses");
                    for (unsigned j = 0; j < homes; ++j, ++next)
                    {
                        widths.emplace(next, 8);
                        pairs.emplace(next, next);
                    }
                }
                else
                {
                    for (auto& arg : sp->deopt_operands())
                    {
                        if (!isa<InvokeInst>(i) || !isa<AllocaInst>(arg.get()))
                            fail("unexpected deopt operand");
                        if (rootWidth(cast<AllocaInst>(arg.get())->getAllocatedType()) != 8)
                            fail("unsupported vector in WinEH spill");
                        unsigned index = indices.try_emplace(arg.get(), next++).first->second;
                        widths.emplace(index, 8);
                        if (++exceptional % 2)
                            base = index;
                        else if (!pairs.emplace(base, index).second)
                            fail("duplicate WinEH spill pair");
                    }
                }
                if (exceptional % 2)
                    fail("odd number of WinEH slots");
                ExpectedSite item{f.getName().str(), static_cast<unsigned>(pairs.size()), shape(pairs, widths),
                                  exceptional, homes, attr.isValid() || f.hasFnAttribute("dotnet.forwarding-frame"),
                                  isa<InvokeInst>(i), entry, f.hasFnAttribute("dotnet.native-body"),
                                  f.hasFnAttribute("dotnet.joined-homes")};
                if (!expected.emplace(sp->getID(), item).second)
                    fail("duplicate site ID");
            }
        }
    }
    return expected;
}

#include "GcInfoBuilder.h"

struct Audit
{
    uint64_t functions = 0, sites = 0, pairs = 0, derived = 0;
    std::set<uint64_t> pcs;
    size_t cursor = 0;
    std::map<uint64_t, uint32_t> fixes;
    std::map<uint64_t, uint32_t> boundaryFixes;
    size_t boundaryCursor = 0;
    struct PinnedTable
    {
        const char* section;
        const char* helper;
        size_t cursor = 0;
        size_t sites = 0;
        uint32_t target = 0;
    };
    PinnedTable allocators{".llvmpc", nullptr}, pinvoke{".llvmpi", "RhpPInvoke"},
                polls{".llvmpp", "RhpGcPoll"}, stress{".llvmps", "RhpGcStressOnce"},
                frameStress{".llvmpv", "RhpGcStressFrame"}, framePoll{".llvmpq", "RhpGcPollFrame"},
                frameNative{".llvmpn", "RhpPInvokeFrame"};
    std::set<uint64_t> transitions;
    struct Boundary { uint64_t method; uint32_t size, home, count; bool entry; };
    std::map<uint64_t, Boundary> linkedBoundaries;
    std::map<uint64_t, uint64_t> nativeTokens;
    std::set<uint64_t> indirect;
    std::set<uint64_t> clearDeopt;
    uint64_t invokes = 0, exceptional = 0, vectors = 0;
    ScopeFixes scopeFixes;
    size_t rawBytes = 0, localPairs = 0;
    std::map<uint64_t, uint32_t> homeOffsets;
    std::map<std::string, unsigned> declared;
    std::map<uint64_t, unsigned> physical;
    std::map<uint64_t, unsigned> joinedOffsets;

    void verifyLocals(Image& pe)
    {
        bool orderedTokens = false;
        if (pe.sections.count(".llvmdx") || pe.sections.count(".llvmlt"))
        {
            if (pe.sections.count(".llvmds"))
                fail("mixed native descriptor formats");
            auto index = pe.bytes(".llvmdx");
            auto layouts = pe.bytes(".llvmlt");
            auto first = pe.coff->getCOFFSection(pe.sections.at(".llvmlt"))->VirtualAddress;
            auto* text = pe.coff->getCOFFSection(pe.sections.at(".text"));
            uint32_t previous = 0;
            size_t cursor = 0;
            std::set<uint32_t> seen;
            for (size_t i = 0; i < index.data.size(); i += 8)
            {
                uint32_t method = index.u32(i), pos = index.u32(i + 4) - first;
                if (method <= previous || method - text->VirtualAddress >= text->VirtualSize)
                    fail("unordered native methods");
                previous = method;
                if ((pos & 3) || pos > cursor || (pos < cursor && !seen.count(pos)))
                    fail("invalid native layout pointer");
                unsigned words = layouts.u32(pos), flags = layouts.u32(pos + 4);
                if (words & 0x80000000u)
                {
                    words &= 0x7fffffffu;
                    if (words & 0x40000000u)
                    {
                        words &= 0x3fffffffu;
                        auto entry = physical.find(pe.coff->getImageBase() + method);
                        if (words != 1 || flags != 4 || entry == physical.end() || entry->second)
                            fail("invalid deferred native token");
                        orderedTokens = true;
                    }
                    if (!words || (flags & ~12u))
                        fail("invalid token-only native layout");
                }
                auto it = physical.find(pe.coff->getImageBase() + method);
                if (bool(flags & 8) != (it != physical.end() && it->second))
                    fail("native layout and physical homes disagree");
                // Check every method, including references to interned layouts.
                // The native LEA and the first stack-map pair must name exactly
                // the same RSP-relative word in the final executable.
                auto joined = joinedOffsets.find(pe.coff->getImageBase() + method);
                if (joined != joinedOffsets.end())
                {
                    unsigned mode = layouts.u8(pos + 10);
                    if (flags != 12 || it == physical.end() || words != it->second + 1 ||
                        layouts.u16(pos + 8) != 0x8d4c || layouts.u8(pos + 11) != 0x24 ||
                        !((mode == 0x5c && joined->second < 128 && layouts.u8(pos + 12) == joined->second) ||
                          (mode == 0x9c && layouts.u32(pos + 12) == joined->second)))
                        fail("joined native layout disagrees with GCInfo");
                    joinedOffsets.erase(joined);
                }
                if (pos < cursor)
                    continue;
                if (words > (1u << 21) || ((flags & 1) && !words) || ((flags & 4) && (flags >> 4)))
                    fail("invalid native frame size");
                seen.insert(pos);
                cursor += 16 + 4 * ((words + 15) / 16);
                layouts.need(0, cursor);
                if (words && (layouts.u32(cursor - 4) >> (2 * ((words - 1) & 15))))
                    fail("invalid terminal native slot");
                unsigned mod = layouts.u8(pos+10) >> 6, rm = layouts.u8(pos+10) & 7;
                if (!words && !(flags >> 4) ? layouts.u64(pos+8) != 0 :
                    layouts.u16(pos+8) != 0x8d4c || (layouts.u8(pos+10) & 56) != 24 || mod == 3 ||
                    !((rm == 4 && layouts.u8(pos+11) == 36) || (rm == 5 && mod)))
                    fail("invalid native local address");
            }
            if (cursor != layouts.data.size())
                fail("orphaned native layout");
        }
        if (!joinedOffsets.empty())
            fail("missing native layout for joined homes");
        if (pe.sections.count(".llvmds"))
        {
            auto table = pe.bytes(".llvmds");
            auto base = pe.coff->getImageBase();
            uint64_t previous = 0;
            auto* text = pe.coff->getCOFFSection(pe.sections.at(".text"));
            for (size_t i = 0; i < table.data.size(); i += 16)
            {
                uint64_t rva = table.u64(i) - base;
                if (rva > UINT32_MAX - 16 || (rva & 7))
                    fail("invalid native layout pointer");
                auto layout = pe.rva(uint32_t(rva), 16);
                auto method = layout.u64(0);
                auto words = layout.u32(8), flags = layout.u32(12);
                if (method <= previous || method - base - text->VirtualAddress >= text->VirtualSize ||
                    words > (1u << 21) || ((flags & 1) && !words) || ((flags & 4) && (flags >> 4)))
                    fail("invalid or unordered native layout");
                previous = method;
                auto it = physical.find(method);
                if (bool(flags & 8) != (it != physical.end() && it->second))
                    fail("native layout and physical homes disagree");
                if (words)
                {
                    auto kinds = pe.rva(uint32_t(rva + 16), words).data;
                    if (kinds.back() != '-' || kinds.find_first_not_of("-obp") != StringRef::npos)
                        fail("invalid native slot kind");
                }
                unsigned mod = table.u8(i+10) >> 6, rm = table.u8(i+10) & 7;
                if (!words && !(flags >> 4) ? table.u64(i+8) != 0 :
                    table.u16(i+8) != 0x8d4c || (table.u8(i+10) & 56) != 24 || mod == 3 ||
                    !((rm == 4 && table.u8(i+11) == 36) || (rm == 5 && mod)))
                    fail("invalid native local address");
            }
        }
        for (auto* t : {&allocators, &pinvoke, &polls, &stress, &frameStress, &framePoll, &frameNative})
            if (t->cursor != (pe.sections.count(t->section) ? pe.bytes(t->section).data.size() : 0))
                fail(Twine("incomplete pinned PC table: ") + t->section);
        if (boundaryCursor != (pe.sections.count(".llvmbg") ? pe.bytes(".llvmbg").data.size() : 0))
            fail("incomplete native boundary table");
        if (!pe.sections.count(".llvmpf") && physical.empty())
            return;
        Bytes table = pe.bytes(".llvmpf");
        bool compact = table.data.size() == 8 + physical.size() * 12;
        if (!compact && table.data.size() != physical.size() * 32)
            fail("wrong physical frame table size");
        uint64_t base = pe.coff->getImageBase();
        auto* section = pe.coff->getCOFFSection(pe.sections.at(".llvmpf"));
        std::set<uint32_t> pointers;
        std::set<uint64_t> tokens;
        if (compact) pointers.insert(0);
        uint64_t previousMethod = 0;
        for (size_t p = compact ? 8 : 0; p < table.data.size(); p += compact ? 12 : 32)
        {
            auto method = physical.find(compact ? base + table.u32(p) : table.u64(p));
            uint64_t token = compact ? table.u32(p + 4) : table.u64(p + 8) - base;
            uint64_t version = (compact ? table.u64(0) : table.u64(p + 24)) - base;
            if (method == physical.end() || (compact ? table.u32(p + 8) : table.u64(p + 16)) != method->second ||
                token > UINT32_MAX || !tokens.insert(token).second || version > UINT32_MAX ||
                pe.rva(static_cast<uint32_t>(version), 1).u8(0) != (compact ? 2 : 1))
                fail("invalid physical frame descriptor");
            if (orderedTokens && method->first <= previousMethod)
                fail("deferred native tokens require ordered physical methods");
            previousMethod = method->first;
            unsigned count = method->second;
            auto native = nativeTokens.find(method->first);
            if (native != nativeTokens.end() && native->second != base + token)
                fail("incorrect native boundary token");
            auto info = pe.rva(static_cast<uint32_t>(token), 1 + (count + 8) / 8);
            if ((info.u8(0) & 63) != count + 1)
                fail("unexpected physical frame size");
            for (unsigned i = 0; i <= count; ++i)
                if (((info.u8(1 + i / 8) >> (i % 8)) & 1) != (i < count))
                    fail("unexpected physical frame bitmap");
            if (!compact)
                for (unsigned offset : {0, 8, 24})
                    pointers.insert(static_cast<uint32_t>(p) + offset);
            physical.erase(method);
        }
        for (auto r : pe.coff->base_relocs())
        {
            uint32_t address;
            uint8_t type;
            check(r.getRVA(address));
            check(r.getType(type));
            uint32_t offset = address - section->VirtualAddress;
            if (type != COFF::IMAGE_REL_BASED_ABSOLUTE && offset < table.data.size() &&
                (type != COFF::IMAGE_REL_BASED_DIR64 || !pointers.erase(offset)))
                fail("invalid physical frame relocation");
        }
        if (!pointers.empty())
            fail("missing physical frame relocation");
    }

    void verifyPinned(Image& obj, Image* pe, bool pack, PinnedTable& info)
    {
        const char* section = info.section;
        if (!obj.sections.count(section))
            return;
        auto table = obj.bytes(section);
        auto text = obj.bytes(".text");
        std::map<uint32_t, SmallVector<unsigned, 4>> calls;
        for (auto r : obj.sections.at(".text").relocations())
        {
            if (r.getType() != COFF::IMAGE_REL_AMD64_REL32)
                continue;
            auto name = check(r.getSymbol()->getName());
            if (info.helper ? name != info.helper : !PhysicalLocals::allocationHelper(name))
                continue;
            auto offset = static_cast<uint32_t>(r.getOffset());
            if (!offset || text.u8(offset - 1) != 0xe8)
                continue;
            auto fn = obj.ranges.upper_bound(offset);
            if (fn != obj.ranges.begin())
            {
                --fn;
                if (offset + 4 < fn->second.first)
                    calls[fn->first].push_back(offset + 4 - fn->first);
            }
        }
        std::map<uint32_t, SmallVector<size_t, 4>> rows;
        std::set<size_t> seen;
        for (auto r : obj.sections.at(section).relocations())
        {
            auto p = r.getOffset();
            if (p % 16 || r.getType() != COFF::IMAGE_REL_AMD64_ADDR64 || !seen.insert(p).second)
                fail("invalid pinned call relocation");
            auto start = check(r.getSymbol()->getValue()) + table.u64(p);
            if (start > UINT32_MAX)
                fail("pinned call record overflow");
            rows[static_cast<uint32_t>(start)].push_back(p);
        }
        if (seen.size() * 16 != table.data.size())
            fail("invalid pinned call record count");
        for (auto& [start, positions] : rows)
        {
            auto& pcs = calls[start];
            if (pcs.size() > positions.size())
                fail(Twine("unexpected pinned call duplication: ") + section);
            unsigned length = 0;
            auto frame = pcs.empty() ? 0 : obj.frame(start, length, false);
            auto decoded = returnPCs(text.data.substr(start, length));
            for (size_t j = 0; j < positions.size(); ++j)
            {
                auto p = positions[j];
                unsigned pc = j < pcs.size() ? pcs[j] : 0;
                unsigned size = pc ? frame : 0;
                if (pc && (!decoded.count(pc) || decoded.at(pc) + 5 != pc))
                    fail("unconfirmed pinned call instruction");
                info.sites += pc != 0;
                if (!pack && !pe)
                {
                    uint64_t offset = table.data.data() - obj.buffer->getBufferStart() + p;
                    boundaryFixes[offset + 8] = pc;
                    boundaryFixes[offset + 12] = size;
                }
                else if (table.u32(p + 8) != pc || table.u32(p + 12) != size)
                    fail("inconsistent pinned PC in COFF");
                if (pe && pc)
                {
                    auto data = pe->bytes(section);
                    size_t where = info.cursor + p;
                    uint64_t rva = data.u64(where) - pe->coff->getImageBase();
                    uint32_t linkedLength;
                    if (rva > UINT32_MAX || data.u32(where + 8) != pc || data.u32(where + 12) != size ||
                        pe->frame(static_cast<uint32_t>(rva), linkedLength, true) != size ||
                        linkedLength != length || returnPCs(pe->rva(static_cast<uint32_t>(rva), length).data) != decoded)
                        fail("invalid linked pinned PC");
                    if (info.helper)
                    {
                        auto inst = pe->rva(static_cast<uint32_t>(rva) + pc - 5, 5);
                        uint32_t dest = static_cast<uint32_t>(rva) + pc + inst.u32(1);
                        if (inst.u8(0) != 0xe8 || !transitions.insert(rva + pc).second ||
                            !pe->ranges.count(dest) || (info.target && dest != info.target))
                            fail(Twine("invalid linked helper: ") + info.helper);
                        info.target = dest;
                    }
                }
            }
        }
        if (pe)
            info.cursor += table.data.size();
    }

    void verify(StringRef object, Sites expected, Image* pe, bool pack = false)
    {
        GcInfoBuilder compact;
        compact.registers = expected.registers;
        bool indexed = pe && pe->sections.count(".llvgc");
        Image obj(object, false);
        for (auto* t : {&allocators, &pinvoke, &polls, &stress, &frameStress, &framePoll, &frameNative})
            verifyPinned(obj, pe, pack, *t);
        std::map<uint32_t, size_t> boundaries;
        Bytes bound{};
        if (obj.sections.count(".llvmbg"))
        {
            bound = obj.bytes(".llvmbg");
            for (size_t pos = 0; pos < bound.data.size(); pos += 32)
            {
                bound.need(pos, 32);
                if (!pe && !pack && !bound.u32(pos + 20) &&
                    !boundaries.emplace(bound.u32(pos + 16), pos).second)
                    fail("duplicate native boundary ID");
            }
        }
        if (!obj.sections.count(".llvm_stackmaps"))
        {
            if (!expected.empty())
                fail("missing .llvm_stackmaps in " + object);
            if (pack)
                compact.write(obj, object);
            return;
        }
        Bytes raw = obj.bytes(".llvm_stackmaps");
        unsigned nf = raw.u32(4);
        unsigned nr = raw.u32(12);
        if (raw.u32(0) != 3 || raw.u32(8) != 0 || nr != expected.size() || nf > nr)
            fail("invalid stack map header or missing record in " + object);
        rawBytes += raw.data.size();
        Bytes linked;
        LlvmGcInfo::Table table{};
        if (indexed)
        {
            linked = pe->bytes(".llvgc");
            linked.need(cursor, LlvmGcInfo::Header);
            if (!table.Open(reinterpret_cast<const uint8_t*>(linked.data.data() + cursor), linked.data.size() - cursor)
                || table.sites != nr || table.textSize != obj.bytes(".text").data.size())
                fail("invalid GCInfo table in " + object);
            verifyLinkedText(obj, *pe, table.textRva);
        }
        else if (pe)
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
            if (frameSize == UINT64_MAX)
                fail("variable-size frame requires the shadow stack in " + name);
            if (obj.frame(start, length, false) != frameSize)
                fail("COFF frame size mismatch in " + name);
            auto scopes = obj.scopes(start, length, false);
            text.need(start, length);
            auto calls = returnPCs(text.data.substr(start, length));
            uint64_t va = 0;
            if (pe && !indexed)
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
            }
            if (pe)
            {
                if (indexed)
                    va = pe->coff->getImageBase() + table.textRva + start;
                uint64_t addr = va - pe->coff->getImageBase();
                uint32_t linkedLength;
                if (pe->frame(static_cast<uint32_t>(addr), linkedLength, true) != frameSize ||
                    pe->scopes(static_cast<uint32_t>(addr), length, true) != scopes ||
                    linkedLength != length || returnPCs(pe->rva(static_cast<uint32_t>(addr), length).data) != calls)
                    fail("linked code or unwind mismatch in " + name);
            }
            uint64_t count = raw.u64(p+16);
            if (count > expected.size() || count == 0)
                fail("invalid site count");
            functions++;
            for (uint64_t j = 0; j < count; j++)
            {
                auto id = raw.u64(next);
                auto where = expected.find(id);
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
                bool covered = false;
                for (auto [begin, end, dest] : scopes)
                {
                    if (dest != std::get<2>(scopes.front()))
                        fail("unexpected second native WinEH handler in " + name);
                    covered |= begin <= pc && pc < end;
                }
                if (where->second.invoke)
                {
                    if (!covered)
                        fail("invoke outside SEH scope in " + name);
                    ++invokes;
                }
                else if (covered)
                {
                    if (pe)
                        fail("non-invoke in SEH scope in " + name);
                    scopeFixes.exclude[start].emplace(start + pc, start + calls.at(pc));
                }
                unsigned num = raw.u16(next+14);
                if (num != 3 + 2*where->second.pairs)
                    fail("relocation pair count mismatch in " + name + " locations=" + Twine(num) +
                         " pairs=" + Twine(where->second.pairs));
                if (pack || indexed)
                    compact.records.push_back({start, static_cast<uint32_t>(frameSize), start + pc, {}});
                RootPairs slots;
                Widths widths;
                next += 16;
                unsigned homes = where->second.homes;
                bool joined = where->second.joined;
                if (joined && !homes)
                    fail("missing joined locals in " + name);
                if (!j && where->second.independent)
                {
                    if (!declared.emplace(name.str(), homes).second ||
                        (pe && !physical.emplace(va, homes).second))
                        fail("duplicate physical frame " + name);
                }
                unsigned eh = where->second.exceptional;
                localPairs += homes;
                unsigned deopt = raw.u32(next + 2*12 + 8);
                uint64_t section = raw.data.data() - obj.buffer->getBufferStart();
                if (deopt)
                {
                    if (pe || deopt != eh + homes * 2)
                        fail("unexpected WinEH spill count in " + name);
                    clearDeopt.insert(section + next + 2*12 + 8);
                }
                exceptional += eh / 2;
                if (frameSize >= LlvmGcInfo::Register)
                    fail("oversized LGCR frame in " + name);
                unsigned homeStart = 0, pendingBase = 0;
                for (unsigned k = 0; k < num; k++, next += 12)
                {
                    if (k < 3)
                    {
                        if (raw.u8(next) != 4 || (k == 1 && raw.u32(next+8) != 0))
                            fail("unexpected statepoint prefix");
                        continue;
                    }
                    uint64_t offset = raw.u32(next+8);
                    bool direct = k < 3 + deopt;
                    if (k < 3 + 2 * homes)
                    {
                        // A repeated Direct alloca address reserves one pair
                        // per word. Expand it once, after final frame layout.
                        if (k == 3)
                            homeStart = static_cast<unsigned>(offset);
                        unsigned pos = ((k - 3) / 2) * 8;
                        if (uint64_t(homeStart) + homes * 8 + (joined ? 32 : 0) > frameSize ||
                            offset != homeStart + (direct ? 0 : pos) || raw.u16(next+2) != 8)
                            fail("inconsistent local block offsets in " + name);
                        if (joined && pe && k == 3 && joinedOffsets.emplace(va, homeStart).first->second != homeStart)
                            fail("inconsistent joined frame addresses in " + name);
                        offset = homeStart + pos;
                        if (direct)
                            homeOffsets.emplace(section + next + 8, static_cast<uint32_t>(offset));
                    }
                    else if (homes && offset < uint64_t(homeStart) + homes * 8 + (joined ? 32 : 0) &&
                             offset + raw.u16(next+2) > homeStart)
                        fail("overlapping live and local slots in " + name);
                    if (direct)
                        indirect.insert(section + next);
                    unsigned width = raw.u16(next+2);
                    if (raw.u8(next) == 1)
                    {
                        if (!expected.registers)
                            fail("register root requires a saved register context in " + name);
                        unsigned reg = raw.u16(next+4);
                        if (direct || k < 3 + eh + 2 * homes || width != 8 || offset ||
                            !llvm::is_contained(LlvmGcInfo::Gpr, reg))
                            fail("invalid LGCR register in " + name);
                        offset = LlvmGcInfo::Register | reg;
                    }
                    else if (raw.u8(next) != (direct ? 2 : 3) || (width != 8 && width != 16) ||
                        (k < 3 + eh && width != 8) || raw.u16(next+4) != 7 ||
                        offset < 32 || (offset % 8) || offset + width > frameSize)
                        fail("invalid RSP root slot in " + name);
                    auto [it, inserted] = widths.emplace(static_cast<unsigned>(offset), width);
                    if (!inserted && it->second != width)
                        fail("inconsistent GC spill width in " + name);
                    if (k % 2)
                        pendingBase = static_cast<unsigned>(offset);
                    else
                    {
                        unsigned base = pendingBase;
                        if (widths.at(base) != width || !slots.emplace(base, static_cast<unsigned>(offset)).second)
                            fail("invalid physical pair in " + name);
                        // Preserve the corresponding base of each derived lane.
                        if (pack || indexed)
                            for (unsigned lane = 0; lane < width; lane += 8)
                            {
                                compact.records.back().slots.push_back(base + lane);
                                compact.records.back().slots.push_back(static_cast<unsigned>(offset) + lane);
                            }
                        vectors += width == 16;
                        derived += base != offset;
                    }
                }
                if (where->second.entry || where->second.native)
                {
                    if (id > UINT32_MAX)
                        fail("native boundary ID overflow");
                    if (!pe && !pack)
                    {
                        auto it = boundaries.find(static_cast<uint32_t>(id));
                        if (it == boundaries.end())
                            fail("missing native boundary row");
                        uint64_t fileOffset = bound.data.data() - obj.buffer->getBufferStart() + it->second;
                        boundaryFixes[fileOffset + 16] = pc;
                        boundaryFixes[fileOffset + 20] = static_cast<uint32_t>(frameSize);
                        boundaryFixes[fileOffset + 24] = homeStart;
                        boundaries.erase(it);
                    }
                    if (pe && !linkedBoundaries.emplace(va + pc, Boundary{va, static_cast<uint32_t>(frameSize),
                        homeStart, where->second.entry ? 0u : homes, where->second.entry}).second)
                        fail("duplicate native return address");
                }
                for (auto [offset, width] : widths)
                    if (width == 16 && widths.count(offset + 8))
                        fail("overlapping vector root in " + name);
                if (shape(slots, widths) != where->second.roots)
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
        if (!boundaries.empty())
            fail("unresolved native boundary");
        if (pe && bound.data.size())
        {
            auto linkedRows = pe->bytes(".llvmbg");
            for (size_t p = 0; p < bound.data.size(); p += 32, boundaryCursor += 32)
            {
                auto pos = boundaryCursor;
                auto method = linkedRows.u64(pos);
                auto token = linkedRows.u64(pos + 8);
                auto found = linkedBoundaries.find(method + linkedRows.u32(pos + 16));
                if (found == linkedBoundaries.end() || found->second.method != method ||
                    found->second.entry != (token == 0) || found->second.size != linkedRows.u32(pos + 20) ||
                    found->second.home != linkedRows.u32(pos + 24) || found->second.count != linkedRows.u32(pos + 28) ||
                    bound.data.substr(p+16,16) != linkedRows.data.substr(pos+16,16))
                    fail("incorrect linked boundary or frame offset in " + object);
                if (token)
                {
                    auto [it, added] = nativeTokens.emplace(method, token);
                    if (!added && it->second != token)
                        fail("inconsistent native boundary tokens");
                }
                linkedBoundaries.erase(found);
            }
        }
        if (!linkedBoundaries.empty())
            fail("missing linked native return address");
        if (!expected.empty() || next != raw.data.size())
            fail("unmatched sites or trailing bytes");
        if (pack || indexed)
        {
            if (!fixes.empty() || !indirect.empty() || !scopeFixes.exclude.empty())
                fail("GCInfo needs finalized StackMaps");
            compact.encode(text.data.size());
            if (indexed)
            {
                compact.compare(linked, table.textRva);
                compact.put(8, table.textRva);
                if (table.size != compact.bytes.size() || memcmp(table.data, compact.bytes.data(), table.size))
                    fail("non-canonical linked GCInfo");
                cursor += table.size;
            }
            else
            {
                compact.compare({StringRef(reinterpret_cast<const char*>(compact.bytes.data()), compact.bytes.size())}, 0);
                compact.write(obj, object);
                cursor += compact.bytes.size();
            }
        }
        else if (pe && linked.data.substr(compared) != raw.data.substr(compared))
            fail("linked stack map differs from COFF");
    }
};
