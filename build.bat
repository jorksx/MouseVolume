@echo off
setlocal
windres res\resource.rc -O coff -o res\resource.o
if errorlevel 1 exit /b 1

g++ -std=c++20 -O2 -s -Wall -Wextra -mwindows -municode ^
    src\main.cpp res\resource.o ^
    -o MouseVolume.exe ^
    -static -static-libgcc -static-libstdc++ ^
    -lole32 -luuid -lgdiplus -lgdi32 -luser32 -lshell32
if errorlevel 1 exit /b 1

del /q res\resource.o 2>nul
echo Build succeeded: MouseVolume.exe
