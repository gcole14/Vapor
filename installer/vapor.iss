; Vapor's installer, for Inno Setup 6. release.ps1 builds it.
;
; It installs for one person, in %LOCALAPPDATA%\Programs\Vapor, so Windows doesn't ask for an
; administrator and Vapor can update itself. An update is this same installer, run by Vapor with
; /VERYSILENT /RELAUNCH=1.

#ifndef AppVersion
  #error Give the version, such as /DAppVersion=0.6.0
#endif
#ifndef Exe
  #define Exe "..\dist\Vapor.exe"
#endif
#ifndef Runtime
  #error Give the folder that holds vcruntime140.dll, such as /DRuntime=C:\...\x64\Microsoft.VC143.CRT
#endif

[Setup]
AppId={{B0C8B7E4-6E0B-4D63-9B0F-0C1B6E5B7A52}
AppName=Vapor
AppVersion={#AppVersion}
AppVerName=Vapor {#AppVersion}
AppPublisher=Vapor
AppPublisherURL=https://github.com/gcole14/Vapor
AppSupportURL=https://github.com/gcole14/Vapor/issues
AppUpdatesURL=https://github.com/gcole14/Vapor/releases
VersionInfoVersion={#AppVersion}
DefaultDirName={localappdata}\Programs\Vapor
DisableProgramGroupPage=yes
DisableDirPage=auto
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17763
OutputDir=..\dist
OutputBaseFilename=Vapor-Setup
SetupIconFile=..\assets\vapor.ico
UninstallDisplayIcon={app}\Vapor.exe
UninstallDisplayName=Vapor
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
; The code below closes Vapor. Windows' own way would only hide it in the tray.
CloseApplications=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "{#Exe}"; DestDir: "{app}"; DestName: "Vapor.exe"; Flags: ignoreversion
; Vapor needs these, and not every PC has them.
Source: "{#Runtime}\vcruntime140.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#Runtime}\vcruntime140_1.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\assets\fonts\OFL.txt"; DestDir: "{app}\licenses"; DestName: "Inter.txt"; Flags: ignoreversion
Source: "..\host\webview2\LICENSE.txt"; DestDir: "{app}\licenses"; DestName: "WebView2.txt"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\Vapor"; Filename: "{app}\Vapor.exe"
Name: "{autodesktop}\Vapor"; Filename: "{app}\Vapor.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\Vapor.exe"; Description: "{cm:LaunchProgram,Vapor}"; Flags: nowait postinstall skipifsilent

[Code]
const
  WM_CLOSE = $0010;
  RunKey = 'Software\Microsoft\Windows\CurrentVersion\Run';

var
  Folder: String;

{ Vapor names its hidden tray window and its mutex after its own path. }
function OwnName: String;
begin
  Result := AnsiLowercase(ExpandConstant('{app}\Vapor.exe'));
  StringChangeEx(Result, '\', '/', True);
end;

{ Asks the Vapor in this folder to close and waits for it. True once it isn't running. }
function VaporClosed: Boolean;
var
  Tray: HWND;
  Tries: Integer;
  Mutex: String;
begin
  Mutex := 'Local\Vapor-' + OwnName;
  { A comma would start another name. }
  StringChangeEx(Mutex, ',', '\,', True);
  for Tries := 1 to 80 do
  begin
    if not CheckForMutexes(Mutex) then
    begin
      Result := True;
      exit;
    end;
    Tray := FindWindowByWindowName(OwnName);
    if (Tray <> 0) and (Tries mod 8 = 1) then PostMessage(Tray, WM_CLOSE, 0, 0);
    Sleep(250);
  end;
  Result := False;
end;

function Relaunch: Boolean;
begin
  Result := ExpandConstant('{param:RELAUNCH|0}') = '1';
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Folder := ExpandConstant('{app}');
  if VaporClosed then Result := '' else Result := 'Vapor is still running. Close it, and then try again.';
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Old: String;
begin
  if CurStep <> ssPostInstall then exit;
  { Someone who already starts Vapor with Windows, from any folder, gets this copy from now on. }
  if RegQueryStringValue(HKCU, RunKey, 'Vapor', Old) then
    RegWriteStringValue(HKCU, RunKey, 'Vapor', '"' + ExpandConstant('{app}\Vapor.exe') + '"');
end;

{ An update that didn't work still brings back the Vapor it closed. }
procedure DeinitializeSetup;
var
  Exe: String;
  Code: Integer;
begin
  if not Relaunch then exit;
  try
    if Folder = '' then Folder := ExpandConstant('{localappdata}\Programs\Vapor');
    Exe := Folder + '\Vapor.exe';
    if FileExists(Exe) then Exec(Exe, '', ExtractFileDir(Exe), SW_SHOWNORMAL, ewNoWait, Code);
  except
  end;
end;

function InitializeUninstall: Boolean;
begin
  Result := VaporClosed;
  if not Result then
    SuppressibleMsgBox('Vapor is still running. Close it, and then try again.', mbError, MB_OK, IDOK);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Old: String;
begin
  if CurUninstallStep <> usPostUninstall then exit;
  if RegQueryStringValue(HKCU, RunKey, 'Vapor', Old) and (Lowercase(Old) = '"' + Lowercase(ExpandConstant('{app}\Vapor.exe')) + '"') then
    RegDeleteValue(HKCU, RunKey, 'Vapor');
  if not DirExists(ExpandConstant('{localappdata}\Vapor')) then exit;
  if SuppressibleMsgBox('Also remove your Vapor settings, collections and Steam sign-in from this PC?', mbConfirmation, MB_YESNO or MB_DEFBUTTON2, IDNO) = IDYES then
    DelTree(ExpandConstant('{localappdata}\Vapor'), True, True, True);
end;
