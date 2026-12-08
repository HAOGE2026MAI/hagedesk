; Set search path
!addincludedir "${__FILEDIR__}"
!addplugindir /x86-unicode "${__FILEDIR__}"
!define /ifndef TARGET_ARCH x64
!define /ifndef APP_BUILD_DIR "..\..\..\..\build\windows\${TARGET_ARCH}\release"

; Installer initial constants
!define PRODUCT_NAME "HageDesk"
!define PRODUCT_VERSION "${VERSION}"
!define PRODUCT_VERSION_NUMERIC "${VERSION_NUMERIC}"
!define PRODUCT_PUBLISHER "HageDesk"
!define PRODUCT_WEB_SITE "https://desk.hage.pw:8443/"
!define APP_NAME "HageDesk"
!define UNINSTALL_REG_KEY "HageDesk"
!define UNLOCK_CLSID "{FBEC31A3-7425-4EB0-9A95-C0F61B79CF3A}"
!define UNLOCK_PROVIDER "Software\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\${UNLOCK_CLSID}"
!define UNLOCK_COM "Software\Classes\CLSID\${UNLOCK_CLSID}"
!define PRODUCT_SERVICE_NAME "HageDeskService"

; Installer icon path
!define MUI_ICON "${__FILEDIR__}\..\..\resources\windows\crossdesk.ico"

; Compression settings
SetCompressor /FINAL lzma

; Request admin privileges (needed to write HKLM)
RequestExecutionLevel admin

; ------ MUI Modern UI Definition ------
!include "MUI.nsh"
!include "nsDialogs.nsh"
!define MUI_ABORTWARNING
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES

; Add run-after-install option
!define MUI_FINISHPAGE_RUN
!define MUI_FINISHPAGE_RUN_TEXT "Run ${PRODUCT_NAME}"
!define MUI_FINISHPAGE_RUN_FUNCTION LaunchApp

!insertmacro MUI_PAGE_FINISH
UninstPage custom un.DataPage un.LeaveDataPage
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "SimpChinese"
!insertmacro MUI_RESERVEFILE_INSTALLOPTIONS
; ------ End of MUI Definition ------

; Include LogicLib for process handling
!include "LogicLib.nsh"
!include "x64.nsh"
!include "FileFunc.nsh"
Var UpdateMode
Var PurgeCheckbox
Var PurgeLocalData

Function .onInit
    !if "${TARGET_ARCH}" == "x64"
        ${IfNot} ${RunningX64}
            MessageBox MB_ICONSTOP|MB_OK "For 32-bit Windows, use the HageDesk x86 installer." /SD IDOK
            SetErrorLevel 1
            Abort
        ${EndIf}
    !endif
    ${GetParameters} $0
    ClearErrors
    ${GetOptions} $0 "/CROSSDESK_UPDATE" $1
    StrCpy $UpdateMode 0
    ${IfNot} ${Errors}
        StrCpy $UpdateMode 1
    ${EndIf}
FunctionEnd

Name "${PRODUCT_NAME} ${PRODUCT_VERSION}"
OutFile "hagedesk-win-${TARGET_ARCH}-${PRODUCT_VERSION}.exe"
VIProductVersion "${PRODUCT_VERSION_NUMERIC}"
VIAddVersionKey /LANG=2052 "CompanyName" "HageDesk"
VIAddVersionKey /LANG=2052 "FileDescription" "HageDesk Installer"
VIAddVersionKey /LANG=2052 "FileVersion" "${PRODUCT_VERSION}"
VIAddVersionKey /LANG=2052 "LegalCopyright" "Copyright (C) HageDesk contributors"
VIAddVersionKey /LANG=2052 "OriginalFilename" "hagedesk-win-${TARGET_ARCH}-${PRODUCT_VERSION}.exe"
VIAddVersionKey /LANG=2052 "ProductName" "${PRODUCT_NAME}"
VIAddVersionKey /LANG=2052 "ProductVersion" "${PRODUCT_VERSION}"
!if "${TARGET_ARCH}" == "x64"
    InstallDir "$PROGRAMFILES64\HageDesk"
!else
    InstallDir "$PROGRAMFILES\HageDesk"
!endif
InstallDirRegKey HKCU "Software\${PRODUCT_NAME}" "InstallDir"
ShowInstDetails show

