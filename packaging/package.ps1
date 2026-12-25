# Builds btop4win and creates the release zip and winget manifests in the release folder.
# Usage: .\packaging\package.ps1 [-Version 1.0.5.1] [-SkipBuild]
param([string]$Version = '1.0.5.1', [switch]$SkipBuild)
$ErrorActionPreference = 'Stop'

$id = 'vishalpj14.btop4win-spotify'
$repo = 'https://github.com/vishalpj14/btop4win'
$root = Split-Path $PSScriptRoot
$out = Join-Path $root 'release'
$zip = Join-Path $out 'btop4win-spotify-x64.zip'
$stage = Join-Path $out 'btop4win'
$manifests = Join-Path $out "winget\$Version"

if (-not $SkipBuild) {
	$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
	$msbuild = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find 'MSBuild\**\Bin\MSBuild.exe' | Select-Object -First 1
	if (-not $msbuild) { throw 'Visual Studio with C++ was not found' }
	& $msbuild (Join-Path $root 'btop4win.sln') /m /nologo /v:m /p:Configuration=Release /p:Platform=x64
	if ($LASTEXITCODE -ne 0) { throw 'Build failed' }
}

foreach ($old in $stage, $manifests) { if (Test-Path $old) { Remove-Item $old -Recurse -Force } }
New-Item -ItemType Directory -Force $stage, $manifests | Out-Null
# Without admin rights winget adds the folder to PATH instead of making a link, so the file name must match the command
Copy-Item (Join-Path $root 'x64\Release\btop4win.exe') (Join-Path $stage 'btop-spotify.exe')
Copy-Item (Join-Path $root 'LICENSE'), (Join-Path $root 'README.md') $stage
Copy-Item (Join-Path $root 'themes') $stage -Recurse
# Compress-Archive in Windows PowerShell writes "\" in file names, which winget rejects as malware
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
if (Test-Path $zip) { Remove-Item $zip }
$archive = [IO.Compression.ZipFile]::Open($zip, 'Create')
try {
	foreach ($file in Get-ChildItem $stage -Recurse -File) {
		$name = $file.FullName.Substring($out.Length + 1).Replace('\', '/')
		[void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $file.FullName, $name, 'Optimal')
	}
}
finally { $archive.Dispose() }
$hash = (Get-FileHash $zip -Algorithm SHA256).Hash

$head = "PackageIdentifier: $id`nPackageVersion: $Version`n"
$files = @{
	'' = "# yaml-language-server: `$schema=https://aka.ms/winget-manifest.version.1.28.0.schema.json`n`n" + $head + @"
DefaultLocale: en-US
ManifestType: version
ManifestVersion: 1.28.0
"@
	'.installer' = "# yaml-language-server: `$schema=https://aka.ms/winget-manifest.installer.1.28.0.schema.json`n`n" + $head + @"
InstallerType: zip
NestedInstallerType: portable
NestedInstallerFiles:
- RelativeFilePath: btop4win/btop-spotify.exe
  PortableCommandAlias: btop-spotify
MinimumOSVersion: 10.0.17763.0
Installers:
- Architecture: x64
  InstallerUrl: $repo/releases/download/v$Version/btop4win-spotify-x64.zip
  InstallerSha256: $hash
ManifestType: installer
ManifestVersion: 1.28.0
"@
	'.locale.en-US' = "# yaml-language-server: `$schema=https://aka.ms/winget-manifest.defaultLocale.1.28.0.schema.json`n`n" + $head + @"
PackageLocale: en-US
Publisher: vishalpj14
PublisherUrl: https://github.com/vishalpj14
PublisherSupportUrl: $repo/issues
PackageName: btop4win with Spotify
PackageUrl: $repo
License: Apache-2.0
LicenseUrl: $repo/blob/spotify-box/LICENSE
ShortDescription: Unofficial fork of the btop4win resource monitor that also shows the song playing in Spotify, with live lyrics.
Tags:
- btop
- lyrics
- monitor
- spotify
- terminal
ManifestType: defaultLocale
ManifestVersion: 1.28.0
"@
}
foreach ($file in $files.GetEnumerator()) {
	[IO.File]::WriteAllText((Join-Path $manifests "$id$($file.Key).yaml"), $file.Value.Replace("`r`n", "`n") + "`n")
}
winget validate --manifest $manifests
Write-Host "Zip:      $zip`nWinget:   $manifests`nSHA256:   $hash"
