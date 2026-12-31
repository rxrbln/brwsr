@echo off
rem Copyright (C) 2026 René Rebe <rene@exactco.de>
setlocal
set "page=%~dp0webgl2.html"
set "BRWSR_WEBGL_TRACE=1"
"%~dp0brwsr.exe" "file:///%page:\=/%"
