# Turn benchmarks/profile samples into a flat CPU profile.
#
# Usage:
#   pwsh -File benchmarks/profile/symbolize.ps1 `
#        -Csv <raw.csv> -Exe <bench_profile.exe> -Out <report.md> [-Top 12]
#
# The sampler records module-relative offsets. This script reads the image base
# from the executable's PE header (the in-memory header is patched by ASLR, so
# it cannot be used), converts offsets to file addresses, resolves them with
# llvm-symbolizer (DWARF + inline chains) and reports self time per function.
#
# An address whose leaf frame is outside the executable (allocator, ntdll,
# CRT) is reported as "outside executable"; those frames cannot be symbolized
# here.

param(
    [Parameter(Mandatory = $true)][string]$Csv,
    [Parameter(Mandatory = $true)][string]$Exe,
    [string]$Out = "profile_report.md",
    [int]$Top = 12,
    [string]$Symbolizer = ""
)

$ErrorActionPreference = 'Stop'

if (-not (Test-Path $Csv)) { throw "sample file not found: $Csv" }
if (-not (Test-Path $Exe)) { throw "executable not found: $Exe" }

if (-not $Symbolizer) {
    $cmd = Get-Command llvm-symbolizer -ErrorAction SilentlyContinue
    if ($cmd) { $Symbolizer = $cmd.Source }
    else { throw "llvm-symbolizer not found; pass -Symbolizer PATH" }
}

# --- metadata ---------------------------------------------------------------
$scenarioNames = @{}
$metaPath = "$Csv.meta"
if (Test-Path $metaPath) {
    foreach ($line in Get-Content $metaPath) {
        if ($line -match '^scenario=(\d+),(.+)$') { $scenarioNames[[int]$Matches[1]] = $Matches[2] }
    }
}

# --- image base -------------------------------------------------------------
$objdump = (Get-Command objdump -ErrorAction SilentlyContinue).Source
if (-not $objdump) { throw "objdump not found (part of binutils)" }
$imageBase = [uint64]0x140000000
$tempPe = [System.IO.Path]::GetTempFileName()
$tempPeErr = [System.IO.Path]::GetTempFileName()
try {
    # Native tools are launched with file redirection rather than a PowerShell
    # pipeline so this script also works under restricted shells.
    Start-Process -FilePath $objdump -ArgumentList @('-p', $Exe) `
        -RedirectStandardOutput $tempPe -RedirectStandardError $tempPeErr `
        -NoNewWindow -Wait | Out-Null
    foreach ($line in (Get-Content $tempPe | Select-String 'ImageBase')) {
        if ($line.Line -match 'ImageBase\s+([0-9a-fA-F]+)') {
            $imageBase = [Convert]::ToUInt64($Matches[1], 16)
            break
        }
    }
}
finally {
    Remove-Item $tempPe, $tempPeErr -ErrorAction SilentlyContinue
}

# --- aggregate leaf addresses per scenario ---------------------------------
$samples = Import-Csv $Csv
$perScenario = @{}
$scenarioTotal = @{}
$scenarioExternal = @{}
foreach ($row in $samples) {
    $sid = [int]$row.scenario
    $scenarioTotal[$sid] = 1 + [int]$scenarioTotal[$sid]
    if ([int]$row.depth -eq 0) {
        $scenarioExternal[$sid] = 1 + [int]$scenarioExternal[$sid]
        continue
    }
    if (-not $perScenario.ContainsKey($sid)) { $perScenario[$sid] = @{} }
    $rva = [uint64]$row.rva0
    $key = $rva.ToString()
    $bucket = $perScenario[$sid]
    $bucket[$key] = 1 + [int]$bucket[$key]
}

$uniqueRvas = @{}
foreach ($bucket in $perScenario.Values) {
    foreach ($key in $bucket.Keys) { $uniqueRvas[[uint64]$key] = $true }
}

$addressToRva = @{}
$addressLines = New-Object System.Collections.Generic.List[string]
foreach ($rva in $uniqueRvas.Keys) {
    $address = $imageBase + $rva
    $text = ('0x{0:x}' -f $address)
    $addressToRva[$text] = $rva
    $addressLines.Add($text)
}
Write-Host "symbolizing $($addressLines.Count) unique addresses"

