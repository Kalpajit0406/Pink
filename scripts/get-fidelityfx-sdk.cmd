@echo off
rem Downloads the AMD files that FSR 3 frame generation needs (about 73 MB) from AMD's own
rem GitHub and puts them where the FG loader looks for them (amd-sdk\FidelityFX\bin\x64 in
rem this folder). Run it once. They are AMD's files under AMD's licences, which are saved
rem beside them; this repository does not contain them. Without them the game still runs, with
rem its own FSR4 upscaling and no SDK frame generation.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0get-fidelityfx-sdk.ps1" %*
echo.
pause
