#define AppName "RemoteDesk Host"
#define AppVersion "0.1.0"
#define AppPublisher "RemoteDesk"
#define AppExeName "remotedesk-host.exe"
#define AppId "{{8CC9655F-43C5-4C8A-A02C-0B9DF946CC8A}"
#define BuildDir AddBackslash(SourcePath) + "..\build\Release"

[Setup]
AppId={#AppId}
AppName={#AppName}
AppVersion={#AppVersion}
AppPublisher={#AppPublisher}
DefaultDirName={localappdata}\Programs\RemoteDesk
DefaultGroupName={#AppName}
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64os
ArchitecturesInstallIn64BitMode=x64os
OutputDir=..\..\..\dist
OutputBaseFilename=RemoteDeskHost-Setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
UninstallDisplayIcon={app}\{#AppExeName}
CloseApplications=yes
RestartApplications=no

[Files]
Source: "{#BuildDir}\{#AppExeName}"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\RemoteDesk Host"; Filename: "{app}\{#AppExeName}"
Name: "{autodesktop}\RemoteDesk Host"; Filename: "{app}\{#AppExeName}"; Tasks: desktopicon

[Tasks]
Name: "desktopicon"; Description: "Tạo lối tắt ngoài Desktop"; GroupDescription: "Lối tắt:"

[Run]
Filename: "{app}\{#AppExeName}"; \
  Parameters: "--server {code:GetServerURL} --pair-code {code:GetPairCode}"; \
  Description: "Khởi chạy RemoteDesk Host và ghép máy"; \
  Flags: postinstall nowait skipifsilent

[Code]
var
  PairingPage: TInputQueryWizardPage;

procedure InitializeWizard;
begin
  PairingPage := CreateInputQueryPage(wpSelectDir,
    'Ghép máy với tài khoản RemoteDesk',
    'Nhập mã ghép máy dùng một lần',
    'Tạo mã trong tài khoản RemoteDesk trước khi tiếp tục. Mã có hiệu lực trong 10 phút.');
  PairingPage.Add('Signaling URL (WSS):', False);
  PairingPage.Values[0] := ExpandConstant('{param:SERVERURL|wss://remote.monmon.io.vn/ws}');
  PairingPage.Add('Mã ghép máy (8 chữ số):', False);
  PairingPage.Values[1] := ExpandConstant('{param:PAIRCODE|}');
end;

function NextButtonClick(CurPageID: Integer): Boolean;
var
  ServerURL, PairCode: String;
  I: Integer;
begin
  Result := True;
  if CurPageID <> PairingPage.ID then
    Exit;

  ServerURL := Trim(PairingPage.Values[0]);
  PairCode := Trim(PairingPage.Values[1]);
  if (Length(ServerURL) < 10) or (CompareText(Copy(ServerURL, 1, 6), 'wss://') <> 0) then
  begin
    MsgBox('Signaling URL phải bắt đầu bằng wss://.', mbError, MB_OK);
    Result := False;
    Exit;
  end;
  if (Pos('"', ServerURL) > 0) or (Pos(' ', ServerURL) > 0) then
  begin
    MsgBox('Signaling URL không được chứa dấu ngoặc kép hoặc khoảng trắng.', mbError, MB_OK);
    Result := False;
    Exit;
  end;
  if Length(PairCode) <> 8 then
  begin
    MsgBox('Mã ghép máy phải gồm đúng 8 chữ số.', mbError, MB_OK);
    Result := False;
    Exit;
  end;
  for I := 1 to Length(PairCode) do
  begin
    if (PairCode[I] < '0') or (PairCode[I] > '9') then
    begin
      MsgBox('Mã ghép máy chỉ được chứa chữ số.', mbError, MB_OK);
      Result := False;
      Exit;
    end;
  end;
end;

function GetServerURL(Param: String): String;
begin
  Result := Trim(PairingPage.Values[0]);
end;

function GetPairCode(Param: String): String;
begin
  Result := Trim(PairingPage.Values[1]);
end;
