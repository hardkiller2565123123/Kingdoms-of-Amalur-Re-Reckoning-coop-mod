@echo off
rem run_tests.cmd            build and run every suite
rem run_tests.cmd <suite>    one suite; separate suites may run at the same time
setlocal
set "VCVARS="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" for /f "usebackq delims=" %%i in (`"%VSWHERE%" -all -prerelease -products * -property installationPath`) do (
  if exist "%%i\VC\Auxiliary\Build\vcvars32.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvars32.bat"
)
if not defined VCVARS echo No MSVC x86 toolchain found& exit /b 1
call "%VCVARS%" >nul
if errorlevel 1 exit /b 1
if not exist "%~dp0..\build\tests" mkdir "%~dp0..\build\tests"
if not "%~1"=="" call :run %~1& goto :done
for %%t in (MotionBufferTests NetworkTests NativeVisualAbiTests WorldApplicationTests) do (
  call :run %%t
  if errorlevel 1 exit /b 1
)
:done
exit /b %errorlevel%

:run
set "OPTS=/DWIN32_LEAN_AND_MEAN /DNOMINMAX"
if "%1"=="NativeVisualAbiTests" set "OPTS=/Od /RTC1"
cl /nologo /std:c++20 /EHsc /W4 /I"%~dp0..\src" %OPTS% /Fe:"%~dp0..\build\tests\%1.exe" /Fo:"%~dp0..\build\tests\%1.obj" "%~dp0%1.cpp"
if errorlevel 1 exit /b 1
"%~dp0..\build\tests\%1.exe"
exit /b %errorlevel%
