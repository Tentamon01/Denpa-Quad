@echo off
rem Opens the Denpa Men PC launcher (build it with: dotnet build launcher -c Release -o build\launcher)
start "" "%~dp0build\launcher\DenpaLauncher.exe"
