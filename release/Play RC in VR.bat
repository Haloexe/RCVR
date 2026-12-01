@echo off
rem Starts Republic Commando directly, not through Steam, so Steam doesn't show it on SteamVR's flat theater screen.
rem Start SteamVR first, and keep Steam running.
cd /d "%~dp0GameData\System"
start "" "SWRepublicCommando.exe"
