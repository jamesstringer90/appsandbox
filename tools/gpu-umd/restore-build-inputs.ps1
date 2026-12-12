[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$CacheRoot,
    [switch]$Headers,
    [switch]$Dxc,
    [switch]$Vulkan
)
$ErrorActionPreference = 'Stop'
$CacheRoot = [IO.Path]::GetFullPath($CacheRoot)
New-Item -ItemType Directory -Path $CacheRoot -Force | Out-Null
Add-Type -AssemblyName System.IO.Compression.FileSystem

$headerPackages = @(
    @{
        Id = 'microsoft.windows.wdk.x64'; Version = '10.0.28000.2526'
        Hash = '63C939FB5A79295BF40E941DB592681272219B04EDFF095FE2F3D123E5579A90'
        Prefix = 'c/Include/10.0.28000.0/'; Pattern = '^(um|shared)/.+$'
    },
    @{
        Id = 'microsoft.windows.sdk.cpp'; Version = '10.0.28000.2526'
        Hash = 'BE1B419491607EAE6F7C57844EBAB39FACE9643C51E2AF1D9176A3BA0D0B23FC'
        Prefix = 'c/Include/10.0.28000.0/'; Pattern = '^(um|shared)/.+$'
    }
)
$dxcPackages = @(
    @{
        Id = 'microsoft.direct3d.dxc'; Version = '1.10.2605.37-preview'
        Hash = '8CF5EC1A8ABB832DE43251BAE1FFCEC89B22240677C599C38D30A18DEE2F4DE6'
        Prefix = 'build/native/bin/'; Pattern = '^(arm64|x64)/dxcompiler\.dll$'
    }
)

$vulkanPackages = @(
    @{
        Name = 'vulkan-headers.1.4.321.zip'
        Url = 'https://codeload.github.com/KhronosGroup/Vulkan-Headers/zip/refs/tags/v1.4.321'
        Hash = 'CACE1D5832FC00287C9B10B27577C41033B2C86434E884EEF5C8DCEA098D5118'
        Prefix = 'Vulkan-Headers-1.4.321/include/'; Pattern = '^(vulkan|vk_video)/.+\.h$'
    }
)

function Get-Package($package) {
    $name = if ($package.Name) { $package.Name } else { "$($package.Id).$($package.Version).nupkg" }
    $path = Join-Path $CacheRoot $name
    if ((Test-Path -LiteralPath $path -PathType Leaf) -and
        (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -eq $package.Hash) {
        return $path
    }
    $partial = "$path.$([Guid]::NewGuid().ToString('N')).partial"
    $url = if ($package.Url) { $package.Url } else { "https://api.nuget.org/v3-flatcontainer/$($package.Id)/$($package.Version)/$name" }
    try {
        Write-Host "Downloading $name"
        & curl.exe --fail --location --retry 2 --silent --show-error --proto '=https' --proto-redir '=https' --output $partial $url
        if ($LASTEXITCODE -ne 0) { throw "Failed to download $name" }
        if ((Get-FileHash -LiteralPath $partial -Algorithm SHA256).Hash -ne $package.Hash) {
            throw "SHA256 mismatch for $name"
        }
        Move-Item -LiteralPath $partial -Destination $path -Force
        return $path
    } finally {
        if (Test-Path -LiteralPath $partial) { Remove-Item -LiteralPath $partial -Force }
    }
}

function Remove-CacheDirectory([string]$path) {
    if (!(Test-Path -LiteralPath $path)) { return }
    $resolved = (Resolve-Path -LiteralPath $path).Path
    if (![IO.Path]::GetFullPath($resolved).StartsWith($CacheRoot.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw "Refusing to remove a directory outside the GPU input cache: $resolved"
    }
    Remove-Item -LiteralPath $resolved -Recurse -Force
}

function Restore-Group([string]$name, $packages, [string[]]$required) {
    $destination = Join-Path $CacheRoot $name
    $identity = ($packages | ForEach-Object { "$($_.Hash)|$($_.Prefix)|$($_.Pattern)" }) -join "`n"
    $marker = Join-Path $destination '.packages'
    if ((Test-Path -LiteralPath $marker -PathType Leaf) -and
        ([IO.File]::ReadAllText($marker) -eq $identity) -and
        !($required | Where-Object { !(Test-Path -LiteralPath (Join-Path $destination $_) -PathType Leaf) })) {
        return
    }
    $temporary = Join-Path $CacheRoot "$name.$([Guid]::NewGuid().ToString('N')).partial"
    New-Item -ItemType Directory -Path $temporary | Out-Null
    try {
        Write-Host "Restoring GPU build inputs: $name"
        foreach ($package in $packages) {
            $archive = [IO.Compression.ZipFile]::OpenRead((Get-Package $package))
            try {
                foreach ($entry in $archive.Entries) {
                    if (!$entry.Name -or !$entry.FullName.StartsWith($package.Prefix, [StringComparison]::Ordinal)) { continue }
                    $relative = $entry.FullName.Substring($package.Prefix.Length)
                    if ($relative -notmatch $package.Pattern) { continue }
                    $target = [IO.Path]::GetFullPath((Join-Path $temporary $relative))
                    if (!$target.StartsWith($temporary + '\', [StringComparison]::OrdinalIgnoreCase)) {
                        throw "Invalid package entry: $($entry.FullName)"
                    }
                    if (Test-Path -LiteralPath $target) { throw "Duplicate package entry: $($entry.FullName)" }
                    New-Item -ItemType Directory -Path ([IO.Path]::GetDirectoryName($target)) -Force | Out-Null
                    [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $target, $false)
                }
            } finally {
                $archive.Dispose()
            }
        }
        foreach ($file in $required) {
            if (!(Test-Path -LiteralPath (Join-Path $temporary $file) -PathType Leaf)) { throw "Missing GPU build input: $file" }
        }
        [IO.File]::WriteAllText((Join-Path $temporary '.packages'), $identity)
        Remove-CacheDirectory $destination
        [IO.Directory]::Move($temporary, $destination)
    } finally {
        Remove-CacheDirectory $temporary
    }
}

$deadline = [DateTime]::UtcNow.AddMinutes(5)
$lock = $null
while (!$lock) {
    try {
        $lock = [IO.File]::Open((Join-Path $CacheRoot '.restore.lock'), 'OpenOrCreate', 'ReadWrite', 'None')
    } catch [IO.IOException] {
        if ([DateTime]::UtcNow -ge $deadline) { throw }
        Start-Sleep -Milliseconds 250
    }
}
try {
    if ($Vulkan) { Restore-Group 'vulkan' $vulkanPackages @('vulkan\vulkan_core.h', 'vulkan\vulkan_win32.h') }
    if ($Headers) { Restore-Group 'headers' $headerPackages @('um\d3d12umddi.h', 'um\d3d12.h', 'shared\d3dkmthk.h') }
    if ($Dxc) { Restore-Group 'compiler' $dxcPackages @('arm64\dxcompiler.dll', 'x64\dxcompiler.dll') }
} finally {
    $lock.Dispose()
}
