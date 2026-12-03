@echo off
setlocal
cd /d "%~dp0"
echo 1. 16 kHz, 2x
echo 2. 16 kHz, 3x
echo 3. 24 kHz, 2x
echo 4. 24 kHz, 3x
choice /c 1234 /n /m "Select recording profile [1-4]: "
set "PROFILE=%ERRORLEVEL%"
if not defined PROFILE exit /b 1
if exist "%USERPROFILE%\miniconda3\python.exe" (
  "%USERPROFILE%\miniconda3\python.exe" "%~dp0pcm_profile.py" %PROFILE%
) else (
  python "%~dp0pcm_profile.py" %PROFILE%
)
pause
