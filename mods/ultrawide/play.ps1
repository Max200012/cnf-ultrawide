param(
    [switch]$Intro,
    [switch]$Check,
    [switch]$SeriesS,
    [ValidateSet('', '21:9', '32:9')][string]$AspectRatio = ''
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$bin = Join-Path $root 'bin'
$ini = Join-Path $root 'options.ini'
. (Join-Path $bin 'options.ps1')
$options = Read-Options $ini
if (-not $options['game_dir']) { throw 'Set the game directory with configure.cmd first.' }

# mods\ultrawide\settings.ini: `key = value` lines, `;` or `#` starts a comment. The values go to the
# DLL as written; it checks them and logs a value it does not take to logs\play.log.
$settingsFile = Join-Path $PSScriptRoot 'settings.ini'
$settings = [ordered]@{ aspect_ratio = '21:9'; display = 'auto'; fov_scale = '1.0'; hud_aspect = '16:9'; hud_edge = '0.25'; hud_gap_fill = 'auto'; hud_seams = 'auto' }
if (Test-Path -LiteralPath $settingsFile) {
    foreach ($line in Get-Content -LiteralPath $settingsFile -Encoding UTF8) {
        $t = ($line -replace '[;#].*$', '').Trim()
        if (-not $t) { continue }
        $k, $v = $t -split '=', 2 | ForEach-Object { $_.Trim() }
        $k = $k.ToLowerInvariant()
        if ($null -eq $v -or -not $settings.Contains($k)) { throw "${settingsFile}: not a setting: $line" }
        if ($v) { $settings[$k] = $v }
    }
}
if ($AspectRatio) { $settings['aspect_ratio'] = $AspectRatio }
$display = $settings['display'].ToLowerInvariant()
if ($display -ne 'auto' -and $display -notmatch '^\d{4}x\d{3,4}$') {
    throw "${settingsFile}: display is auto or a size such as 3840x1600, not $($settings['display'])"
}
if ($display -eq 'auto' -and $settings['aspect_ratio'] -notin '21:9', '32:9') {
    throw ("${settingsFile}: aspect_ratio must be 21:9 or 32:9 (the display's shape), not $($settings['aspect_ratio']). " +
        "Set aspect_ratio = 21:9 in that file. For a 16:9 display use series-x.cmd or series-s.cmd; the HUD width is hud_aspect.")
}

$required = @(
    (Join-Path $bin 'larp.exe')
    (Join-Path $bin 'dxgi.dll')
    (Join-Path $options['game_dir'] 'game_scarlett_master.exe')
)
foreach ($file in $required) {
    if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { throw "Required file is missing: $file" }
}

$profileName = if ($SeriesS) { 'Series S' } else { 'Series X' }
if ($display -eq 'auto') {
    Write-Host "CNF ultrawide ($profileName, $($settings['aspect_ratio'])), base resolution: $($options['resolution'])."
} else {
    Write-Host "CNF ultrawide ($profileName), output size from settings.ini: $display."
}
Write-Host "Settings: fov_scale = $($settings['fov_scale']), hud_aspect = $($settings['hud_aspect']), hud_edge = $($settings['hud_edge']), hud_gap_fill = $($settings['hud_gap_fill']), hud_seams = $($settings['hud_seams'])."
if ($Check) {
    Write-Host 'Required files found. Code signatures and settings values are checked when the game image loads.'
    return
}

$env:CNF_ULTRAWIDE = '1'
$env:CNF_ULTRAWIDE_BASE_RESOLUTION = $options['resolution']
$env:CNF_ULTRAWIDE_ASPECT_RATIO = $settings['aspect_ratio']
$env:CNF_ULTRAWIDE_DISPLAY = $display
$env:CNF_ULTRAWIDE_FOV_SCALE = $settings['fov_scale']
$env:CNF_ULTRAWIDE_HUD_ASPECT = $settings['hud_aspect']
$env:CNF_ULTRAWIDE_HUD_EDGE = $settings['hud_edge']
$env:CNF_ULTRAWIDE_HUD_GAP_FILL = $settings['hud_gap_fill'].ToLowerInvariant()
$env:CNF_ULTRAWIDE_HUD_SEAMS = $settings['hud_seams'].ToLowerInvariant()
& (Join-Path $bin 'launch.ps1') -Intro:$Intro -SeriesS:$SeriesS
exit $LASTEXITCODE
