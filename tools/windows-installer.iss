; SPDX-FileCopyrightText: MunkiCast contributors
; SPDX-License-Identifier: GPL-3.0-or-later
#ifndef StagePath
  #error StagePath must name a tested portable package
#endif
#ifndef AppVersion
  #error AppVersion must match the application version
#endif

[Setup]
AppId={{5A738E80-92B0-4A30-AFE9-CF3A37B72AA8}
AppName=MunkiCast
AppVersion={#AppVersion}
AppPublisher=MunkiCast contributors
DefaultDirName={localappdata}\Programs\MunkiCast
DefaultGroupName=MunkiCast
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.19041
LicenseFile={#StagePath}\LICENSE
OutputBaseFilename=munkicast-{#AppVersion}-windows-x64-setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
UninstallDisplayIcon={app}\munkicast-ui.exe
CloseApplications=yes
RestartApplications=no

[Tasks]
Name: desktopicon; Description: "Create a desktop shortcut"; Flags: unchecked

[Files]
Source: "{#StagePath}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\MunkiCast"; Filename: "{app}\munkicast-ui.exe"
Name: "{autodesktop}\MunkiCast"; Filename: "{app}\munkicast-ui.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\munkicast-ui.exe"; Description: "Launch MunkiCast"; Flags: nowait postinstall skipifsilent
