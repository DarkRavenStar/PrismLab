@echo off
rem check.bat - runs tools\check.py (configure, build, test, smoke, format, manifests, engine). Arguments are passed on.
python -I "%~dp0tools\check.py" %*
exit /b %errorlevel%
