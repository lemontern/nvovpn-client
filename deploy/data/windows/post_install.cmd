sc stop AmneziaWGTunnel$AmneziaVPN
sc delete AmneziaWGTunnel$AmneziaVPN
taskkill /IM "NvoVPN-service.exe" /F
taskkill /IM "NvoVPN.exe" /F
rem NvoVPN: a tun2socks left by the previous service (the service is terminated by force) keeps the tun2 adapter,
rem and the new service then cannot bring VLESS up. Only tun2socks.exe started from this folder is closed.
powershell -NoProfile -NonInteractive -Command "Get-CimInstance Win32_Process | Where-Object { $_.Name -eq 'tun2socks.exe' -and $_.ExecutablePath -like '%~dp0*' } | ForEach-Object { & taskkill.exe /PID $_.ProcessId /F }"
exit /b 0
