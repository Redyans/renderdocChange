@echo off
call "%~1" >nul
if errorlevel 1 exit /b 1
cl /nologo /EHsc /std:c++17 /O2 /MT /DUNICODE /D_UNICODE "%~dp0BreadFrames.cpp" /Fo"%~2" /Fe"%~3\BreadFrames.exe" /link /SUBSYSTEM:WINDOWS /NOIMPLIB shell32.lib
