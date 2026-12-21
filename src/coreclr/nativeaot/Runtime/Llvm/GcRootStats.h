// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#pragma once

// Classifies the words of a conservatively scanned range for DOTNET_WasmGcRootStats=1; see GcRootStats.cpp.
void WasmGcRootStats_RecordRange(PTR_OBJECTREF pLowerBound, PTR_OBJECTREF pUpperBound, ScanContext* pScanContext);
