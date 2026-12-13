<#
.SYNOPSIS
  IcpService benchmark with the M0 harness: the 3 x 3 server/client matrix of
  Measure(channel, ref gain, out unit) over TCP loopback and named pipes, plus throughput.

.DESCRIPTION
  Uses the Release build of this repository (build/bin/Release). C++ uses icp.hpp; C# and
  Python call the C interface through P/Invoke and ctypes, because their bindings come in
  Phase 2. Downloads and builds go to bench/_deps (ignored by git):
    - a Python venv with msgpack
    - the C# program (MessagePack from NuGet)
  Results are printed and written to bench/_deps/results.csv. Run on an idle machine:
  background load changes these numbers a lot (see eval/*/RESULTS.md).

.EXAMPLE
  ./run_bench.ps1 -Iterations 5000
  ./run_bench.ps1 -Transports tcp -SkipThroughput
#>
param(
    [int]$Iterations = 5000,
    [string[]]$Transports = @("tcp", "pipe"),
    [int]$BasePort = 50300,
    [int[]]$ThroughputThreads = @(1, 2, 4, 8),
    [int]$ThroughputSeconds = 3,
    [switch]$SkipBuild,
    [switch]$SkipThroughput
)
$ErrorActionPreference = "Continue"   # native tools write to stderr; exit codes are checked instead
$B    = $PSScriptRoot
$Root = Split-Path $B -Parent
$Deps = Join-Path $B "_deps"
New-Item -ItemType Directory -Force $Deps | Out-Null

function Step($text) { Write-Host "== $text" -ForegroundColor Cyan }

if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * `
            -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    & "$vs\Common7\Tools\Launch-VsDevShell.ps1" -Arch amd64 -SkipAutomaticLocation | Out-Null
}

# --- Build ----------------------------------------------------------------------------
if (-not $SkipBuild) {
    Step "Building IcpService (Release)"
    Push-Location $Root
    cmake --preset windows-x64 *> "$Deps\configure.log"
    if ($LASTEXITCODE) { Pop-Location; throw "CMake configure failed, see bench\_deps\configure.log" }
    cmake --build --preset release *> "$Deps\build.log"
    if ($LASTEXITCODE) { Pop-Location; throw "Build failed, see bench\_deps\build.log" }
    Pop-Location

    Step "Building C#"
    dotnet build "$B\cs" -c Release -o "$Deps\build-cs" --nologo -v q *> "$Deps\cs-build.log"
    if ($LASTEXITCODE) { throw "C# build failed, see bench\_deps\cs-build.log" }
}

$venvPy = Join-Path $Deps "venv\Scripts\python.exe"
if (-not (Test-Path $venvPy)) {
    Step "Creating Python venv with msgpack"
    py -m venv (Join-Path $Deps "venv")
    & $venvPy -m pip install --quiet msgpack
    if ($LASTEXITCODE) { throw "pip install msgpack failed" }
}

$bin = Join-Path $Root "build\bin\Release"
$env:ICPSERVICE_DLL = Join-Path $bin "icpservice.dll"
$programs = [ordered]@{
    "C++"    = @{ exe = "$bin\icp_bench.exe";         pre = @() }
    "C#"     = @{ exe = "$Deps\build-cs\icp_bench_cs.exe"; pre = @() }
    "Python" = @{ exe = $venvPy;                       pre = @("$B\py\icp_bench.py") }
}

function Endpoint($transport, $n) {
    if ($transport -eq "pipe") { "pipe://IcpBench.$PID.$n" } else { "tcp://127.0.0.1:$($BasePort + $n)" }
}

function Start-Server($program, $endpoint, [string[]]$extra = @()) {
    $quoted = $program.pre | ForEach-Object { "`"$_`"" }
    Start-Process $program.exe -ArgumentList (@($quoted) + @("server", $endpoint) + $extra) -PassThru -WindowStyle Hidden
}

# --- Latency matrix ---------------------------------------------------------------------
$rows = @()
$n = 0
foreach ($transport in $Transports) {
    Step "Running 3 x 3 matrix over $transport ($Iterations calls per pair)"
    foreach ($server in $programs.Keys) {
        foreach ($client in $programs.Keys) {
            $endpoint = Endpoint $transport ($n++)
            $srv = Start-Server $programs[$server] $endpoint
            try {
                $c = $programs[$client]
                $out = & $c.exe @($c.pre + @("client", $endpoint, $Iterations)) 2>&1 | Out-String
                $m = [regex]::Match($out, "ok=(\d) p50_us=([\d.]+) p99_us=([\d.]+)")
                $rows += [pscustomobject]@{
                    Transport = $transport; Server = $server; Client = $client
                    Result = if ($m.Success -and $m.Groups[1].Value -eq "1") { "pass" } else { "FAIL" }
                    P50us  = if ($m.Success) { [double]$m.Groups[2].Value } else { $null }
                    P99us  = if ($m.Success) { [double]$m.Groups[3].Value } else { $null }
                    Detail = if ($m.Success) { "" } else { $out.Trim() }
                }
            } finally {
                Stop-Process $srv -Force -ErrorAction SilentlyContinue
                $srv.WaitForExit(5000) | Out-Null
            }
        }
    }
}
$rows | Format-Table Transport, Server, Client, Result, P50us, P99us -AutoSize
$rows | Where-Object Detail | ForEach-Object { Write-Host "$($_.Transport) $($_.Server) <- $($_.Client): $($_.Detail)" -ForegroundColor Red }

# --- Throughput: C++ server, C++ client threads sharing one connection -----------------
$tput = @()
if (-not $SkipThroughput) {
    foreach ($transport in $Transports) {
        Step "Throughput over $transport (C++ server with 4 workers, $ThroughputSeconds s per run)"
        foreach ($threads in $ThroughputThreads) {
            $endpoint = Endpoint $transport ($n++)
            $srv = Start-Server $programs["C++"] $endpoint @("4")
            try {
                $out = & $programs["C++"].exe throughput $endpoint $threads $ThroughputSeconds 2>&1 | Out-String
                $m = [regex]::Match($out, "failures=(\d+) calls_per_s=([\d.]+) p50_us=([\d.]+) p99_us=([\d.]+)")
                $tput += [pscustomobject]@{
                    Transport = $transport; Threads = $threads
                    CallsPerS = if ($m.Success) { [double]$m.Groups[2].Value } else { $null }
                    P50us     = if ($m.Success) { [double]$m.Groups[3].Value } else { $null }
                    P99us     = if ($m.Success) { [double]$m.Groups[4].Value } else { $null }
                    Failures  = if ($m.Success) { [int]$m.Groups[1].Value } else { -1 }
                }
                if (-not $m.Success) { Write-Host $out -ForegroundColor Red }
            } finally {
                Stop-Process $srv -Force -ErrorAction SilentlyContinue
                $srv.WaitForExit(5000) | Out-Null
            }
        }
    }
    $tput | Format-Table -AutoSize
}

$rows | ConvertTo-Csv -NoTypeInformation | Set-Content -Encoding utf8 (Join-Path $Deps "results.csv")
if ($tput) { $tput | ConvertTo-Csv -NoTypeInformation | Set-Content -Encoding utf8 (Join-Path $Deps "throughput.csv") }
if ($rows.Result -contains "FAIL" -or ($tput | Where-Object { $_.Failures -ne 0 })) { exit 1 }
