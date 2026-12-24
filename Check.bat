@echo off
rem Check.bat - runs Tools\Check.py (configure, build, test, smoke, format, manifests). Arguments are passed on.
python -IB "%~dp0Tools\Check.py" %*
exit /b %errorlevel%
