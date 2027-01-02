<#
Builds dist\Vapor.exe.

  .\build.ps1          build
  .\build.ps1 -Test    check, lint and test first
  .\build.ps1 -Out x   build to another file, such as while dist\Vapor.exe is open
#>
param([switch]$Test, [string]$Out = 'dist\Vapor.exe')
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

# Use tools already on PATH, or else the per-user installs.
foreach ($tool in @(@('blood', 'Blood\bin'), @('lld-link', 'LLVM-21.1.8\bin'), @('clang', 'LLVM-21.1.8\bin'))) {
    $dir = Join-Path $env:LOCALAPPDATA "Programs\$($tool[1])"
    if (-not (Get-Command $tool[0] -ErrorAction SilentlyContinue) -and (Test-Path $dir)) { $env:PATH = "$dir;$env:PATH" }
    if (-not (Get-Command $tool[0] -ErrorAction SilentlyContinue)) { throw "$($tool[0]) was not found. See README.md for what to install." }
}

function Invoke-Blood { & blood @args; if ($LASTEXITCODE) { throw "blood $($args[0]) failed" } }

if ($Test) {
    Invoke-Blood check --all-errors
    Invoke-Blood lint
    Invoke-Blood test
    # The C code has tests of its own.
    New-Item -ItemType Directory -Force dist\test | Out-Null
    $libs = 'winhttp', 'bcrypt', 'ws2_32', 'crypt32', 'shell32', 'advapi32', 'user32', 'gdi32', 'dwmapi', 'uxtheme', 'ole32', 'version', 'comdlg32' | ForEach-Object { "-l$_" }
    & clang -std=c23 -DWIN32_LEAN_AND_MEAN -DNOMINMAX -DUNICODE -D_UNICODE -Wall -Wextra host\host_test.c host\vapor_host.c -o dist\test\host_test.exe @libs
    if ($LASTEXITCODE) { throw 'The C tests could not be built' }
    & .\dist\test\host_test.exe
    if ($LASTEXITCODE) { throw 'The C tests failed' }
}

$exe = if ([IO.Path]::IsPathRooted($Out)) { $Out } else { Join-Path $PSScriptRoot $Out }
New-Item -ItemType Directory -Force (Split-Path $exe) | Out-Null
if (Test-Path $exe) {
    try { [IO.File]::Open($exe, 'Open', 'ReadWrite', 'None').Close() } catch { throw "$exe is in use. Close Vapor first, and check the tray if it isn't on screen." }
}
Invoke-Blood build --release -o $exe.Replace('\', '/')
"Built $exe"
