<#
.SYNOPSIS
  M0 evaluation of gRPC: builds the C++, C# and Python programs and runs the 3 x 3
  server/client matrix for Measure(channel, ref gain, out unit) over loopback TCP.

.DESCRIPTION
  Everything downloaded or built goes to eval/grpc/_deps (ignored by git):
    - gRPC and protobuf built by vcpkg (first build is long; later runs use the vcpkg binary cache)
    - a Python venv with grpcio and grpcio-tools, and the generated Python code
  C# gets Grpc.AspNetCore and Grpc.Net.Client from NuGet; Grpc.Tools generates the code.
  Run from any PowerShell; the script loads the Visual Studio 2026 developer environment.

.EXAMPLE
  ./run_matrix.ps1 -Iterations 5000
#>
param(
    [int]$Iterations = 5000,
    [int]$BasePort = 50200,
    [string]$GrpcioVersion = "1.86.0"
)
# Native tools write warnings to stderr; Windows PowerShell 5.1 would turn those into
# terminating errors under "Stop", so exit codes are checked explicitly instead.
$ErrorActionPreference = "Continue"
$G    = $PSScriptRoot
$Deps = Join-Path $G "_deps"
New-Item -ItemType Directory -Force $Deps | Out-Null

function Step($text) { Write-Host "== $text" -ForegroundColor Cyan }

# --- Visual Studio developer environment (cmake, MSVC, vcpkg) --------------------------
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * `
            -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    & "$vs\Common7\Tools\Launch-VsDevShell.ps1" -Arch amd64 -SkipAutomaticLocation | Out-Null
}

# --- Python venv and generated code ----------------------------------------------------
$venvPy = Join-Path $Deps "venv\Scripts\python.exe"
if (-not (Test-Path $venvPy)) {
    Step "Creating Python venv with grpcio $GrpcioVersion"
    py -m venv (Join-Path $Deps "venv")
    & $venvPy -m pip install --quiet "grpcio==$GrpcioVersion" "grpcio-tools==$GrpcioVersion"
}
$pyGen = Join-Path $Deps "py-gen"
New-Item -ItemType Directory -Force $pyGen | Out-Null
& $venvPy -m grpc_tools.protoc "-I$G" "--python_out=$pyGen" "--grpc_python_out=$pyGen" "$G\device.proto"
if ($LASTEXITCODE) { throw "Python code generation failed" }
$env:GRPC_EVAL_GEN = $pyGen

# --- Build C++ (vcpkg installs gRPC on first configure) --------------------------------
Step "Building C++ (first run builds gRPC through vcpkg)"
cmake -S "$G\cpp" -B "$Deps\build-cpp" -A x64 `
      "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
      "-DVCPKG_INSTALLED_DIR=$Deps\vcpkg_installed" *> "$Deps\cpp-configure.log"
if ($LASTEXITCODE) { throw "CMake configure failed, see _deps\cpp-configure.log" }
cmake --build "$Deps\build-cpp" --config Release *> "$Deps\cpp-build.log"
if ($LASTEXITCODE) { throw "C++ build failed, see _deps\cpp-build.log" }

# --- Build C# --------------------------------------------------------------------------
Step "Building C#"
dotnet build "$G\cs" -c Release -o "$Deps\build-cs" --nologo -v q *> "$Deps\cs-build.log"
if ($LASTEXITCODE) { throw "C# build failed, see _deps\cs-build.log" }

# --- Run the matrix --------------------------------------------------------------------
$programs = [ordered]@{
    "C++"    = @{ exe = "$Deps\build-cpp\Release\grpc_eval_cpp.exe"; pre = @() }
    "C#"     = @{ exe = "$Deps\build-cs\grpc_eval_cs.exe";           pre = @() }
    "Python" = @{ exe = $venvPy;                                      pre = @("$G\py\grpc_eval.py") }
}

Step "Running 3 x 3 matrix ($Iterations calls per pair)"
$rows = @()
$n = 0
foreach ($server in $programs.Keys) {
    foreach ($client in $programs.Keys) {
        $port = $BasePort + $n++
        $s = $programs[$server]; $c = $programs[$client]
        $quoted = $s.pre | ForEach-Object { "`"$_`"" }
        $srv = Start-Process $s.exe -ArgumentList (@($quoted) + @("server", $port)) -PassThru -WindowStyle Hidden
        try {
            # Every client waits (up to 15 s) until the server accepts calls.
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
