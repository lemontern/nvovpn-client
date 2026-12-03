set AmneziaPath=%~dp0
echo %AmneziaPath%

rem Define directories for logs
set "ORG_DIR=%AppData%\AmneziaVPN.ORG"
set "USER_APP_DIR=%ORG_DIR%\AmneziaVPN"
set "USER_LOG_DIR=%USER_APP_DIR%\log"
set "SYS_APP_DIR=%ProgramData%\AmneziaVPN"
set "SYS_LOG_DIR=%SYS_APP_DIR%\log"
set "SYS_LOG_FILE=%SYS_LOG_DIR%\NvoVPN-service.log"

timeout /t 1
sc stop NvoVPN-service
rem NvoVPN: let the service release the tunnel, routes and filters by itself before it is removed
ping -n 4 127.0.0.1 >nul
sc delete NvoVPN-service
sc stop AmneziaWGTunnel$AmneziaVPN
sc delete AmneziaWGTunnel$AmneziaVPN
taskkill /IM "NvoVPN-service.exe" /F
taskkill /IM "NvoVPN.exe" /F
rem NvoVPN: a tun2socks left by the previous service (the service is terminated by force) keeps the tun2 adapter,
rem and the new service then cannot bring VLESS up. Only tun2socks.exe started from this folder is closed.
powershell -NoProfile -NonInteractive -Command "Get-CimInstance Win32_Process | Where-Object { $_.Name -eq 'tun2socks.exe' -and $_.ExecutablePath -like '%~dp0*' } | ForEach-Object { & taskkill.exe /PID $_.ProcessId /F }"

rem Delete the service log file under ProgramData
if exist "%SYS_LOG_FILE%" del /F /Q "%SYS_LOG_FILE%"
if exist "%SYS_LOG_DIR%" rmdir /S /Q "%SYS_LOG_DIR%"
rem Try to remove application dir if empty
rd "%SYS_APP_DIR%" 2>nul

rem Delete client logs under current user's AppData\Roaming (Organization\Application)
if exist "%USER_LOG_DIR%" rmdir /S /Q "%USER_LOG_DIR%"
rem Try to remove app and org directories if empty
rd "%USER_APP_DIR%" 2>nul
rd "%ORG_DIR%" 2>nul

exit /b 0
