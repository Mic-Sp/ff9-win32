param([int[]]$Battles = @(67, 21, 12, 101))
$ErrorActionPreference = 'Stop'
$repo = (Get-Item (Join-Path $PSScriptRoot '../..')).FullName
$base = 'C:\Program Files (x86)\Steam\steamapps\common\FINAL FANTASY IX'
$exe = Join-Path $repo 'build/importer-mingw/ff9_asset_importer.exe'
$run = Join-Path $PSScriptRoot 'live'
$mod = Join-Path $run 'mods/steam_imported'
$null = New-Item -Force -ItemType Directory $mod
Copy-Item (Join-Path $repo 'build/win32/ff9.exe'), (Join-Path $repo 'build/win32/SDL2.dll'), (Join-Path $repo 'build/win32/psxrel.bin') $run -Force

function Export-Texture($inputFile, $filter) {
    & $exe (Join-Path $base $inputFile) --filter $filter --out $mod
    if ($LASTEXITCODE) { throw "Export failed for $filter" }
}
foreach ($filter in @('bbg_b013/', 'bbg_b019/', 'bbg_b023/', 'bbg_b029/', 'battlemodel/6/476/', 'battlemodel/6/478/')) {
    Export-Texture 'StreamingAssets/p0data2.bin' $filter
}
foreach ($filter in @('models/2/5415/', 'models/2/668/', 'models/2/185/', 'models/2/658/', 'models/3/151/', 'models/3/152/', 'models/3/346/', 'models/3/450/', 'models/3/158/')) {
    Export-Texture 'StreamingAssets/p0data4.bin' $filter
}
Export-Texture 'x64/FF9_Data/resources.assets' 'dbfile'

$env:SDL_AUDIODRIVER = 'dummy'
$cfg = @"
[launcher]
opengl=1
interpolation=1
lights=1
hot_reload=1
[hotkeys]
backend=F3
authentic=F4
overrides=F11
aspect=None
fullscreen=None
"@
[IO.File]::WriteAllText((Join-Path $run 'ff9_config.ini'), $cfg)
$symbols = Get-Content (Join-Path $PSScriptRoot 'addresses.json') | ConvertFrom-Json

# Reuse Stage E1's process-memory and keyboard capture support.
$stageE1 = Get-Content (Join-Path $PSScriptRoot '../stage-e1/live.ps1') -Raw
$support = [regex]::Match($stageE1, "(?s)Add-Type @'.*?\r?\n'@").Value
if (!$support) { throw "Stage E1 capture support was not found" }
Invoke-Expression $support
Add-Type -AssemblyName System.Drawing

function Wait-Log($game, $log, $pattern, $count = 1) {
    $clock = [Diagnostics.Stopwatch]::StartNew()
    do {
        $game.Refresh()
        if ($game.HasExited) { throw "Game exited while waiting for $pattern" }
        $lines = @(Select-String -Path $log -Pattern $pattern)
        if ($game.MainWindowHandle -and $lines.Count -ge $count) { return }
        Start-Sleep -Milliseconds 150
    } while ($clock.Elapsed.TotalSeconds -lt 25)
    throw "No '$pattern' in $log"
}

function Save-Frame($game, $log, $label) {
    $count = @(Select-String -Path $log -Pattern 'screenshot: saved').Count
    [Smoke]::Byte($game.Handle, $symbols.screenshot_pending, 1)
    Wait-Log $game $log 'screenshot: saved' ($count + 1)
    $shot = Get-ChildItem (Join-Path $run 'screenshots') -Filter 'ff9_*.png' |
        Sort-Object LastWriteTime | Select-Object -Last 1
    Copy-Item $shot.FullName (Join-Path $run "$label.png") -Force
}

function Key($game, [int]$key, [int]$scan) {
    $w = $game.MainWindowHandle
    [void][Smoke]::PostMessage($w, 7, [IntPtr]::Zero, [IntPtr]::Zero)
    [Smoke]::Byte($game.Handle, $symbols.focused, 1)
    $press = 1 -bor ($scan -shl 16)
    [void][Smoke]::PostMessage($w, 0x100, [IntPtr]$key, [IntPtr]$press)
    Start-Sleep -Milliseconds 100
    [void][Smoke]::PostMessage($w, 0x101, [IntPtr]$key, [IntPtr]($press -bor 0xc0000000))
    Start-Sleep -Milliseconds 500
}

