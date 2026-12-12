#define AppName "RemoteDesk Viewer"
#define AppVersion "0.1.0"
#define AppExeName "remotedesk-viewer.exe"
#define BuildDir AddBackslash(SourcePath) + "..\build\Release"

[Setup]
AppId={{5D1E7B3A-9C42-4E0B-A7F1-3B6C2D8E4F10}
AppName={#AppName}
AppVersion={#AppVersion}
AppPublisher=RemoteDesk
DefaultDirName={autopf}\RemoteDeskViewer
DefaultGroupName={#AppName}
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64os
ArchitecturesInstallIn64BitMode=x64os
OutputDir=..\..\..\dist
OutputBaseFilename=RemoteDeskViewer-Setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
UninstallDisplayIcon={app}\{#AppExeName}
SetupIconFile=..\..\assets\remotedesk.ico

[Files]
Source: "{#BuildDir}\{#AppExeName}"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\RemoteDesk Viewer"; Filename: "{app}\{#AppExeName}"
Name: "{autodesktop}\RemoteDesk Viewer"; Filename: "{app}\{#AppExeName}"; Tasks: desktopicon

[Tasks]
Name: "desktopicon"; Description: "Tạo biểu tượng ngoài Desktop"; Flags: unchecked

[Run]
Filename: "{app}\{#AppExeName}"; Description: "Mở RemoteDesk Viewer"; Flags: nowait postinstall skipifsilent
