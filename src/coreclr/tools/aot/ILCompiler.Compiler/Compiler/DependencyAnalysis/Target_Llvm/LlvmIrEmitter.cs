// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.Text;

namespace ILCompiler.DependencyAnalysis.Llvm
{
    // The part of the LLVM module being written that the stubs need to interact with.
    public interface ILlvmIrModule
    {
        // Returns the (quoted) name of the global symbol and ensures it is declared in the module.
        string ReferenceSymbol(ISymbolNode symbol);

        // Returns a constant expression of type 'ptr' that points to "symbol + addend".
        string GetSymbolAddressExpression(ISymbolNode symbol, long addend);
    }

    //
    // Emits stubs (see "IStubEmitter") as textual LLVM IR. Values on the operand stack are typed the way
    // LLVM IR types them: addresses are 'ptr's, integer values are converted from and to pointers when the
    // stub's logic requires it (e. g. when passing a pointer for a 'nint' parameter). Calls use the exact
    // signature of the callee as defined by "LlvmAbi". Locals are allocas, which the optimizer promotes.
    //
    public sealed class LlvmIrEmitter : IStubEmitter
    {
        private const string I1 = "i1";
        private const string Ptr = "ptr";

        private readonly NodeFactory _factory;
        private readonly ILlvmIrModule _module;
        private readonly LlvmFunctionType _functionType;
        private readonly int _pointerSize;
        private readonly string _intPtrType;

        private readonly StringBuilder _out = new();
        private readonly List<(string Type, string Value)> _stack = [];
        private readonly List<string> _localTypes = [];
        private readonly Stack<string> _blockEndLabels = new();
        private int _nextValue;
        private bool _isDead;
        private bool _isFinished;

        // Used to compute the dependencies of the stub, when we don't need its IR.
        public ObjectDataBuilder Builder;

        public LlvmIrEmitter(NodeFactory factory, bool relocsOnly)
        {
            _factory = factory;
            _pointerSize = factory.Target.PointerSize;
            _intPtrType = _pointerSize == 8 ? "i64" : "i32";
            Builder = new ObjectDataBuilder(factory, relocsOnly);
        }

        public LlvmIrEmitter(NodeFactory factory, ILlvmIrModule module, LlvmFunctionType functionType, string functionName,
            int alignment, string unwindAttribute)
            : this(factory, relocsOnly: false)
        {
            _module = module;
            _functionType = functionType;

            string parameters = "";
            ReadOnlySpan<LlvmValueType> parameterTypes = functionType.Parameters;
            for (int i = 0; i < parameterTypes.Length; i++)
            {
                parameters += (i != 0 ? ", " : "") + functionType.ParameterSignature(i) + " %p" + i;
            }

            string visibility = factory.Target.IsWasm ? "" : "hidden ";
            _out.Append($"define {visibility}{functionType.ReturnSignature} {functionName}({parameters}){unwindAttribute} align {alignment} {{\nentry:\n");

            // Parameters are the first locals.
            for (int i = 0; i < parameterTypes.Length; i++)
            {
                string type = LlvmAbi.GetTypeName(parameterTypes[i]);
                _localTypes.Add(type);
                Emit($"%l{i} = alloca {type}");
                Emit($"store {type} %p{i}, ptr %l{i}");
            }
        }

        private bool IsCollectingDependencies => _module == null;

        // The complete function definition. Only valid once the stub has been fully emitted.
        public string GetFunctionText()
        {
            Debug.Assert(!IsCollectingDependencies && _isFinished);
            return _out.ToString();
        }

        public void EmitPointerReloc(ISymbolNode target)
        {
            if (IsCollectingDependencies)
            {
                Builder.EmitPointerReloc(target);
            }
        }

        public void DefineNaturalLocals(uint count)
        {
            if (IsCollectingDependencies)
            {
                return;
            }

            for (uint i = 0; i < count; i++)
            {
                int index = _localTypes.Count;
                _localTypes.Add(Ptr);
                Emit($"%l{index} = alloca ptr");
                Emit($"store ptr null, ptr %l{index}");
            }
        }

