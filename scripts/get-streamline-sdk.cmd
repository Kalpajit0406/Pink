@echo off
rem Downloads the NVIDIA files that DLSS Super Resolution needs (about 70 MB) from NVIDIA's own
rem GitHub and puts them where the DLSS loader looks for them (nvidia-sdk\Streamline\bin\x64 in
rem this folder). Run it once. They are NVIDIA's files under NVIDIA's licences, which are saved
rem beside them; this repository does not contain them. Without them the game still runs, with
rem its own FSR4 upscaling and no DLSS.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0get-streamline-sdk.ps1" %*
echo.
pause
