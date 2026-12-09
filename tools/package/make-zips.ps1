# Builds the release ZIPs into dist/ from the current HEAD and the built DLLs:
#   obs-proxy-generator-<ver>-source.zip                         (one for all targets)
#   obs-proxy-generator-<ver>-<target>-windows-x64.zip           (C:\ProgramData\obs-studio\plugins layout)
#   obs-proxy-generator-<ver>-<target>-windows-x64-portable.zip  (portable OBS folder layout)
# Build first: cmake --build --preset windows-x64 / windows-x64-obs30
# Usage: pwsh -NoProfile -File tools/package/make-zips.ps1

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$version = (Get-Content -Raw (Join-Path $repo 'buildspec.json') | ConvertFrom-Json).version

# target tag, title, supported versions, build folder of its DLL, plugin folder layout:
#   legacy: bin\64bit\<name>.dll (installer) / obs-plugins\64bit (portable): all OBS versions
#   new:    <name>\<name>.dll + <name>\data (installer) / plugins\<name>\ (portable): OBS 33+ plugin manager
$targets = @(
    @{ tag = 'obs33'; title = 'OBS 33 版'; req = 'OBS Studio 33.0 以降 (33.0.3 で動作確認)'; build = 'build_x64'; layout = 'new' },
    @{ tag = 'obs32'; title = 'OBS 32 版'; req = 'OBS Studio 32.1.2 / 32.2.2 (両版で動作確認)'; build = 'build_x64' },
    # OBS 31.0.x ships older Qt/deps than the 31.1.1 SDK build needs, so 31.x also uses the 30.2.3 SDK build
    # (one package for 30 and 31: same DLL and layout)
    @{ tag = 'obs30'; title = 'OBS 30 / 31 版'; req = 'OBS Studio 30.2.3 以降の 30.x、31.0 / 31.1 (30.2.3 / 31.0.4 / 31.1.2 で動作確認)'; build = 'build_x64_obs30' }
)

$templates = @{
    normal       = Get-Content -Raw -Encoding utf8 (Join-Path $PSScriptRoot 'readme-normal.txt')
    portable     = Get-Content -Raw -Encoding utf8 (Join-Path $PSScriptRoot 'readme-portable.txt')
    normal_new   = Get-Content -Raw -Encoding utf8 (Join-Path $PSScriptRoot 'readme-normal-new.txt')
    portable_new = Get-Content -Raw -Encoding utf8 (Join-Path $PSScriptRoot 'readme-portable-new.txt')
}
$utf8bom = New-Object Text.UTF8Encoding $true
$dist = Join-Path $repo 'dist'
New-Item -ItemType Directory -Force $dist | Out-Null
$stageRoot = Join-Path ([IO.Path]::GetTempPath()) ("obs-proxy-generator-package-" + [guid]::NewGuid())

Push-Location $repo
try {
    # the source is the same for every target
    $srcName = "obs-proxy-generator-$version-source"
    $src = Join-Path $dist "$srcName.zip"
    if (Test-Path $src) { Remove-Item $src -Force }
    git archive --format=zip --prefix="$srcName/" -o $src HEAD
    if ($LASTEXITCODE) { throw 'git archive failed' }
    Write-Output "$srcName.zip"

    foreach ($t in $targets) {
        $dll = Join-Path $repo "$($t.build)\RelWithDebInfo\obs-proxy-generator.dll"
        if (-not (Test-Path $dll)) { throw "missing $dll (build $($t.build) first)" }
        $name = "obs-proxy-generator-$version-$($t.tag)"

        foreach ($kind in 'normal', 'portable') {
            $zipName = if ($kind -eq 'normal') { "$name-windows-x64" } else { "$name-windows-x64-portable" }
            $stage = Join-Path $stageRoot $zipName
            $newLayout = $t.layout -eq 'new'
            if ($kind -eq 'normal' -and $newLayout) {
                $bin = Join-Path $stage 'obs-proxy-generator'
                $loc = Join-Path $stage 'obs-proxy-generator\data\locale'
            } elseif ($kind -eq 'normal') {
                $bin = Join-Path $stage 'obs-proxy-generator\bin\64bit'
                $loc = Join-Path $stage 'obs-proxy-generator\data\locale'
            } elseif ($newLayout) {
                $bin = Join-Path $stage 'plugins\obs-proxy-generator'
                $loc = Join-Path $stage 'plugins\obs-proxy-generator\data\locale'
            } else {
                $bin = Join-Path $stage 'obs-plugins\64bit'
                $loc = Join-Path $stage 'data\obs-plugins\obs-proxy-generator\locale'
            }
            New-Item -ItemType Directory -Force $bin, $loc | Out-Null
            Copy-Item $dll $bin
            Copy-Item (Join-Path $repo 'data\locale\*.ini') $loc
            Copy-Item (Join-Path $repo 'LICENSE') $stage
            $tmpl = if ($newLayout) { $templates["${kind}_new"] } else { $templates[$kind] }
            $txt = $tmpl.Replace('@TITLE@', $t.title).Replace('@REQ@', $t.req).Replace('@VERSION@', $version) -replace "`r?`n", "`r`n"
            [IO.File]::WriteAllText((Join-Path $stage 'はじめにお読みください.txt'), $txt, $utf8bom)

            $zip = Join-Path $dist "$zipName.zip"
            if (Test-Path $zip) { Remove-Item $zip -Force }
            Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zip
            Write-Output ("{0}  ({1})" -f "$zipName.zip", $t.build)
        }
    }
} finally {
    Pop-Location
    if (Test-Path $stageRoot) { Remove-Item -Recurse -Force $stageRoot }
}
