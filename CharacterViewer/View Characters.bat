@echo off
rem Grabbed by the Ghoulies - character viewer (retail + prototypes). Needs Python and an internet connection for three.js.
rem Serves the whole "Grabbed by the Ghoulies (USA)" folder so the prototype folders are reachable.
cd /d "%~dp0..\.."
start "" http://localhost:8765/GhouliesPort/CharacterViewer/
python -m http.server 8765 --bind 127.0.0.1
