<#
Builds dist\Vapor.exe and gives it Vapor's icon.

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

# Blood builds console programs. Mark this one as a windowed program, as editbin /SUBSYSTEM:WINDOWS
# does, so that no console opens beside it.
$pe = [IO.File]::ReadAllBytes($exe)
$subsystem = [BitConverter]::ToInt32($pe, 0x3C) + 24 + 68
if ([BitConverter]::ToUInt16($pe, $subsystem) -ne 3) { throw 'Vapor.exe is not laid out as expected.' }
$pe[$subsystem] = 2
[IO.File]::WriteAllBytes($exe, $pe)

# Blood can't embed an icon either, so add it to the finished program as icon 1.
Add-Type -Namespace Vapor -Name Res -MemberDefinition @'
[DllImport("kernel32", SetLastError = true, CharSet = CharSet.Unicode)]
public static extern IntPtr BeginUpdateResource(string file, bool deleteExisting);
[DllImport("kernel32", SetLastError = true)]
public static extern bool UpdateResource(IntPtr h, IntPtr type, IntPtr name, ushort lang, byte[] data, uint size);
[DllImport("kernel32", SetLastError = true)]
public static extern bool EndUpdateResource(IntPtr h, bool discard);
'@
$ico = [IO.File]::ReadAllBytes("$PSScriptRoot\assets\vapor.ico")
$count = [BitConverter]::ToUInt16($ico, 4)
$group = New-Object IO.MemoryStream
$group.Write($ico, 0, 6)
$h = [Vapor.Res]::BeginUpdateResource($exe, $false)
if ($h -eq [IntPtr]::Zero) { throw 'Could not open Vapor.exe to add its icon. Is it running?' }
$ok = $true
for ($i = 0; $i -lt $count; $i++) {
    $entry = 6 + 16 * $i
    $size = [BitConverter]::ToUInt32($ico, $entry + 8)
    $image = New-Object byte[] $size
    [Array]::Copy($ico, [BitConverter]::ToUInt32($ico, $entry + 12), $image, 0, $size)
    $ok = [Vapor.Res]::UpdateResource($h, [IntPtr]3, [IntPtr]($i + 1), 1033, $image, $size) -and $ok
    $group.Write($ico, $entry, 12)
    $group.Write([BitConverter]::GetBytes([uint16]($i + 1)), 0, 2)
}
$bytes = $group.ToArray()
$ok = [Vapor.Res]::UpdateResource($h, [IntPtr]14, [IntPtr]1, 1033, $bytes, $bytes.Length) -and $ok
$ok = [Vapor.Res]::EndUpdateResource($h, -not $ok) -and $ok
if (-not $ok) { throw 'Could not add the icon to Vapor.exe.' }
"Built $exe"
