; DmsSetupScriptX64-cmake.nsi
; NSIS installer for GeoDMS Windows x64 — built from CMake release output
; Source: build/windows-x64-release/bin  (relative: ..\build\windows-x64-release\bin)
; Run from the nsi/ directory:
;   set GeoDmsVersion=19.5.0
;   "C:\Program Files (x86)\NSIS\makensis.exe" DmsSetupScriptX64-cmake.nsi

;--------------------------------

!define GeoDmsPlatform "x64"
!define CMakeBinDir "..\build\windows-x64-release\bin"

; Flavor suffix — c for cmake, so install dir / setup filename become
;   GeoDms<version>c   /   GeoDms<version>c-Setup-x64.exe
; and co-exist with the msbuild (m) and linux (l) outputs of the same version.
!define GeoDmsFlavor "c"

!define GeoDmsVersion "$%GeoDmsVersion%"
!echo "Current Version: ${GeoDmsVersion}"
Name "GeoDms${GeoDmsVersion}.${GeoDmsFlavor} for ${GeoDmsPlatform} (CMake)"

; The file to write — flavor suffix (`c`) is enough; the trailing `-cmake`
; in the older filename was redundant once GeoDmsFlavor was introduced.
OutFile "..\distr\GeoDms${GeoDmsVersion}.${GeoDmsFlavor}-Setup-${GeoDmsPlatform}.exe"

; The default installation directory
InstallDir $PROGRAMFILES64\ObjectVision\GeoDms${GeoDmsVersion}.${GeoDmsFlavor}

; Request application privileges for Windows Vista
RequestExecutionLevel admin

;--------------------------------

; Pages

Page directory
Page instfiles

;--------------------------------

