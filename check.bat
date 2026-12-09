@echo off
rem check.bat - runs Tools\check.py (configure, build, test, smoke, format, manifests, engine). Arguments are passed on.
python -IB "%~dp0Tools\check.py" %*
exit /b %errorlevel%
