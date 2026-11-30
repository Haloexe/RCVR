@echo off
rem Starts Republic Commando directly (not through Steam) so SteamVR does not open Desktop Game Theatre.
rem Start SteamVR first, and keep Steam running.
cd /d "%~dp0GameData\System"
start "" "SWRepublicCommando.exe"