Section "GeoDMS Program Folder"

  SetOutPath $INSTDIR
  CreateDirectory $INSTDIR

  ; Executables and scripts
  File ${CMakeBinDir}\GeoDmsRun.exe
  File ${CMakeBinDir}\GeoDmsGuiQt.exe
  File ${CMakeBinDir}\RewriteExpr.lsp
  File ${CMakeBinDir}\prelude.dms
  File ${CMakeBinDir}\profiler.py
  File ${CMakeBinDir}\regression.py

  ; Python ABI matrix (validated exactly before packaging)
  File ${CMakeBinDir}\geodms.cp*-win_amd64.pyd

  ; GeoDMS DLLs (Dm-prefixed in CMake build)
  File ${CMakeBinDir}\DmRtc.dll
  File ${CMakeBinDir}\DmShv.dll
  File ${CMakeBinDir}\DmStg.dll
  File ${CMakeBinDir}\DmStx.dll
  File ${CMakeBinDir}\DmClc.dll
  File ${CMakeBinDir}\DmGeo.dll

  File ${CMakeBinDir}\Qt6Core.dll
  File ${CMakeBinDir}\Qt6Gui.dll
  File ${CMakeBinDir}\Qt6Svg.dll
  File ${CMakeBinDir}\Qt6Widgets.dll
  File ${CMakeBinDir}\tinyxml2.dll

  ; Microsoft C/C++ runtime, shipped app-locally (mirrors DmsSetupScript.nsh for
  ; the msbuild flavor). Without these the install silently borrows the machine's
  ; VC++ redistributable; anything older than 14.40 has no __std_calloc_crt in
  ; msvcp140_atomic_wait.dll, which arrow.dll imports, and GeoDmsGuiQt.exe then
  ; fails to start with "procedure entry point ... not found". See #1186.
  ; These six are genuine imports of the shipped binaries, so a missing one must
  ; fail the packaging step rather than surface as a startup error on a user PC.
  File ${CMakeBinDir}\vcruntime140.dll
  File ${CMakeBinDir}\vcruntime140_1.dll
  File ${CMakeBinDir}\msvcp140.dll
  File ${CMakeBinDir}\msvcp140_1.dll
  File ${CMakeBinDir}\msvcp140_2.dll
  File ${CMakeBinDir}\msvcp140_atomic_wait.dll
  ; Part of the same redistributable and deployed alongside the six above, but
  ; not imported by anything we ship -- /nonfatal so a redist layout change
  ; cannot break the build over a DLL nobody loads.
  File /nonfatal ${CMakeBinDir}\concrt140.dll
  File /nonfatal ${CMakeBinDir}\msvcp140_codecvt_ids.dll

  ; vcpkg third-party DLLs
  File ${CMakeBinDir}\fftw3.dll
  File ${CMakeBinDir}\fftw3f.dll
  File ${CMakeBinDir}\gdal.dll
  File ${CMakeBinDir}\tiff.dll
  File ${CMakeBinDir}\arrow.dll
  File ${CMakeBinDir}\brotlicommon.dll
  File ${CMakeBinDir}\brotlidec.dll
  File ${CMakeBinDir}\brotlienc.dll
  File ${CMakeBinDir}\bz2.dll
  File ${CMakeBinDir}\freexl-1.dll
  File ${CMakeBinDir}\geos.dll
  File ${CMakeBinDir}\geos_c.dll
  File ${CMakeBinDir}\geotiff.dll
  File ${CMakeBinDir}\gif.dll
  File ${CMakeBinDir}\gmp-10.dll
  File ${CMakeBinDir}\hdf5.dll
  File ${CMakeBinDir}\hdf5_hl.dll
  File ${CMakeBinDir}\iconv-2.dll
  File ${CMakeBinDir}\jpeg62.dll
  File ${CMakeBinDir}\json-c.dll
  File ${CMakeBinDir}\Lerc.dll
  File ${CMakeBinDir}\libcrypto-3-x64.dll
  File ${CMakeBinDir}\libcurl.dll
  File ${CMakeBinDir}\libexpat.dll
  File ${CMakeBinDir}\liblzma.dll
  File ${CMakeBinDir}\libpng16.dll
  File ${CMakeBinDir}\LIBPQ.dll
  File ${CMakeBinDir}\libsharpyuv.dll
  File ${CMakeBinDir}\libssl-3-x64.dll
  File ${CMakeBinDir}\libwebp.dll
  File ${CMakeBinDir}\libxml2.dll
  File ${CMakeBinDir}\lz4.dll
  File ${CMakeBinDir}\minizip.dll
  File ${CMakeBinDir}\mpfr-6.dll
  File ${CMakeBinDir}\netcdf.dll
  File ${CMakeBinDir}\openjp2.dll
  File ${CMakeBinDir}\parquet.dll
  File ${CMakeBinDir}\pcre2-8.dll
  File ${CMakeBinDir}\proj_9.dll
  File ${CMakeBinDir}\qhull_r.dll
  File ${CMakeBinDir}\snappy.dll
  File ${CMakeBinDir}\spatialite.dll
  File ${CMakeBinDir}\sqlite3.dll
  File ${CMakeBinDir}\szip.dll
  File ${CMakeBinDir}\z.dll
  File ${CMakeBinDir}\zstd.dll

  ; Notepad++ syntax definition
  File ..\res\NotePadPlusPlus\GeoDMS_npp_def.xml
  ; Ship the VS Code extension WITH the product, not only into a user profile.
  ; The profile copy in the section below lands in the profile of whoever ran the
  ; setup -- which is elevated, so often not the account that edits .dms files.
  ; This copy is the one a user can always find; README names the .vsix releases.
  SetOutPath "$INSTDIR\VSCode\geodms-language"
  File /r "..\res\Visual Studio Code\local.geodms-language-0.0.2\*"
  SetOutPath "$INSTDIR\VSCode"
  File "..\res\Visual Studio Code\README-vscode-extension.txt"
  SetOutPath $INSTDIR

  ; The GPL of GeoDMS and the licence texts of the bundled libraries (#1371), as in
  ; DmsSetupScript.nsh: tools\setup_licences.py writes the licenses folder from the File lines of
  ; this script right before makensis runs, and checks the installation against it afterwards.
  File ..\license.txt
  SetOutPath $INSTDIR\licenses
  File /r ${CMakeBinDir}\licenses\*
  SetOutPath $INSTDIR

  WriteUninstaller $INSTDIR\uninstaller.exe

  ; Register in Windows "Apps & Features" so the install is visible there
  ; and can be removed via the standard system UI. Subkey includes flavor
  ; so side-by-side .m/.c/.g/.l installs of the same version each get their
  ; own row. See issue #499.
  !define UninstKey "Software\Microsoft\Windows\CurrentVersion\Uninstall\GeoDms${GeoDmsVersion}.${GeoDmsFlavor}"
  SetRegView 64
  WriteRegStr   HKLM "${UninstKey}" "DisplayName"          "GeoDMS ${GeoDmsVersion}.${GeoDmsFlavor} (${GeoDmsPlatform})"
  WriteRegStr   HKLM "${UninstKey}" "DisplayVersion"       "${GeoDmsVersion}.${GeoDmsFlavor}"
  WriteRegStr   HKLM "${UninstKey}" "Publisher"            "Object Vision B.V."
  WriteRegStr   HKLM "${UninstKey}" "URLInfoAbout"         "https://github.com/ObjectVision/GeoDMS"
  WriteRegStr   HKLM "${UninstKey}" "InstallLocation"      "$INSTDIR"
  WriteRegStr   HKLM "${UninstKey}" "DisplayIcon"          "$INSTDIR\GeoDmsGuiQt.exe"
  WriteRegStr   HKLM "${UninstKey}" "UninstallString"      '"$INSTDIR\uninstaller.exe"'
  WriteRegStr   HKLM "${UninstKey}" "QuietUninstallString" '"$INSTDIR\uninstaller.exe" /S'
  WriteRegDWORD HKLM "${UninstKey}" "NoModify" 1
  WriteRegDWORD HKLM "${UninstKey}" "NoRepair" 1

  ; Qt plugin subdirectories. No generic, networkinformation and tls: their plugins import
  ; Qt6Network.dll, which GeoDmsGuiQt does not use and no setup installs, so Windows cannot
  ; load them (#1374).
  SetOutPath $INSTDIR\iconengines
  File ${CMakeBinDir}\iconengines\*.*

  SetOutPath $INSTDIR\imageformats
  File ${CMakeBinDir}\imageformats\*.*

  SetOutPath $INSTDIR\platforms
  File ${CMakeBinDir}\platforms\*.*

  SetOutPath $INSTDIR\styles
  File ${CMakeBinDir}\styles\*.*

  ; Qt translations: /nonfatal because the cmake build only stages this
  ; directory when Qt's qttranslations component is present on the build
  ; machine. Recipients can still localize via system Qt if needed.
  SetOutPath $INSTDIR\translations
  File /nonfatal ${CMakeBinDir}\translations\*.*

  ; Geographic data
  SetOutPath $INSTDIR\gdaldata
  File ${CMakeBinDir}\gdaldata\*.*

  SetOutPath $INSTDIR\proj4data
  File ${CMakeBinDir}\proj4data\*.*

  ; Fonts
  SetOutPath $INSTDIR\misc\fonts
  File ${CMakeBinDir}\misc\fonts\*.*

  ; DMS library scripts
  SetOutPath $INSTDIR\library
  File ${CMakeBinDir}\library\*.*

  SetOutPath $INSTDIR\library\basedata_nl
  File ${CMakeBinDir}\library\basedata_nl\*.*

  SetOutPath $INSTDIR\library\basedata_nl\rdc
  File ${CMakeBinDir}\library\basedata_nl\rdc\*.*

  SetOutPath $INSTDIR\library\geometry
  File ${CMakeBinDir}\library\geometry\*.*

  SetOutPath $INSTDIR\examples
  File ${CMakeBinDir}\examples\*.*

  ; typed-function testcases battery (also the regression suite: run via
  ; examples\testcases\run_testcases.bat against the installed GeoDmsRun)
  SetOutPath $INSTDIR\examples\testcases
  File ${CMakeBinDir}\examples\testcases\*.*
  ; its fixtures (#1271): the flat *.* above does not descend, and 17 cases read data\
  ; (\* rather than \*.*: data\strfiles has no dot, and only Win32 matching lets *.* pass it)
  SetOutPath $INSTDIR\examples\testcases\data
  File /r ${CMakeBinDir}\examples\testcases\data\*

  ; Start menu shortcuts
  IfSilent skip_set_all
    MessageBox MB_YESNO 'Install startmenu shortcuts for all users?' IDNO skip_set_all
    SetShellVarContext all
  skip_set_all:

  CreateDirectory "$SMPROGRAMS\GeoDMS\version${GeoDmsVersion}"
  ; SW_SHOWNORMAL, not SW_SHOWMAXIMIZED: Explorer passes a shortcut's "Run:" field to
  ; CreateProcess as STARTUPINFO.wShowWindow, and Windows lets that OVERRIDE the nCmdShow of
  ; the process's first ShowWindow call, so a maximized shortcut beat the window placement the
  ; GUI restores at startup -- the window flashed at its remembered spot and was maximized by
  ; the shell right after. Harmless while the GUI always came up maximized anyway; since 20.0.0
  ; it remembers its placement, so the flag has to go.
  CreateShortCut "$SMPROGRAMS\GeoDMS\version${GeoDmsVersion}\GeoDms Qt GUI ${GeoDmsVersion}.lnk" "$INSTDIR\GeoDmsGuiQt.exe" "" "$INSTDIR\GeoDmsGuiQt.exe" 0 SW_SHOWNORMAL    "" "Preview the new GeoDMS GuiQt"
  CreateShortCut "$SMPROGRAMS\GeoDMS\version${GeoDmsVersion}\uninstall.lnk" "$INSTDIR\uninstaller.exe" "" "$INSTDIR\uninstaller.exe" 0 SW_SHOWNORMAL "" "Remove the Geographic Data & Model Software"

SectionEnd

;--------------------------------

Section "Install VSCode extension"

  CreateDirectory "$PROFILE\.vscode"
  CreateDirectory "$PROFILE\.vscode\extensions"
  CreateDirectory "$PROFILE\.vscode\extensions\local.geodms-language-0.0.2"

  SetOutPath "$PROFILE\.vscode\extensions\local.geodms-language-0.0.2"
  File /r "..\res\Visual Studio Code\local.geodms-language-0.0.2\*"

SectionEnd

;--------------------------------

Section uninstall

  Delete $INSTDIR\GeoDmsRun.exe
  Delete $INSTDIR\GeoDmsGuiQt.exe
  Delete $INSTDIR\RewriteExpr.lsp
  Delete $INSTDIR\prelude.dms
  Delete $INSTDIR\profiler.py
  Delete $INSTDIR\regression.py
  Delete $INSTDIR\geodms*.pyd
  Delete $INSTDIR\GeoDMS_npp_def.xml
  Delete $INSTDIR\license.txt

  ; The shipped VS Code extension and the licence texts have nested folders, so remove them as trees.
  RMDir /r "$INSTDIR\VSCode"
  RMDir /r $INSTDIR\licenses

  Delete $INSTDIR\*.dll
  Delete $INSTDIR\*.pyd

  Delete $INSTDIR\gdaldata\*.*
  Delete $INSTDIR\iconengines\*.*
  Delete $INSTDIR\imageformats\*.*
  Delete $INSTDIR\misc\fonts\*.*
  Delete $INSTDIR\platforms\*.*
  Delete $INSTDIR\proj4data\*.*
  Delete $INSTDIR\styles\*.*
  Delete $INSTDIR\translations\*.*
  ; The setup no longer installs the Qt plugin folders generic, networkinformation and tls (#1374).
  ; Their lines stay, here and among the RMDIR lines below, so that the uninstaller of this setup,
  ; installed over an installation of the same version by an older setup, still removes them;
  ; they do nothing when the folders are absent.
  Delete $INSTDIR\generic\*.*
  Delete $INSTDIR\networkinformation\*.*
  Delete $INSTDIR\tls\*.*
  Delete $INSTDIR\library\geometry\*.*
  Delete $INSTDIR\library\basedata_nl\rdc\*.*
  Delete $INSTDIR\library\basedata_nl\*.*
  Delete $INSTDIR\library\*.*
  RMDir /r $INSTDIR\examples\testcases\data
  Delete $INSTDIR\examples\testcases\*.*
  Delete $INSTDIR\examples\*.*

  Delete "$SMPROGRAMS\GeoDMS\version${GeoDmsVersion}\GeoDms Qt GUI ${GeoDmsVersion}.lnk"
  Delete "$SMPROGRAMS\GeoDMS\version${GeoDmsVersion}\uninstall.lnk"
  Delete $INSTDIR\uninstaller.exe

  RMDIR $SMPROGRAMS\GeoDMS\version${GeoDmsVersion}
  RMDIR $SMPROGRAMS\GeoDMS
  RMDIR $INSTDIR\gdaldata
  RMDIR $INSTDIR\iconengines
  RMDIR $INSTDIR\imageformats
  RMDIR $INSTDIR\misc\fonts
  RMDIR $INSTDIR\misc
  RMDIR $INSTDIR\platforms
  RMDIR $INSTDIR\proj4data
  RMDIR $INSTDIR\styles
  RMDIR $INSTDIR\translations
  RMDIR $INSTDIR\generic
  RMDIR $INSTDIR\networkinformation
  RMDIR $INSTDIR\tls
  RMDIR $INSTDIR\library\geometry
  RMDIR $INSTDIR\library\basedata_nl\rdc
  RMDIR $INSTDIR\library\basedata_nl
  RMDIR $INSTDIR\library
  RMDIR $INSTDIR\examples\testcases
  RMDIR $INSTDIR\examples

  ; Remove the Apps & Features entry created at install time (issue #499).
  SetRegView 64
  DeleteRegKey HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\GeoDms${GeoDmsVersion}.${GeoDmsFlavor}"

  RMDIR $INSTDIR

SectionEnd
