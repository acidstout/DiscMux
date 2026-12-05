; DiscMux setup (NSIS 3, Modern UI 2)
; Build: first .\build.ps1 (fills dist\), then
;   makensis installer\DiscMux.nsi
; Result: setup\DiscMux-<version>-Setup.exe
; SPDX-License-Identifier: GPL-3.0-or-later

Unicode true
SetCompressor /SOLID lzma
ManifestDPIAware true

!include "MUI2.nsh"
!include "x64.nsh"
!include "FileFunc.nsh"
!include "LogicLib.nsh"

; ---- version from the built program (res\version.rc via src\version.h)
!getdllversion "..\dist\DiscMuxGUI.exe" DMV_
!define VERSION     "${DMV_1}.${DMV_2}.${DMV_3}"
!define COMPANY     "Rekow IT"
!define APPNAME     "DiscMux"
!define APPEXE      "DiscMuxGUI.exe"
!define UNINSTKEY   "Software\Microsoft\Windows\CurrentVersion\Uninstall\DiscMux"

; uninstaller file list, generated from the dist folder
!system 'powershell -NoProfile -ExecutionPolicy Bypass -File gen_uninst.ps1 -Dist ..\dist -Out ..\build\uninst_files.nsh' = 0
!system 'if not exist ..\setup mkdir ..\setup'

Name "${APPNAME} ${VERSION}"
OutFile "..\setup\DiscMux-${VERSION}-Setup.exe"
InstallDir "$PROGRAMFILES64\${APPNAME}"
InstallDirRegKey HKLM "${UNINSTKEY}" "InstallLocation"
RequestExecutionLevel admin
BrandingText "${APPNAME} ${VERSION} - ${COMPANY}"

VIProductVersion "${DMV_1}.${DMV_2}.${DMV_3}.${DMV_4}"
VIFileVersion    "${DMV_1}.${DMV_2}.${DMV_3}.${DMV_4}"

; ---- pages
!define MUI_ICON   "..\res\discmux.ico"
!define MUI_UNICON "..\res\discmux.ico"
!define MUI_ABORTWARNING
!define MUI_COMPONENTSPAGE_SMALLDESC

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "..\COPYING"
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_RUN "$INSTDIR\${APPEXE}"
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

; the first language is the fallback; Windows' UI language picks the other
!insertmacro MUI_LANGUAGE "English"
!insertmacro MUI_LANGUAGE "German"

VIAddVersionKey /LANG=${LANG_ENGLISH} "ProductName"     "${APPNAME}"
VIAddVersionKey /LANG=${LANG_ENGLISH} "CompanyName"     "${COMPANY}"
VIAddVersionKey /LANG=${LANG_ENGLISH} "LegalCopyright"  "Copyright © 2026 ${COMPANY}"
VIAddVersionKey /LANG=${LANG_ENGLISH} "FileDescription" "${APPNAME} Setup"
VIAddVersionKey /LANG=${LANG_ENGLISH} "FileVersion"     "${VERSION}"
VIAddVersionKey /LANG=${LANG_ENGLISH} "ProductVersion"  "${VERSION}"

; ---- texts
LangString SecMain      ${LANG_GERMAN}  "DiscMux (erforderlich)"
LangString SecMain      ${LANG_ENGLISH} "DiscMux (required)"
LangString SecDesktop   ${LANG_GERMAN}  "Verknüpfung auf dem Desktop"
LangString SecDesktop   ${LANG_ENGLISH} "Desktop shortcut"
LangString SecStart     ${LANG_GERMAN}  "Verknüpfungen im Startmenü"
LangString SecStart     ${LANG_ENGLISH} "Start menu shortcuts"
LangString DescMain     ${LANG_GERMAN}  "Programm (Oberfläche und Kommandozeile) mit allen Bibliotheken."
LangString DescMain     ${LANG_ENGLISH} "The program (GUI and command line) with all libraries."
LangString DescDesktop  ${LANG_GERMAN}  "Legt DiscMux auf den Desktop (für alle Benutzer)."
LangString DescDesktop  ${LANG_ENGLISH} "Puts DiscMux on the desktop (all users)."
LangString DescStart    ${LANG_GERMAN}  "Startmenü-Ordner DiscMux mit Programm und Deinstallation."
LangString DescStart    ${LANG_ENGLISH} "Start menu folder DiscMux with the program and the uninstaller."
LangString LnkUninst    ${LANG_GERMAN}  "DiscMux deinstallieren"
LangString LnkUninst    ${LANG_ENGLISH} "Uninstall DiscMux"
LangString LnkDesc      ${LANG_GERMAN}  "DVDs und Blu-rays als MKV sichern"
LangString LnkDesc      ${LANG_ENGLISH} "Save DVDs and Blu-rays as MKV"
LangString MsgRunning   ${LANG_GERMAN}  "DiscMux läuft noch. Bitte schließen Sie das Programm und klicken Sie auf Wiederholen."
LangString MsgRunning   ${LANG_ENGLISH} "DiscMux is still running. Please close it and click Retry."
LangString MsgNo64      ${LANG_GERMAN}  "DiscMux benötigt ein 64-Bit-Windows."
LangString MsgNo64      ${LANG_ENGLISH} "DiscMux needs 64-bit Windows."

