@echo off
rem Builds the release archive from the last build: this mod's own files only (no requirements,
rem no debug symbols). Run after a successful build.
setlocal
cd /d "%~dp0.."
set "OUT=%~dp0Advanced Shipbuilding Tools"
set "BIN=build\windows\x64\releasedbg"
if not exist "%BIN%\AdvancedShipbuildingTools.dll" (
  echo No built DLL in %BIN% & exit /b 1
)
if exist "%OUT%" rmdir /s /q "%OUT%"
mkdir "%OUT%\SFSE\Plugins"
copy /Y "%BIN%\AdvancedShipbuildingTools.dll" "%OUT%\SFSE\Plugins\" >nul
copy /Y "data\SFSE\Plugins\AdvancedShipbuildingTools.ini" "%OUT%\SFSE\Plugins\" >nul
copy /Y "%~dp0README.md" "%OUT%\" >nul
if exist "%~dp0AdvancedShipbuildingTools-0.1.2.zip" del "%~dp0AdvancedShipbuildingTools-0.1.2.zip"
powershell -NoProfile -Command "Compress-Archive -Path '%OUT%\*' -DestinationPath '%~dp0AdvancedShipbuildingTools-0.1.2.zip'"
echo Packaged: %~dp0AdvancedShipbuildingTools-0.1.2.zip
endlocal
