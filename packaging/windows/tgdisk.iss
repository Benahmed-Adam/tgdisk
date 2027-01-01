; Installer for the current user. Built by build-installer.ps1, which defines Version, Programs, WinFsp and Notices.
[Setup]
AppId={{6B0F6E0C-5B0E-4C43-9B43-0E0B0C7D5A11}
AppName=tgdisk
AppVersion={#Version}
AppPublisher=Adam Benahmed
AppPublisherURL=https://github.com/Benahmed-Adam/tgdisk
DefaultDirName={localappdata}\Programs\tgdisk
DisableProgramGroupPage=yes
; Shows the notice required by the WinFsp licence.
DisableWelcomePage=no
LicenseFile=..\..\LICENSE
; Explorer does not see the disks of a program running as administrator. Only the WinFsp driver asks for these rights.
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; First version that ships the ICU library.
MinVersion=10.0.18362
ChangesEnvironment=yes
WizardStyle=modern
SolidCompression=yes
OutputBaseFilename=tgdisk-{#Version}-setup
UninstallDisplayIcon={app}\tgdisk.exe

[Messages]
WelcomeLabel2=This will install [name/ver] on your computer.%n%ntgdisk uses WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos, https://github.com/winfsp/winfsp. If it is missing, it is installed too, and Windows asks for administrator rights.

[Tasks]
Name: startup; Description: "Mount my disks when I sign in to Windows"
Name: path; Description: "Add tgdisk to the PATH, to use it from a terminal"

[Files]
Source: "{#Programs}\tgdisk.exe"; DestDir: "{app}"
Source: "{#Programs}\tgdiskd.exe"; DestDir: "{app}"
Source: "..\..\LICENSE"; DestDir: "{app}"
Source: "..\..\README.md"; DestDir: "{app}"
Source: "{#Notices}"; DestName: "THIRD-PARTY-NOTICES.txt"; DestDir: "{app}"
Source: "{#WinFsp}"; DestName: "winfsp.msi"; Flags: dontcopy

[Icons]
Name: "{userprograms}\tgdisk\Set up tgdisk"; Filename: "{app}\tgdisk.exe"; Parameters: "setup"
Name: "{userprograms}\tgdisk\Mount my disks"; Filename: "{app}\tgdisk.exe"; Parameters: "mount"
Name: "{userprograms}\tgdisk\Unmount my disks"; Filename: "{app}\tgdisk.exe"; Parameters: "unmount"
Name: "{userstartup}\tgdisk"; Filename: "{app}\tgdiskd.exe"; Tasks: startup

[Registry]
Root: HKCU; Subkey: "Environment"; ValueType: expandsz; ValueName: "Path"; ValueData: "{code:PathWithApp}"; Tasks: path

[Run]
Filename: "{app}\tgdisk.exe"; Parameters: "setup"; Description: "Set up tgdisk now: log in to Telegram and create a disk"; Flags: postinstall nowait skipifsilent

[UninstallRun]
Filename: "{app}\tgdisk.exe"; Parameters: "unmount"; Flags: runhidden; RunOnceId: "unmount"

[Code]
function WinFspInstalled: Boolean;
begin
  Result := RegValueExists(HKLM32, 'SOFTWARE\WinFsp', 'InstallDir');
end;

function UserPath: String;
begin
  Result := '';
  if RegValueExists(HKCU, 'Environment', 'Path') and not RegQueryStringValue(HKCU, 'Environment', 'Path', Result) then
    RaiseException('The PATH of the user cannot be read.');  { rather than overwriting it }
end;

{ The PATH of the user without our folder. Never touches the other entries. }
function PathWithoutApp: String;
var
  Folder: String;
  Position: Integer;
begin
  Folder := ';' + ExpandConstant('{app}') + ';';
  Result := ';' + UserPath + ';';
  Position := Pos(Lowercase(Folder), Lowercase(Result));
  if Position = 0 then
    Result := UserPath
  else begin
    Delete(Result, Position, Length(Folder) - 1);
    Result := Copy(Result, 2, Length(Result) - 2);
  end;
end;

function PathWithApp(Param: String): String;
begin
  Result := PathWithoutApp;
  if (Result <> '') and (Result[Length(Result)] <> ';') then Result := Result + ';';
  Result := Result + ExpandConstant('{app}');
end;

{ A mounted disk would keep the programs in use during an update. }
function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Code: Integer;
begin
  Result := '';
  if FileExists(ExpandConstant('{app}\tgdisk.exe')) then
    Exec(ExpandConstant('{app}\tgdisk.exe'), 'unmount', '', SW_HIDE, ewWaitUntilTerminated, Code);
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Code: Integer;
begin
  if (CurStep <> ssPostInstall) or WinFspInstalled then Exit;
  ExtractTemporaryFile('winfsp.msi');
  ShellExec('runas', 'msiexec.exe', '/i "' + ExpandConstant('{tmp}\winfsp.msi') + '" /qb', '', SW_SHOW, ewWaitUntilTerminated, Code);
  if not WinFspInstalled then
    SuppressibleMsgBox('WinFsp was not installed, and no disk can be mounted without it.' + #13#10 +
      'Run this installer again, or get WinFsp from https://github.com/winfsp/winfsp/releases/latest.', mbError, MB_OK, IDOK);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if (CurUninstallStep = usUninstall) and (PathWithoutApp <> UserPath) then
    RegWriteExpandStringValue(HKCU, 'Environment', 'Path', PathWithoutApp);
end;