; ---- helpers
!macro WAIT_CLOSED UN
Function ${UN}WaitClosed
  retry:
    FindWindow $0 "DiscMuxGUI" ""
    ${If} $0 <> 0
      MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "$(MsgRunning)" IDRETRY retry
      Abort
    ${EndIf}
FunctionEnd
!macroend
!insertmacro WAIT_CLOSED ""
!insertmacro WAIT_CLOSED "un."

Function .onInit
  ${IfNot} ${RunningX64}
    MessageBox MB_OK|MB_ICONSTOP "$(MsgNo64)"
    Abort
  ${EndIf}
  SetRegView 64
FunctionEnd

Function un.onInit
  SetRegView 64
FunctionEnd

; ---- install
Section "!$(SecMain)" SEC_MAIN
  SectionIn RO
  Call WaitClosed
  SetShellVarContext all

  ; an older version: remove its files first (DLL set may have changed)
  ReadRegStr $R0 HKLM "${UNINSTKEY}" "InstallLocation"
  ${If} $R0 != ""
  ${AndIf} ${FileExists} "$R0\Uninstall.exe"
    StrCpy $R1 "$PROGRAMFILES64\"
    StrLen $R2 $R1
    StrCpy $R3 $R0 $R2
    ${If} $R3 == $R1
      ; only admins can write there: the old uninstaller is the one we installed
      ExecWait '"$R0\Uninstall.exe" /S _?=$R0'
    ${Else}
      ; a folder users may write to (e.g. D:\Programme): never run a program
      ; from it with admin rights. Delete this version's files there instead;
      ; files that only older versions had stay behind.
      Push $INSTDIR
      StrCpy $INSTDIR $R0
      !include "..\build\uninst_files.nsh"
      Pop $INSTDIR
      Delete "$R0\COPYING.txt"
    ${EndIf}
    Delete "$R0\Uninstall.exe"
  ${EndIf}

  SetOutPath "$INSTDIR"
  File /r "..\dist\*.*"
  File "/oname=COPYING.txt" "..\COPYING"

  WriteUninstaller "$INSTDIR\Uninstall.exe"

  WriteRegStr   HKLM "${UNINSTKEY}" "DisplayName"     "${APPNAME}"
  WriteRegStr   HKLM "${UNINSTKEY}" "DisplayVersion"  "${VERSION}"
  WriteRegStr   HKLM "${UNINSTKEY}" "Publisher"       "${COMPANY}"
  WriteRegStr   HKLM "${UNINSTKEY}" "DisplayIcon"     "$INSTDIR\${APPEXE},0"
  WriteRegStr   HKLM "${UNINSTKEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr   HKLM "${UNINSTKEY}" "UninstallString" '"$INSTDIR\Uninstall.exe"'
  WriteRegStr   HKLM "${UNINSTKEY}" "QuietUninstallString" '"$INSTDIR\Uninstall.exe" /S'
  WriteRegDWORD HKLM "${UNINSTKEY}" "NoModify" 1
  WriteRegDWORD HKLM "${UNINSTKEY}" "NoRepair" 1
  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  IntFmt $0 "0x%08X" $0
  WriteRegDWORD HKLM "${UNINSTKEY}" "EstimatedSize" $0
SectionEnd

Section "$(SecDesktop)" SEC_DESKTOP
  SetShellVarContext all
  CreateShortcut "$DESKTOP\DiscMux.lnk" "$INSTDIR\${APPEXE}" "" "$INSTDIR\${APPEXE}" 0 SW_SHOWNORMAL "" "$(LnkDesc)"
SectionEnd

Section "$(SecStart)" SEC_START
  SetShellVarContext all
  CreateDirectory "$SMPROGRAMS\DiscMux"
  CreateShortcut "$SMPROGRAMS\DiscMux\DiscMux.lnk" "$INSTDIR\${APPEXE}" "" "$INSTDIR\${APPEXE}" 0 SW_SHOWNORMAL "" "$(LnkDesc)"
  CreateShortcut "$SMPROGRAMS\DiscMux\$(LnkUninst).lnk" "$INSTDIR\Uninstall.exe"
SectionEnd

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${SEC_MAIN}    "$(DescMain)"
  !insertmacro MUI_DESCRIPTION_TEXT ${SEC_DESKTOP} "$(DescDesktop)"
  !insertmacro MUI_DESCRIPTION_TEXT ${SEC_START}   "$(DescStart)"
!insertmacro MUI_FUNCTION_DESCRIPTION_END

; ---- uninstall
Section "Uninstall"
  Call un.WaitClosed
  SetShellVarContext all

  Delete "$DESKTOP\DiscMux.lnk"
  ; both languages' uninstall link names
  Delete "$SMPROGRAMS\DiscMux\DiscMux.lnk"
  Delete "$SMPROGRAMS\DiscMux\DiscMux deinstallieren.lnk"
  Delete "$SMPROGRAMS\DiscMux\Uninstall DiscMux.lnk"
  RMDir  "$SMPROGRAMS\DiscMux"

  !include "..\build\uninst_files.nsh"
  Delete "$INSTDIR\COPYING.txt"
  Delete "$INSTDIR\Uninstall.exe"
  RMDir  "$INSTDIR"

  DeleteRegKey HKLM "${UNINSTKEY}"
  ; user settings (HKCU\Software\DiscMux) are kept on purpose
SectionEnd
