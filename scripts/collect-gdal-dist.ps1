# Collects the standalone GDAL runtime for tiff-earth:
#   1. Recursive DLL closure of tiff-earth-tiles.exe (dumpbin /dependents BFS)
#   2. VC runtime DLLs (msvcp140 / vcruntime140 / vcruntime140_1) if required
#   3. PROJ data (proj.db + grids) and GDAL data
# Output: tiff-earth/gdal-dist/  (bin next to exe at runtime, data under share/)
param(
    [string]$CondaLib = "D:\ChatGPT\rsemb-fm-local\env\Library",
    [string]$Exe = "$PSScriptRoot\..\native\build\Release\tiff-earth-tiles.exe"
)
$ErrorActionPreference = 'Stop'

$dumpbin = Get-ChildItem "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC\*\bin\Hostx64\x64\dumpbin.exe" -ErrorAction Stop |
    Select-Object -First 1 -ExpandProperty FullName
$binDir = Join-Path $CondaLib 'bin'
if (-not (Test-Path $Exe)) { throw "sidecar exe not built: $Exe" }

function Get-DllDependencies([string]$file) {
    $output = & $dumpbin /dependents $file 2>$null
    $names = @()
    $inBlock = $false
    foreach ($line in $output) {
        if ($line -match 'dependencies:') { $inBlock = $true; continue }
        if (-not $inBlock) { continue }
        if ($line -match '^\s+(\S+\.dll)\s*$') { $names += $Matches[1] }
        elseif ($line.Trim().Length -eq 0 -and $names.Count -gt 0) { break }
        elseif ($line -match 'Summary') { break }
    }
    return $names
}

# BFS over the dependency graph, resolving names against the conda bin dir.
$queue = [System.Collections.Generic.Queue[string]]::new()
foreach ($name in (Get-DllDependencies $Exe)) { $queue.Enqueue($name) }
$found = [ordered]@{}   # lowercase name -> source path in conda bin
$unresolved = [System.Collections.Generic.HashSet[string]]::new()
while ($queue.Count -gt 0) {
    $name = $queue.Dequeue()
    $lower = $name.ToLowerInvariant()
    if ($found.Contains($lower) -or $unresolved.Contains($lower)) { continue }
    $candidate = Join-Path $binDir $name
    if (Test-Path $candidate) {
        $found[$lower] = $candidate
        foreach ($dep in (Get-DllDependencies $candidate)) { $queue.Enqueue($dep) }
    } else {
        [void]$unresolved.Add($lower)
    }
}
# System DLLs / api-ms-* / UCRT stay unresolved on purpose (ships with Windows).

# VC runtime: copy from System32 if the binary needs it and conda lacks it.
$direct = Get-DllDependencies $Exe
foreach ($crt in @('msvcp140.dll', 'vcruntime140.dll', 'vcruntime140_1.dll')) {
    $lower = $crt.ToLowerInvariant()
    if ($direct -notcontains $crt) { continue }
    if (-not $found.Contains($lower)) {
        $sys = Join-Path $env:SystemRoot "System32\$crt"
        if (Test-Path $sys) { $found[$lower] = $sys }
    }
}

$outDir = Join-Path $PSScriptRoot '..\gdal-dist'
if (Test-Path $outDir) { Remove-Item $outDir -Recurse -Force }
New-Item -ItemType Directory -Path $outDir | Out-Null

$totalMb = 0.0
foreach ($entry in $found.GetEnumerator()) {
    Copy-Item $entry.Value $outDir
    $totalMb += (Get-Item $entry.Value).Length / 1MB
}

# PROJ data (proj.db is mandatory for CRS transforms) and GDAL data.
foreach ($pair in @(@('share\proj', 'share\proj'), @('share\gdal', 'share\gdal'))) {
    $src = Join-Path $CondaLib $pair[0]
    if (Test-Path $src) {
        $dst = Join-Path $outDir $pair[1]
        New-Item -ItemType Directory -Path (Split-Path $dst -Parent) -Force | Out-Null
        Copy-Item $src $dst -Recurse
        $totalMb += (Get-ChildItem $src -Recurse -File | Measure-Object Length -Sum).Sum / 1MB
    }
}

Write-Host ("collected {0} DLLs + data, total {1:N1} MB -> {2}" -f $found.Count, $totalMb, (Resolve-Path $outDir))
Write-Host ("unresolved (system) deps: " + (($unresolved | Select-Object -First 40) -join ', '))
