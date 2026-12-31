@echo off
rem Builds the pre-Aquatica version into out-preaquatica\ (the normal build uses out\).
rem Usage: build-preaquatica.bat C:\path\to\pre-Aquatica-AseApi
setlocal
if "%~1"=="" ( echo Usage: build-preaquatica.bat ^<pre-Aquatica AseApi folder^> & exit /b 1 )
if not exist "%~f1\out_lib\ArkApi.lib" ( echo No out_lib\ArkApi.lib in "%~f1" & exit /b 1 )
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "MSBUILD="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -requires Microsoft.Component.MSBuild -find MSBuild\**\Bin\MSBuild.exe`) do set "MSBUILD=%%i"
if not defined MSBUILD ( echo MSBuild not found & exit /b 1 )
"%MSBUILD%" "%~dp0LogoutVaults.sln" /t:Rebuild /p:Configuration=Release /p:Platform=x64 "/p:AseApiDir=%~f1\\" "/p:OutDir=%~dp0out-preaquatica\\" /m /nologo /v:minimal
exit /b %errorlevel%
