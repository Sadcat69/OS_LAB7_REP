@echo off
rem Збирання всього проєкту. Запускати з "x64 Native Tools Command Prompt for VS 2022"
rem (або з будь-якого терміналу, де є cmake і компілятор).
cmake -S . -B build || exit /b 1
cmake --build build --config Release || exit /b 1
echo.
echo Готово. Виконувані файли: build\bin\
