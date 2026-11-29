; DmsSetupScript
;--------------------------------

!define GeoDmsVersion "$%GeoDmsVersion%"
!ifndef GeoDmsBinDir
  !define GeoDmsBinDir "..\bin\Release\${GeoDmsPlatform}"
!endif
!echo "Current Version: {GeoDmsVersion}"
Name "GeoDms${GeoDmsVersion}.${GeoDmsFlavor} for ${GeoDmsPlatform}"


; The file to write
OutFile "..\distr\GeoDms${GeoDmsVersion}.${GeoDmsFlavor}-Setup-${GeoDmsPlatform}.exe"

; The default installation directory
InstallDir ${PlatformPF}\ObjectVision\GeoDms${GeoDmsVersion}.${GeoDmsFlavor}

; Request application privileges for Windows Vista
RequestExecutionLevel admin ; required for writing in program files and start menu

;--------------------------------

; Pages

Page directory
Page instfiles

;--------------------------------

; The stuff to install
Section "GeoDMS Program Folder" ;No components page, name is not important

  ; Set output path to the installation directory.
  SetOutPath $INSTDIR
  
  CreateDirectory $INSTDIR
  File ${GeoDmsBinDir}\GeoDmsRun.exe
  File ${GeoDmsBinDir}\GeoDmsGuiQt.exe
  File ${GeoDmsBinDir}\RewriteExpr.lsp
  File ${GeoDmsBinDir}\prelude.dms
  File ${GeoDmsBinDir}\profiler.py
  File ${GeoDmsBinDir}\regression.py

