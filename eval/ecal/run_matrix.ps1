<#
.SYNOPSIS
  M0 evaluation of Eclipse eCAL 6.1: builds the C++, C# and Python programs and runs the
  3 x 3 server/client matrix for Measure(channel, gain -> code, newGain, unit) over eCAL services.

.DESCRIPTION
  Everything downloaded or built goes to eval/ecal/_deps (ignored by git):
    - eCAL and msgpack built by vcpkg (static; the first build takes about 75 minutes,
      later runs reuse the vcpkg binary cache)
    - ecal_core_c.dll: eCAL linked statically with the C API re-exported, for the C# program
    - a Python venv with eclipse-ecal and msgpack
  Run from any PowerShell; the script loads the Visual Studio 2026 developer environment.

.EXAMPLE
  ./run_matrix.ps1 -Iterations 5000
#>
param(
    [int]$Iterations = 5000,
    [string]$EcalVersion = "6.1.1"
)
# Native tools write warnings to stderr; Windows PowerShell 5.1 would turn those into
# terminating errors under "Stop", so exit codes are checked explicitly instead.
$ErrorActionPreference = "Continue"
$E    = $PSScriptRoot
$Deps = Join-Path $E "_deps"
New-Item -ItemType Directory -Force $Deps | Out-Null

function Step($text) { Write-Host "== $text" -ForegroundColor Cyan }

# --- Visual Studio developer environment (cmake, MSVC, vcpkg) --------------------------
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * `
            -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    & "$vs\Common7\Tools\Launch-VsDevShell.ps1" -Arch amd64 -SkipAutomaticLocation | Out-Null
}

# --- Python venv -----------------------------------------------------------------------
$venvPy = Join-Path $Deps "venv\Scripts\python.exe"
if (-not (Test-Path $venvPy)) {
    Step "Creating Python venv with eclipse-ecal $EcalVersion"
    py -m venv (Join-Path $Deps "venv")
    & $venvPy -m pip install --quiet "eclipse-ecal==$EcalVersion" msgpack
}

# --- Build C++ (vcpkg installs eCAL on first configure) --------------------------------
Step "Building C++ and ecal_core_c.dll (first run builds eCAL through vcpkg)"
cmake -S "$E\cpp" -B "$Deps\build-cpp" -A x64 `
      "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
      "-DVCPKG_INSTALLED_DIR=$Deps\vcpkg_installed" *> "$Deps\cpp-configure.log"
if ($LASTEXITCODE) { throw "CMake configure failed, see _deps\cpp-configure.log" }
cmake --build "$Deps\build-cpp" --config Release *> "$Deps\cpp-build.log"
if ($LASTEXITCODE) { throw "C++ build failed, see _deps\cpp-build.log" }

# --- Build C# and give it ecal_core_c.dll ----------------------------------------------
Step "Building C#"
dotnet build "$E\cs" -c Release -o "$Deps\build-cs" --nologo -v q *> "$Deps\cs-build.log"
if ($LASTEXITCODE) { throw "C# build failed, see _deps\cs-build.log" }
Copy-Item "$Deps\build-cpp\Release\*.dll" "$Deps\build-cs\" -Force

# --- Struct layout check: C# P/Invoke structs must match the C headers -----------------
$cppLayout = & "$Deps\build-cpp\Release\ecal_eval_cpp.exe" layout
$csLayout  = & "$Deps\build-cs\ecal_eval_cs.exe" layout
if ($cppLayout -ne $csLayout) { throw "struct layout mismatch: C '$cppLayout' vs C# '$csLayout'" }
Step "Struct layouts match: $cppLayout"

# --- Run the matrix --------------------------------------------------------------------
$programs = [ordered]@{
    "C++"    = @{ exe = "$Deps\build-cpp\Release\ecal_eval_cpp.exe"; pre = @() }
    "C#"     = @{ exe = "$Deps\build-cs\ecal_eval_cs.exe";           pre = @() }
    "Python" = @{ exe = $venvPy;                                      pre = @("$E\py\ecal_eval.py") }
}

Step "Running 3 x 3 matrix ($Iterations calls per pair)"
$rows = @()
$n = 0
foreach ($server in $programs.Keys) {
    foreach ($client in $programs.Keys) {
        $n++
        $service = "EvalDevice$n-$PID"          # unique per pair: eCAL calls every server with that name
        $s = $programs[$server]; $c = $programs[$client]
        $quoted = $s.pre | ForEach-Object { "`"$_`"" }
        $srv = Start-Process $s.exe -ArgumentList (@($quoted) + @("server", $service)) -PassThru -WindowStyle Hidden
        try {
            # The client waits (up to 15 s) until eCAL discovery connects it to the server.
            $out = & $c.exe @($c.pre + @("client", $service, $Iterations)) 2>&1 | Out-String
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
