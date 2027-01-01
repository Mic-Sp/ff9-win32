$ErrorActionPreference='Stop'
$root=$PSScriptRoot
$repo=(Get-Item (Join-Path $root '../..')).FullName
$base='C:\Program Files (x86)\Steam\steamapps\common\FINAL FANTASY IX\StreamingAssets'
$exe=Join-Path $repo 'build/importer-mingw/ff9_asset_importer.exe'
$run=Join-Path $root 'live'
$null=New-Item -Force -ItemType Directory $run
Copy-Item (Join-Path $repo 'build/win32/ff9.exe'),(Join-Path $repo 'build/win32/SDL2.dll'),(Join-Path $repo 'build/win32/psxrel.bin') $run -Force
$mods=Join-Path $run 'mods'
$null=New-Item -Force -ItemType Directory $mods
$mod=Join-Path $mods 'steam_imported'
foreach ($filter in @('models/2/8/','models/2/5415/','models/4/220/','models/4/212/','models/3/151/','models/3/152/','GEO_MAIN_F0_VIV.tab','GEO_MAIN_B0_006.tab')) {
 & $exe (Join-Path $base 'p0data4.bin') --filter $filter --out $mod
}
foreach ($filter in @('battlemodel/6/37/','battlemodel/6/476/','battlemodel/6/478/')) {
 & $exe (Join-Path $base 'p0data2.bin') --filter $filter --out $mod
}
Copy-Item (Join-Path $root '../stage-d/export-steam/backgrounds') $mod -Recurse -Force
$env:SDL_AUDIODRIVER='dummy'
$cfg="[launcher]`r`nopengl=1`r`ninterpolation=1`r`nlights=1`r`nhot_reload=1`r`n[widescreen]`r`n[hotkeys]`r`nbackend=F3`r`nauthentic=F11`r`naspect=None`r`nfullscreen=None`r`n"
[IO.File]::WriteAllText((Join-Path $run 'ff9_config.ini'),$cfg)
$symbols=Get-Content (Join-Path $root 'addresses.json') | ConvertFrom-Json
Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class Smoke {
 [DllImport("kernel32.dll",SetLastError=true)]
 public static extern bool WriteProcessMemory(IntPtr h, IntPtr addr, byte[] data, IntPtr size, out IntPtr done);
 [DllImport("kernel32.dll",SetLastError=true)]
 public static extern bool ReadProcessMemory(IntPtr h, IntPtr addr, byte[] data, IntPtr size, out IntPtr done);
 public static uint Read(IntPtr h, long addr, int size) {
   byte[] data=new byte[4]; IntPtr done;
   if (!ReadProcessMemory(h,(IntPtr)addr,data,(IntPtr)size,out done)) throw new Exception("memory read failed at "+addr.ToString("x"));
   return BitConverter.ToUInt32(data,0);
 }
 public static void Word(IntPtr h,long addr,uint v) {
   IntPtr done; if (!WriteProcessMemory(h,(IntPtr)addr,BitConverter.GetBytes(v),(IntPtr)4,out done)) throw new Exception("memory write failed");
 }
 [DllImport("user32.dll")]
 public static extern bool PostMessage(IntPtr window, uint message, IntPtr wParam, IntPtr lParam);
 public static void Byte(IntPtr h,long addr,byte b) { IntPtr done; if (!WriteProcessMemory(h,(IntPtr)addr,new byte[]{b},(IntPtr)1,out done)) throw new Exception("memory write failed"); }
}
'@
function Save-Frame($game,[string]$label) {
 [Smoke]::Byte($game.Handle,$symbols.screenshot_pending,1)
 Start-Sleep -Milliseconds 480
 $shot=Get-ChildItem (Join-Path $run 'screenshots') -Filter 'ff9_*.png' | Sort-Object LastWriteTime | Select-Object -Last 1
 if (!$shot) {throw 'Screenshot failed'}
 Copy-Item $shot.FullName (Join-Path $run "$label.png") -Force
}
function Key($game,[int]$key,[int]$scan) {
 $w=$game.MainWindowHandle
 [void][Smoke]::PostMessage($w,7,[IntPtr]::Zero,[IntPtr]::Zero)
 [Smoke]::Byte($game.Handle,$symbols.focused,1)
 $press = 1 -bor ($scan -shl 16)
 [void][Smoke]::PostMessage($w,0x100,[IntPtr]$key,[IntPtr]$press)
 Start-Sleep -Milliseconds 100
 [void][Smoke]::PostMessage($w,0x101,[IntPtr]$key,[IntPtr]($press -bor 0xc0000000))
 Start-Sleep -Milliseconds 700
}
foreach ($test in @(@('field',115,4,'16:9'),@('battle',67,4,'16:9'),@('battle',67,2,'4:3'))) {
 $label= "$($test[0])-$($test[1])-$($test[2])x"
 $log= Join-Path $run "$label.log"
 $args='--data "'+(Join-Path $repo 'build/win32/data')+'" --'+$test[0]+' '+$test[1]+' --gl-backend --scale '+$test[2]+' --aspect '+$test[3]+' --no-movie'
 $game=Start-Process (Join-Path $run 'ff9.exe') -WorkingDirectory $run -ArgumentList $args -RedirectStandardError $log -PassThru
 try {
  $clock=[Diagnostics.Stopwatch]::StartNew()
  while (!$game.HasExited -and $clock.Elapsed.TotalSeconds -lt 21) {
   $game.Refresh()
   if ($game.MainWindowHandle -and (Select-String -Path $log -Pattern 'scenario.*ready|gl_model_texture: loaded' -Quiet)) {break}
   Start-Sleep -Milliseconds 200
  }
  if ($game.HasExited) {throw "Game exited unexpectedly"}
  Start-Sleep -Milliseconds 1600
  Key $game 116 0x3f
  if (!(Select-String -Path $log -Pattern 'interp: 60fps ON' -Quiet)) { Key $game 116 0x3f }
  Save-Frame $game $label
  if ($test[0] -eq 'field') {
   $h=$game.Handle
   $gs=[Smoke]::Read($h,$symbols.g_gameState,4)
   $gd=[Smoke]::Read($h,$gs+0x1c,4)
   $n=[Smoke]::Read($h,$gd+0x38,1)
   $npcs=[Smoke]::Read($h,$gd+0x8e0,4)
   $party=[Smoke]::Read($h,$gd+0x8d8,4)
   $vivi=[Smoke]::Read($h,$party+20+12,4)
   $viviModel=[Smoke]::Read($h,$party+20+8,4)
   $blinkSet=[Smoke]::Read($h,$viviModel+0x50,4)
   $x=[Smoke]::Read($h,$vivi+0x14,4)
   $y=[Smoke]::Read($h,$vivi+0x18,4)
   $z=[Smoke]::Read($h,$vivi+0x1c,4)
   for($i=0; $i -lt $n; $i++) {
    $slot=$npcs+$i*20
    $id=[Smoke]::Read($h,$slot+4,2)
    if ($id -ne 220) {continue}
    $mog=[Smoke]::Read($h,$slot+12,4)
    [Smoke]::Word($h,$mog+0x14,$x+220)
    [Smoke]::Word($h,$mog+0x18,$y)
    [Smoke]::Word($h,$mog+0x1c,$z)
    [Smoke]::Byte($h,$mog+15,([Smoke]::Read($h,$mog+15,1) -bor 1))
    Start-Sleep -Milliseconds 700
    Save-Frame $game 'field-115-vivi-moogle'
    break
   }
   if ($blinkSet -ge 0x10000000 -and $blinkSet -lt 0x10200000) {
    $frames = foreach($j in 0..64) {
     [Smoke]::Read($h,$blinkSet+4+2*20+14,2)
     Start-Sleep -Milliseconds 38
    }
    $frames | Set-Content (Join-Path $run 'blink-frames.txt')
   }
   Key $game 122 0x57
   Save-Frame $game 'field-115-f11-native'
   Key $game 122 0x57
   Key $game 114 0x3d
   Save-Frame $game 'field-115-f3-softgpu'
   Key $game 114 0x3d
   Save-Frame $game 'field-115-gl-restored'
  }
 } finally {
  if (!$game.HasExited) {[void]$game.CloseMainWindow(); if (!$game.WaitForExit(3000)) {$game.Kill()}}
  Get-Content $log -Tail 26
 }
}
