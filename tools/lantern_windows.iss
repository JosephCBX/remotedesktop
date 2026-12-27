#ifndef LanternVersion
  #error LanternVersion is required
#endif
#ifndef LanternPayload
  #error LanternPayload is required
#endif

[Setup]
AppId=Lantern.Stream
AppName=Lantern
AppVersion={#LanternVersion}
VersionInfoVersion={#LanternVersion}
AppPublisher=Lantern
DefaultDirName={localappdata}\Programs\Lantern
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
UninstallDisplayIcon={app}\lantern-ui.exe
SetupIconFile=..\src\lantern.ico
OutputBaseFilename=Lantern-Windows-x64-Setup
WizardStyle=modern
Compression=lzma2
SolidCompression=yes
CloseApplications=yes
RestartApplications=no

[Files]
Source: "{#LanternPayload}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{userprograms}\Lantern"; Filename: "{app}\lantern-ui.exe"; WorkingDir: "{app}"; AppUserModelID: "Lantern.Stream"

[Run]
Filename: "{app}\lantern-ui.exe"; Description: "Launch Lantern"; Flags: nowait postinstall skipifsilent

[Code]
const
  RunKey = 'Software\Microsoft\Windows\CurrentVersion\Run';
  RunValue = 'Lantern LAN Host';

function InstalledLauncher: String;
begin
  Result := '"' + ExpandConstant('{app}\lantern-ui.exe') + '"';
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Previous: String;
begin
  if (CurStep = ssPostInstall) and RegQueryStringValue(HKCU, RunKey, RunValue, Previous) and
     (CompareText(ExtractFileName(RemoveQuotes(Previous)), 'lantern-ui.exe') = 0) then
    RegWriteStringValue(HKCU, RunKey, RunValue, InstalledLauncher);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Previous: String;
begin
  if (CurUninstallStep = usUninstall) and RegQueryStringValue(HKCU, RunKey, RunValue, Previous) and
     (CompareText(RemoveQuotes(Previous), RemoveQuotes(InstalledLauncher)) = 0) then
    RegDeleteValue(HKCU, RunKey, RunValue);
end;