# --- symbolize --------------------------------------------------------------
$tempAddresses = [System.IO.Path]::GetTempFileName()
$tempJson = [System.IO.Path]::GetTempFileName()
$addressLines | Set-Content $tempAddresses -Encoding Ascii
try {
    $arguments = @("--obj=$Exe", '--functions', '--inlines', '--output-style=JSON')
    $tempSymbolizerErr = [System.IO.Path]::GetTempFileName()
    Start-Process -FilePath $Symbolizer -ArgumentList $arguments `
        -RedirectStandardInput $tempAddresses -RedirectStandardOutput $tempJson `
        -RedirectStandardError $tempSymbolizerErr -NoNewWindow -Wait | Out-Null
    if ((Get-Item $tempJson).Length -eq 0) {
        $message = Get-Content $tempSymbolizerErr -Raw
        Remove-Item $tempSymbolizerErr -ErrorAction SilentlyContinue
        throw "llvm-symbolizer produced no output: $message"
    }
    Remove-Item $tempSymbolizerErr -ErrorAction SilentlyContinue

    $symbols = @{}
    foreach ($line in Get-Content $tempJson) {
        if (-not $line.Trim()) { continue }
        $record = $line | ConvertFrom-Json
        $address = [string]$record.Address
        $name = '<unknown>'
        $location = ''
        foreach ($frame in @($record.Symbol)) {
            if ($frame -and $frame.FunctionName) {
                $name = [string]$frame.FunctionName
                if ($frame.FileName) {
                    $file = [string]$frame.FileName
                    $file = $file -replace '\\', '/'
                    $parts = $file.Split('/')
                    if ($parts.Count -gt 2) {
                        $file = ($parts[-2..-1] -join '/')
                    }
                    $location = "${file}:$($frame.Line)"
                }
                break
            }
        }
        $symbols[$address] = @{ Name = $name; Location = $location }
    }
}
finally {
    Remove-Item $tempAddresses, $tempJson -ErrorAction SilentlyContinue
}

function Shorten([string]$name) {
    $name = $name -replace '\(\.isra\.\d+\)$', ''
    $name = $name -replace '\(\.constprop\.\d+\)$', ''
    if ($name.Length -gt 120) { return $name.Substring(0, 117) + '...' }
    return $name
}

# --- report -----------------------------------------------------------------
$builder = New-Object System.Text.StringBuilder
$totalSamples = $samples.Count
[void]$builder.AppendLine('# liglog CPU profile')
[void]$builder.AppendLine()
[void]$builder.AppendLine("Executable: ``$Exe``")
[void]$builder.AppendLine()
[void]$builder.AppendLine("Total samples: $totalSamples (statistical sampling, self time = leaf frame).")
[void]$builder.AppendLine()

foreach ($sid in ($perScenario.Keys | Sort-Object)) {
    $name = if ($scenarioNames.ContainsKey($sid)) { $scenarioNames[$sid] } else { "scenario $sid" }
    $total = [int]$scenarioTotal[$sid]
    $external = [int]$scenarioExternal[$sid]
    $bucket = $perScenario[$sid]

    [void]$builder.AppendLine("## $name")
    [void]$builder.AppendLine()
    [void]$builder.AppendLine("Samples: $total; outside executable: $external ($([math]::Round(100.0 * $external / [math]::Max(1, $total), 1))%).")
    [void]$builder.AppendLine()
    [void]$builder.AppendLine('| self % | samples | function | location |')
    [void]$builder.AppendLine('|---:|---:|---|---|')

    $rows = foreach ($key in $bucket.Keys) {
        $rva = [uint64]$key
        $address = '0x{0:x}' -f ($imageBase + $rva)
        $info = $symbols[$address]
        $function = if ($info) { $info.Name } else { '<unresolved>' }
        $location = if ($info) { $info.Location } else { '' }
        [pscustomobject]@{
            Function = Shorten $function
            Location = $location
            Count    = [int]$bucket[$key]
        }
    }

    $rows | Group-Object Function | ForEach-Object {
        [pscustomobject]@{
            Function = $_.Name
            Location = ($_.Group[0].Location)
            Count    = ($_.Group | Measure-Object Count -Sum).Sum
        }
    } | Sort-Object Count -Descending | Select-Object -First $Top | ForEach-Object {
        $percent = [math]::Round(100.0 * $_.Count / [math]::Max(1, $total), 2)
        [void]$builder.AppendLine("| $percent | $($_.Count) | $($_.Function) | $($_.Location) |")
    }
    [void]$builder.AppendLine()
}

$builder.ToString() | Set-Content $Out -Encoding UTF8
Write-Host "wrote $Out"
