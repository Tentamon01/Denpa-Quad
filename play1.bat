@echo off
rem Starts The Denpa Men (game 1). Needs build\denpa1.exe (run build.ps1 -Game 1) and extracted\1.
cd /d "%~dp0"
if not exist "build\denpa1.exe" ( echo build\denpa1.exe not found - run: .\build.ps1 -Game 1 & pause & exit /b 1 )
if not exist "The Denpa Men.cxi" ( echo "The Denpa Men.cxi" not found in this folder & pause & exit /b 1 )
build\denpa1.exe extracted\1 "The Denpa Men.cxi"
echo.
echo Exited with code %errorlevel%. Output above (if any) shows why.
pause
