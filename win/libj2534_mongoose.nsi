Unicode true
ManifestDPIAware true
SetCompressor /SOLID lzma
RequestExecutionLevel admin

!include LogicLib.nsh
!include MUI2.nsh

!ifndef DLL
!define DLL "../libj2534_mongoose.dll"
!endif
!ifndef DLL64
!define DLL64 "../libj2534_mongoose64.dll"
!endif
!ifndef OUTFILE
!define OUTFILE "../dist/libj2534_mongoose-setup.exe"
!endif

!define PRODUCT "libj2534_mongoose"
!define PASSTHRU_KEY "SOFTWARE\PassThruSupport.04.04\libj2534_mongoose - MongoosePro GM II"
!define UNINSTALL_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\${PRODUCT}"

Name "${PRODUCT}"
Caption "${PRODUCT}: J2534 driver for the MongoosePro GM II"
OutFile "${OUTFILE}"
InstallDir "$PROGRAMFILES64\${PRODUCT}"

!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

!macro RequireAdmin
	UserInfo::GetAccountType
	Pop $0
	${If} $0 != "admin"
		MessageBox MB_ICONSTOP "Run this as an administrator." /SD IDOK
		SetErrorLevel 740
		Quit
	${EndIf}
!macroend

!macro PassThruKey FILE
	WriteRegStr HKLM "${PASSTHRU_KEY}" "Name" "MongoosePro GM II (libj2534_mongoose)"
	WriteRegStr HKLM "${PASSTHRU_KEY}" "Vendor" "libj2534_mongoose"
	WriteRegStr HKLM "${PASSTHRU_KEY}" "FunctionLibrary" "$INSTDIR\${FILE}"
	WriteRegDWORD HKLM "${PASSTHRU_KEY}" "CAN" 1
	WriteRegDWORD HKLM "${PASSTHRU_KEY}" "ISO15765" 1
	WriteRegDWORD HKLM "${PASSTHRU_KEY}" "ISO9141" 1
	WriteRegDWORD HKLM "${PASSTHRU_KEY}" "ISO14230" 1
	WriteRegDWORD HKLM "${PASSTHRU_KEY}" "J1850VPW" 1
	WriteRegDWORD HKLM "${PASSTHRU_KEY}" "J1850PWM" 0
	WriteRegDWORD HKLM "${PASSTHRU_KEY}" "CAN_PS" 1
	WriteRegDWORD HKLM "${PASSTHRU_KEY}" "ISO15765_PS" 1
	WriteRegDWORD HKLM "${PASSTHRU_KEY}" "SW_CAN_PS" 1
	WriteRegDWORD HKLM "${PASSTHRU_KEY}" "SW_ISO15765_PS" 1
	WriteRegDWORD HKLM "${PASSTHRU_KEY}" "ISO9141_PS" 1
	WriteRegDWORD HKLM "${PASSTHRU_KEY}" "ISO14230_PS" 1
	WriteRegDWORD HKLM "${PASSTHRU_KEY}" "J1850VPW_PS" 1
!macroend

Function .onInit
	!insertmacro RequireAdmin
FunctionEnd

Function un.onInit
	!insertmacro RequireAdmin
FunctionEnd

Section "-uninstaller"
	SetOutPath "$INSTDIR"
	WriteUninstaller "$INSTDIR\uninstall.exe"
	SetRegView 64
	WriteRegStr HKLM "${UNINSTALL_KEY}" "DisplayName" "${PRODUCT} (J2534 driver for MongoosePro GM II)"
	WriteRegStr HKLM "${UNINSTALL_KEY}" "Publisher" "${PRODUCT}"
	!ifdef VERSION
	WriteRegStr HKLM "${UNINSTALL_KEY}" "DisplayVersion" "${VERSION}"
	!endif
	WriteRegStr HKLM "${UNINSTALL_KEY}" "InstallLocation" "$INSTDIR"
	WriteRegStr HKLM "${UNINSTALL_KEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
	WriteRegStr HKLM "${UNINSTALL_KEY}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
	WriteRegDWORD HKLM "${UNINSTALL_KEY}" "NoModify" 1
	WriteRegDWORD HKLM "${UNINSTALL_KEY}" "NoRepair" 1
SectionEnd

Section "32-bit driver (32-bit J2534 applications)"
	SetOutPath "$INSTDIR"
	File "/oname=libj2534_mongoose.dll" "${DLL}"
	SetRegView 32
	!insertmacro PassThruKey libj2534_mongoose.dll
SectionEnd

Section "64-bit driver (64-bit J2534 applications)"
	SetOutPath "$INSTDIR"
	File "/oname=libj2534_mongoose64.dll" "${DLL64}"
	SetRegView 64
	!insertmacro PassThruKey libj2534_mongoose64.dll
SectionEnd

Section "Uninstall"
	SetRegView 32
	DeleteRegKey HKLM "${PASSTHRU_KEY}"
	DeleteRegKey /ifempty HKLM "SOFTWARE\PassThruSupport.04.04"
	SetRegView 64
	DeleteRegKey HKLM "${PASSTHRU_KEY}"
	DeleteRegKey /ifempty HKLM "SOFTWARE\PassThruSupport.04.04"
	DeleteRegKey HKLM "${UNINSTALL_KEY}"
	Delete /REBOOTOK "$INSTDIR\libj2534_mongoose.dll"
	Delete /REBOOTOK "$INSTDIR\libj2534_mongoose64.dll"
	Delete /REBOOTOK "$INSTDIR\uninstall.exe"
	RMDir /REBOOTOK "$INSTDIR"
SectionEnd
