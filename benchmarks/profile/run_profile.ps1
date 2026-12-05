# Run bench_profile and symbolize its output in one step.
#
#   pwsh -File benchmarks/profile/run_profile.ps1 -BuildDir build -OutDir benchmarks/results
#
# Requires: build configured with -DLIGLOG_BUILD_PROFILE=ON, objdump and
# llvm-symbolizer on PATH.

param(
    [string]$BuildDir = "build",
    [string]$OutDir = "benchmarks/results",
    [double]$Seconds = 2,
    [int]$Top = 12
)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$exe = Join-Path $root "$BuildDir/benchmarks/profile/bench_profile.exe"
if (-not (Test-Path $exe)) {
    throw "bench_profile.exe not found at $exe; configure with -DLIGLOG_BUILD_PROFILE=ON and build the target"
}

$outDirFull = Join-Path $root $OutDir
New-Item -ItemType Directory -Force -Path $outDirFull | Out-Null

$csv = Join-Path $outDirFull "profile_raw.csv"
$report = Join-Path $outDirFull "profile_report.md"

Write-Host "collecting samples ($Seconds s per scenario)..."
Start-Process -FilePath $exe -ArgumentList @('--seconds', "$Seconds", '--out', $csv) `
    -WorkingDirectory $root -NoNewWindow -Wait | Out-Null

& (Join-Path $PSScriptRoot "symbolize.ps1") -Csv $csv -Exe $exe -Out $report -Top $Top
Write-Host "report: $report"