        public void EmitLocalGet(uint index)
        {
            if (IsCollectingDependencies)
            {
                return;
            }

            string type = _localTypes[(int)index];
            string result = NewValue();
            Emit($"{result} = load {type}, ptr %l{index}");
            Push(type, result);
        }

        public void EmitLocalTee(uint index)
        {
            if (IsCollectingDependencies)
            {
                return;
            }

            string type = _localTypes[(int)index];
            string value = Pop(type);
            Emit($"store {type} {value}, ptr %l{index}");
            Push(type, value);
        }

        public void EmitLoadNatural(uint offset = 0) => EmitLoad(Ptr, _pointerSize, offset);

        public void EmitLoadInt32(uint offset = 0) => EmitLoad("i32", 4, offset);

        private void EmitLoad(string type, int alignment, uint offset)
        {
            if (IsCollectingDependencies)
            {
                return;
            }

            string address = PopAddress(offset);
            string result = NewValue();
            Emit($"{result} = load {type}, ptr {address}, align {alignment}");
            Push(type, result);
        }

        public void EmitNaturalConst(ISymbolNode target, int delta = 0)
        {
            if (IsCollectingDependencies)
            {
                Builder.EmitPointerReloc(target, delta);
                return;
            }

            Push(Ptr, _module.GetSymbolAddressExpression(target, delta));
        }

        public void EmitNaturalConst(int value)
        {
            if (!IsCollectingDependencies)
            {
                Push(Ptr, value == 0 ? "null" : $"inttoptr ({_intPtrType} {value.ToString(CultureInfo.InvariantCulture)} to ptr)");
            }
        }

        public void EmitNaturalAddConst(int addend)
        {
            if (IsCollectingDependencies)
            {
                return;
            }

            string pointer = Pop(Ptr);
            if (addend == 0)
            {
                Push(Ptr, pointer);
                return;
            }

            string result = NewValue();
            Emit($"{result} = getelementptr i8, ptr {pointer}, {_intPtrType} {addend.ToString(CultureInfo.InvariantCulture)}");
            Push(Ptr, result);
        }

        public void EmitNaturalEQZ()
        {
            if (IsCollectingDependencies)
            {
                return;
            }

            string value = Pop(Ptr);
            string result = NewValue();
            Emit($"{result} = icmp eq ptr {value}, null");
            Push(I1, result);
        }

        public void EmitIf()
        {
            if (IsCollectingDependencies)
            {
                return;
            }

            (string type, string value) = PopAny();
            string condition = value;
            if (type != I1)
            {
                condition = NewValue();
                Emit($"{condition} = icmp ne {type} {value}, {(type == Ptr ? "null" : "0")}");
            }

            string thenLabel = NewLabel("then");
            string endLabel = NewLabel("end");
            Emit($"br i1 {condition}, label %{thenLabel}, label %{endLabel}");
            StartBlock(thenLabel);
            _blockEndLabels.Push(endLabel);
        }

        public void EmitEnd()
        {
            if (IsCollectingDependencies)
            {
                return;
            }

            if (_blockEndLabels.Count != 0)
            {
                string endLabel = _blockEndLabels.Pop();
                Emit(_isDead ? "unreachable" : $"br label %{endLabel}");
                StartBlock(endLabel);
                return;
            }

            EmitRet();
            _out.Append("}\n");
            _isFinished = true;
        }

        public void EmitReturn()
        {
            if (!IsCollectingDependencies)
            {
                EmitRet();
                StartDeadBlock();
            }
        }

        public void EmitUnreachable()
        {
            if (!IsCollectingDependencies)
            {
                Emit("unreachable");
                StartDeadBlock();
            }
        }

        public void EmitDrop()
        {
            if (!IsCollectingDependencies)
            {
                PopAny();
            }
        }

