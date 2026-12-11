@echo off
rem Project Nativ - Wii U: abre el conversor (juegos de Vita a canal de Wii U)
start "" "%~dp0nativ\.venv\Scripts\pythonw.exe" "%~dp0nativ-wiiu\tools\convert_gui.py"