Section "MainSection"
    ; The updater has already coordinated shutdown. Never kill unrelated
    ; instances by name during an unattended upgrade.
    ${If} $UpdateMode = 1
        Goto installApp
    ${EndIf}
    ; Check if HageDesk is running
    StrCpy $1 "HageDesk.exe"
    
    nsProcess::_FindProcess "$1"
    Pop $R0
    ${If} $R0 = 0  ;
        MessageBox MB_ICONQUESTION|MB_YESNO "HageDesk is running. Do you want to close it and continue the installation?" IDYES closeApp IDNO cancelInstall
    ${Else}
        Goto installApp
    ${EndIf}

closeApp:
    nsProcess::_KillProcess "$1"
    Pop $R0
    Sleep 500
    Goto installApp

cancelInstall:
    SetDetailsPrint both
    MessageBox MB_ICONEXCLAMATION|MB_OK "Installation has been aborted."
    Abort

installApp:
    Call StopInstalledService

    SetOutPath "$INSTDIR"
    ; The signed release determines file versions, not filesystem timestamps.
    SetOverwrite on

    ; Main application executable path
    File /oname=HageDesk.exe "${APP_BUILD_DIR}\crossdesk.exe"
    File "${APP_BUILD_DIR}\hagedesk_updater.exe"
    ; Bundle service-side binaries required by the Windows service flow
    File "${APP_BUILD_DIR}\hagedesk_service.exe"
    File "${APP_BUILD_DIR}\hagedesk_session_helper.exe"
    File "${APP_BUILD_DIR}\hagedesk_privacy_cursor_helper.exe"
    File "${APP_BUILD_DIR}\hagedesk_privacy_window.dll"
    ; Require the Slint runtime so an incomplete build cannot be packaged.
    File "${APP_BUILD_DIR}\slint_cpp.dll"
    ; Bundle the remaining runtime DLLs from the release output directory
    File /x crossdesk_unlock.dll /x hagedesk_privacy_window.dll /x slint_cpp.dll "${APP_BUILD_DIR}\*.dll"
    ; Amyuni usbmmidd_v2 virtual display driver for headless hosts. xmake
    ; copies apps\desktop\resources\windows\usbmmidd_v2 into the release
    ; output directory after building crossdesk; its License.txt ships with it.
    File /r "${APP_BUILD_DIR}\usbmmidd_v2"


    ; LogonUI loads this DLL as SYSTEM. Always use the native, protected
    ; system directory even when the user chooses a custom application folder.
    !if "${TARGET_ARCH}" == "x64"
        SetRegView 64
        ${DisableX64FSRedirection}
    !else
        ${IfNot} ${RunningX64}
    !endif
        SetOutPath "$SYSDIR"
        File "${APP_BUILD_DIR}\crossdesk_unlock.dll"
        WriteRegStr HKLM "${UNLOCK_COM}\InprocServer32" "" "$SYSDIR\crossdesk_unlock.dll"
        WriteRegStr HKLM "${UNLOCK_COM}\InprocServer32" "ThreadingModel" "Apartment"
        WriteRegStr HKLM "${UNLOCK_PROVIDER}" "" "HageDesk"
        SetOutPath "$INSTDIR"
    !if "${TARGET_ARCH}" == "x64"
        ${EnableX64FSRedirection}
        SetRegView 32
    !else
        ${EndIf}
    !endif

    Call RegisterInstalledService

    ; Import the previous user's startup preference after installing service
    ; binaries. The migration CLI also runs during a silent updater install.
    ClearErrors
    ExecWait '"$INSTDIR\HageDesk.exe" --autostart-migrate' $0
    ${If} ${Errors}
    ${OrIf} $0 != 0
        DetailPrint "HageDesk will retry auto-start migration on the next launch."
        IfSilent +2
        MessageBox MB_ICONEXCLAMATION|MB_OK "HageDesk will retry auto-start migration when you next open it."
    ${EndIf}

    ; Write uninstall information
    WriteUninstaller "$INSTDIR\uninstall.exe"

    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "DisplayName" "${PRODUCT_NAME}"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "UninstallString" "$INSTDIR\uninstall.exe"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "DisplayVersion" "${PRODUCT_VERSION}"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "InstallLocation" "$INSTDIR"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "Publisher" "${PRODUCT_PUBLISHER}"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "URLInfoAbout" "${PRODUCT_WEB_SITE}"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "DisplayIcon" "$INSTDIR\HageDesk.exe"
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "NoModify" 1
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "NoRepair" 1
    WriteRegStr HKCU "Software\${PRODUCT_NAME}" "InstallDir" "$INSTDIR"
