Unicode true
RequestExecutionLevel admin
ManifestDPIAware true
!include "MUI2.nsh"
!include "FileFunc.nsh"
!include "x64.nsh"
!include "nsDialogs.nsh"
!include "LogicLib.nsh"
Name "PrintIS ${VERSION}"
OutFile "../dist/PrintIS-Client-Setup.exe"
InstallDir "$PROGRAMFILES64\PrintIS"
SetCompressor /SOLID lzma
VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "PrintIS"
VIAddVersionKey "FileDescription" "Установка клиента PrintIS"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "PrintIS"
Var IP
Var Port
Var HostEdit
Var PortEdit
Var DeskFlag
Var StartFlag
Var DeskBox
Var StartBox
Var Result
Var Options
!define Unkey "Software\Microsoft\Windows\CurrentVersion\Uninstall\PrintIS"
!insertmacro MUI_PAGE_DIRECTORY
Page custom AddressPage ReadAddress
Page custom TestPage
Page custom ExtraPage ReadExtra
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_RUN "$INSTDIR\printis-client.exe"
!define MUI_FINISHPAGE_RUN_TEXT "Запустить PrintIS"
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "Russian"

Function .onInit
 SetRegView 64
 SetShellVarContext all
 ${GetParameters} $Options
 ClearErrors
 ${GetOptions} $Options "/SILENT" $0
 ${Unless} ${Errors}
   SetSilent silent
 ${EndUnless}
 ${Unless} ${RunningX64}
   MessageBox MB_ICONSTOP "Нужна 64-разрядная версия Windows." /SD IDOK
   SetErrorLevel 1
   Quit
 ${EndUnless}
 ReadRegStr $0 HKLM "Software\PrintIS" "Path"
 StrCpy $DeskFlag 1
 StrCpy $StartFlag 0
 StrCpy $Port "8080"
 ${If} $0 != ""
   StrCpy $INSTDIR $0
   ReadRegStr $IP HKLM "Software\PrintIS" "Server"
   ReadRegStr $Port HKLM "Software\PrintIS" "Port"
   ReadRegDWORD $DeskFlag HKLM "Software\PrintIS" "DeskFlag"
   ReadRegDWORD $StartFlag HKLM "Software\PrintIS" "StartFlag"
 ${EndIf}
 ClearErrors
 ${GetOptions} $Options "/SERVER=" $0
 ${Unless} ${Errors}
   StrCpy $IP $0
 ${EndUnless}
 ClearErrors
 ${GetOptions} $Options "/PORT=" $0
 ${Unless} ${Errors}
   StrCpy $Port $0
 ${EndUnless}
 InitPluginsDir
 SetOutPath "$PLUGINSDIR\client"
 File /r "../build/bundle/*"
 IfSilent 0 end
 Call Validate
 ${If} $Result != 0
   SetErrorLevel 2
   Quit
 ${EndIf}
 end:
FunctionEnd

Function Validate
 StrCpy $Result 2
 ExecWait '"$PLUGINSDIR\client\printis-client.exe" --validate "$IP" "$Port"' $Result
FunctionEnd
Function AddressPage
 !insertmacro MUI_HEADER_TEXT "Подключение к серверу" "Укажите адрес, который выдал администратор."
 nsDialogs::Create 1018
 Pop $0
 ${NSD_CreateLabel} 0 8u 100% 14u "IP-адрес сервера PrintIS"
 Pop $0
 ${NSD_CreateText} 0 25u 62% 15u "$IP"
 Pop $HostEdit
 ${NSD_CreateLabel} 0 45u 100% 13u "Например, 192.168.1.10"
 Pop $0
 ${NSD_CreateLabel} 0 70u 100% 14u "Порт от 1 до 65535"
 Pop $0
 ${NSD_CreateText} 0 86u 32% 15u "$Port"
 Pop $PortEdit
 ${NSD_SetFocus} $HostEdit
 nsDialogs::Show
FunctionEnd
Function ReadAddress
 ${NSD_GetText} $HostEdit $IP
 ${NSD_GetText} $PortEdit $Port
 Call Validate
 ${If} $Result != 0
   MessageBox MB_ICONEXCLAMATION "Укажите корректный IPv4 и целый порт от 1 до 65535."
   Abort
 ${EndIf}
