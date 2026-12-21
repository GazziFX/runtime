// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System.Runtime;

using Internal.Runtime.Augments;

namespace System.Diagnostics
{
    public partial class StackFrame
    {
        private const string UnknownStackFrameString = "<unknown>";

        /// <summary>
        /// The method-level IP of this frame (the IP of a frame may represent a call site within the method).
        /// </summary>
        private IntPtr _methodStartAddress;

#pragma warning disable CA1822 // Member 'GetNativeIPAddress' does not access instance data and can be marked as static
        internal IntPtr GetNativeIPAddress()
#pragma warning restore CA1822
        {
            // Return "null" - same rationale as below.
            return 0;
        }

        private int GetNativeOffsetImpl()
        {
            // With precise virtual unwinding, the "native offset" is the (1-based) index of the call site the frame is at,
            // or zero for frames that do not record their call site.
            if (RuntimeAugments.PreciseVirtualUnwind)
            {
                return _nativeOffset;
            }

            // We could in principle make this work on Browser with the native unwind scheme. However, it would involve
            // parsing the WASM binary, which is not easy to obtain, and in general, we don't want to keep it in memory.
            // So, we return OFFSET_UNKNOWN.
            return OFFSET_UNKNOWN;
        }

        private void InitializeMethodNameForWasm()
        {
            if (_ipAddress == Exception.EdiSeparator)
            {
                return;
            }

            if (RuntimeAugments.PreciseVirtualUnwind)
            {
                // In the current setup, we hide frames without stack trace metadata on the unwinder level.
                Debug.Assert(_methodName != null, "Unexpected null method name with precise virtual unwinding enabled");
                _methodName ??= UnknownStackFrameString;
                return;
            }

#if TARGET_BROWSER
            InitializeMethodNameForNativeUnwind();
#else
            _methodName ??= UnknownStackFrameString;
#endif
        }
    }
}