SectionEnd

Section -AdditionalIcons
    ; Desktop shortcut
    CreateShortCut "$DESKTOP\${PRODUCT_NAME}.lnk" "$INSTDIR\HageDesk.exe" "" "$INSTDIR\HageDesk.exe"

    ; Start menu shortcut
    CreateShortCut "$SMPROGRAMS\${PRODUCT_NAME}.lnk" "$INSTDIR\HageDesk.exe" "" "$INSTDIR\HageDesk.exe"
SectionEnd

Section "Uninstall"
    ; Check if HageDesk is running
    StrCpy $1 "HageDesk.exe"
    
    nsProcess::_FindProcess "$1"
    Pop $R0
    ${If} $R0 = 0
        MessageBox MB_ICONQUESTION|MB_YESNO "HageDesk is running. Do you want to close it and uninstall?" IDYES closeApp IDNO cancelUninstall
    ${Else}
        Goto uninstallApp
    ${EndIf}

closeApp:
    nsProcess::_KillProcess "$1"
    Pop $R0
    Sleep 500
    Goto uninstallApp

cancelUninstall:
    SetDetailsPrint both
    MessageBox MB_ICONEXCLAMATION|MB_OK "Uninstallation has been aborted."
    Abort

uninstallApp:
    ClearErrors
    ExecWait '"$INSTDIR\HageDesk.exe" --autostart-uninstall' $0
    ${If} ${Errors}
    ${OrIf} $0 != 0
        MessageBox MB_ICONEXCLAMATION|MB_OK "Could not remove HageDesk auto-start. Remove any remaining HageDesk Autostart tasks in Task Scheduler."
    ${EndIf}

    ; LogonUI loads this DLL as SYSTEM. Always use the native, protected
    ; system directory even when the user chooses a custom application folder.
    !if "${TARGET_ARCH}" == "x64"
        SetRegView 64
        ${DisableX64FSRedirection}
    !else
        ${IfNot} ${RunningX64}
    !endif
        DeleteRegKey HKLM "${UNLOCK_PROVIDER}"
        DeleteRegKey HKLM "${UNLOCK_COM}"
        Delete /REBOOTOK "$SYSDIR\crossdesk_unlock.dll"
    !if "${TARGET_ARCH}" == "x64"
        ${EnableX64FSRedirection}
        SetRegView 32
    !else
        ${EndIf}
    !endif

    Call un.UnregisterInstalledService
    ${If} $PurgeLocalData == ${BST_CHECKED}
        ClearErrors
        ExecWait '"$INSTDIR\HageDesk.exe" --purge-local-data' $0
        ${If} ${Errors}
        ${OrIf} $0 != 0
            MessageBox MB_ICONSTOP|MB_OK "未能清除全部 HageDesk 数据。请关闭占用这些文件的程序，然后重新运行卸载。" /SD IDOK
            SetErrorLevel 1
            Quit
        ${EndIf}
    ${EndIf}
    Call un.RemoveUsbmmiddDriver

    ; Delete main executable and uninstaller
    Delete "$INSTDIR\HageDesk.exe"
    Delete "$INSTDIR\hagedesk_updater.exe"
    Delete "$INSTDIR\hagedesk_service.exe"
    Delete "$INSTDIR\hagedesk_session_helper.exe"
    Delete "$INSTDIR\hagedesk_privacy_cursor_helper.exe"
    Delete "$INSTDIR\hagedesk_privacy_window.dll"
    Delete "$INSTDIR\uninstall.exe"

    ; Leave the install directory before removing it
    SetOutPath "$TEMP"

    ; Recursively delete installation directory
    RMDir /r "$INSTDIR"

    ; Delete desktop and start menu shortcuts
    Delete "$DESKTOP\${PRODUCT_NAME}.lnk"
    Delete "$SMPROGRAMS\${PRODUCT_NAME}.lnk"

    ; Delete registry uninstall entry
    DeleteRegKey HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}"

    ; Delete remembered install dir
    DeleteRegKey HKCU "Software\${PRODUCT_NAME}"
SectionEnd

