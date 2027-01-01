$ErrorActionPreference='Stop'
# Run as the signed-in desktop user (not elevated). No live wallpaper or real deck is used.
$source=Join-Path $PSScriptRoot '..\..\build\debug\Debug\rdwallpapers.exe'
if(!(Test-Path -LiteralPath $source -PathType Leaf)){throw "Debug executable not found: $source"}
if(Get-Process -Name rdwallpapers -ErrorAction SilentlyContinue){throw 'Exit the existing rdWallpapers daemon before starting the check.'}
$root=(New-Item -ItemType Directory -Path (Join-Path ([IO.Path]::GetTempPath()) ('rdWallpapers-Check-'+[Guid]::NewGuid().ToString('N')))).FullName
Write-Output "Isolated fixture and logs: $root"
$exe=Join-Path $root 'rdwallpapers.exe'
Copy-Item -LiteralPath $source -Destination $exe
$data=(New-Item -ItemType Directory -Path (Join-Path $root 'data')).FullName
$lib=(New-Item -ItemType Directory -Path (Join-Path $root 'empty-library')).FullName
$state=Join-Path $data 'deck_state.json'
$cfg=Join-Path $data 'config.json'
$enc=New-Object System.Text.UTF8Encoding($false)
function JsonFile($file,$obj) {[IO.File]::WriteAllText($file,($obj | ConvertTo-Json -Depth 8),$enc)}
function Config($seconds) {JsonFile $cfg @{library_folders=@($lib);interval_seconds=$seconds}}
Config 1800
if (!('WallCheck' -as [type])) {
Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
public class WallCheck {
 [DllImport("user32.dll",CharSet=CharSet.Unicode)] public static extern IntPtr FindWindow(string cls,string title);
 [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hwnd,out uint pid);
 [DllImport("user32.dll",SetLastError=true)] public static extern bool PostMessage(IntPtr hwnd,uint msg,IntPtr w,IntPtr l);
 [DllImport("user32.dll",CharSet=CharSet.Unicode)] public static extern uint RegisterWindowMessage(string name);
 [StructLayout(LayoutKind.Sequential)] public struct ID {public uint size;public IntPtr hwnd;public uint id;public Guid guid;}
 [StructLayout(LayoutKind.Sequential)] public struct Rect {public int left,top,right,bottom;}
 [DllImport("shell32.dll")] static extern int Shell_NotifyIconGetRect(ref ID id,out Rect rect);
 public static string Tray(IntPtr hwnd) { ID id=new ID();id.size=(uint)Marshal.SizeOf(typeof(ID));id.hwnd=hwnd;id.id=32768;Rect r;int hr=Shell_NotifyIconGetRect(ref id,out r);return hr+" ["+r.left+","+r.top+","+r.right+","+r.bottom+"]"; }
}
'@
}
function State {if(Test-Path $state){try {return (Get-Content -Raw $state | ConvertFrom-Json)}catch{}}}
function WaitFor($name,[scriptblock]$cond,$seconds=7) {
 $watch=[Diagnostics.Stopwatch]::StartNew()
 do {if (& $cond){Write-Output "PASS $name";return}; if($null -ne $script:proc -and $script:proc.HasExited){throw "$name : rdwallpapers exited $($script:proc.ExitCode)"}; Start-Sleep -Milliseconds 100} while($watch.Elapsed.TotalSeconds -lt $seconds)
 throw "$name : timed out"
}
function Remaining { $s=State; if(!$s -or !$s.next_change_utc){return -99999}; return ([DateTimeOffset]::Parse($s.next_change_utc).UtcDateTime-[datetime]::UtcNow).TotalSeconds }
function Post($msg,$w=0,$l=0){if(![WallCheck]::PostMessage($script:hw,$msg,[IntPtr]([int]$w),[IntPtr]([int]$l))){throw "PostMessage failed: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"}}
function Launch($tag){
 $script:tag=$tag
 $script:proc=Start-Process $exe -ArgumentList '--daemon' -PassThru -WorkingDirectory $root -RedirectStandardOutput "$root\$tag.out" -RedirectStandardError "$root\$tag.err" -WindowStyle Hidden
 # Windows PowerShell 5.1: retain the native handle while the child is alive so ExitCode remains available.
 $null = $script:proc.Handle
 WaitFor "started $tag and owns daemon window" {
   $h=[WallCheck]::FindWindow('rdWallpapers.Daemon.Window','rdWallpapers'); [uint32]$owner=0
   if($h -ne [IntPtr]::Zero){[void][WallCheck]::GetWindowThreadProcessId($h,[ref]$owner)}
   if($owner -eq $script:proc.Id){$script:hw=$h;return $true};return $false
 }
}
function StopTray(){
 Post 0x111 5
 if(!$script:proc.WaitForExit(5000)){throw 'Tray Exit timed out'}
 $code = $script:proc.ExitCode
 if($null -eq $code){throw "Tray Exit completed, but PowerShell could not read the exit code"}
 if($code -ne 0){throw "Tray Exit returned $code"}
 Write-Output 'PASS tray Exit returned 0'
}
function Ticks($tag){return @(Select-String -Path "$root\$tag.out","$root\$tag.err" -SimpleMatch 'nothing to show').Count}  # a refused tick is a warning
function Seed($delta){$s=State; $s.state='playing';$s.next_change_utc=[datetime]::UtcNow.AddSeconds($delta).ToString('yyyy-MM-ddTHH:mm:ssZ');JsonFile $state $s}
$rc=0
try {
 Launch first
 WaitFor 'initial playing state and 30-minute deadline' { (State).state -eq 'playing' -and (Remaining) -gt 1785 -and (Remaining) -le 1801 }
 $tray=[WallCheck]::Tray($script:hw)
 Write-Output "Shell icon rectangle HRESULT and bounds: $tray"
 if(!$tray.StartsWith('0 ')){throw 'Explorer did not confirm the notification icon'}
 Write-Output 'PASS Explorer recognizes the tray icon'
 Post 0x111 2
 WaitFor 'Pause cancels deadline' { $s=State; $s.state -eq 'paused' -and $null -eq $s.next_change_utc }
 Post 0x111 1
 WaitFor 'Next invokes exactly one tick while paused' { (Ticks first) -eq 1 -and (State).state -eq 'paused' -and $null -eq (State).next_change_utc }
 $cycle=(State).cycle
 Post 0x111 3
 WaitFor 'Reshuffle increments cycle' { (State).cycle -gt $cycle }
 Post 0x111 2
 WaitFor 'Resume schedules a fresh 30 minutes' { (State).state -eq 'playing' -and (Remaining) -gt 1790 -and (Remaining) -le 1801 }
 Config 3600
 Post ([WallCheck]::RegisterWindowMessage('rdWallpapers.Reload.v1'))
 WaitFor 'reload changes the deadline to one hour' { (Remaining) -gt 3590 -and (Remaining) -le 3601 }
 StopTray
 Seed 5
 Launch future
 WaitFor 'restored future deadline not advanced early' { (Remaining) -gt 0 -and (Remaining) -lt 8 -and (Ticks future) -eq 0 }
 WaitFor 'real timer expires once and schedules one hour' { (Ticks future) -eq 1 -and (Remaining) -gt 3590 } 9
 StopTray
 Seed -20000
 Launch overdue
 WaitFor 'overdue startup advances once and schedules one hour' { (Ticks overdue) -eq 1 -and (Remaining) -gt 3590 }
 StopTray
 if((Ticks overdue) -ne 1){throw 'Missed intervals replayed'}
 Write-Output 'PASS no replay of missed intervals'
}catch {Write-Output "FAIL: $_";$rc=1}
finally {
 if($script:proc -and !$script:proc.HasExited){$script:proc.Kill();[void]$script:proc.WaitForExit(3000);Write-Output 'Cleanup: stopped the test process'}
 foreach($name in 'first','future','overdue'){foreach($ext in 'out','err'){$log="$root\$name.$ext";if(Test-Path $log){Write-Output "${name}.${ext}: $(Get-Content $log -Tail 6 | Out-String)"}}}
}
exit $rc
