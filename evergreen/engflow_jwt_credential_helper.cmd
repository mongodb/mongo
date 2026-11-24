@echo off
rem Windows launcher for engflow_jwt_credential_helper.sh. Bazel runs on the Windows host and starts
rem credential helpers directly (not through Bash), so it cannot execute the .sh helper there. This
rem prints the same jwt-v0 headers for the token downloaded by the "get engflow release jwt" command.
rem It uses only cmd built-ins and findstr so it does not depend on which bash is first on PATH.
rem Bazel passes the request URI on stdin; it is not needed.
setlocal
set "token_file=%~dp0..\.tmp\ci_release_2026_jwt.txt"
if defined ENGFLOW_JWT_FILE set "token_file=%ENGFLOW_JWT_FILE%"
if not exist "%token_file%" echo engflow_jwt_credential_helper: no JWT at %token_file% 1>&2 & exit /b 1
rem Read the first line with for /f, not "set /p": set /p stops at 1023 characters and the JWT is
rem longer than that, so it would silently hand Bazel a truncated, invalid token.
set "token="
for /f "usebackq delims=" %%t in ("%token_file%") do if not defined token set "token=%%t"
if not defined token echo engflow_jwt_credential_helper: %token_file% is empty 1>&2 & exit /b 1
rem A JWT is three base64url segments, so it needs no JSON escaping; refuse anything else.
echo %token%| findstr /r /c:"^[A-Za-z0-9_-][A-Za-z0-9_-]*\.[A-Za-z0-9_-][A-Za-z0-9_-]*\.[A-Za-z0-9_-][A-Za-z0-9_-]*$" >nul
if errorlevel 1 echo engflow_jwt_credential_helper: %token_file% does not contain a JWT 1>&2 & exit /b 1
echo {"headers":{"x-engflow-auth-method":["jwt-v0"],"x-engflow-auth-token":["%token%"]}}
