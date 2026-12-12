#define AppName "RemoteDesk Host"
#define AppVersion "0.1.0"
#define AppPublisher "RemoteDesk"
#define AppExeName "remotedesk-host.exe"
#define ServiceExeName "remotedesk-service.exe"
#define AppId "{{8CC9655F-43C5-4C8A-A02C-0B9DF946CC8A}"
#define BuildDir AddBackslash(SourcePath) + "..\build\Release"

[Setup]
AppId={#AppId}
AppName={#AppName}
AppVersion={#AppVersion}
AppPublisher={#AppPublisher}
DefaultDirName={autopf}\RemoteDesk
UsePreviousAppDir=no
DefaultGroupName={#AppName}
DisableProgramGroupPage=no
PrivilegesRequired=admin
ArchitecturesAllowed=x64os
ArchitecturesInstallIn64BitMode=x64os
OutputDir=..\..\..\dist
OutputBaseFilename=RemoteDeskHost-Setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
UninstallDisplayIcon={app}\{#AppExeName}
SetupIconFile=..\..\assets\remotedesk.ico
CloseApplications=yes
RestartApplications=no

[Dirs]
Name: "{commonappdata}\RemoteDesk"

[Files]
Source: "{#BuildDir}\{#AppExeName}"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\{#ServiceExeName}"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{autodesktop}\Liên kết tài khoản RemoteDesk"; Filename: "{app}\{#AppExeName}"; Parameters: "--server ""{code:GetServerURL}"" --link"; Flags: runminimized
Name: "{group}\Liên kết tài khoản RemoteDesk"; Filename: "{app}\{#AppExeName}"; Parameters: "--server ""{code:GetServerURL}"" --link"; Flags: runminimized

[Run]
Filename: "{app}\{#AppExeName}"; Parameters: "--server ""{code:GetServerURL}"" --link"; Description: "Liên kết máy này với tài khoản RemoteDesk ngay (cửa sổ đăng nhập)"; Flags: postinstall nowait skipifsilent

[UninstallDelete]
Type: files; Name: "{commonappdata}\RemoteDesk\service.ini"

[Code]
const
  SC_MANAGER_CONNECT = $0001;
  SERVICE_QUERY_STATUS = $0004;
  SERVICE_STOP = $0020;
  SERVICE_CONTROL_STOP = 1;
  SERVICE_STOPPED = 1;
  SERVICE_STOP_PENDING = 3;
  ERROR_SERVICE_DOES_NOT_EXIST = 1060;

type
  TServiceStatus = record
    dwServiceType: DWORD;
    dwCurrentState: DWORD;
    dwControlsAccepted: DWORD;
    dwWin32ExitCode: DWORD;
    dwServiceSpecificExitCode: DWORD;
    dwCheckPoint: DWORD;
    dwWaitHint: DWORD;
  end;

var
  PairingPage: TInputQueryWizardPage;

function OpenSCManager(lpMachineName, lpDatabaseName: String; dwDesiredAccess: DWORD): THandle;
  external 'OpenSCManagerW@advapi32.dll stdcall';
function OpenService(hSCManager: THandle; lpServiceName: String; dwDesiredAccess: DWORD): THandle;
  external 'OpenServiceW@advapi32.dll stdcall';
function QueryServiceStatus(hService: THandle; var lpServiceStatus: TServiceStatus): Boolean;
  external 'QueryServiceStatus@advapi32.dll stdcall';
function ControlService(hService: THandle; dwControl: DWORD; var lpServiceStatus: TServiceStatus): Boolean;
  external 'ControlService@advapi32.dll stdcall';
function CloseServiceHandle(hSCObject: THandle): Boolean;
  external 'CloseServiceHandle@advapi32.dll stdcall';
function GetLastError(): DWORD;
  external 'GetLastError@kernel32.dll stdcall';

function StopHostService(): Boolean;
var
  Manager, Service: THandle;
  Status: TServiceStatus;
  I: Integer;
begin
  Result := True;
  Manager := OpenSCManager('', '', SC_MANAGER_CONNECT);
  if Manager = 0 then
  begin
    Result := False;
    Exit;
  end;
  Service := OpenService(Manager, 'RemoteDeskHost', SERVICE_QUERY_STATUS or SERVICE_STOP);
  if Service = 0 then
  begin
    Result := GetLastError() = ERROR_SERVICE_DOES_NOT_EXIST;
    CloseServiceHandle(Manager);
    Exit;
  end;

  if not QueryServiceStatus(Service, Status) then
  begin
    Result := False;
  end
  else if Status.dwCurrentState <> SERVICE_STOPPED then
  begin
    if (Status.dwCurrentState <> SERVICE_STOP_PENDING) and
       (not ControlService(Service, SERVICE_CONTROL_STOP, Status)) then
      Result := False;
    if Result then
    begin
      Result := False;
      for I := 1 to 60 do
      begin
        Sleep(500);
        if not QueryServiceStatus(Service, Status) then Break;
        if Status.dwCurrentState = SERVICE_STOPPED then
        begin
          Result := True;
          Break;
        end;
      end;
    end;
  end;
  CloseServiceHandle(Service);
  CloseServiceHandle(Manager);
end;

function RunSc(const Parameters: String): Boolean;
var
  ExitCode: Integer;
begin
  ExitCode := -1;
  Result := Exec(ExpandConstant('{sys}\sc.exe'), Parameters, '', SW_HIDE,
                 ewWaitUntilTerminated, ExitCode) and (ExitCode = 0);
end;

function SetRemoteDeskDataAcl(AllowSetupWrite: Boolean): Boolean;
var
  ExitCode: Integer;
  Parameters: String;
begin
  if AllowSetupWrite then
    Parameters := '"' + ExpandConstant('{commonappdata}\RemoteDesk') +
      '" /inheritance:r /grant:r "*S-1-5-18:(OI)(CI)F" "*S-1-5-32-544:(OI)(CI)F" "*S-1-5-32-545:(OI)(CI)M"'
  else
    Parameters := '"' + ExpandConstant('{commonappdata}\RemoteDesk') +
      '" /inheritance:r /remove:g *S-1-5-32-545 /grant:r "*S-1-5-18:(OI)(CI)F" "*S-1-5-32-544:(OI)(CI)F"';
  ExitCode := -1;
  Result := Exec(ExpandConstant('{sys}\icacls.exe'), Parameters, '', SW_HIDE,
                 ewWaitUntilTerminated, ExitCode) and (ExitCode = 0);
end;

function SetRemoteDeskConfigAcl(ConfigPath: String; AllowSetupWrite: Boolean): Boolean;
var
  ExitCode: Integer;
  Parameters: String;
begin
  if AllowSetupWrite then
    Parameters := '"' + ConfigPath +
      '" /inheritance:r /grant:r "*S-1-5-18:F" "*S-1-5-32-544:F" "*S-1-5-32-545:M"'
  else
    Parameters := '"' + ConfigPath +
      '" /inheritance:r /remove:g *S-1-5-32-545 /grant:r "*S-1-5-18:F" "*S-1-5-32-544:F"';
  ExitCode := -1;
  Result := Exec(ExpandConstant('{sys}\icacls.exe'), Parameters, '', SW_HIDE,
                 ewWaitUntilTerminated, ExitCode) and (ExitCode = 0);
end;

function InstallOrUpdateService(): Boolean;
var
  ServicePath, Parameters: String;
begin
  ServicePath := ExpandConstant('{app}\{#ServiceExeName}');
  Parameters := 'create RemoteDeskHost binPath= "' + ServicePath +
                '" start= auto obj= LocalSystem DisplayName= "RemoteDesk Host Service"';
  Result := RunSc(Parameters);
  if not Result then
  begin
    Parameters := 'config RemoteDeskHost binPath= "' + ServicePath +
                  '" start= auto obj= LocalSystem DisplayName= "RemoteDesk Host Service"';
    Result := RunSc(Parameters);
  end;
  if not Result then Exit;

  Result := RunSc('failure RemoteDeskHost reset= 86400 actions= restart/5000/restart/5000/restart/5000');
  if not Result then Exit;
  Result := RunSc('start RemoteDeskHost');
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Result := '';
  if not StopHostService() then
    Result := 'Không thể dừng RemoteDesk Host Service. Hãy thử khởi động lại máy rồi chạy bộ cài lại.';
end;

procedure InitializeWizard;
var
  ConfigPath, ExistingServer: String;
begin
  PairingPage := CreateInputQueryPage(wpSelectDir,
    'Cài RemoteDesk Host chạy nền',
    'Nhập địa chỉ máy chủ (mã ghép 8 số là tùy chọn)',
    'Host sẽ chạy như Windows Service và tự khởi động cùng máy tính. Bạn có thể bỏ trống mã ghép: cuối bước cài sẽ hiện cửa sổ đăng nhập tài khoản (cũng có biểu tượng "Liên kết tài khoản RemoteDesk" ngoài Desktop và Start Menu).');
  ConfigPath := ExpandConstant('{commonappdata}\RemoteDesk\service.ini');
  ExistingServer := GetIniString('Host', 'Server', '', ConfigPath);
  PairingPage.Add('Signaling URL (WSS):', False);
  if ExistingServer <> '' then
    PairingPage.Values[0] := ExistingServer
  else
    PairingPage.Values[0] := ExpandConstant('{param:SERVERURL|wss://remote.monmon.io.vn/ws}');
  PairingPage.Add('Mã ghép máy (8 chữ số, tùy chọn — có thể bỏ trống):', False);
  PairingPage.Values[1] := ExpandConstant('{param:PAIRCODE|}');
end;

function NextButtonClick(CurPageID: Integer): Boolean;
var
  ServerURL, PairCode: String;
  I: Integer;
begin
  Result := True;
  if CurPageID <> PairingPage.ID then Exit;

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
  if (PairCode <> '') and (Length(PairCode) <> 8) then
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

procedure CurStepChanged(CurStep: TSetupStep);
var
  WriteError: DWORD;
  ConfigPath, ConfigText: String;
begin
  if CurStep <> ssPostInstall then Exit;

  if not ForceDirectories(ExpandConstant('{commonappdata}\RemoteDesk')) then
    RaiseException('Không thể tạo thư mục cấu hình RemoteDesk trong ProgramData.');

  if not SetRemoteDeskDataAcl(True) then
    RaiseException('Không thể cấp quyền ghi tạm cấu hình RemoteDesk trong ProgramData.');

  ConfigPath := ExpandConstant('{commonappdata}\RemoteDesk\service.ini');
  if FileExists(ConfigPath) and not SetRemoteDeskConfigAcl(ConfigPath, True) then
    RaiseException('Không thể cấp quyền ghi tạm cho service.ini.');
  ConfigText := '[Host]' + #13#10 +
                'Server=' + Trim(PairingPage.Values[0]) + #13#10 +
                'PairCode=' + Trim(PairingPage.Values[1]) + #13#10;
  if not SaveStringToFile(ConfigPath, ConfigText, False) then
  begin
    WriteError := GetLastError();
    SetRemoteDeskDataAcl(False);
    RaiseException('Không thể ghi cấu hình RemoteDesk trong ProgramData (Windows error ' +
                   IntToStr(WriteError) + ').');
  end;
  if not SetRemoteDeskConfigAcl(ConfigPath, False) then
    RaiseException('Không thể bảo vệ quyền truy cập service.ini.');
  if not SetRemoteDeskDataAcl(False) then
    RaiseException('Không thể khóa quyền cấu hình RemoteDesk trong ProgramData.');

  if not InstallOrUpdateService() then
    RaiseException('Không thể cài hoặc khởi động RemoteDesk Host Service.');
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  ExitCode: Integer;
begin
  if CurUninstallStep <> usUninstall then Exit;
  if not StopHostService() then
  begin
    MsgBox('Không thể dừng RemoteDesk Host Service. Hãy khởi động lại máy rồi thử gỡ cài đặt lại.',
           mbError, MB_OK);
    Abort;
  end;
  ExitCode := -1;
  if not Exec(ExpandConstant('{sys}\sc.exe'), 'delete RemoteDeskHost', '',
              SW_HIDE, ewWaitUntilTerminated, ExitCode) then
  begin
    MsgBox('Không thể xóa RemoteDesk Host Service khỏi Windows.', mbError, MB_OK);
    Abort;
  end;
  if (ExitCode <> 0) and (ExitCode <> ERROR_SERVICE_DOES_NOT_EXIST) then
  begin
    MsgBox('Không thể xóa RemoteDesk Host Service khỏi Windows.', mbError, MB_OK);
    Abort;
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