        public void EmitCall(ISymbolNode target)
        {
            if (IsCollectingDependencies)
            {
                Builder.EmitPointerReloc(target);
                return;
            }

            if (!LlvmAbi.TryGetFunctionType(_factory, target, out LlvmFunctionType calleeType))
            {
                throw new NotSupportedException($"Unknown function signature for: {target}");
            }

            string calleeName = _module.ReferenceSymbol(target);
            ReadOnlySpan<LlvmValueType> parameterTypes = calleeType.Parameters;
            string[] args = new string[parameterTypes.Length];
            for (int i = args.Length - 1; i >= 0; i--)
            {
                string argType = LlvmAbi.GetTypeName(parameterTypes[i]);
                args[i] = $"{calleeType.ParameterSignature(i)} {Pop(argType)}";
            }

            if (calleeType.Result == LlvmValueType.Void)
            {
                Emit($"call {calleeType.ReturnSignature} {calleeName}({string.Join(", ", args)})");
            }
            else
            {
                string resultType = LlvmAbi.GetTypeName(calleeType.Result);
                string result = NewValue();
                Emit($"{result} = call {calleeType.ReturnSignature} {calleeName}({string.Join(", ", args)})");
                Push(resultType, result);
            }
        }

        public void EmitReturnAfterAlwaysThrowCall(ISymbolNode caller, bool isEnd)
        {
            if (IsCollectingDependencies)
            {
                return;
            }

            bool mismatch = _functionType.Result != LlvmValueType.Void;
            if (_factory.TargetsEmulatedEH())
            {
                if (mismatch)
                {
                    string returnType = LlvmAbi.GetTypeName(_functionType.Result);
                    string zero = _functionType.Result switch
                    {
                        LlvmValueType.Ptr => "null",
                        LlvmValueType.Float or LlvmValueType.Double => "0.0",
                        LlvmValueType.Void => throw new NotSupportedException(),
                        _ => "0"
                    };
                    Push(returnType, zero);
                }

                if (isEnd)
                {
                    EmitEnd();
                }
                else
                {
                    EmitReturn();
                }
            }
            else
            {
                // We can optimize out the unreachable in case we're 'end'ing with the correct return type.
                if (mismatch || !isEnd)
                {
                    EmitUnreachable();
                }

                if (isEnd)
                {
                    EmitEnd();
                }
            }
        }

        private void EmitRet()
        {
            if (_isDead)
            {
                Emit("unreachable");
            }
            else if (_functionType.Result == LlvmValueType.Void)
            {
                Emit("ret void");
            }
            else
            {
                string returnType = LlvmAbi.GetTypeName(_functionType.Result);
                Emit($"ret {returnType} {Pop(returnType)}");
            }
        }

        // Pops a value and converts it, if required, to an address "value + offset".
        private string PopAddress(uint offset)
        {
            string pointer = Pop(Ptr);
            if (offset == 0)
            {
                return pointer;
            }

            string result = NewValue();
            Emit($"{result} = getelementptr i8, ptr {pointer}, {_intPtrType} {offset}");
            return result;
        }

        private string Pop(string expectedType)
        {
            if (_stack.Count == 0 && _isDead)
            {
                return "poison";
            }

            (string type, string value) = PopAny();
            if (type == expectedType)
            {
                return value;
            }

            // The stubs treat pointers and integers of the same size interchangeably. LLVM does not.
            string result = NewValue();
            if (type == Ptr && expectedType.StartsWith('i'))
            {
                Emit($"{result} = ptrtoint ptr {value} to {expectedType}");
            }
            else if (expectedType == Ptr && type.StartsWith('i') && type != I1)
            {
                Emit($"{result} = inttoptr {type} {value} to ptr");
            }
            else
            {
                throw new InvalidOperationException($"Stub type mismatch: {type} vs {expectedType}");
            }
            return result;
        }

        private (string Type, string Value) PopAny()
        {
            if (_stack.Count == 0)
            {
                if (_isDead)
                {
                    return (Ptr, "poison");
                }
                throw new InvalidOperationException("Stub value stack underflow");
            }

            (string Type, string Value) top = _stack[^1];
            _stack.RemoveAt(_stack.Count - 1);
            return top;
        }

        private void Push(string type, string value) => _stack.Add((type, value));

        private void Emit(string instruction) => _out.Append("  ").Append(instruction).Append('\n');

        private void StartBlock(string label)
        {
            _out.Append(label).Append(":\n");
            _isDead = false;
        }

        private void StartDeadBlock()
        {
            StartBlock(NewLabel("dead"));
            _isDead = true;
        }

        private string NewValue() => $"%v{_nextValue++}";
        private string NewLabel(string prefix) => $"{prefix}{_nextValue++}";
    }
}
