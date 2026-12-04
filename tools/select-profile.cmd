@echo off
setlocal
chcp 65001 >nul
cd /d "%~dp0"
echo 1. 16 kHz / 16-bit / 2x (防削波直听)
echo 2. 16 kHz / 16-bit / 3x (防削波直听)
echo 3. 24 kHz / 16-bit / 2x (防削波直听)
echo 4. 24 kHz / 16-bit / 3x (防削波直听)
echo 5. 16 kHz / 24-bit / 1x (原始无压缩，后期推荐)
echo 6. 24 kHz / 24-bit / 1x (宽带原始，后期处理)
echo V. 开启「只保存人声」
echo C. 关闭「只保存人声」，恢复连续录音
echo S. 查看「只保存人声」当前状态
choice /c 123456VCS /n /m "请选择 [1-6/V/C/S]: "
set "OPTION=%ERRORLEVEL%"
if "%OPTION%"=="7" set "OPTION=--voice-only on"
if "%OPTION%"=="8" set "OPTION=--voice-only off"
if "%OPTION%"=="9" set "OPTION=--voice-only status"
if exist "%USERPROFILE%\miniconda3\python.exe" (
  "%USERPROFILE%\miniconda3\python.exe" "%~dp0pcm_profile.py" %OPTION%
) else (
  python "%~dp0pcm_profile.py" %OPTION%
)
pause
