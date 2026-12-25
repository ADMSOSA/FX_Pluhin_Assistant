[Setup]
AppId={{8F3A1C52-7B64-4E0D-9A2E-5C1D7F0B3E91}
AppName=HuecoFX
AppVersion={#Version}
DefaultDirName={commoncf64}\VST3\HuecoFX.vst3
DisableDirPage=yes
OutputDir=..\dist
OutputBaseFilename=HuecoFX-{#Version}-Windows
ArchitecturesInstallIn64BitMode=x64compatible
[Files]
Source: "..\build\HuecoFX_artefacts\Release\VST3\HuecoFX.vst3\*"; DestDir: "{app}"; Flags: recursesubdirs ignoreversion
