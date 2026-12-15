@echo off
setlocal
rem ---------------------------------------------------------------------------
rem  Goggles3 UVC Player: install everything (player, button daemon, boot hook, UI layer).
rem  Needs: Goggles 3 on USB whose adb shell is already root (id -u = 0). Windows; on
rem  Linux/macOS run the same adb commands by hand (README.md, "Install by hand").
rem  Every file goes to a .new name first and is then renamed: a running program or a
rem  library the DJI UI has loaded is never written over.
rem ---------------------------------------------------------------------------
set "HERE=%~dp0goggles\"
set "ADB=adb"
where adb >nul 2>&1 || set "ADB=C:\platform-tools\adb.exe"
"%ADB%" get-state >nul 2>&1 || ( echo Goggles not found on adb. & goto end )
rem Never run "adb root" / "adb tcpip" on a G3: restarting adbd kills USB adb until a reboot.
for /f %%U in ('"%ADB%" shell -n id -u') do set "UID=%%U"
if not "%UID%"=="0" ( echo adb shell is not root on these goggles; this install needs a root adb shell. & goto end )
"%ADB%" shell -n "mkdir -p /data/local/tmp/vst /data/local/tmp/g3/boot.d /data/local/tmp/g3/hdmi" || goto end

call :put "%HERE%vst\vst_ui.so"            /data/local/tmp/vst/vst_ui.so || goto end
call :put "%HERE%vst\vstctl"               /data/local/tmp/vst/vstctl || goto end
call :put "%HERE%boot\g3btn"               /data/local/tmp/g3/g3btn || goto end
call :put "%HERE%boot\boot.sh"             /data/local/tmp/g3/boot.sh || goto end
call :put "%HERE%boot\g3boot.rc"           /data/local/tmp/g3/g3boot.rc || goto end
call :put "%HERE%boot\install.sh"          /data/local/tmp/g3/install.sh || goto end
call :put "%HERE%boot\rollback.sh"         /data/local/tmp/g3/rollback.sh || goto end
call :put "%HERE%boot\boot.d\10-defaults.sh" /data/local/tmp/g3/boot.d/10-defaults.sh || goto end
call :put "%HERE%boot\boot.d\20-g3btn.sh"  /data/local/tmp/g3/boot.d/20-g3btn.sh || goto end
call :put "%HERE%hdmi\hdmiin"              /data/local/tmp/g3/hdmi/hdmiin || goto end
call :put "%~dp0hdmi.sh"                   /data/local/tmp/g3/hdmi.sh || goto end
call :put "%~dp0net.sh"                    /data/local/tmp/g3/net.sh || goto end

"%ADB%" shell -n "chmod 755 /data/local/tmp/vst/vstctl /data/local/tmp/g3/g3btn /data/local/tmp/g3/*.sh /data/local/tmp/g3/boot.d/*.sh /data/local/tmp/g3/hdmi/hdmiin; chmod 644 /data/local/tmp/vst/vst_ui.so; sh /data/local/tmp/g3/install.sh && (kill $(pidof g3btn) 2>/dev/null; setsid sh /data/local/tmp/g3/boot.d/20-g3btn.sh </dev/null >/dev/null 2>&1 &) ; sleep 1; echo button daemon pid: $(pidof g3btn)"
echo.
echo Done. Reboot the goggles once (the UI layer loads at boot). Then: plug in the capture
echo card, triple-tap BACK, wait about 15 seconds.
goto end

:put
"%ADB%" push %1 %2.new >nul || exit /b 1
"%ADB%" shell -n "mv %2.new %2" || exit /b 1
exit /b 0

:end
echo.
pause