foreach ($test in @(@(67,13,2), @(67,13,4), @(21,19,2), @(21,19,4), @(12,23,2), @(101,29,2))) {
    $battle, $arena, $scale = $test
    if ($battle -notin $Battles) { continue }
    $label = "battle-$battle-${scale}x"
    $log = Join-Path $run "$label.log"
    $args = '--data "' + (Join-Path $repo 'build/win32/data') + '" --battle ' + $battle +
        ' --gl-backend --scale ' + $scale + ' --aspect 16:9 --no-movie'
    $game = Start-Process (Join-Path $run 'ff9.exe') -WorkingDirectory $run -ArgumentList $args -RedirectStandardError $log -PassThru
    try {
        Wait-Log $game $log "gl_battle_bg_texture: loaded .*battlebg/$arena/"
        Wait-Log $game $log "gl_scene: battle=$battle party"
        Key $game 116 0x3f
        if (!(Select-String -Path $log -Pattern 'interp: 60fps ON' -Quiet)) { Key $game 116 0x3f }
        Wait-Log $game $log 'interp: 60fps ON'
        Wait-Log $game $log 'gl_model_texture: loaded .*models/2/668/668_1.png'
        if ($battle -eq 21) {
            Wait-Log $game $log 'gl_model_texture: loaded .*models/3/450/'
            Start-Sleep -Milliseconds 1800
        }
        Start-Sleep -Milliseconds 1200
        Save-Frame $game $log "$label-hd"
        if ($battle -eq 21) {
            Wait-Log $game $log 'gl_model_texture: loaded .*models/3/346/' 4
            Start-Sleep -Milliseconds 3200
            Save-Frame $game $log "$label-arena"
            if ($scale -eq 4) {
                Key $game 122 0x57
                Wait-Log $game $log 'Texture overrides: OFF'
                Save-Frame $game $log "$label-f11-native"
                Key $game 122 0x57
            }
        }
        if ($battle -eq 67 -and $scale -eq 4) {
            Key $game 122 0x57
            Wait-Log $game $log 'Texture overrides: OFF'
            Save-Frame $game $log "$label-f11-native"
            Key $game 122 0x57
            Wait-Log $game $log 'Texture overrides: ON'
            Key $game 114 0x3d
            Wait-Log $game $log 'SoftGPU'
            Save-Frame $game $log "$label-f3-softgpu"
            Key $game 114 0x3d
            Save-Frame $game $log "$label-f3-restored"
            Key $game 115 0x3e
            Wait-Log $game $log 'preset: PS1 Authentic ON'
            Save-Frame $game $log "$label-authentic"
            Key $game 115 0x3e

            [Smoke]::Word($game.Handle, $symbols.hot_reload, 1)
            Start-Sleep -Milliseconds 2200
            $path = (Get-Item (Join-Path $mod 'battlebg/13/6.png')).FullName
            $loads = @(Select-String -Path $log -Pattern 'gl_battle_bg_texture: loaded .*battlebg/13/6.png').Count
            $original = [IO.File]::ReadAllBytes($path)
            $bitmap = [Drawing.Bitmap]::new(512, 512)
            $graphics = [Drawing.Graphics]::FromImage($bitmap)
            try {
                $graphics.Clear([Drawing.Color]::Magenta)
                $bitmap.Save($path, [Drawing.Imaging.ImageFormat]::Png)
                Wait-Log $game $log 'gl_battle_bg_texture: loaded .*battlebg/13/6.png' ($loads + 1)
                Save-Frame $game $log "$label-reloaded"
            } finally {
                $graphics.Dispose()
                $bitmap.Dispose()
                [IO.File]::WriteAllBytes($path, $original)
            }
            Wait-Log $game $log 'gl_battle_bg_texture: loaded .*battlebg/13/6.png' ($loads + 2)
            Save-Frame $game $log "$label-reload-restored"
        }
    } finally {
        if (!$game.HasExited) {
            [void]$game.CloseMainWindow()
            if (!$game.WaitForExit(3000)) { $game.Kill() }
        }
        Get-Content $log -Tail 12
    }
}
