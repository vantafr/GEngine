# GEngine Full Release

Canonical build output for the GEngine toolchain. Rebuild **Release | x64** and all required files are copied here automatically.

## Contents

| Path | Description |
|------|-------------|
| `GEngine.exe` | Mod loader / installer UI |
| `version.dll` | Doorstop proxy (required for game install) |
| `GEngineDumper.dll` | In-game SDK dumper (built from Dumper-7) |
| `Resources/` | UI assets (icons, fonts) |
| `GSDK/GSDK.exe` | Mod studio (Create Mod, editor, MSBuild) |
| `GSDK/Resources/` | Shared UI assets |
| `GSDK/ModTemplate/` | Full [ImGui-DirectX-11-Kiero-Hook](https://github.com/rdbo/ImGui-DirectX-11-Kiero-Hook) template |
| `ModTemplate/` | Same hook template (reference copy) |

## Build order

1. `Dumper-7\Dumper\Dumper.vcxproj` (Release x64) — updates `GEngineDumper.dll`
2. `GEngine\GEngine.sln` (Release x64) — builds `GEngine.exe`, `version.dll` (Doorstop), deploys here
3. `GSDK\GSDK.sln` (Release x64)

Or build GEngine then GSDK; post-build steps refresh this folder.