; ------ Functions ------
Function un.DataPage
    !insertmacro MUI_HEADER_TEXT "卸载 HageDesk" "默认保留本地数据，供重新安装时使用。"
    nsDialogs::Create 1018
    Pop $0
    ${If} $0 == error
        Abort
    ${EndIf}
    ${NSD_CreateCheckbox} 0 4u 100% 14u "同时删除 HageDesk 本地数据"
    Pop $PurgeCheckbox
    ${NSD_CreateLabel} 12u 23u 94% 42u "删除本机设备 ID、保存的密码、可信设备、当前用户的设置和连接记录，以及应用和服务日志。删除后无法恢复。"
    Pop $0
    nsDialogs::Show
FunctionEnd

Function un.LeaveDataPage
    ${NSD_GetState} $PurgeCheckbox $PurgeLocalData
FunctionEnd

Function LaunchApp
    ${If} $UpdateMode = 1
        Return
    ${EndIf}
    Exec "$INSTDIR\HageDesk.exe"
FunctionEnd

Function .onInstFailed
    SetErrorLevel 1
FunctionEnd

Function StopInstalledService
    IfFileExists "$INSTDIR\HageDesk.exe" 0 stop_with_sc
    IfFileExists "$INSTDIR\hagedesk_service.exe" 0 stop_with_sc

    DetailPrint "Stopping existing HageDesk service"
    ExecWait '"$INSTDIR\HageDesk.exe" --service-stop' $0
    ${If} $0 = 0
        Return
    ${EndIf}

stop_with_sc:
    DetailPrint "Stopping existing HageDesk service via Service Control Manager"
    ExecWait '"$SYSDIR\sc.exe" stop ${PRODUCT_SERVICE_NAME}' $0
    ${If} $0 != 0
    ${AndIf} $0 != 1060
    ${AndIf} $0 != 1062
        MessageBox MB_ICONSTOP|MB_OK "Failed to stop the existing HageDesk service. The installation will be aborted."
        Abort
    ${EndIf}
    Sleep 1500
FunctionEnd

Function RegisterInstalledService
    IfFileExists "$INSTDIR\HageDesk.exe" 0 missing_service_binary
    IfFileExists "$INSTDIR\hagedesk_service.exe" 0 missing_service_binary
    IfFileExists "$INSTDIR\hagedesk_session_helper.exe" 0 missing_service_binary

    DetailPrint "Registering HageDesk service"
    ExecWait '"$INSTDIR\HageDesk.exe" --service-install' $0
    ${If} $0 != 0
        MessageBox MB_ICONSTOP|MB_OK "Failed to register the HageDesk service. The installation will be aborted."
        Abort
    ${EndIf}

    ; Preserve an existing unattended opt-in and resume it after upgrades.
    ; A fresh install still registers the ordinary on-demand lock-screen service.
    ${If} ${RunningX64}
        SetRegView 64
    ${EndIf}
    ReadRegDWORD $1 HKLM "Software\CrossDesk\Unattended" "Enabled"
    SetRegView 32
    ${If} $1 = 1
        ExecWait '"$INSTDIR\HageDesk.exe" --service-start' $0
        ${If} $0 != 0
            MessageBox MB_ICONEXCLAMATION|MB_OK "Could not restart the unattended host. Run HageDesk.exe --service-start from an administrator terminal."
        ${EndIf}
    ${EndIf}
    DetailPrint "HageDesk service registered"

    Return

missing_service_binary:
    MessageBox MB_ICONSTOP|MB_OK "HageDesk service files are missing from the installer package. The installation will be aborted."
    Abort
FunctionEnd

Function un.UnregisterInstalledService
    ; Also disarm unattended startup when removal must fall back to sc.exe.
    ${If} ${RunningX64}
        SetRegView 64
    ${EndIf}
    DeleteRegKey HKLM "Software\CrossDesk\Unattended"
    SetRegView 32
    IfFileExists "$INSTDIR\HageDesk.exe" 0 unregister_with_sc

    DetailPrint "Stopping HageDesk service"
    ExecWait '"$INSTDIR\HageDesk.exe" --service-stop' $0
    ${If} $0 = 0
        DetailPrint "Removing HageDesk service"
        ExecWait '"$INSTDIR\HageDesk.exe" --service-uninstall' $0
        ${If} $0 = 0
            Return
        ${EndIf}
    ${EndIf}

