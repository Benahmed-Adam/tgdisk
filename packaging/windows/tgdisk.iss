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
UninstallDisplayIcon={app}\tgdiskw.exe
SetupIconFile=..\..\apps\tgdiskw\tgdisk.ico

[Messages]
WelcomeLabel2=This will install [name/ver] on your computer.%n%ntgdisk uses WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos, https://github.com/winfsp/winfsp. If it is missing, it is installed too, and Windows asks for administrator rights.

[Tasks]
Name: startup; Description: "Start tgdisk and mount my disks when I sign in to Windows"
Name: path; Description: "Add tgdisk to the PATH, to use it from a terminal"

[Files]
Source: "{#Programs}\tgdisk.exe"; DestDir: "{app}"
Source: "{#Programs}\tgdiskd.exe"; DestDir: "{app}"
Source: "{#Programs}\tgdiskw.exe"; DestDir: "{app}"
Source: "..\..\LICENSE"; DestDir: "{app}"
Source: "..\..\README.md"; DestDir: "{app}"
Source: "{#Notices}"; DestName: "THIRD-PARTY-NOTICES.txt"; DestDir: "{app}"
Source: "{#WinFsp}"; DestName: "winfsp.msi"; Flags: dontcopy

[Icons]
Name: "{userprograms}\tgdisk\tgdisk"; Filename: "{app}\tgdiskw.exe"
Name: "{userprograms}\tgdisk\Uninstall tgdisk"; Filename: "{uninstallexe}"
Name: "{userstartup}\tgdisk"; Filename: "{app}\tgdiskw.exe"; Parameters: "--startup"; Tasks: startup

; Shortcuts of version 0.2.0, which the window replaces.
[InstallDelete]
Type: files; Name: "{userprograms}\tgdisk\Set up tgdisk.lnk"
Type: files; Name: "{userprograms}\tgdisk\Mount my disks.lnk"
Type: files; Name: "{userprograms}\tgdisk\Unmount my disks.lnk"

[Registry]
Root: HKCU; Subkey: "Environment"; ValueType: expandsz; ValueName: "Path"; ValueData: "{code:PathWithApp}"; Tasks: path

[Run]
Filename: "{app}\tgdiskw.exe"; Description: "Open tgdisk"; Flags: postinstall nowait skipifsilent

[UninstallRun]
Filename: "{app}\tgdiskw.exe"; Parameters: "--quit"; RunOnceId: "quit"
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

{ The icon and a mounted disk would keep the programs in use during an update. }
function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Code: Integer;
begin
  Result := '';
  if FileExists(ExpandConstant('{app}\tgdiskw.exe')) then
    Exec(ExpandConstant('{app}\tgdiskw.exe'), '--quit', '', SW_HIDE, ewWaitUntilTerminated, Code);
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

{ Files that exist nowhere else: waiting to be sent, or set aside after the loss of an index. }
function UnsentFiles: Integer;
var
  Disks, Folder: String;
  Disk, Staging, Item: TFindRec;
begin
  Result := 0;
  Disks := ExpandConstant('{localappdata}\tgdisk\data\disks\');
  if FindFirst(Disks + '*', Disk) then
  try
    repeat
      if (Disk.Name <> '.') and (Disk.Name <> '..') and FindFirst(Disks + Disk.Name + '\staging*', Staging) then
      try
        repeat
          Folder := Disks + Disk.Name + '\' + Staging.Name;
          if FindFirst(Folder + '\*', Item) then
          try
            repeat
              if (Item.Attributes and FILE_ATTRIBUTE_DIRECTORY) = 0 then Result := Result + 1;
            until not FindNext(Item);
          finally
            FindClose(Item);
          end;
        until not FindNext(Staging);
      finally
        FindClose(Staging);
      end;
    until not FindNext(Disk);
  finally
    FindClose(Disk);
  end;
end;

var
  DeleteData: Boolean;

{ "No" is the answer of a silent uninstallation, unless it was started with /DELETEDATA. }
procedure AskDeleteData;
var
  Question: String;
  Unsent, I: Integer;
begin
  for I := 1 to ParamCount do
    if CompareText(ParamStr(I), '/DELETEDATA') = 0 then DeleteData := True;
  if DeleteData then Exit;
  Question := 'Also delete the settings and the Telegram session from this computer?' + #13#10#13#10 +
    'The files already on Telegram stay there. Choose No if you plan to install tgdisk again.';
  Unsent := UnsentFiles;
  if Unsent > 0 then
    Question := Question + #13#10#13#10 + 'WARNING: files not sent to Telegram yet: ' + IntToStr(Unsent) +
      '. Yes deletes them for good. To keep them, choose No: they leave once tgdisk is installed again and the disks are mounted.';
  DeleteData := SuppressibleMsgBox(Question, mbConfirmation, MB_YESNO or MB_DEFBUTTON2, IDNO) = IDYES;
end;

{ Only the default folders: a "data_dir" or "cache_dir" chosen in the settings may hold something else. }
procedure DeleteFolder(Folder: String);
begin
  Folder := ExpandConstant(Folder);
  if DirExists(Folder) and not DelTree(Folder, True, True, True) then
    SuppressibleMsgBox('Some files could not be deleted. You can delete this folder yourself:' + #13#10 + Folder, mbError, MB_OK, IDOK);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usUninstall then begin
    if PathWithoutApp <> UserPath then RegWriteExpandStringValue(HKCU, 'Environment', 'Path', PathWithoutApp);
    AskDeleteData;
  end;
  { The disks are unmounted by then. }
  if CurUninstallStep = usPostUninstall then
    if DeleteData then begin
      DeleteFolder('{localappdata}\tgdisk');
      DeleteFolder('{userappdata}\tgdisk');
    end else
      DeleteFolder('{localappdata}\tgdisk\cache');
end;
