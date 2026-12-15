@echo off
rem Record a play-through of Recemoddar2 and keep it as a replay + description.
rem Double-click this file. It asks for a name and a one-line description, opens
rem a disposable test install of the game, and saves the recording under
rem tests\replays (plus any F10 frame captures under tests\captures).
setlocal
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0record_play.ps1" %*
if errorlevel 1 (
    echo.
    echo The recording did not finish cleanly - read the messages above.
)
echo.
pause
endlocal
