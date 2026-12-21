// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

//
// The LLVM backend generates code from LIR with LLVM, so it has no CodeGen and
// no emitter. This file declares stand-ins for the parts of the code generator
// interface that the shared phases of the Jit use, so that they can use them
// without a TARGET_LLVM guard. The setters do nothing, and the queries answer
// what holds for code that LLVM generates.
//

#ifndef _LLVM_CODEGEN_INTERFACE_H_
#define _LLVM_CODEGEN_INTERFACE_H_

class CodeGenInterface;

class emitLocation
{
};

class emitter
{
public:
    static void emitInit()
    {
    }
    static void emitDone()
    {
    }

    void emitBegCG(Compiler* comp, COMP_HANDLE cmpHandle)
    {
    }
    void emitEndCG()
    {
    }
};

CodeGenInterface* getCodeGenerator(Compiler* comp);

class CodeGenInterface
{
public:
    CodeGenInterface(Compiler* theCompiler);

    emitter* GetEmitter()
    {
        return &m_emitter;
    }

    void setVerbose(bool value)
    {
    }

    // LLVM decides on frames and on GC reporting, which is never fully interruptible.
    bool isGCTypeFixed() const
    {
        return false;
    }
    bool isFramePointerUsed() const
    {
        return false;
    }
    void setFramePointerRequired(bool value)
    {
    }
    void setFramePointerRequiredEH(bool value)
    {
    }
    void setFramePointerRequiredGCInfo(bool value)
    {
    }
    void setFrameRequired(bool value)
    {
    }
    void SetAlignLoops(bool value)
    {
    }
    bool GetInterruptible()
    {
        return false;
    }
    void SetInterruptible(bool value)
    {
    }
    bool IsFullPtrRegMapRequired()
    {
        return false;
    }
    void SetFullPtrRegMapRequired(bool value)
    {
    }

private:
    emitter m_emitter;
};

#endif // _LLVM_CODEGEN_INTERFACE_H_
