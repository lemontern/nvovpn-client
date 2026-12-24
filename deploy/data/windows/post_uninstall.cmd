set AmneziaPath=%~dp0
echo %AmneziaPath%

timeout /t 1
sc stop NvoVPN-service
rem NvoVPN: let the service release the tunnel, routes and filters by itself before it is removed
ping -n 4 127.0.0.1 >nul
sc delete NvoVPN-service
rem NvoVPN: the AmneziaWG tunnel service of this application.
sc stop AmneziaWGTunnel$NvoVPN
sc delete AmneziaWGTunnel$NvoVPN
rem NvoVPN: versions up to 1.0.6.8 created the tunnel service under the name that the original AmneziaVPN uses too.
rem Such a service is removed only when its command line starts NvoVPN-service.exe; the one of AmneziaVPN is left alone.
powershell -NoProfile -NonInteractive -Command "Get-CimInstance Win32_Service | Where-Object { $_.Name -eq 'AmneziaWGTunnel$AmneziaVPN' -and $_.PathName -match '^\x22?[^\x22]*[\\/]NvoVPN-service\.exe' } | ForEach-Object { & sc.exe stop $_.Name; & sc.exe delete $_.Name }"
taskkill /IM "NvoVPN-service.exe" /F
taskkill /IM "NvoVPN.exe" /F
rem NvoVPN: a tun2socks left by the previous service (the service is terminated by force) keeps the tun2 adapter,
rem and the new service then cannot bring VLESS up. Only tun2socks.exe started from this folder is closed.
powershell -NoProfile -NonInteractive -Command "Get-CimInstance Win32_Process | Where-Object { $_.Name -eq 'tun2socks.exe' -and $_.ExecutablePath -like '%~dp0*' } | ForEach-Object { & taskkill.exe /PID $_.ProcessId /F }"

rem NvoVPN: the log folders that were deleted here belonged to the original AmneziaVPN (its folders under ProgramData
rem and AppData\Roaming): the paths had not been changed when the application was renamed. They were wiped on every
rem removal and every update of NvoVPN. Nothing of AmneziaVPN is touched any more; the logs of NvoVPN are kept, as before.

exit /b 0
