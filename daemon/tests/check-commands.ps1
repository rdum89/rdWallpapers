$ErrorActionPreference = 'Stop'
# Checks the settings-window commands against an isolated copy of the Debug daemon with an
# empty library. Run as the signed-in desktop user, not elevated. No wallpaper is changed: with an
# empty library and an empty cache, "previous" and "preview" can only be refused.
$source = Join-Path $PSScriptRoot '..\..\build\debug\Debug\rdwallpapers.exe'
if (!(Test-Path -LiteralPath $source -PathType Leaf)) { throw "Debug executable not found: $source" }
if (Get-Process -Name rdwallpapers -ErrorAction SilentlyContinue) { throw 'Exit the existing rdWallpapers daemon before starting the check.' }
$root = (New-Item -ItemType Directory -Path (Join-Path ([IO.Path]::GetTempPath()) ('rdWallpapers-Commands-' + [Guid]::NewGuid().ToString('N')))).FullName
Write-Output "Isolated fixture and logs: $root"
$exe = Join-Path $root 'rdwallpapers.exe'
Copy-Item -LiteralPath $source -Destination $exe
$data = (New-Item -ItemType Directory -Path (Join-Path $root 'data')).FullName
$lib = (New-Item -ItemType Directory -Path (Join-Path $root 'empty-library')).FullName
$enc = New-Object System.Text.UTF8Encoding($false)
[IO.File]::WriteAllText((Join-Path $data 'config.json'), (@{ library_folders = @($lib); interval_seconds = 1800 } | ConvertTo-Json), $enc)
$statusFile = Join-Path $data 'status.json'

if (!('WallCommands' -as [type])) {
Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
public class WallCommands {
 [DllImport("user32.dll",CharSet=CharSet.Unicode)] public static extern IntPtr FindWindow(string cls,string title);
 [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hwnd,out uint pid);
 [DllImport("user32.dll",SetLastError=true)] public static extern bool PostMessage(IntPtr hwnd,uint msg,IntPtr w,IntPtr l);
 [DllImport("user32.dll",CharSet=CharSet.Unicode)] public static extern uint RegisterWindowMessage(string name);
 [StructLayout(LayoutKind.Sequential)] struct CopyData { public IntPtr dwData; public int cbData; public IntPtr lpData; }
 [DllImport("user32.dll")] static extern IntPtr SendMessage(IntPtr hwnd,uint msg,IntPtr w,ref CopyData data);
 public static long Preview(IntPtr hwnd,string path) {
  IntPtr text=Marshal.StringToHGlobalUni(path);
  try { CopyData data=new CopyData(); data.dwData=(IntPtr)0x57504C31; data.cbData=(path.Length+1)*2; data.lpData=text;
        return SendMessage(hwnd,0x004A,IntPtr.Zero,ref data).ToInt64(); }
  finally { Marshal.FreeHGlobal(text); }
 }
}
'@
}

function Status { try { return (Get-Content -Raw $statusFile | ConvertFrom-Json) } catch { return $null } }
function WaitFor($name, [scriptblock]$cond, $seconds = 7) {
    $watch = [Diagnostics.Stopwatch]::StartNew()
    do {
        if (& $cond) { Write-Output "PASS $name"; return }
        if ($proc.HasExited) { throw "$name : rdwallpapers exited $($proc.ExitCode)" }
        Start-Sleep -Milliseconds 100
    } while ($watch.Elapsed.TotalSeconds -lt $seconds)
    throw "$name : timed out"
}
$command = [WallCommands]::RegisterWindowMessage('rdWallpapers.Command.v1')
function Send($code) { if (![WallCommands]::PostMessage($hw, $command, [IntPtr]$code, [IntPtr]::Zero)) { throw "PostMessage failed" } }

$rc = 0
$proc = $null
try {
    $proc = Start-Process $exe -ArgumentList '--daemon' -PassThru -WorkingDirectory $root -WindowStyle Hidden
    $null = $proc.Handle
    WaitFor 'daemon window' {
        $h = [WallCommands]::FindWindow('rdWallpapers.Daemon.Window', 'rdWallpapers'); [uint32]$owner = 0
        if ($h -ne [IntPtr]::Zero) { [void][WallCommands]::GetWindowThreadProcessId($h, [ref]$owner) }
        if ($owner -eq $proc.Id) { $script:hw = $h; return $true }; return $false
    }
    WaitFor 'status.json written at start' {
        $s = Status
        $s -and $s.version -eq 1 -and $s.pid -eq $proc.Id -and $s.state -eq 'playing' -and $s.next_change_utc -and
        $s.interval_seconds -eq 1800 -and @($s.monitors).Count -ge 1 -and $null -ne $s.monitors[0].width
    }
    $s = Status
    foreach ($m in $s.monitors) { Write-Output "  monitor $($m.width)x$($m.height) at ($($m.x),$($m.y)) primary=$($m.primary) refresh_hz=$($m.refresh_hz)" }
    if (@($s.monitors | Where-Object { $_.refresh_hz -gt 0 }).Count -ne @($s.monitors).Count) { throw 'A monitor has no refresh rate' }
    Write-Output 'PASS every monitor reports a refresh rate'

    Send 3; WaitFor 'pause command' { $s = Status; $s.state -eq 'paused' -and !$s.next_change_utc }
    Send 4; WaitFor 'stop command' { $s = Status; $s.state -eq 'stopped' -and !$s.next_change_utc }
    Send 2; WaitFor 'play command starts a fresh interval' {
        $s = Status; $s.state -eq 'playing' -and $s.next_change_utc -and
        [Math]::Abs((([DateTimeOffset]::Parse($s.next_change_utc).UtcDateTime - [datetime]::UtcNow).TotalSeconds) - 1800) -lt 30
    }
    Send 1; WaitFor 'previous with nothing earlier is refused' { (Status).last_problem -like '*no earlier picture*' }
    $missing = Join-Path $lib 'not-there.png'
    if ([WallCommands]::Preview($hw, $missing) -ne 1) { throw 'WM_COPYDATA preview was not accepted' }
    WaitFor 'preview of a picture outside the library is refused' { (Status).last_problem -like '*not in the library*' }
    $before = (Status).updated_utc
    Send 99; Start-Sleep -Milliseconds 500
    if ($proc.HasExited) { throw 'Unknown command ended the daemon' }
    Write-Output 'PASS unknown command is ignored'

    [void][WallCommands]::PostMessage($hw, 0x111, [IntPtr]5, [IntPtr]::Zero)
    if (!$proc.WaitForExit(5000)) { throw 'Tray Exit timed out' }
    if ($proc.ExitCode -ne 0) { throw "Tray Exit returned $($proc.ExitCode)" }
    Write-Output 'PASS tray Exit returned 0'
} catch {
    Write-Output "FAIL: $_"; $rc = 1
} finally {
    if ($proc -and !$proc.HasExited) { $proc.Kill(); [void]$proc.WaitForExit(3000); Write-Output 'Cleanup: stopped the test process' }
    $log = Join-Path $data 'rdwallpapers.log'
    if (Test-Path $log) { Write-Output "log tail:"; Get-Content $log -Tail 8 }
}
exit $rc
