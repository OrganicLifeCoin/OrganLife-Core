#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
installer="$root/share/setup.nsi.in"
grep -Fxq 'Unicode true' "$installer"
grep -Fq '${IfNot} ${AtLeastBuild} 17763' "$installer"
grep -Fq 'SetErrorLevel 1633' "$installer"
if grep -Fq 'ReadRegStr $INSTDIR' "$installer"; then
    echo 'An old uninstaller must not follow a registry path into another installation' >&2
    exit 1
fi
grep -Fq 'StrCmp $R0 $INSTDIR registered_installation' "$installer"
grep -Fq 'File @abs_top_srcdir@/release/@BITCOIN_TX_NAME@@EXEEXT@' "$installer"
grep -Fq "UninstallString '\"\$INSTDIR\\uninstall.exe\"'" "$installer"
grep -Fq 'Delete /REBOOTOK "$INSTDIR\daemon\@BITCOIN_TX_NAME@@EXEEXT@"' "$installer"
if grep -Eq 'RMDir /r|File /r|example.invalid' "$installer"; then
    echo 'Installer must not recursively remove user files or bundle development documentation' >&2
    exit 1
fi
awk '/Function un.onInit/{inside=1; next} inside && /SetRegView 64/{found=1} inside && /FunctionEnd/{exit !found}' "$installer"
grep -Fq 'BITCOIN_WIN_INSTALLER=OrganicLifeCoin-$(PACKAGE_VERSION)-win64-setup$(EXEEXT)' "$root/Makefile.am"
grep -Fq '$(INSTALL_STRIP_PROGRAM) $(BITCOIN_TX_BIN)' "$root/Makefile.am"
if grep -Fq 'echo error: could not build $@' "$root/Makefile.am"; then
    echo 'Installer compiler failure must fail the build' >&2
    exit 1
fi
grep -Fq 'IfFileExists "$INSTDIR\@BITCOIN_GUI_NAME@@EXEEXT@" conflict' "$installer"
grep -Fq 'ReadRegStr $R0 HKCU "Software\Classes\@PACKAGE_TARNAME@\shell\open\command" ""' "$installer"
grep -Fq 'IfFileExists "$INSTDIR\daemon\@BITCOIN_TX_NAME@@EXEEXT@" conflict' "$installer"
grep -Fq '${AndIf} $3 == "$INSTDIR\@BITCOIN_GUI_NAME@@EXEEXT@"' "$installer"
grep -Fq '$SMSTARTUP\@PACKAGE_NAME@ (testnet).lnk' "$installer"
echo 'Windows installer safety checks passed'
