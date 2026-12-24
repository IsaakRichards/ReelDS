@echo off
rem Rebuilds pc\reelds_codec.dll. Needs GCC (MSYS2: C:\msys64\ucrt64\bin).
setlocal
set "PATH=C:\msys64\ucrt64\bin;%PATH%"
gcc -O3 -std=gnu11 -Wall -Wextra -ffp-contract=off -fno-math-errno -fno-trapping-math -shared -static -s -o "%~dp0..\pc\reelds_codec.dll" "%~dp0codec.c"
