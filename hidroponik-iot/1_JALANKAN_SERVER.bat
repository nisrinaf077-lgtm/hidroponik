@echo off
title Server Hidroponik (EMQX -> localhost:8000)
cd /d "%~dp0backend"
python server.py
pause
