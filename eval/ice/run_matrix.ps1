<#
.SYNOPSIS
  M0 evaluation of ZeroC Ice 3.8: builds the C++, C# and Python programs and runs the
  3 x 3 server/client matrix for Measure(channel, gain -> newGain, unit).

.DESCRIPTION
  Everything downloaded or built goes to eval/ice/_deps (ignored by git):
    - ZeroC.Ice.Cpp NuGet package (C++ headers, libraries, slice2cpp, CMake package)
    - a Python venv with zeroc-ice, and the code slice2py generates
    - build output of the C++ and C# programs
  Run from any PowerShell; the script loads the Visual Studio 2026 developer environment.

.EXAMPLE
  ./run_matrix.ps1 -Iterations 5000
#>
param(
    [int]$Iterations = 5000,
    [string]$IceVersion = "3.8.3",
    [int]$BasePort = 10200
)
$ErrorActionPreference = "Stop"
$E    = $PSScriptRoot
$Deps = Join-Path $E "_deps"
New-Item -ItemType Directory -Force $Deps | Out-Null

function Step($text) { Write-Host "== $text" -ForegroundColor Cyan }

# --- Visual Studio developer environment (cmake, MSVC) ---------------------------------
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * `
            -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    & "$vs\Common7\Tools\Launch-VsDevShell.ps1" -Arch amd64 -SkipAutomaticLocation | Out-Null
}

# --- Ice for C++ (NuGet package) -------------------------------------------------------
$cppPkg = Join-Path $Deps "cpp"
if (-not (Test-Path "$cppPkg\cmake\IceConfig.cmake")) {
    Step "Downloading ZeroC.Ice.Cpp $IceVersion"
    $nupkg = Join-Path $Deps "ice-cpp.nupkg"
    Invoke-WebRequest "https://api.nuget.org/v3-flatcontainer/zeroc.ice.cpp/$IceVersion/zeroc.ice.cpp.$IceVersion.nupkg" -OutFile $nupkg
    Expand-Archive $nupkg -DestinationPath $cppPkg -Force
}

# --- Ice for Python (venv) -------------------------------------------------------------
$venvPy = Join-Path $Deps "venv\Scripts\python.exe"
if (-not (Test-Path $venvPy)) {
    Step "Creating Python venv with zeroc-ice $IceVersion"
    py -m venv (Join-Path $Deps "venv")
    & $venvPy -m pip install --quiet "zeroc-ice==$IceVersion"
}
$pyGen = Join-Path $Deps "py-gen"
New-Item -ItemType Directory -Force $pyGen | Out-Null
& (Join-Path $Deps "venv\Scripts\slice2py.exe") --output-dir $pyGen (Join-Path $E "Device.ice")
if ($LASTEXITCODE) { throw "slice2py failed" }

# --- Build C++ and C# ------------------------------------------------------------------
Step "Building C++"
cmake -S "$E\cpp" -B "$Deps\build-cpp" -A x64 "-DIce_DIR=$cppPkg\cmake" | Out-Null
if ($LASTEXITCODE) { throw "CMake configure failed" }
cmake --build "$Deps\build-cpp" --config Release | Out-Null
if ($LASTEXITCODE) { throw "C++ build failed" }

Step "Building C#"
dotnet build "$E\cs" -c Release -o "$Deps\build-cs" --nologo -v q | Out-Null
if ($LASTEXITCODE) { throw "C# build failed" }

# --- Run the matrix --------------------------------------------------------------------
$env:ICE_EVAL_GEN = $pyGen
$programs = [ordered]@{
    "C++"    = @{ exe = "$Deps\build-cpp\Release\ice_eval_cpp.exe"; pre = @() }
    "C#"     = @{ exe = "$Deps\build-cs\ice_eval_cs.exe";           pre = @() }
    "Python" = @{ exe = $venvPy;                                     pre = @("$E\py\ice_eval.py") }
}

function Wait-Port([int]$port, [int]$timeoutMs = 15000) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $timeoutMs) {
        $c = [Net.Sockets.TcpClient]::new()
        try { $c.Connect("127.0.0.1", $port); return $true } catch { Start-Sleep -Milliseconds 100 } finally { $c.Dispose() }
    }
    return $false
}

Step "Running 3 x 3 matrix ($Iterations calls per pair)"
$rows = @()
$port = $BasePort
foreach ($server in $programs.Keys) {
    foreach ($client in $programs.Keys) {
        $port++
        $s = $programs[$server]; $c = $programs[$client]
        $srv = Start-Process $s.exe -ArgumentList ($s.pre + @("server", $port)) -PassThru -WindowStyle Hidden
        try {
            if (-not (Wait-Port $port)) { throw "server $server did not start on port $port" }
            $out = & $c.exe @($c.pre + @("client", $port, $Iterations)) 2>&1 | Out-String
            $m = [regex]::Match($out, "ok=(\d) p50_us=([\d.]+) p99_us=([\d.]+)")
            $rows += [pscustomobject]@{
                Server = $server; Client = $client
                Result = if ($m.Success -and $m.Groups[1].Value -eq "1") { "pass" } else { "FAIL" }
                P50us  = if ($m.Success) { [double]$m.Groups[2].Value } else { $null }
                P99us  = if ($m.Success) { [double]$m.Groups[3].Value } else { $null }
                Detail = if ($m.Success) { "" } else { $out.Trim() }
            }
        } finally {
            Stop-Process $srv -Force -ErrorAction SilentlyContinue
        }
    }
}

$rows | Format-Table Server, Client, Result, P50us, P99us -AutoSize
$rows | Where-Object Detail | ForEach-Object { Write-Host "$($_.Server) <- $($_.Client): $($_.Detail)" -ForegroundColor Red }
$rows | ConvertTo-Csv -NoTypeInformation | Set-Content -Encoding utf8 (Join-Path $Deps "matrix.csv")
if ($rows.Result -contains "FAIL") { exit 1 }
