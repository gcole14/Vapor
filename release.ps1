<#
Makes a release of Vapor.

  .\release.ps1            test, build, and make the installer and latest.json in dist
  .\release.ps1 -Publish   the same, and then publish them on GitHub as the newest release

Before you publish, set the new version in package.blood and app\ui_settings.blood, describe it in
CHANGELOG.md, and commit and push. Copies of Vapor that are open offer the update within minutes.
#>
param([switch]$Publish)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
$repo = 'gcole14/Vapor'

if ((Get-Content package.blood -Raw) -notmatch '(?m)^\s*version: "(\d+\.\d+\.\d+)"') { throw 'package.blood has no version.' }
$version = $Matches[1]
if ((Get-Content app\ui_settings.blood -Raw) -notmatch "VERSION: str = `"$([regex]::Escape($version))`"") { throw "app\ui_settings.blood doesn't say $version." }

# The part of the changelog under this version's heading.
$log = (Get-Content CHANGELOG.md -Raw -Encoding UTF8) -replace "`r"
if ($log -notmatch "(?ms)^## $([regex]::Escape($version))\n(.+?)(?=^## |\z)") { throw "CHANGELOG.md doesn't describe $version." }
$notes = $Matches[1].Trim()

if ($Publish) {
    if (git status --porcelain) { throw 'Commit your changes first.' }
    git fetch --quiet origin
    if ((git rev-parse HEAD) -ne (git rev-parse '@{upstream}')) { throw 'Push your commits first.' }
    if (git ls-remote --tags origin "v$version") { throw "Version $version is already published." }
}

$iscc = @("$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe") | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $iscc) { throw 'Inno Setup 6 was not found. Get it from jrsoftware.org.' }
$runtime = Get-ChildItem "${env:ProgramFiles(x86)}\Microsoft Visual Studio\*\*\VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT", "$env:ProgramFiles\Microsoft Visual Studio\*\*\VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT" -ErrorAction SilentlyContinue |
    Sort-Object FullName | Select-Object -Last 1
if (-not $runtime) { throw "Microsoft's C++ runtime files were not found. They come with Visual Studio Build Tools." }

# Built apart from dist\Vapor.exe, which may be open.
& .\build.ps1 -Test -Out 'dist\release\Vapor.exe'
# Antivirus sometimes holds on to the half-made installer for a moment, which stops Inno Setup.
foreach ($try in 1..4) {
    & $iscc /Q "/DAppVersion=$version" "/DExe=$PSScriptRoot\dist\release\Vapor.exe" "/DRuntime=$($runtime.FullName)" installer\vapor.iss
    if (-not $LASTEXITCODE) { break }
    Start-Sleep -Seconds 2
}
if ($LASTEXITCODE) { throw 'The installer could not be built.' }

$setup = Get-Item dist\Vapor-Setup.exe
$about = [ordered]@{ version = $version; size = $setup.Length; sha256 = (Get-FileHash $setup -Algorithm SHA256).Hash.ToLower() } | ConvertTo-Json
# Without a byte-order mark, which a JSON reader may refuse.
[IO.File]::WriteAllText("$PSScriptRoot\dist\latest.json", $about)
[IO.File]::WriteAllText("$PSScriptRoot\dist\notes.md", $notes)
"Made dist\Vapor-Setup.exe and dist\latest.json for $version"

if ($Publish) {
    # Nobody sees a draft, so no one can be offered a release that is still missing a file.
    gh release create "v$version" dist\Vapor-Setup.exe dist\latest.json --repo $repo --target (git rev-parse HEAD) --title "Vapor $version" --notes-file dist\notes.md --draft
    if ($LASTEXITCODE) { throw 'GitHub did not take the release.' }
    gh release edit "v$version" --repo $repo --draft=false --latest
    if ($LASTEXITCODE) { throw "The release is still a draft. Publish it at https://github.com/$repo/releases." }
}
