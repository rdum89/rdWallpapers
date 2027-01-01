# Run from a normal, signed-in Windows PowerShell. -PrepareOnly never accesses the desktop.
[CmdletBinding()] param([switch]$PrepareOnly)
$ErrorActionPreference = 'Stop'
$build = Join-Path $PSScriptRoot '..\..\build\debug\Debug\rdwallpapers.exe'
if (!(Test-Path -LiteralPath $build -PathType Leaf)) { throw "Debug binary not found: $build" }
$root = (New-Item -ItemType Directory -Path (Join-Path ([IO.Path]::GetTempPath()) ('rdWallpapers-Restore-' + [guid]::NewGuid().ToString('N')))).FullName
$exe = Join-Path $root 'rdwallpapers.exe'
$data = (New-Item -ItemType Directory -Path (Join-Path $root 'data')).FullName
$lib = (New-Item -ItemType Directory -Path (Join-Path $root 'stills')).FullName
$backup = Join-Path $data 'wallpaper_backup.json'
$state = Join-Path $data 'deck_state.json'
$baseline = Join-Path $root 'original-wallpapers.json'
$enc = New-Object Text.UTF8Encoding($false)
function SaveJson($path,$object) { [IO.File]::WriteAllText($path,($object | ConvertTo-Json -Depth 8),$enc) }
Write-Output "Fixture, recovery snapshot and logs: $root"
Copy-Item -LiteralPath $build -Destination $exe
Add-Type -AssemblyName System.Drawing
$colors = @{'A-amber.png'='#E88927';'B-blue.png'='#2678C9'}
foreach ($name in $colors.Keys) {
    $bmp = New-Object Drawing.Bitmap(2560,1440)
    try {
        $g = [Drawing.Graphics]::FromImage($bmp)
        try {
            $g.Clear([Drawing.ColorTranslator]::FromHtml($colors[$name]))
            $g.ScaleTransform(8,8)
            $g.DrawString($name,[Drawing.SystemFonts]::DefaultFont,[Drawing.Brushes]::White,16,16)
        } finally { $g.Dispose() }
        $bmp.Save((Join-Path $lib $name),[Drawing.Imaging.ImageFormat]::Png)
    } finally { $bmp.Dispose() }
}
function ImageInfo($path) {
    $img = New-Object Drawing.Bitmap($path)
    try { return @{w=$img.Width;h=$img.Height;rgb=$img.GetPixel([int]($img.Width/2),[int]($img.Height/2)).ToArgb()} }
    finally { $img.Dispose() }
}
foreach ($name in $colors.Keys) {
    $i=ImageInfo (Join-Path $lib $name)
    if ($i.w -ne 2560 -or $i.h -ne 1440 -or $i.rgb -ne [Drawing.ColorTranslator]::FromHtml($colors[$name]).ToArgb()) { throw "Invalid fixture: $name" }
}
SaveJson (Join-Path $data 'config.json') @{library_folders=@($lib);interval_seconds=1800}
if (!('rdWallpapersRestoreProbe' -as [type])) {
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
[StructLayout(LayoutKind.Sequential)] public struct WallRect { public int left,top,right,bottom; }
[ComImport,Guid("B92B56A9-8B55-4E14-9A89-0199BBB6F93B"),InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
public interface IWallSnapshot {
 void SetWallpaper([MarshalAs(UnmanagedType.LPWStr)] string id,[MarshalAs(UnmanagedType.LPWStr)] string path);
 void GetWallpaper([MarshalAs(UnmanagedType.LPWStr)] string id,[MarshalAs(UnmanagedType.LPWStr)] out string path);
 void GetMonitorDevicePathAt(uint index,[MarshalAs(UnmanagedType.LPWStr)] out string id);
 void GetMonitorDevicePathCount(out uint count);
 [PreserveSig] int GetMonitorRECT([MarshalAs(UnmanagedType.LPWStr)] string id,out WallRect rect);
 void SetBackgroundColor(uint color); void GetBackgroundColor(out uint color);
 void SetPosition(int position); void GetPosition(out int position);
}
public class rdWallpapersRestoreProbe {
 public int Position;
 public Dictionary<string,string> Paths=new Dictionary<string,string>(StringComparer.OrdinalIgnoreCase);
 public Dictionary<string,WallRect> Bounds=new Dictionary<string,WallRect>(StringComparer.OrdinalIgnoreCase);
 public static rdWallpapersRestoreProbe Read() {
   var com=(IWallSnapshot)Activator.CreateInstance(Type.GetTypeFromCLSID(new Guid("C2CF3110-460E-4FC1-B9D0-8A1C0C9CC4BD")));
   try {
     var s=new rdWallpapersRestoreProbe(); uint n; com.GetPosition(out s.Position); com.GetMonitorDevicePathCount(out n);
     for(uint i=0;i<n;++i){string id,path;WallRect r;com.GetMonitorDevicePathAt(i,out id);
       if(com.GetMonitorRECT(id,out r)!=0 || r.right<=r.left || r.bottom<=r.top)continue;
       com.GetWallpaper(id,out path);s.Paths.Add(id,path);s.Bounds.Add(id,r);}
     return s;
   } finally {Marshal.FinalReleaseComObject(com);}
 }
 [DllImport("user32.dll",CharSet=CharSet.Unicode)] public static extern IntPtr FindWindow(string cls,string name);
 [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h,out uint pid);
 [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h,uint m,IntPtr w,IntPtr l);
}
'@
}
Write-Output 'PASS generated and decoded two distinct 2560x1440 stills; desktop probe compiled'
if ($PrepareOnly) { Write-Output 'PrepareOnly: no daemon launch, wallpaper change or restore.'; return }
if (Get-Process -Name rdwallpapers -ErrorAction SilentlyContinue) { throw 'Exit the existing rdWallpapers daemon before running this test.' }
$list = & $exe --list | Write-Output  # piped so PowerShell waits for the Windows program
if ($LASTEXITCODE -ne 0 -or $list -notcontains 'Windows slideshow active: no' -or ($list -match '\[could not be restored\]')) {
    throw "Original background not confirmed restorable; no wallpapers changed. $($list -join ' ')"
}
$bg=Get-ItemPropertyValue -LiteralPath 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Explorer\Wallpapers' -Name BackgroundType -ErrorAction SilentlyContinue
if ($null -ne $bg -and $bg -ne 0) {throw "Not a static Picture background (BackgroundType=$bg); no change made."}
$before=[rdWallpapersRestoreProbe]::Read()
if ($before.Paths.Count -ne 2) { throw "Exactly two attached monitors required; found $($before.Paths.Count)." }
$original=@{}
foreach ($id in $before.Paths.Keys) {
    $path=$before.Paths[$id]
    if (!$path -or $path -match '\\AppData\\' -or !(Test-Path -LiteralPath $path -PathType Leaf)) {throw 'Both original pictures must be restorable files.'}
    $original[$id]=$path
}
SaveJson $baseline @{position=$before.Position; wallpapers=$original}
function MatchesOriginal($snap) {
    if ($snap.Paths.Count -ne 2 -or $snap.Position -ne $before.Position) {return $false}
    foreach ($id in $before.Paths.Keys) {if (!$snap.Paths.ContainsKey($id) -or $snap.Paths[$id] -ine $before.Paths[$id]) {return $false}}
    return $true
}
# The configured 30-minute interval is unchanged; only this fresh fixture's first deadline is near.
$due=[datetime]::UtcNow.AddSeconds(8)
SaveJson $state @{version=1;cycle=0;cycle_started=$false;order=@();shown=@();last_shown=@{};current=@{};state='playing';next_change_utc=$due.ToString('yyyy-MM-ddTHH:mm:ssZ')}
$p=$null; $failure=$null; $restoreOK=$false
try {
    Write-Output 'Baseline saved. Leave both monitors connected and do not change Windows wallpaper settings during the test.'
    $p=Start-Process -FilePath $exe -ArgumentList '--daemon' -WorkingDirectory $root -WindowStyle Hidden -PassThru -RedirectStandardOutput "$root\daemon.out" -RedirectStandardError "$root\daemon.err"
    $null=$p.Handle
    $watch=[Diagnostics.Stopwatch]::StartNew()
    do {
        if ($p.HasExited) {throw "Daemon exited early: $($p.ExitCode); see daemon.out/daemon.err"}
        $deck=Get-Content $state -Raw -Encoding UTF8 | ConvertFrom-Json
        if (@($deck.current.PSObject.Properties | Where-Object MemberType -eq NoteProperty).Count -eq 2) {break}
        Start-Sleep -Milliseconds 200
    } while ($watch.Elapsed.TotalSeconds -lt 75)
    if (!(Test-Path $backup) -or @($deck.current.PSObject.Properties | Where-Object MemberType -eq NoteProperty).Count -ne 2) {throw 'Timed out waiting for the scheduled two-monitor apply.'}
    $saved=Get-Content $backup -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($saved.position -ne $before.Position) {throw 'App backup fit mode differs from baseline.'}
    $live=[rdWallpapersRestoreProbe]::Read()
    $seen=@{}
    foreach ($id in $before.Paths.Keys) {
        if ($saved.wallpapers.PSObject.Properties[$id].Value -ine $original[$id]) {throw 'App backup path differs from baseline.'}
        $src=$deck.current.PSObject.Properties[$id].Value
        $name=[IO.Path]::GetFileName($src)
        if (!$colors.ContainsKey($name) -or $src -ine (Join-Path $lib $name) -or $seen.ContainsKey($name)) {throw 'Expected a different known fixture image on each monitor.'}
        $seen[$name]=$true
        $actual=$live.Paths[$id]
        $prefix=(Join-Path $data 'cache\wallpaper')+'\'
        if (!$actual -or !$actual.StartsWith($prefix,[StringComparison]::OrdinalIgnoreCase)) {throw 'Windows does not report the fixture cache as the live wallpaper.'}
        $i=ImageInfo $actual
        if ($i.rgb -ne [Drawing.ColorTranslator]::FromHtml($colors[$name]).ToArgb()) {throw "Applied image color does not match $name"}
        Write-Output "PASS Windows reports $name on monitor $id (verified cached image center pixel)"
    }
    Write-Output 'Both test pictures will remain visible for five seconds before restore.'
    Start-Sleep -Seconds 5
} catch {$failure=$_.Exception.Message}
finally {
    try {
        if ($p -and !$p.HasExited) {
            $h=[rdWallpapersRestoreProbe]::FindWindow('rdWallpapers.Daemon.Window','rdWallpapers'); [uint32]$owner=0
            if ($h -ne [IntPtr]::Zero) {[void][rdWallpapersRestoreProbe]::GetWindowThreadProcessId($h,[ref]$owner)}
            if ($owner -eq $p.Id) {[void][rdWallpapersRestoreProbe]::PostMessage($h,0x10,[IntPtr]::Zero,[IntPtr]::Zero)}
            if (!$p.WaitForExit(5000)) {$p.Kill();if(!$p.WaitForExit(5000)){throw 'Cannot stop fixture daemon safely.'};$failure="$failure Fixture daemon had to be stopped forcibly."}
        }
        if (Test-Path $backup) {
            & $exe --restore | Out-Host  # piped so PowerShell waits for the Windows program
            if ($LASTEXITCODE -ne 0) {throw "Normal --restore exited $LASTEXITCODE"}
            $restoreOK=MatchesOriginal ([rdWallpapersRestoreProbe]::Read())
        } elseif (MatchesOriginal ([rdWallpapersRestoreProbe]::Read())) {
            if (!$failure){$failure='No application backup; restore was not exercised.'}
        } else {throw 'Application backup missing and desktop no longer matches baseline.'}
        if ($restoreOK) {Write-Output 'PASS --restore: both original monitor paths and the shared fit mode match the independent baseline'}
        elseif (!$failure -or !(MatchesOriginal ([rdWallpapersRestoreProbe]::Read()))) {throw 'Normal restore could not be verified.'}
    } catch {
        $failure="$failure Restore issue: $($_.Exception.Message)"
        if (!$p -or $p.HasExited) {
            # Restore using the independent baseline, but never convert this recovery into a test pass.
            Copy-Item -LiteralPath $baseline -Destination $backup -Force
            & $exe --restore | Out-Host  # piped so PowerShell waits for the Windows program
            if ($LASTEXITCODE -eq 0 -and (MatchesOriginal ([rdWallpapersRestoreProbe]::Read()))) {Write-Warning 'Original desktop recovered from independent snapshot; normal restore test did not pass.'}
            else {Write-Warning "Recovery not verified. Original paths and fit are in $baseline"}
        }
    }
}
if ($failure){throw "$failure Logs and recovery snapshot: $root"}
if (!$restoreOK){throw "Restore unverified. See $root"}
Write-Output 'PASS scheduled two-monitor still-image apply and restore'
