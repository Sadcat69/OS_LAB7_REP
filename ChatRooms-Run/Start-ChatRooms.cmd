@echo off
setlocal
pushd "%~dp0"
start "ChatRooms server" server.exe --port 50707
timeout /t 2 /nobreak >nul
start "ChatRooms A" client.exe --port 50707 --id A
start "ChatRooms B" client.exe --port 50707 --id B
start "ChatRooms C" client.exe --port 50707 --id C
popd
