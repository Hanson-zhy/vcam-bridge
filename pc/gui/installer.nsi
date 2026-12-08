; VCam Bridge 安装包（NSIS）
;
; 用 --onedir 打出来的文件夹做安装源：安装后程序直接跑目录里的 exe，
; 不需要像单文件版那样每次启动都解压几十 MB 到临时目录，启动快 3-5 倍。
;
; 编译（在 pc/gui 目录下）：
;   makensis /DARCH=x86_64 /DVERSION=0.1.0 installer.nsi
;
; 产物：dist\VCamConsole-<ARCH>-setup.exe

Unicode true

!include "MUI2.nsh"

!ifndef ARCH
  !define ARCH "x86_64"
!endif
!ifndef VERSION
  !define VERSION "0.1.0"
!endif

!define EXENAME "VCamConsole-${ARCH}.exe"

Name "VCam Bridge ${VERSION} (${ARCH})"
OutFile "dist\VCamConsole-${ARCH}-setup.exe"
InstallDir "$LOCALAPPDATA\VCamBridge"
InstallDirRegKey HKCU "Software\VCamBridge" "InstallDir"
RequestExecutionLevel user          ; 不申请管理员权限，装到用户目录
SetCompressor /SOLID lzma
ShowInstDetails show
ShowUninstDetails show

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "SimpChinese"

Section "VCam Bridge" SecMain
  SetOutPath "$INSTDIR"
  ; onedir 打出来的整个文件夹
  File /r "dist\VCamConsole-${ARCH}\*.*"

  CreateShortCut "$DESKTOP\VCam Bridge.lnk" "$INSTDIR\${EXENAME}"
  CreateDirectory "$SMPROGRAMS\VCam Bridge"
  CreateShortCut "$SMPROGRAMS\VCam Bridge\VCam Bridge.lnk" "$INSTDIR\${EXENAME}"
  CreateShortCut "$SMPROGRAMS\VCam Bridge\卸载.lnk" "$INSTDIR\uninstall.exe"

  WriteRegStr HKCU "Software\VCamBridge" "InstallDir" "$INSTDIR"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\VCamBridge" "DisplayName" "VCam Bridge"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\VCamBridge" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\VCamBridge" "UninstallString" "$INSTDIR\uninstall.exe"

  WriteUninstaller "$INSTDIR\uninstall.exe"
SectionEnd

Section "Uninstall"
  Delete "$DESKTOP\VCam Bridge.lnk"
  RMDir /r "$SMPROGRAMS\VCam Bridge"
  RMDir /r "$INSTDIR"
  DeleteRegKey HKCU "Software\VCamBridge"
  DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\VCamBridge"
SectionEnd
