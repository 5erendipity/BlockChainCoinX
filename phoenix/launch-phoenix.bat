@echo off
setlocal
set "SCRIPT_DIR=%~dp0"

where python >nul 2>&1
if %ERRORLEVEL%==0 (
  python "%SCRIPT_DIR%bridge\phoenix_bridge.py" %*
  exit /b %ERRORLEVEL%
)

where node >nul 2>&1
if %ERRORLEVEL%==0 (
  node "%SCRIPT_DIR%bridge\phoenix-bridge.mjs" %*
  exit /b %ERRORLEVEL%
)

echo [PhoeniX] Error: Python 3 or Node.js is required to run the local loopback bridge.
pause
exit /b 1