FunctionEnd
Function TestPage
 !insertmacro MUI_HEADER_TEXT "Проверка подключения" "Сервер $IP · порт $Port"
 nsDialogs::Create 1018
 Pop $0
 StrCpy $Result 3
 ExecWait '"$PLUGINSDIR\client\printis-client.exe" --probe "$IP" "$Port"' $Result
 ${If} $Result == 0
  StrCpy $1 "Сервер доступен, версия совпадает. Компьютер зарегистрирован."
 ${ElseIf} $Result == 4
  StrCpy $1 "Версия приложения не соответствует версии сервера. Для печати установите одинаковые версии."
 ${ElseIf} $Result == 5
  StrCpy $1 "Сервер отвечает. Для регистрации компьютера обратитесь к администратору."
 ${Else}
  StrCpy $1 "Сервер недоступен. Проверьте адрес и порт. Установку можно продолжить и подключиться позднее."
 ${EndIf}
 ${NSD_CreateLabel} 0 12u 100% 58u "$1"
 Pop $0
 ${NSD_CreateLabel} 0 82u 100% 35u "Для изменения адреса нажмите «Назад». После установки адрес можно изменить в настройках PrintIS."
 Pop $0
 nsDialogs::Show
FunctionEnd
Function ExtraPage
 !insertmacro MUI_HEADER_TEXT "Дополнительные параметры" "Выберите способы запуска приложения."
 nsDialogs::Create 1018
 Pop $0
 ${NSD_CreateCheckbox} 0 12u 100% 16u "Создать ярлык на рабочем столе"
 Pop $DeskBox
 ${NSD_SetState} $DeskBox $DeskFlag
 ${NSD_CreateCheckbox} 0 39u 100% 16u "Запускать свёрнутым при входе в Windows"
 Pop $StartBox
 ${NSD_SetState} $StartBox $StartFlag
 nsDialogs::Show
FunctionEnd
Function ReadExtra
 ${NSD_GetState} $DeskBox $DeskFlag
 ${NSD_GetState} $StartBox $StartFlag
FunctionEnd
Section
 SetOutPath "$INSTDIR"
 ClearErrors
 CopyFiles /SILENT "$PLUGINSDIR\client\*.*" "$INSTDIR"
 IfErrors failed
 WriteUninstaller "$INSTDIR\Uninstall.exe"
 WriteRegStr HKLM "Software\PrintIS" "Server" "$IP"
 WriteRegStr HKLM "Software\PrintIS" "Port" "$Port"
 WriteRegStr HKLM "Software\PrintIS" "Path" "$INSTDIR"
 WriteRegDWORD HKLM "Software\PrintIS" "DeskFlag" $DeskFlag
 WriteRegDWORD HKLM "Software\PrintIS" "StartFlag" $StartFlag
 WriteRegStr HKLM "${Unkey}" "DisplayName" "PrintIS"
 WriteRegStr HKLM "${Unkey}" "DisplayVersion" "${VERSION}"
 WriteRegStr HKLM "${Unkey}" "DisplayIcon" "$INSTDIR\printis-client.exe"
 WriteRegStr HKLM "${Unkey}" "UninstallString" '"$INSTDIR\Uninstall.exe"'
 WriteRegStr HKLM "${Unkey}" "QuietUninstallString" '"$INSTDIR\Uninstall.exe" /S'
 WriteRegDWORD HKLM "${Unkey}" "NoModify" 1
 WriteRegDWORD HKLM "${Unkey}" "NoRepair" 1
 CreateShortCut "$SMPROGRAMS\PrintIS.lnk" "$INSTDIR\printis-client.exe"
 Delete "$DESKTOP\PrintIS.lnk"
 Delete "$SMSTARTUP\PrintIS.lnk"
 ${If} $DeskFlag == 1
 CreateShortCut "$DESKTOP\PrintIS.lnk" "$INSTDIR\printis-client.exe"
 ${EndIf}
 ${If} $StartFlag == 1
 CreateShortCut "$SMSTARTUP\PrintIS.lnk" "$INSTDIR\printis-client.exe" "--minimized"
 ${EndIf}
 SetErrorLevel 0
 Goto done
 failed:
 MessageBox MB_ICONSTOP "Не удалось записать файлы. Закройте PrintIS и повторите установку." /SD IDOK
 SetErrorLevel 3
 Abort
 done:
SectionEnd
Section "Uninstall"
 SetRegView 64
 SetShellVarContext all
 Delete "$SMPROGRAMS\PrintIS.lnk"
 Delete "$SMSTARTUP\PrintIS.lnk"
 Delete "$DESKTOP\PrintIS.lnk"
 DeleteRegKey HKLM "${Unkey}"
 DeleteRegKey HKLM "Software\PrintIS"
 !include "../build/uninstall.nsh"
 Delete "$INSTDIR\Uninstall.exe"
 RMDir "$INSTDIR"
SectionEnd
