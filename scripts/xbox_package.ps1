#requires -Version 5.1
param(
    [Parameter(Mandatory=$true)][string]$BuildDir,
    [string]$OutputDir = [System.IO.Path]::Combine($PSScriptRoot, '..', 'build-uwp', 'package'),
    [string]$RuntimeDllDir = '',
    [string]$PrxDir = '',
    [string]$EbootPath = '',
    [string]$PackageVersion = ''
)

$ErrorActionPreference = 'Stop'
$root = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$build = [System.IO.Path]::GetFullPath($BuildDir)
$out = [System.IO.Path]::GetFullPath($OutputDir)
$exe = Get-ChildItem -Path $build -Recurse -File -Filter 'InFamous2Recomp.exe' |
    Select-Object -First 1
if (-not $exe) { throw "InFamous2Recomp.exe was not found under $build" }
$manifest = [System.IO.Path]::Combine($root, 'xbox', 'Package.appxmanifest')
$assets = [System.IO.Path]::Combine($root, 'xbox', 'Assets')
if (-not (Test-Path $manifest)) { throw "Missing $manifest" }
if (-not (Test-Path $assets)) { throw "Missing $assets" }
if (-not $RuntimeDllDir) {
    throw 'RuntimeDllDir is required so the package includes the Store CRT App runtime DLLs'
}
if (-not (Test-Path $RuntimeDllDir)) { throw "Runtime DLL directory not found: $RuntimeDllDir" }
$required = @('vcruntime140_app.dll', 'vcruntime140_1_app.dll', 'msvcp140_app.dll')
# D3DCompile imports D3DCOMPILER_47.dll. Prefer the Windows SDK's x64
# redistributable; the runtime directory is a CI-provided fallback only.
$d3dCompilerDll = $null
foreach ($sdkRoot in @($env:WindowsSdkDir, 'C:\Program Files (x86)\Windows Kits\10')) {
    if (-not $sdkRoot) { continue }
    $candidate = Join-Path $sdkRoot 'Redist\D3D\x64\d3dcompiler_47.dll'
    if (Test-Path $candidate) { $d3dCompilerDll = $candidate; break }
}
if (-not $d3dCompilerDll) {
    $candidate = Join-Path $RuntimeDllDir 'd3dcompiler_47.dll'
    if (Test-Path $candidate) { $d3dCompilerDll = $candidate }
}
if (-not $d3dCompilerDll) {
    throw 'Windows SDK Redist\D3D\x64\d3dcompiler_47.dll was not found'
}
foreach ($name in $required) {
    if (-not (Test-Path (Join-Path $RuntimeDllDir $name))) {
        throw "Required Store CRT runtime is missing: $(Join-Path $RuntimeDllDir $name)"
    }
}

# Resolve an x64 SDK tool explicitly; a recursive SDK search can otherwise
# select the x86 or ARM64 binary.  The developer-command-prompt PATH remains a
# valid fallback for other Windows SDK layouts.
$makeappxPath = $null
# Prefer an explicit x64 SDK tool. PATH is only a fallback because a desktop
# developer prompt can otherwise select an x86 or ARM64 makeappx.
$sdkRoots = @($env:WindowsSdkDir, 'C:\Program Files (x86)\Windows Kits\10') |
    Where-Object { $_ -and (Test-Path $_) } | Select-Object -Unique
foreach ($sdkRoot in $sdkRoots) {
    $versions = Get-ChildItem (Join-Path $sdkRoot 'bin') -Directory -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -match '^10\.' } | Sort-Object Name -Descending
    foreach ($version in $versions) {
        $candidate = Join-Path (Join-Path $version.FullName 'x64') 'makeappx.exe'
        if (Test-Path $candidate) { $makeappxPath = $candidate; break }
    }
    if ($makeappxPath) { break }
}
if (-not $makeappxPath) {
    $makeappxCommand = Get-Command makeappx.exe -CommandType Application -ErrorAction SilentlyContinue
    if ($makeappxCommand) { $makeappxPath = $makeappxCommand.Source }
}
if (-not $makeappxPath) {
    throw 'x64 makeappx.exe is required; install the Windows SDK or run from a developer prompt'
}