unregister_with_sc:
    DetailPrint "Removing HageDesk service via Service Control Manager"
    ExecWait '"$SYSDIR\sc.exe" stop ${PRODUCT_SERVICE_NAME}' $0
    ${If} $0 != 0
    ${AndIf} $0 != 1060
    ${AndIf} $0 != 1062
        MessageBox MB_ICONSTOP|MB_OK "Failed to stop the HageDesk service. Uninstall will be aborted."
        Abort
    ${EndIf}
    Sleep 1500

    ExecWait '"$SYSDIR\sc.exe" delete ${PRODUCT_SERVICE_NAME}' $0
    ${If} $0 != 0
    ${AndIf} $0 != 1060
        MessageBox MB_ICONSTOP|MB_OK "Failed to remove the HageDesk service. Uninstall will be aborted."
        Abort
    ${EndIf}
FunctionEnd

; The session helper (or an elevated CrossDesk) installs the bundled usbmmidd
; driver on first headless use and records HKLM\SOFTWARE\CrossDesk\
; UsbmmiddDriverInstalled in the 64-bit registry view. Only a driver CrossDesk
; installed is removed here; one set up by the user for other software stays.
; The native driver installer resolves usbmmIdd.dll relative to the working
; directory, so run it from the driver folder. Failures are logged, not fatal:
; the driver can still be removed from Device Manager.
Function un.RemoveUsbmmiddDriver
    ${If} ${RunningX64}
        StrCpy $3 "$INSTDIR\usbmmidd_v2\deviceinstaller64.exe"
        SetRegView 64
    ${Else}
        StrCpy $3 "$INSTDIR\usbmmidd_v2\deviceinstaller.exe"
    ${EndIf}
    ClearErrors
    ReadRegDWORD $0 HKLM "Software\${PRODUCT_NAME}" "UsbmmiddDriverInstalled"
    ${If} ${Errors}
        Goto done
    ${EndIf}

    ; 1 = installed by CrossDesk, 2 = removal attempted or pending.
    ; A device with the same hardware ID may have been installed since the
    ; last uninstall. A pending marker permits only a read-only query.
    ${If} $0 == 1
        ; Record the attempt first so interruption cannot authorize another removal.
        ClearErrors
        WriteRegDWORD HKLM "Software\${PRODUCT_NAME}" "UsbmmiddDriverInstalled" 2
        ${If} ${Errors}
            DetailPrint "Could not record pending usbmmidd removal; leaving the driver untouched"
            Goto done
        ${EndIf}
    ${ElseIf} $0 != 2
        Goto done
    ${EndIf}

    IfFileExists "$3" 0 done
    SetOutPath "$INSTDIR\usbmmidd_v2"
    ${If} $0 == 2
        Goto confirm_absence
    ${EndIf}

    DetailPrint "Removing the usbmmidd virtual display driver installed by CrossDesk"
    ; Unplug every virtual monitor first (the driver allows up to four).
    StrCpy $1 0
unplug_loop:
    nsExec::ExecToLog '"$3" enableidd 0'
    Pop $2
    IntOp $1 $1 + 1
    ${If} $2 = 0
    ${AndIf} $1 < 4
        Goto unplug_loop
    ${EndIf}
    nsExec::ExecToLog '"$3" stop usbmmidd'
    Pop $2
    nsExec::ExecToLog '"$3" remove usbmmidd'
    Pop $2
    ${If} $2 = 1
        DetailPrint "usbmmidd driver removal requires a restart; keeping its installation marker"
        Goto leave_driver_dir
    ${ElseIf} $2 != 0
        DetailPrint "usbmmidd driver removal returned $2; keeping its installation marker. Remove 'USB Mobile Monitor Virtual Display' from Device Manager if it remains"
        Goto leave_driver_dir
    ${EndIf}

confirm_absence:
    ; DevCon may return zero even when a per-device removal failed. Check all
    ; devices (including non-present ones) and require the bundled tool's exact
    ; absence message; errors, unknown or truncated output must keep ownership.
    nsExec::ExecToStack '"$3" findall usbmmidd'
    Pop $2
    Pop $4
    ${If} $2 != 0
    ${OrIf} $4 S!= "No matching devices found.$\r$\n"
        DetailPrint "Could not confirm usbmmidd removal (query returned $2); keeping its installation marker"
        DetailPrint "$4"
        Goto leave_driver_dir
    ${EndIf}

    DeleteRegValue HKLM "Software\${PRODUCT_NAME}" "UsbmmiddDriverInstalled"
    DeleteRegKey /ifempty HKLM "Software\${PRODUCT_NAME}"

leave_driver_dir:
    SetOutPath "$TEMP"
done:
    SetRegView 32
FunctionEnd
