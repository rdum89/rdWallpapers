; rdWallpapers installer. Build with installer\build.ps1, which compiles both programs first.
;
; - Installs for the person running it, in %LOCALAPPDATA%\Programs\rdWallpapers\, with no administrator prompt. Settings in data\ are private to that Windows account.
; - "Start with Windows" adds the HKCU Run value; the settings window keeps it in step.
; - Uninstall closes rdWallpapers, puts back the recorded wallpaper, and asks whether to keep data\.

#define AppVersion "1.1.0"

[Setup]
AppId={{3D9A51C4-8E27-4B0F-A6C3-5F7E19B2D860}
AppName=rdWallpapers
AppVersion={#AppVersion}
AppPublisher=rdWallpapers
VersionInfoVersion={#AppVersion}.0
VersionInfoTextVersion={#AppVersion}
VersionInfoProductName=rdWallpapers
VersionInfoProductVersion={#AppVersion}.0
VersionInfoProductTextVersion={#AppVersion}
VersionInfoCompany=rdWallpapers
VersionInfoDescription=rdWallpapers Setup
VersionInfoCopyright=Copyright (C) 2026 rdWallpapers
DefaultDirName={localappdata}\Programs\rdWallpapers
UsePreviousAppDir=no
DisableDirPage=yes
DefaultGroupName=rdWallpapers
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17763
OutputDir=Output
OutputBaseFilename=rdWallpapers-Setup-{#AppVersion}
SetupIconFile=..\ui\src-tauri\icons\icon.ico
UninstallDisplayIcon={app}\rdwallpapers-ui.exe
UninstallDisplayName=rdWallpapers
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
CloseApplications=no

[Tasks]
Name: "startup"; Description: "Start rdWallpapers with Windows"
Name: "desktopicon"; Description: "Create a desktop shortcut for rdWallpapers"; Flags: unchecked

[Files]
Source: "..\build\release\Release\rdwallpapers.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\ui\src-tauri\target\release\rdwallpapers-ui.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "wallpapers\*"; DestDir: "{app}\wallpapers"; Flags: ignoreversion
Source: "THIRD-PARTY-NOTICES.txt"; DestDir: "{app}"; Flags: ignoreversion

[InstallDelete]
; 1.0.0 and 1.0.1 came with this wallpaper. Nothing else in the folder is touched.
Type: files; Name: "{app}\wallpapers\Aquarium.mp4"

[Dirs]
Name: "{app}\data"

[Icons]
Name: "{group}\rdWallpapers"; Filename: "{app}\rdwallpapers-ui.exe"; Comment: "rdWallpapers wallpaper slideshow"
Name: "{autodesktop}\rdWallpapers"; Filename: "{app}\rdwallpapers-ui.exe"; Tasks: desktopicon

[Registry]
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "rdWallpapers"; ValueData: """{app}\rdwallpapers.exe"""; Tasks: startup; Check: ShouldRegisterStartup
Root: HKCU; Subkey: "Software\Classes\DesktopBackground\Shell\rdWallpapersNext"; ValueType: string; ValueData: "Next rdWallpapers picture"; Flags: uninsdeletekey
Root: HKCU; Subkey: "Software\Classes\DesktopBackground\Shell\rdWallpapersNext"; ValueType: string; ValueName: "Icon"; ValueData: "{app}\rdwallpapers.exe,0"
Root: HKCU; Subkey: "Software\Classes\DesktopBackground\Shell\rdWallpapersNext"; ValueType: string; ValueName: "Position"; ValueData: "Bottom"
Root: HKCU; Subkey: "Software\Classes\DesktopBackground\Shell\rdWallpapersNext"; ValueType: string; ValueName: "SeparatorBefore"; ValueData: ""
Root: HKCU; Subkey: "Software\Classes\DesktopBackground\Shell\rdWallpapersNext"; ValueType: string; ValueName: "SeparatorAfter"; ValueData: ""
Root: HKCU; Subkey: "Software\Classes\DesktopBackground\Shell\rdWallpapersNext"; ValueType: dword; ValueName: "CommandFlags"; ValueData: "$60"
Root: HKCU; Subkey: "Software\Classes\DesktopBackground\Shell\rdWallpapersNext\command"; ValueType: string; ValueData: """{app}\rdwallpapers.exe"" --next"

[Run]
; Post-install launch. rdwallpapers-ui.exe starts rdwallpapers itself if it is not already running (checks the daemon mutex first).
Filename: "{app}\rdwallpapers-ui.exe"; Description: "Open rdWallpapers"; Flags: postinstall nowait skipifsilent

[Code]
const
  WebView2RegKey64 = 'SOFTWARE\WOW6432Node\Microsoft\EdgeUpdate\Clients\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}';
  WebView2RegKeyUser = 'Software\Microsoft\EdgeUpdate\Clients\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}';

var
  // Set before any file is copied: afterwards a first installation would look like an upgrade.
  Upgrading: Boolean;

function HasWebView2(): Boolean;
var
  Ver: String;
begin
  Result :=
    (RegQueryStringValue(HKLM, WebView2RegKey64, 'pv', Ver) and (Ver <> '') and (Ver <> '0.0.0.0')) or
    (RegQueryStringValue(HKCU, WebView2RegKeyUser, 'pv', Ver) and (Ver <> '') and (Ver <> '0.0.0.0'));
end;

function InitializeSetup(): Boolean;
var
  Code: Integer;
begin
  Result := True;
  if not HasWebView2() then
  begin
    // Microsoft's own link to the small WebView2 installer. rdWallpapers can be installed first.
    if SuppressibleMsgBox(
      'rdWallpapers needs a free Microsoft component called WebView2 to show its window, and it is not on this PC.' + #13#10 + #13#10 +
      'Download it from Microsoft now? Run the downloaded file, then carry on here.',
      mbConfirmation, MB_YESNO, IDNO) = IDYES then
      ShellExec('open', 'https://go.microsoft.com/fwlink/p/?LinkId=2124703', '', '', SW_SHOWNORMAL, ewNoWait, Code);
  end;
end;

function ShouldRegisterStartup(): Boolean;
begin
  // On silent upgrades, preserve the existing Run value instead of re-enabling startup.
  if WizardSilent() and Upgrading then
    Result := RegValueExists(HKEY_CURRENT_USER, 'Software\Microsoft\Windows\CurrentVersion\Run', 'rdWallpapers')
  else
    Result := True;
end;

procedure CurPageChanged(CurPageID: Integer);
begin
  // On upgrade, sync the "Start rdWallpapers with Windows" task to the live Run key so upgrades do not
  // re-enable startup after the user turned it off in rdWallpapers Settings.
  if (CurPageID = wpSelectTasks) and
     FileExists(ExpandConstant('{app}\rdwallpapers.exe')) and
     (not RegValueExists(HKEY_CURRENT_USER, 'Software\Microsoft\Windows\CurrentVersion\Run', 'rdWallpapers')) and
     (WizardForm.TasksList.Items.Count > 0) then
  begin
    WizardForm.TasksList.Checked[0] := False;
  end;
end;

// Asks a running program to close (taskkill without /f sends WM_CLOSE) and waits until its mutex is gone.
// The mutexes belong to this sign-in, so a copy that someone else on the PC is running does not matter.
function CloseProcess(const ImageName, MutexName: String; MaxWaitSteps: Integer): Boolean;
var
  Code, I: Integer;
begin
  if not CheckForMutexes(MutexName) then
  begin
    Result := True;
    Exit;
  end;
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/im ' + ImageName, '', SW_HIDE, ewWaitUntilTerminated, Code);
  I := 0;
  while (I < MaxWaitSteps) and CheckForMutexes(MutexName) do
  begin
    Sleep(250);
    I := I + 1;
  end;
  Result := not CheckForMutexes(MutexName);
  Sleep(500);  // the program ends a moment after it lets go of the mutex
end;

function CloseApp(): Boolean;
var
  UiClosed, DaemonClosed: Boolean;
begin
  UiClosed := CloseProcess('rdwallpapers-ui.exe', 'Local\rdWallpapers.Settings.v1', 20);
  DaemonClosed := CloseProcess('rdwallpapers.exe', 'Local\rdWallpapers.DeckWriter.v1', 40);
  Result := UiClosed and DaemonClosed;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Upgrading := FileExists(ExpandConstant('{app}\rdwallpapers.exe'));
  if not CloseApp() then
    Result := 'rdWallpapers is still running. Close the rdWallpapers window and exit rdWallpapers from its tray icon, then try again.'
  else
    Result := '';
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep <> ssPostInstall then Exit;
  // If user unchecked "Start rdWallpapers with Windows" on an interactive upgrade, remove any existing Run entry.
  if (not WizardSilent()) and (not WizardIsTaskSelected('startup')) then
    RegDeleteValue(HKEY_CURRENT_USER, 'Software\Microsoft\Windows\CurrentVersion\Run', 'rdWallpapers');
end;

function InitializeUninstall(): Boolean;
begin
  Result := CloseApp();
  if not Result then
  begin
    SuppressibleMsgBox(
      'rdWallpapers is still running. Close the rdWallpapers window and exit rdWallpapers from its tray icon, then try uninstalling again.',
      mbError, MB_OK, IDOK);
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Code: Integer;
  Backup: String;
  CanRemoveData: Boolean;
begin
  if CurUninstallStep <> usUninstall then Exit;
  CanRemoveData := CloseApp();
  if not CanRemoveData then
  begin
    SuppressibleMsgBox(
      'rdWallpapers is still running. Original wallpaper restoration and full cleanup may be incomplete.',
      mbError, MB_OK, IDOK);
  end;
  // Put back the wallpaper that was there before rdWallpapers first changed it.
  Backup := ExpandConstant('{app}\data\wallpaper_backup.json');
  if CanRemoveData and FileExists(Backup) then
  begin
    // rdwallpapers removes the backup only after restoring the wallpapers and fit.
    Exec(ExpandConstant('{app}\rdwallpapers.exe'), '--restore', ExpandConstant('{app}'), SW_HIDE,
         ewWaitUntilTerminated, Code);
    CanRemoveData := not FileExists(Backup);
    if not CanRemoveData then
    begin
      SuppressibleMsgBox(
        'Your old wallpaper could not be put back. You can choose another one in Windows Settings. The rdWallpapers settings folder will be kept.',
        mbError, MB_OK, IDOK);
    end;
  end;
  RegDeleteValue(HKEY_CURRENT_USER, 'Software\Microsoft\Windows\CurrentVersion\Run', 'rdWallpapers');
  if CanRemoveData and (SuppressibleMsgBox('Keep your rdWallpapers settings and picture cache (the data folder)?',
                        mbConfirmation, MB_YESNO, IDYES) = IDNO) then
  begin
    // data\previous can hold the picture that was just put back on the desktop, so it stays.
    if DirExists(ExpandConstant('{app}\data\previous')) then
    begin
      DelTree(ExpandConstant('{app}\data\cache'), True, True, True);
      DelTree(ExpandConstant('{app}\data\webview'), True, True, True);
      DelTree(ExpandConstant('{app}\data\*'), False, True, False);
    end
    else
      DelTree(ExpandConstant('{app}\data'), True, True, True);
  end;
end;
