# Licensed to the .NET Foundation under one or more agreements.
# The .NET Foundation licenses this file to you under the MIT license.
# Run in an x64 Developer PowerShell. Use the same LLVM distribution as clang.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$LlvmBin,
    [Parameter(Mandatory)][string]$NativeLibs,
    [Parameter(Mandatory)][string]$Output
)
$ErrorActionPreference = 'Stop'
$config = Join-Path $LlvmBin 'llvm-config.exe'
$include = & $config --includedir
if ($LASTEXITCODE) { throw 'llvm-config --includedir failed' }
$lib = & $config --libdir
if ($LASTEXITCODE) { throw 'llvm-config --libdir failed' }
$names = & $config --libnames core bitreader bitwriter scalaropts passes object x86disassembler x86desc x86info
if ($LASTEXITCODE) { throw 'llvm-config --libnames failed' }
$libs = $names.Trim() -split '\s+'
$dest = New-Item -ItemType Directory -Force -Path $Output
$obj = Join-Path $dest.FullName 'ilc-statepoints.obj'
$exe = Join-Path $dest.FullName 'ilc-statepoints.exe'
& cl.exe /nologo /std:c++17 /MT /O2 /GR- /EHsc /DNDEBUG /D_CRT_SECURE_NO_WARNINGS "/external:I$include" /external:W0 /c `
    "$PSScriptRoot\statepoints.cpp" "/Fo$obj"
if ($LASTEXITCODE) { throw 'statepoints.cpp failed to compile' }
& "$LlvmBin\lld-link.exe" /nologo "/out:$exe" $obj "/libpath:$lib" @libs `
    "$NativeLibs\zlibstatic.lib" "$NativeLibs\zstd_static.lib" psapi.lib shell32.lib ole32.lib uuid.lib `
    advapi32.lib ws2_32.lib ntdll.lib version.lib
if ($LASTEXITCODE) { throw 'ilc-statepoints.exe failed to link' }
