param(
    [Parameter(Mandatory=$true)][string]$MesaRuntime,
    [Parameter(Mandatory=$true)][string]$OutputDirectory,
    [string]$MesaRuntimeX64 = '',
    [string]$OutputRuntimeName = 'opengl32.dll',
    [string]$SystemRuntime = (Join-Path ([Environment]::SystemDirectory) 'opengl32.dll')
)
$ErrorActionPreference = 'Stop'
$MesaRuntime = (Resolve-Path -LiteralPath $MesaRuntime).Path
$SystemRuntime = (Resolve-Path -LiteralPath $SystemRuntime).Path
$signature = Get-AuthenticodeSignature -LiteralPath $SystemRuntime
if ($signature.Status -ne 'Valid' -or
    $signature.SignerCertificate.Subject -notmatch '(^|, )CN=Microsoft (Windows|Corporation)(,|$)' -or
    [IO.Path]::GetFileNameWithoutExtension([Diagnostics.FileVersionInfo]::GetVersionInfo($SystemRuntime).OriginalFilename) -ine 'opengl32') {
    throw 'The system OpenGL export source must be the verified Microsoft runtime'
}
function Get-Exports([string]$Path) {
    $table = @(& dumpbin.exe /nologo /exports $Path)
    if ($LASTEXITCODE) { throw "Unable to read exports: $Path" }
    $exports = @{}
    foreach ($line in $table) {
        if ($line -match '^\s+(\d+)\s+[0-9a-fA-F]+\s+[0-9a-fA-F]+\s+(\w+)\s*(?:=|$)') {
            $exports[$Matches[2]] = [int]$Matches[1]
        } elseif ($line -match '^\s+\d+\s+[0-9a-fA-F]+\s+') {
            throw "Unsupported export entry in ${Path}: $line"
        }
    }
    if (!$exports.ContainsKey('wglCreateContext') -or !$exports.ContainsKey('glGetString')) {
        throw "Required OpenGL exports missing: $Path"
    }
    return $exports
}
$mesa = Get-Exports $MesaRuntime
if (!$mesa.ContainsKey('DrvCreateContext')) { throw 'The Mesa source must contain its native ICD exports' }
$system = Get-Exports $SystemRuntime
$mesaX64 = @{}
if ($MesaRuntimeX64) {
    $mesaX64 = Get-Exports (Resolve-Path -LiteralPath $MesaRuntimeX64).Path
    if (!$mesaX64.ContainsKey('DrvCreateContext')) { throw 'The x64 Mesa source must contain its native ICD exports' }
}
$null = New-Item -ItemType Directory -Path $OutputDirectory -Force
$OutputDirectory = (Resolve-Path -LiteralPath $OutputDirectory).Path
$work = Join-Path ([IO.Path]::GetTempPath()) ('asb-opengl-' + [Guid]::NewGuid().ToString('N'))
$null = New-Item -ItemType Directory -Path $work
Push-Location $work
try {
    $native = @('EXPORTS')
    $emulated = @('EXPORTS')
    foreach ($name in ($system.Keys | Sort-Object)) {
        $emulatedBackend = if ($mesaX64.ContainsKey($name)) { 'appsandbox-mesa-opengl32-x64' } else { 'appsandbox-opengl32' }
        $emulated += "    $name=$emulatedBackend.$name @$($system[$name])"
        $backend = if ($mesa.ContainsKey($name)) { 'appsandbox-mesa-opengl32' } else { 'appsandbox-opengl32' }
        $native += "    $name=$backend.$name @$($system[$name])"
    }
    $lastOrdinal = [Math]::Max(($mesa.Values | Measure-Object -Maximum).Maximum, ($system.Values | Measure-Object -Maximum).Maximum)
    foreach ($name in ($mesa.Keys | Sort-Object)) {
        if ($system.ContainsKey($name)) { continue }
        $ordinal = $mesa[$name]
        if ($system.Values -contains $ordinal) { $ordinal = ++$lastOrdinal }
        $native += "    $name=appsandbox-mesa-opengl32.$name @$ordinal"
    }
    $lastEmulatedOrdinal = [Math]::Max(($mesaX64.Values | Measure-Object -Maximum).Maximum, ($system.Values | Measure-Object -Maximum).Maximum)
    foreach ($name in ($mesaX64.Keys | Sort-Object)) {
        if ($system.ContainsKey($name)) { continue }
        $ordinal = $mesaX64[$name]
        if ($system.Values -contains $ordinal) { $ordinal = ++$lastEmulatedOrdinal }
        $emulated += "    $name=appsandbox-mesa-opengl32-x64.$name @$ordinal"
    }
    [IO.File]::WriteAllLines((Join-Path $work 'native.def'), $native, [Text.Encoding]::ASCII)
    [IO.File]::WriteAllLines((Join-Path $work 'emulated.def'), $emulated, [Text.Encoding]::ASCII)
    [IO.File]::WriteAllText((Join-Path $work 'empty.cpp'), '', [Text.Encoding]::ASCII)
    & cl.exe /nologo /c /Foempty-arm64.obj empty.cpp
    if ($LASTEXITCODE) { throw 'ARM64 forwarder object compilation failed' }
    & cl.exe /nologo /c /arm64EC /Foempty-arm64ec.obj empty.cpp
    if ($LASTEXITCODE) { throw 'ARM64EC forwarder object compilation failed' }
    & lib.exe /nologo /machine:arm64 /def:native.def /out:native.lib
    if ($LASTEXITCODE) { throw 'ARM64 forwarder import library failed' }
    & lib.exe /nologo /machine:x64 /def:emulated.def /out:emulated.lib
    if ($LASTEXITCODE) { throw 'x64 forwarder import library failed' }
    & link.exe /nologo /dll /noentry /machine:arm64x /defArm64Native:native.def /def:emulated.def empty-arm64.obj empty-arm64ec.obj /out:opengl32.dll native.lib emulated.lib
    if ($LASTEXITCODE) { throw 'ARM64X OpenGL forwarder link failed' }
    Copy-Item -LiteralPath $MesaRuntime -Destination (Join-Path $OutputDirectory 'appsandbox-mesa-opengl32.dll') -Force
    Copy-Item -LiteralPath (Join-Path $work 'opengl32.dll') -Destination (Join-Path $OutputDirectory $OutputRuntimeName) -Force
} finally {
    Pop-Location
    Remove-Item -LiteralPath $work -Recurse -Force
}
