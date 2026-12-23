@echo off
setlocal
call "%~1" >nul
if errorlevel 1 exit /b 1
pushd "%~2"
cl /nologo /EHsc /O2 /std:c++17 /MT "%~dp0decode.cpp" "%~dp0smolv.cpp" /Fe"%~3\BreadSmolv.exe"
set "result=%errorlevel%"
popd
exit /b %result%
