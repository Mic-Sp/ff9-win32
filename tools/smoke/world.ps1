param(
    [int[]]$Scales = @(2, 4),
    [string[]]$Passes = @('terrain', 'water', 'transition', 'dataset4')
)
$ErrorActionPreference = 'Stop'
$repo = (Get-Item (Join-Path $PSScriptRoot '../..')).FullName
$symbols = Get-Content (Join-Path $PSScriptRoot 'addresses.json') -Raw | ConvertFrom-Json
$run = Join-Path $PSScriptRoot ('live-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
$mod = Join-Path $run 'mods/steam_imported'
$null = New-Item -ItemType Directory -Path $mod -Force
Copy-Item (Join-Path $repo 'build/win32/ff9.exe'), (Join-Path $repo 'build/win32/SDL2.dll'), (Join-Path $repo 'build/win32/psxrel.bin') $run
Copy-Item (Join-Path $PSScriptRoot 'worldmap'), (Join-Path $PSScriptRoot 'models'), (Join-Path $PSScriptRoot 'mod.json') $mod -Recurse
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
$cfg = ($cfg -replace '\r?\n', "`r`n") + "`r`n"
$stageE1 = Get-Content (Join-Path $PSScriptRoot '../stage-e1/live.ps1') -Raw
$support = [regex]::Match($stageE1, "(?s)Add-Type @'.*?\r?\n'@").Value
if (!$support) { throw 'Stage E1 capture support was not found' }
Invoke-Expression $support
Add-Type -AssemblyName System.Drawing
Add-Type -ReferencedAssemblies 'System.dll' @'
using System;
using System.Diagnostics;
using System.Runtime.InteropServices;
public static class WorldSmoke {
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool ReadProcessMemory(IntPtr process, IntPtr address,
        byte[] data, IntPtr count, out IntPtr copied);

    public static string BlendModes(IntPtr process, long cache, long batch) {
        // i686 ModelTexture entries, and BatchState through world_mask.
        byte[] entries = new byte[28 * 512];
        byte[] state = new byte[116];
        IntPtr copied;
        if (!ReadProcessMemory(process, (IntPtr)cache, entries, (IntPtr)entries.Length, out copied))
            throw new InvalidOperationException("Could not read world texture cache");
        uint sky = 0, orb = 0;
        for (int offset = 0; offset < entries.Length; offset += 28) {
            uint key = BitConverter.ToUInt32(entries, offset);
            if (key == ((66536 + 11) << 8) + 1) sky = BitConverter.ToUInt32(entries, offset + 12);
            if (key == ((66536 + 14) << 8) + 1) orb = BitConverter.ToUInt32(entries, offset + 12);
        }
        var skyModes = new int[5];
        var orbModes = new int[5];
        var timer = Stopwatch.StartNew();
        while (timer.ElapsedMilliseconds < 3000) {
            if (!ReadProcessMemory(process, (IntPtr)batch, state, (IntPtr)state.Length, out copied))
                throw new InvalidOperationException("Could not read GL batch state");
            uint texture = BitConverter.ToUInt32(state, 100);
            if (texture == 0 || BitConverter.ToInt32(state, 80) != 3 ||
                BitConverter.ToInt32(state, 112) == 0) continue;
            int mode = BitConverter.ToInt32(state, 12) == 0 ? 0 : 1 + BitConverter.ToInt32(state, 16);
            if (mode < 0 || mode >= skyModes.Length) continue;
            if (texture == sky) skyModes[mode]++;
            if (texture == orb) orbModes[mode]++;
        }
        string counts = "sky=" + string.Join(",", skyModes) + " orb=" + string.Join(",", orbModes) +
                        " (opaque, ABR 0, ABR 1, ABR 2, ABR 3)";
        if (skyModes[0] == 0 || orbModes[2] == 0)
            throw new InvalidOperationException("Sky backdrop or additive orb not observed. " + counts);
        return counts;
    }
}
'@

# The prepared model 311 sample stays installed. Model 310 is the on-foot
# actor in the inland fixture, so give it a high-contrast test texture.
$actor = Join-Path $mod 'models/5/310'
$null = New-Item -ItemType Directory -Path $actor -Force
$actorImage = [Drawing.Bitmap]::new(256, 256)
$actorGraphics = [Drawing.Graphics]::FromImage($actorImage)
try {
    $actorGraphics.Clear([Drawing.Color]::Fuchsia)
    $actorImage.Save((Join-Path $actor '310_0.png'), [Drawing.Imaging.ImageFormat]::Png)
} finally {
    $actorGraphics.Dispose()
    $actorImage.Dispose()
}

function Wait-Condition($description, [scriptblock]$condition, $timeout = 20) {
    $watch = [Diagnostics.Stopwatch]::StartNew()
    do {
        $game.Refresh()
        if ($game.HasExited) { throw "Game exited while waiting for $description" }
        if (& $condition) { return }
        Start-Sleep -Milliseconds 10
    } while ($watch.Elapsed.TotalSeconds -lt $timeout)
    throw "Timed out waiting for $description"
}
function Log-Lines($pattern) {
    Select-String -Path $log -Pattern $pattern
}
function Wait-Log($pattern, $count = 1) {
    Wait-Condition $pattern { @(Log-Lines $pattern).Count -ge $count }
}
function Read-Value($symbol, $size = 4, $offset = 0) {
    [Smoke]::Read($game.Handle, ($symbols.$symbol + $offset), $size)
}
function Place-Player([string]$coordinates) {
    $player = Read-Value g_worldPlayer
    $camera = Read-Value g_worldCamera
    if ($player -lt 0x10010000 -or $player -ge 0x101fff80 -or !$camera) {
        throw 'World actor or camera is unavailable'
    }
    $x, $z = $coordinates.Split(',') | ForEach-Object { [int]$_ }
    $y = switch ($pass) {
        'dataset4' { -5000 }
        'water' { 0 }
        default { -4200 }
    }
    # EvtObject.pos and prevPos are matching ActorPos structures.
    foreach ($offset in @(0x14, 0x40)) {
        [Smoke]::Word($game.Handle, ($player + $offset), [BitConverter]::ToUInt32([BitConverter]::GetBytes([int]$x), 0))
        [Smoke]::Word($game.Handle, ($player + $offset + 4), [BitConverter]::ToUInt32([BitConverter]::GetBytes([int]$y), 0))
        [Smoke]::Word($game.Handle, ($player + $offset + 8), [BitConverter]::ToUInt32([BitConverter]::GetBytes([int]$z), 0))
    }
    $yaw = if ($pass -eq 'dataset4') { 2048 } else { 0 }
    [Smoke]::Byte($game.Handle, ($camera + 12), 0)
    [Smoke]::Byte($game.Handle, ($camera + 13), ($yaw -shr 8))
}
function State($name) {
    $palette = foreach ($i in 0..11) { Read-Value g_worldClutAnimFrame 1 $i }
    $shore = foreach ($i in 0..1) { Read-Value g_worldTexAnimStep 1 $i }
    $camera = Read-Value g_worldCamera
    $yaw = if ($camera) { [Smoke]::Read($game.Handle, ($camera + 12), 2) }
    "$name ms=$($clock.ElapsedMilliseconds) frame=$(Read-Value g_worldFrameCount) palette=$($palette -join ',') shore=$($shore -join ',') hold=$(Read-Value ff_hold) swirl=$(Read-Value g_swirlFrame) wide_capture=$(Read-Value fb_sample_wide_valid) yaw=$yaw fog=$(Read-Value g_worldFog 1) scale=$(Read-Value fbo_scale) gl=$(Read-Value gl_backend_on) overrides=$(Read-Value overrides_enabled)" |
        Add-Content (Join-Path $run "$label-state.txt")
}
function Save-Frame($name) {
    $count = @(Log-Lines 'screenshot: saved').Count
    [Smoke]::Byte($game.Handle, $symbols.screenshot_pending, 1)
    Wait-Log 'screenshot: saved' ($count + 1)
    $line = (Log-Lines 'screenshot: saved' | Select-Object -Last 1).Line
    $path = ($line -split 'screenshot: saved ', 2)[1].Trim()
    Copy-Item (Join-Path $run $path) (Join-Path $run "$label-$name.png")
    State $name
}
function Key-Event([int]$key, [int]$scan, [bool]$down) {
    $w = $game.MainWindowHandle
    if ($down) {
        [void][Smoke]::PostMessage($w, 7, [IntPtr]::Zero, [IntPtr]::Zero)
        [Smoke]::Byte($game.Handle, $symbols.focused, 1)
    }
    $press = 1 -bor ($scan -shl 16)
    if ($down) {
        [void][Smoke]::PostMessage($w, 0x100, [IntPtr]$key, [IntPtr]$press)
    } else {
        [void][Smoke]::PostMessage($w, 0x101, [IntPtr]$key, [IntPtr]($press -bor 0xc0000000))
    }
}
function Key($key, $scan, $milliseconds = 100) {
    Key-Event $key $scan $true
    Start-Sleep -Milliseconds $milliseconds
    Key-Event $key $scan $false
}
function Wait-WorldFrames($count) {
    $target = (Read-Value g_worldFrameCount) + $count
    Wait-Condition "$count world frames" { (Read-Value g_worldFrameCount) -ge $target }
}
function Swap-Sky {
    $path = Join-Path $mod 'worldmap/materials/kworldpackeffectsky.png'
    $original = [IO.File]::ReadAllBytes($path)
    $before = (Get-FileHash $path).Hash
    $bitmap = [Drawing.Bitmap]::new($path)
    try { $replacement = [Drawing.Bitmap]::new($bitmap.Width, $bitmap.Height) } finally { $bitmap.Dispose() }
    $graphics = [Drawing.Graphics]::FromImage($replacement)
    $staged = Join-Path $run 'reload.png'
    try {
        $graphics.Clear([Drawing.Color]::Magenta)
        $replacement.Save($staged, [Drawing.Imaging.ImageFormat]::Png)
        $pattern = 'loaded .*kworldpackeffectsky\.png'
        Wait-WorldFrames 25
        $loads = @(Log-Lines $pattern).Count
        Copy-Item $staged $path -Force
        Wait-Log $pattern ($loads + 1)
        Save-Frame 'swapped'
    } finally {
        $graphics.Dispose()
        $replacement.Dispose()
        [IO.File]::WriteAllBytes($path, $original)
        if ((Get-FileHash $path).Hash -ne $before) { throw "Restored PNG hash mismatch: $path" }
    }
    Wait-Log $pattern ($loads + 2)
    Save-Frame 'restored'
}

Write-Output "Capture directory $run"
$failed = $false
foreach ($scale in $Scales) {
    foreach ($pass in $Passes) {
        $label = "$pass-${scale}x"
        $log = Join-Path $run "$label.log"
        [IO.File]::WriteAllText((Join-Path $run 'ff9_config.ini'), $cfg)
        $disc = 1
        $position = '279500,-202000'
        if ($pass -eq 'water') { $position = '228500,-254500' }
        if ($pass -eq 'dataset4') { $disc = 4; $position = '196602,-87000' }
        $arguments = '--data "' + (Join-Path $repo 'build/win32/data') + '" --world ' + $position +
            " --disc $disc --gl-backend --scale $scale --aspect 16:9 --no-movie"
        $clock = [Diagnostics.Stopwatch]::StartNew()
        $game = Start-Process (Join-Path $run 'ff9.exe') -WorkingDirectory $run -ArgumentList $arguments -RedirectStandardError $log -PassThru
        try {
            # scenario.c's enabled, world, and story members, verified against the linked bootstrap.
            Wait-Condition 'scenario configuration' { (Read-Value scenario 4 236) -eq 1 }
            $world = if ($disc -eq 4) { 9008 } else { 9000 }
            $story = if ($disc -eq 4) { 11100 } else { 2840 }
            [Smoke]::Word($game.Handle, ($symbols.scenario + 260), $world)
            [Smoke]::Word($game.Handle, ($symbols.scenario + 272), $story)
            Wait-Log "scenario entered .*mode 3, disc $disc, id $world"
            Wait-Condition 'SDL window' { $game.MainWindowHandle -ne 0 }
            Wait-Log 'GL backend on'
            Wait-Condition 'running world map' { (Read-Value g_worldState 1) -eq 2 } 55
            if ((Read-Value g_worldDataSet 1) -ne $disc) { throw "Expected world dataset $disc" }
            if (!(Read-Value wm_interp_on)) {
                Key 116 0x3f
                Wait-Condition '60 FPS interpolation' { (Read-Value wm_interp_on) -eq 1 }
            }
            if (!(Read-Value hot_reload)) {
                [Smoke]::Word($game.Handle, $symbols.hot_reload, 1)
            }
            Wait-Condition 'world actor and camera' { (Read-Value g_worldPlayer) -and (Read-Value g_worldCamera) }
            Place-Player $position
            Wait-Condition 'settled terrain' { (Read-Value g_worldReadyFrameCount) -ge 35 } 25
            Start-Sleep -Milliseconds 1100
            Save-Frame 'hd'
            switch ($pass) {
                'terrain' {
                    Wait-Log 'gl_world_texture: loaded .*models/5/310/310_0\.png'
                    Wait-Log 'gl_world_texture: loaded .*worldmap/atlases/terrain\.png'
                    Wait-Log 'gl_world_texture: loaded .*kworldpackeffectwindmill\.png'
                    Key 81 0x10 650
                    Start-Sleep -Milliseconds 400
                    Save-Frame 'rotated'
                }
                'water' {
                    # The combined shoreline and open-water capture needs a
                    # view across the bank. Search the four cardinal views.
                    $camera = Read-Value g_worldCamera
                    $shoreline = 'gl_world_texture: loaded .*textures/11_(0_128|128_128)_'
                    foreach ($heading in @(0, 1024, 2048, 3072)) {
                        [Smoke]::Byte($game.Handle, ($camera + 12), 0)
                        [Smoke]::Byte($game.Handle, ($camera + 13), ($heading -shr 8))
                        Start-Sleep -Milliseconds 1200
                        if (@(Log-Lines $shoreline).Count -ge 2) { break }
                    }
                    1..3 | ForEach-Object { Start-Sleep -Milliseconds 75; Save-Frame "normal-$_" }
                    Key-Event 9 0x0f $true
                    try {
                        Wait-Condition 'Tab held' { (Read-Value ff_hold) -eq 1 }
                        1..3 | ForEach-Object { Start-Sleep -Milliseconds 75; Save-Frame "tab-$_" }
                    } finally { Key-Event 9 0x0f $false }
                    Wait-Condition 'Tab released' { (Read-Value ff_hold) -eq 0 }
                    Wait-Log $shoreline 2
                    Wait-Log 'gl_world_texture: loaded .*textures/(10_(64_0|128_0|128_64|128_128)|11_(64_0|192_64|128_0))_' 2
                }
                'transition' {
                    Key 122 0x57
                    Wait-Log 'Texture overrides: OFF'
                    Save-Frame 'f11-native'
                    Key 122 0x57
                    Wait-Log 'Texture overrides: ON'
                    Key 114 0x3d
                    Wait-Log 'GL backend off \(softgpu\)'
                    Save-Frame 'f3-softgpu'
                    Key 114 0x3d
                    Wait-Log 'GL backend on' 2
                    Wait-WorldFrames 12
                    Save-Frame 'f3-restored'
                    Key 115 0x3e
                    Wait-Log 'preset: PS1 Authentic ON'
                    Wait-WorldFrames 12
                    Save-Frame 'authentic'
                    Key 115 0x3e
                    Wait-Log 'preset: Enhanced \(restored:'
                    Wait-WorldFrames 12
                    Save-Frame 'authentic-restored'
                    $deadline = [DateTime]::UtcNow.AddSeconds(5)
                    do {
                        [Smoke]::Word($game.Handle, $symbols.g_worldEventResult, 3)
                    } while (!(Read-Value g_swirlFrame) -and [DateTime]::UtcNow -lt $deadline)
                    if (!(Read-Value g_swirlFrame)) { throw 'World battle transition did not start' }
                    Wait-Condition 'wide framebuffer snapshot' { (Read-Value fb_sample_wide_valid) -eq 1 } 3
                    'Wide framebuffer sample observed during the swirl' | Add-Content (Join-Path $run "$label-state.txt")
                    Save-Frame 'swirl'
                }
                'dataset4' {
                    Wait-Log 'loaded .*kworldpackeffectsky\.png'
                    Wait-Log 'loaded .*kworldpackeffectsphere3\.png'
                    [WorldSmoke]::BlendModes($game.Handle, $symbols.model_textures, $symbols.batch_state) |
                        Set-Content (Join-Path $run "$label-blend.txt")
                    Swap-Sky
                }
                default { throw "Unknown pass $pass" }
            }
            Write-Output "$label captured"
        } catch {
            $failed = $true
            Write-Output "$label failed. $_"
        } finally {
            if (!$game.HasExited) {
                [void]$game.CloseMainWindow()
                if (!$game.WaitForExit(3000)) { $game.Kill(); $game.WaitForExit() }
            }
            Get-Content $log -Tail 14
        }
    }
}
if ($failed) { exit 1 }