$stage = Join-Path $out 'stage'
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
New-Item -ItemType Directory -Path $stage -Force | Out-Null
New-Item -ItemType Directory -Path (Join-Path $stage 'Assets') -Force | Out-Null
Copy-Item $exe.FullName (Join-Path $stage 'InFamous2Recomp.exe')
# makeappx requires this exact filename in the package root.
Copy-Item $manifest (Join-Path $stage 'AppxManifest.xml')
$stagedManifest = Join-Path $stage 'AppxManifest.xml'
if ($PackageVersion) {
    if ($PackageVersion -notmatch '^\d+\.\d+\.\d+\.\d+$') {
        throw "Invalid PackageVersion format (expected Major.Minor.Build.Revision): $PackageVersion"
    }
    [xml]$xml = Get-Content -LiteralPath $stagedManifest -Raw -Encoding UTF8
    $ns = New-Object System.Xml.XmlNamespaceManager($xml.NameTable)
    $ns.AddNamespace('m', $xml.DocumentElement.NamespaceURI)
    $identityNode = $xml.SelectSingleNode('/m:Package/m:Identity', $ns)
    if (-not $identityNode) { throw 'Staged AppxManifest.xml is missing <Identity>' }
    $identityNode.SetAttribute('Version', $PackageVersion)
    $xml.Save($stagedManifest)
    Write-Host "Staged AppxManifest.xml Identity Version=$PackageVersion"
}
# Do not package local Python cache files; retain licenses and provenance.
Get-ChildItem $assets -Force |
    Where-Object { $_.Name -ne '__pycache__' -and $_.Extension -ne '.pyc' } |
    ForEach-Object { Copy-Item $_.FullName (Join-Path $stage 'Assets') -Recurse -Force }
foreach ($name in $required) {
    Copy-Item (Join-Path $RuntimeDllDir $name) (Join-Path $stage $name)
}
# D3DCompile is a runtime dependency of the video backend; stage the SDK
# redistributable rather than relying on a developer machine's installation.
Copy-Item $d3dCompilerDll (Join-Path $stage 'd3dcompiler_47.dll')

if ($PrxDir) {
    $prxSrc = Join-Path ([System.IO.Path]::GetFullPath($PrxDir)) 'libsre.linked.bin'
    if (-not (Test-Path $prxSrc)) {
        throw "Required PRX image missing from PrxDir: $prxSrc"
    }
    $prxDstDir = Join-Path $stage 'prx'
    New-Item -ItemType Directory -Path $prxDstDir -Force | Out-Null
    Copy-Item $prxSrc (Join-Path $prxDstDir 'libsre.linked.bin')
    Write-Host "Staged PRX image: prx/libsre.linked.bin"
}

if ($EbootPath) {
    $ebootSrc = [System.IO.Path]::GetFullPath($EbootPath)
    if (-not (Test-Path $ebootSrc)) {
        throw "Required EBOOT.elf missing at EbootPath: $ebootSrc"
    }
    Copy-Item $ebootSrc (Join-Path $stage 'EBOOT.elf')
    $ebootLen = (Get-Item $ebootSrc).Length
    Write-Host "Staged EBOOT.elf ($ebootLen bytes)"
}

$package = Join-Path $out 'InFamous2Xbox.msix'
& $makeappxPath pack /d $stage /p $package /o
if ($LASTEXITCODE -ne 0) { throw "makeappx failed with exit code $LASTEXITCODE" }
Get-FileHash $package -Algorithm SHA256 | Format-List
Write-Host "Unsigned MSIX package: $package"
Write-Host 'CI signs this package with a runner-local certificate; no private key is bundled.'