!ifdef GeoDmsGlobio
  ; The G output is wiped before every release build and its dependency-closure
  ; verifier rejects gdal.dll, so package its validated DLL set as one unit.
  ; Excluded: what the glob sweeps up that nothing in bin_GLOBIO actually imports,
  ; and that the curated m/c lists below therefore also omit. Verified by scanning
  ; the import tables of every dll/exe/pyd in the output; redo that scan before
  ; assuming an entry here is still dead weight.
  ;   opengl32sw    software-OpenGL fallback, ~20 MB
  ;   D3Dcompiler_47, dxcompiler, dxil  shader compilers, ~15 MB for the last two
  ;   Qt6Network    imported by nothing this setup installs; windeployqt deploys it only for
  ;                 the plugin generic\qtuiotouchplugin, a plugin type it is told to skip (#1374)
  ;   boost_*       GeoDMS links no compiled boost (only header-only libs); these
  ;                 reach bin_GLOBIO from vcpkg_installed_GLOBIO and reference
  ;                 only each other
  ; Together ~6 MB of the setup. g stays some MB above m/c regardless, because
  ; conda's GDAL 3.1.4 drags in a much wider driver closure than vcpkg's build
  ; (tiledb, poppler, xerces-c, cfitsio, hdf, krb5, openssl) and those ARE
  ; load-bearing -- only partly offset by m carrying arrow and parquet, which
  ; GDAL 3.1.4 does not use.
  File /x opengl32sw.dll /x D3Dcompiler_47.dll /x dxcompiler.dll /x dxil.dll /x Qt6Network.dll /x boost_*.dll ${GeoDmsBinDir}\*.dll
!else
  File ${GeoDmsBinDir}\Rtc.dll
  File ${GeoDmsBinDir}\Shv.dll
  File ${GeoDmsBinDir}\Stg.dll
  File ${GeoDmsBinDir}\Stx.dll
  File ${GeoDmsBinDir}\Clc.dll
  File ${GeoDmsBinDir}\Geo.dll

  File ${GeoDmsBinDir}\Qt6Core.dll
  File ${GeoDmsBinDir}\Qt6Gui.dll
  File ${GeoDmsBinDir}\Qt6Svg.dll
  File ${GeoDmsBinDir}\Qt6Widgets.dll
  File ${GeoDmsBinDir}\tinyxml2.dll
  
  File ${GeoDmsBinDir}\vccorlib140.dll
  File ${GeoDmsBinDir}\vcomp140.dll
  File ${GeoDmsBinDir}\vcruntime140.dll
  File ${GeoDmsBinDir}\vcruntime140_1.dll
  File ${GeoDmsBinDir}\vcruntime140_threads.dll
  File ${GeoDmsBinDir}\concrt140.dll
  File ${GeoDmsBinDir}\msvcp140.dll
  File ${GeoDmsBinDir}\msvcp140_1.dll
  File ${GeoDmsBinDir}\msvcp140_2.dll
  File ${GeoDmsBinDir}\msvcp140_atomic_wait.dll
  File ${GeoDmsBinDir}\msvcp140_codecvt_ids.dll

  File ${GeoDmsBinDir}\fftw3.dll
  File ${GeoDmsBinDir}\fftw3f.dll
  File ${GeoDmsBinDir}\gdal.dll
  File ${GeoDmsBinDir}\tiff.dll
  File ${GeoDmsBinDir}\arrow.dll
  File ${GeoDmsBinDir}\brotlicommon.dll
  File ${GeoDmsBinDir}\brotlidec.dll
  File ${GeoDmsBinDir}\brotlienc.dll
  File ${GeoDmsBinDir}\bz2.dll
  File ${GeoDmsBinDir}\freexl-1.dll
  File ${GeoDmsBinDir}\geos.dll
  File ${GeoDmsBinDir}\geos_c.dll
  File ${GeoDmsBinDir}\geotiff.dll
  File ${GeoDmsBinDir}\gif.dll
  File ${GeoDmsBinDir}\gmp-10.dll
  File ${GeoDmsBinDir}\hdf5.dll
  File ${GeoDmsBinDir}\hdf5_hl.dll
  File ${GeoDmsBinDir}\iconv-2.dll
  File ${GeoDmsBinDir}\jpeg62.dll
  File ${GeoDmsBinDir}\json-c.dll
  File ${GeoDmsBinDir}\Lerc.dll
  File ${GeoDmsBinDir}\libcrypto-3-x64.dll
  File ${GeoDmsBinDir}\libcurl.dll
  File ${GeoDmsBinDir}\libexpat.dll
  File ${GeoDmsBinDir}\liblzma.dll
  File ${GeoDmsBinDir}\libpng16.dll
  File ${GeoDmsBinDir}\LIBPQ.dll
  File ${GeoDmsBinDir}\libsharpyuv.dll
  File ${GeoDmsBinDir}\libssl-3-x64.dll
  File ${GeoDmsBinDir}\libwebp.dll
  File ${GeoDmsBinDir}\libxml2.dll
  File ${GeoDmsBinDir}\lz4.dll
  File ${GeoDmsBinDir}\minizip.dll
  File ${GeoDmsBinDir}\mpfr-6.dll
  File ${GeoDmsBinDir}\netcdf.dll
  File ${GeoDmsBinDir}\openjp2.dll
  File ${GeoDmsBinDir}\parquet.dll
  File ${GeoDmsBinDir}\pcre2-8.dll
  File ${GeoDmsBinDir}\proj_9.dll
  File ${GeoDmsBinDir}\qhull_r.dll
  File ${GeoDmsBinDir}\snappy.dll
  File ${GeoDmsBinDir}\spatialite.dll
  File ${GeoDmsBinDir}\sqlite3.dll
  File ${GeoDmsBinDir}\szip.dll
  File ${GeoDmsBinDir}\z.dll
  File ${GeoDmsBinDir}\zstd.dll
!endif

  ; The pre-package verifier requires the exact configured ABI matrix, so this
  ; wildcard cannot silently admit a stale or missing binding.
  File ${GeoDmsBinDir}\geodms.cp*-${GeoDmsPythonPlatformTag}.pyd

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

  ; The GPL of GeoDMS, and beside it the licence texts of the libraries this setup bundles, with
  ; README.txt, a table of every binary it installs and the file with its licence (#1371).
  ; tools\setup_licences.py writes the licenses folder into the output folder right before
  ; makensis runs: it reads the File lines of this script, and stops on a line it cannot read and
  ; on a binary without a known licence. After the install it checks the installed binaries
  ; against the table. A new File line, or a new command in this script, is therefore read by
  ; that script too.
  File ..\license.txt
  SetOutPath $INSTDIR\licenses
  File /r ${GeoDmsBinDir}\licenses\*
  SetOutPath $INSTDIR

  WriteUninstaller $INSTDIR\uninstaller.exe

  ; Register in Windows "Apps & Features" so the install is visible there
  ; and can be removed via the standard system UI. Subkey includes flavor
  ; so side-by-side .m/.c/.g/.l installs of the same version each get their
  ; own row. See issue #499.
  !define UninstKey "Software\Microsoft\Windows\CurrentVersion\Uninstall\GeoDms${GeoDmsVersion}.${GeoDmsFlavor}"
  !if "${GeoDmsPlatform}" == "x64"
    SetRegView 64
  !endif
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

  SetOutPath $INSTDIR\gdaldata
  File ${GeoDmsBinDir}\gdaldata\*.*

  ; No Qt plugin folders generic, networkinformation and tls: their plugins import Qt6Network.dll,
  ; which GeoDmsGuiQt does not use and no setup installs, so Windows cannot load them (#1374).
  SetOutPath $INSTDIR\iconengines
  File ${GeoDmsBinDir}\iconengines\*.*
  
  SetOutPath $INSTDIR\imageformats
  File ${GeoDmsBinDir}\imageformats\*.*
  
  SetOutPath $INSTDIR\misc\fonts
  File ${GeoDmsBinDir}\misc\fonts\*.*

  SetOutPath $INSTDIR\platforms
  File ${GeoDmsBinDir}\platforms\*.*
  
  SetOutPath $INSTDIR\proj4data
  File ${GeoDmsBinDir}\proj4data\*.*

  SetOutPath $INSTDIR\styles
  File ${GeoDmsBinDir}\styles\*.*

  SetOutPath $INSTDIR\examples
  File ${GeoDmsBinDir}\examples\*.*

  ; typed-function testcases battery (also the regression suite: run via
  ; examples\testcases\run_testcases.bat against the installed GeoDmsRun)
  SetOutPath $INSTDIR\examples\testcases
  File ${GeoDmsBinDir}\examples\testcases\*.*
  ; its fixtures (#1271): the flat *.* above does not descend, and 17 cases read data\
  ; (\* rather than \*.*: data\strfiles has no dot, and only Win32 matching lets *.* pass it)
  SetOutPath $INSTDIR\examples\testcases\data
  File /r ${GeoDmsBinDir}\examples\testcases\data\*

  SetOutPath $INSTDIR\library
  File ${GeoDmsBinDir}\library\*.*

  SetOutPath $INSTDIR\library\basedata_nl
  File ${GeoDmsBinDir}\library\basedata_nl\*.*

  SetOutPath $INSTDIR\library\basedata_nl\rdc
  File ${GeoDmsBinDir}\library\basedata_nl\rdc\*.*

  SetOutPath $INSTDIR\library\geometry
  File ${GeoDmsBinDir}\library\geometry\*.*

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
  CreateShortCut "$SMPROGRAMS\GeoDMS\version${GeoDmsVersion}\GeoDms Qt GUI ${GeoDmsVersion}.lnk" "$INSTDIR\GeoDmsGuiQt.exe"   "" "$INSTDIR\GeoDmsGuiQt.exe"   0 SW_SHOWNORMAL    "" "Preview the new GeoDMS GuiQt"
  CreateShortCut "$SMPROGRAMS\GeoDMS\version${GeoDmsVersion}\uninstall.lnk" "$INSTDIR\uninstaller.exe" "" "$INSTDIR\uninstaller.exe" 0 SW_SHOWNORMAL    "" "Remove the Geographic Data & Model Software"
 
  
SectionEnd ; end the section

Section "Install VSCode extension"

    ; gebruik context zoals eerder ingesteld
    ; (current of all)

    CreateDirectory "$PROFILE\.vscode"
    CreateDirectory "$PROFILE\.vscode\extensions"
    CreateDirectory "$PROFILE\.vscode\extensions\local.geodms-language-0.0.2"

    SetOutPath "$PROFILE\.vscode\extensions\local.geodms-language-0.0.2"
    File /r "..\res\Visual Studio Code\local.geodms-language-0.0.2\*"

SectionEnd


Section uninstall

  Delete $INSTDIR\GeoDmsRun.exe
  Delete $INSTDIR\GeoDmsGuiQt.exe
  Delete $INSTDIR\RewriteExpr.lsp
  Delete $INSTDIR\prelude.dms
  Delete $INSTDIR\profiler.py
  Delete $INSTDIR\regression.py
  Delete $INSTDIR\*.dll
  Delete $INSTDIR\geodms*.pyd
  Delete $INSTDIR\GeoDMS_npp_def.xml
  Delete $INSTDIR\license.txt

  ; The shipped VS Code extension and the licence texts have nested folders, so remove them as trees.
  RMDir /r "$INSTDIR\VSCode"
  RMDir /r $INSTDIR\licenses


  Delete $INSTDIR\gdaldata\*.*
  Delete $INSTDIR\iconengines\*.*
  Delete $INSTDIR\imageformats\*.*
  Delete $INSTDIR\misc\fonts\*.*
  Delete $INSTDIR\platforms\*.*
  Delete $INSTDIR\proj4data\*.*
  Delete $INSTDIR\styles\*.*
  ; The setup no longer installs the Qt plugin folders generic, networkinformation and tls (#1374).
  ; Their lines stay, here and among the RMDIR lines below, so that the uninstaller of this setup,
  ; installed over an installation of the same version by an older setup, still removes them;
  ; they do nothing when the folders are absent.
  Delete $INSTDIR\generic\*.*
  Delete $INSTDIR\networkinformation\*.*
  Delete $INSTDIR\tls\*.*
  ; Delete removes files, not folders: these lines used to name the folders themselves, so the shipped
  ; library and example .dms files stayed behind and every RMDir below, $INSTDIR included, failed.
  ; The same lines as in DmsSetupScriptX64-cmake.nsi.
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
  !if "${GeoDmsPlatform}" == "x64"
    SetRegView 64
  !endif
  DeleteRegKey HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\GeoDms${GeoDmsVersion}.${GeoDmsFlavor}"

  RMDIR $INSTDIR

SectionEnd ; end the section
  
