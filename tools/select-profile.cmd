@echo off
setlocal
chcp 65001 >nul
cd /d "%~dp0"
echo 1. 16 kHz, 2x
echo 2. 16 kHz, 3x
echo 3. 24 kHz, 2x
echo 4. 24 kHz, 3x
echo V. 开启「只保存人声」
echo C. 关闭「只保存人声」，恢复连续录音
echo S. 查看「只保存人声」当前状态
choice /c 1234VCS /n /m "请选择 [1-4/V/C/S]: "
set "OPTION=%ERRORLEVEL%"
if "%OPTION%"=="5" set "OPTION=--voice-only on"
if "%OPTION%"=="6" set "OPTION=--voice-only off"
if "%OPTION%"=="7" set "OPTION=--voice-only status"
if exist "%USERPROFILE%\miniconda3\python.exe" (
  "%USERPROFILE%\miniconda3\python.exe" "%~dp0pcm_profile.py" %OPTION%
) else (
  python "%~dp0pcm_profile.py" %OPTION%
)
pause
