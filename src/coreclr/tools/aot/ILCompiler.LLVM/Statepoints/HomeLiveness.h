// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Logical typed homes are implicit reads at every statepoint. A null
// write ends a lifetime but can itself destroy a neighbour's last copy.
struct HomeLiveness
{
    using Mask = uint64_t;
    static Mask bit(unsigned i) { return Mask(1) << i; }
    struct Event
    {
        StoreInst* store; // null denotes a collecting call
        Mask slot;
        bool clear;
        Mask present = 0, needed = 0;
        Mask protect() const { return present & needed & ~slot; }
    };
    struct Block
    {
        SmallVector<Event, 8> events;
        SmallVector<unsigned, 2> next;
        Mask in = 0, live = 0;
    };
    SmallVector<Block, 16> blocks;
    unsigned leader[32] = {};
    SmallPtrSet<Instruction*, 16> ignored;

    static bool grow(Mask& dest, Mask more)
    {
        if (!(more & ~dest)) return false;
        dest |= more;
        return true;
    }

    // Independent forward proof for one proposed color. 'lost' tracks
    // must-survive logical values clobbered by another store. 'owner'
    // is the set of possible last physical writers. A skipped clear can
    // leave a stale physical root even when no logical value was lost.
    bool verify(Mask members) const
    {
        struct State { Mask lost = 0, owner = 0; };
        const Mask stale = bit(32);
        SmallVector<State, 16> entry(blocks.size());
        for (bool changed = true; changed; )
        {
            changed = false;
            for (unsigned k = 0; k < blocks.size(); ++k)
            {
                State state = entry[k];
                for (auto& e : blocks[k].events)
                {
                    if (!e.store)
                    {
                        if (state.lost || (state.owner & stale)) return false;
                        continue;
                    }
                    if (!(members & e.slot)) continue;
                    state.lost &= ~e.slot;
                    if (e.clear && (members & e.protect()))
                    {
                        if (state.owner & e.slot) state.owner |= stale;
                        state.owner &= ~e.slot;
                    }
                    else
                    {
                        state.lost |= e.present & members & ~e.slot;
                        state.owner = e.clear ? 0 : e.slot;
                    }
                }
                for (unsigned succ : blocks[k].next)
                {
                    changed |= grow(entry[succ].lost, state.lost);
                    changed |= grow(entry[succ].owner, state.owner);
                }
            }
        }
        return true;
    }

    Mask assign(Function& f, StringRef kinds, Mask possible, unsigned budget, unsigned& sites,
                const DenseMap<Instruction*, unsigned>& access)
    {
        unsigned n = kinds.size()-1;
        for (unsigned j = 0; j < n; ++j) leader[j] = j;
        if (n < 2 || !budget || llvm::popcount(possible) < 2) return 0;
        DenseMap<BasicBlock*, unsigned> order;
        blocks.resize(f.size());
        unsigned number = 0;
        for (auto& bb : f) order[&bb] = number++;
        for (auto& bb : f)
        {
            auto& block = blocks[order.lookup(&bb)];
            for (auto* succ : successors(&bb)) block.next.push_back(order.lookup(succ));
            for (auto& i : bb)
            {
                if (isa<GCStatepointInst>(i))
                {
                    block.events.push_back({nullptr, 0, false});
                    ++sites;
                }
                else if (auto* st = dyn_cast<StoreInst>(&i); st && access.count(st))
                {
                    Mask slot = bit(access.lookup(st));
                    if (possible & slot)
                        block.events.push_back({st, slot, PhysicalLocals::matchZero(st->getValueOperand())});
                }
            }
        }
        // The volatile entry memset initializes all homes to null. Treat
        // every other unknown SSA value as potentially non-null.
        for (bool changed = true; changed; )
        {
            changed = false;
            for (auto& b : blocks)
            {
                Mask present = b.in;
                for (auto& e : b.events)
                {
                    e.present = present;
                    if (e.store) present = e.clear ? present & ~e.slot : present | e.slot;
                }
                for (unsigned succ : b.next) changed |= grow(blocks[succ].in, present);
            }
        }
        // Work backwards through all CFG successors, including backedges.
        // A non-null store cannot share with any value needed past it.
        Mask conflict[32] = {};
        for (bool changed = true; changed; )
        {
            changed = false;
            for (auto& b : llvm::reverse(blocks))
            {
                Mask live = 0;
                for (unsigned succ : b.next) live |= blocks[succ].live;
                for (auto& e : llvm::reverse(b.events))
                {
                    if (!e.store) { live = possible; continue; }
                    e.needed = live;
                    live &= ~e.slot;
                    if (!e.clear) conflict[llvm::countr_zero(e.slot)] |= e.protect();
                }
                changed |= grow(b.live, live);
            }
        }
        for (unsigned i = 0; i < n; ++i)
            for (unsigned j = 0; j < n; ++j)
                if (conflict[i] & bit(j)) conflict[j] |= bit(i);
        Mask groups[32] = {}, removed = 0;
        for (unsigned j = 0; j < n; ++j)
        {
            groups[j] = bit(j);
            if (!(possible & bit(j)) || llvm::popcount(removed) == budget) continue;
            for (unsigned i = 0; i < j; ++i)
            {
                if (leader[i] != i || !(possible & bit(i)) || kinds[i] != kinds[j] ||
                    (conflict[j] & groups[i]) || !verify(groups[i] | bit(j))) continue;
                leader[j] = i;
                groups[i] |= bit(j);
                removed |= bit(j);
                break;
            }
        }
        if (removed)
            for (auto& b : blocks)
                for (auto& e : b.events)
                    if (e.clear && (e.protect() & groups[leader[llvm::countr_zero(e.slot)]]))
                        ignored.insert(e.store);
        return removed;
    }
};
