@echo off
rem SOLID 발표용 GUI 실행 (더블클릭). 저장소의 tools 폴더 기준으로 찾는다.
cd /d "%~dp0.."
py firmware\nand\watch_demo.py --elf firmware\nand\build\tcp-2-chip\solid_stm32_tcp.elf
if errorlevel 1 pause
