@echo off
cd /d "%~dp0"
start "1. Server Hidroponik (localhost:8000)" cmd /k "cd /d "%~dp0backend" && python server.py"
timeout /t 2 /nobreak >nul
start "2. Simulator Sensor -> MQTT" cmd /k "cd /d "%~dp0backend" && python test_simulator.py"
