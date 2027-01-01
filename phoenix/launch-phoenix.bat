@echo off
setlocal
set "SCRIPT_DIR=%~dp0"

if exist "%SCRIPT_DIR%runtime\node.exe" (
  "%SCRIPT_DIR%runtime\node.exe" "%SCRIPT_DIR%bridge\phoenix-bridge.mjs" %*
  exit /b %ERRORLEVEL%
)

if exist "%SCRIPT_DIR%node\node.exe" (
  "%SCRIPT_DIR%node\node.exe" "%SCRIPT_DIR%bridge\phoenix-bridge.mjs" %*
  exit /b %ERRORLEVEL%
)

rem Verify real Python >= 3.8 (avoids Windows 10/11 Microsoft Store python.exe stub)
python -c "import sys; raise SystemExit(0 if sys.version_info >= (3, 8) else 1)" >nul 2>&1
if %ERRORLEVEL%==0 (
  python "%SCRIPT_DIR%bridge\phoenix_bridge.py" %*
  exit /b %ERRORLEVEL%
)

py -3 -c "import sys; raise SystemExit(0 if sys.version_info >= (3, 8) else 1)" >nul 2>&1
if %ERRORLEVEL%==0 (
  py -3 "%SCRIPT_DIR%bridge\phoenix_bridge.py" %*
  exit /b %ERRORLEVEL%
)

node -e "process.exit(parseInt(process.versions.node.split('.')[0], 10) >= 18 ? 0 : 1)" >nul 2>&1
if %ERRORLEVEL%==0 (
  node "%SCRIPT_DIR%bridge\phoenix-bridge.mjs" %*
  exit /b %ERRORLEVEL%
)

echo [PhoeniX] Error: Python 3.8+ or Node.js 18+ is required to run the local loopback bridge.
pause
exit /b 1
