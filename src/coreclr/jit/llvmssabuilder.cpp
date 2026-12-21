// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// ================================================================================================================
// |                                            SSA for LIR (NAOT-LLVM)                                            |
// ================================================================================================================
//
// The LLVM backend (re)builds SSA after lowering. Upstream's SsaBuilder works on HIR statements, so these
// are its LIR counterparts. In LIR, a phi is a GT_PHI node followed by the GT_STORE_LCL_VAR that defines it,
// at the start of the block, and memory SSA is not built.
// TODO-LLVM: this file goes away once upstream SsaBuilder supports LIR. See issue #401.

#include "jitpch.h"
#include "ssaconfig.h"
#include "ssarenamestate.h"
#include "ssabuilder.h"

//------------------------------------------------------------------------
// InsertPhiLIR: Insert a phi for a local at the start of a LIR block, unless it already has one.
//
// Arguments:
//    block  - The block
//    lclNum - The local
//
void SsaBuilder::InsertPhiLIR(BasicBlock* block, unsigned lclNum)
{
    assert(block->IsLIR());

    for (GenTree* tree : LIR::AsRange(block))
    {
        if (!tree->IsPhiNode())
        {
            break;
        }

        // Skip the phi node to get to the GT_STORE_LCL_VAR.
        if (tree->OperIs(GT_PHI_ARG, GT_PHI))
        {
            continue;
        }

        assert(tree->OperIs(GT_STORE_LCL_VAR));
        if (tree->AsLclVarCommon()->GetLclNum() == lclNum)
        {
            return;
        }
    }

    var_types type     = m_compiler->lvaGetDesc(lclNum)->TypeGet();
    GenTree*  phi      = new (m_compiler, GT_PHI) GenTreePhi(type);
    GenTree*  storeLcl = m_compiler->gtNewStoreLclVarNode(lclNum, phi);

    GenTree* insertionPoint = nullptr;
    for (GenTree* node : LIR::AsRange(block))
    {
        if (!node->OperIs(GT_PHI))
        {
            insertionPoint = node;
            break;
        }
    }
    LIR::AsRange(block).InsertAtBeginning(phi);
    LIR::AsRange(block).InsertBefore(insertionPoint, storeLcl);

    JITDUMP("Added PHI definition for V%02u at start of " FMT_BB ".\n", lclNum, block->bbNum);
}

//------------------------------------------------------------------------
// AddDefToEHSuccessorPhiLIR: Add a definition of a local in "block" to its phi in the LIR EH successor "succ".
//
// Arguments:
//    block  - The block with the definition
//    succ   - The EH successor
//    lclNum - The local
//    ssaNum - The SSA number of the definition
//
// Return Value:
//    Whether "succ" has a phi for the local.
//
bool SsaBuilder::AddDefToEHSuccessorPhiLIR(BasicBlock* block, BasicBlock* succ, unsigned lclNum, unsigned ssaNum)
{
    bool phiFound = false;
    for (GenTree* tree : LIR::AsRange(succ))
    {
        if (!tree->IsPhiNode())
        {
            break;
        }

        // Skip the phi node to get to the GT_STORE_LCL_VAR.
        if (tree->OperIs(GT_PHI_ARG, GT_PHI))
        {
            continue;
        }

        assert(tree->OperIs(GT_STORE_LCL_VAR));
        if (tree->AsLclVarCommon()->GetLclNum() == lclNum)
        {
            AddPhiArg(succ, nullptr, tree->gtGetOp1()->AsPhi(), lclNum, ssaNum, block);
            phiFound = true;
        }
    }

    return phiFound;
}

//------------------------------------------------------------------------
// BlockRenameVariablesLIR: Rename the local definitions and uses within a LIR block.
//
// Arguments:
//    block - The block
//
void SsaBuilder::BlockRenameVariablesLIR(BasicBlock* block)
{
    for (GenTree* tree : LIR::AsRange(block))
    {
        if (tree->OperIsLocalStore())
        {
            RenameDef(tree, block);
        }
        // PHI_ARG nodes already have SSA numbers so we only need to check LCL_VAR and LCL_FLD nodes.
        else if (tree->OperIs(GT_LCL_VAR, GT_LCL_FLD))
        {
            RenameLclUse(tree->AsLclVarCommon(), block);
        }
    }
}

//------------------------------------------------------------------------
// AddPhiArgsToSuccessorLIR: Add the current SSA numbers of the locals to the phis of the LIR successor "succ".
//
// Arguments:
//    block - The predecessor
//    succ  - The successor
//
void SsaBuilder::AddPhiArgsToSuccessorLIR(BasicBlock* block, BasicBlock* succ)
{
    for (GenTree* tree : LIR::AsRange(succ))
    {
        if (!tree->IsPhiNode())
        {
            break;
        }

        if (!tree->OperIsLocalStore())
        {
            continue; // Skip the phi nodes.
        }

        unsigned    lclNum = tree->AsLclVar()->GetLclNum();
        GenTreePhi* phi    = tree->AsLclVar()->Data()->AsPhi();
        unsigned    ssaNum = m_renameStack.Top(lclNum);

        AddPhiArg(succ, nullptr /* no statements in LIR form */, phi, lclNum, ssaNum, block);
    }
}
