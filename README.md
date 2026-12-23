# GeoDMS

GeoDMS (Geographic Data & Model Software) is an open-source platform for spatial models that calculate with large grid, vector and attribute data: discrete allocation of land use under capacity restrictions, accessibility with impedance matrices and network assignment, and scenarios compared side by side. A model is a set of plain-text configuration files that declare every map, table and indicator as an expression over source data. A multi-threaded C++ engine calculates what is requested, checks units and domains, and shows how any result was derived, so a model is scripted, reproducible and auditable, at the scale of the Netherlands at 10 m or Europe at 100 m on a single workstation.

## When to use GeoDMS, and when another tool fits better

GeoDMS is a modelling platform, not a general-purpose GIS. It is less suitable for quickly making a simple thematic map (use QGIS or ArcGIS for that) and for managing or versioning data (use a database or a version control system).

| Tool | Fits better for | GeoDMS fits better for |
|---|---|---|
| Desktop GIS: QGIS, GRASS GIS | a quick map, editing geometry, exploring a dataset, a one-off analysis with an algorithm from the toolbox | a model that is rerun for many scenarios and years, kept as text in git, with every intermediate result traceable to its source |
| Map-algebra frameworks: PCRaster, LUE | time-stepped raster models of environmental processes, such as hydrology or erosion, written in Python; LUE also runs such models on a cluster | models that combine grids with polygons, points, networks and attribute tables, with discrete allocation and network operators built in |
| Python raster libraries: xarray-spatial | a few raster operations, such as slope, proximity or zonal statistics, inside a Python, xarray or dask workflow | a whole model of many steps: only requested results are calculated, intermediate results can be kept on disk between runs, and each one opens as a map with one click |
| Dataframe and SQL engines: GeoPandas, DuckDB Spatial, Apache Sedona | preparing, cleaning and querying vector data, and ad hoc spatial joins in Python or SQL; Sedona for data spread over a Spark cluster | a calculation chain over many datasets at national scale on one machine, with domains and units checked by the engine before anything is calculated |

[Why GeoDMS](https://github.com/ObjectVision/GeoDMS/wiki/Why-GeoDMS) makes the case in more detail, with a translation table for pandas users.

## Who uses it

GeoDMS is the engine behind models that national and European policy leans on: the RuimteScanner and Vesta at PBL, LUISA and CRISP at the Joint Research Centre, the spatial projections in the United Nations' World Urbanization Prospects 2025, and the WoonZorgWijzer used by Dutch provinces and municipalities. Who commissioned what is on [objectvision.nl/projects](https://www.objectvision.nl/projects/), and the reports and dissertations that came out of it are on [objectvision.nl/publications](https://www.objectvision.nl/publications/).

## Quick start

### Windows

Download `GeoDms<version>.m-Setup-x64.exe` from the [release page](https://github.com/ObjectVision/GeoDMS/releases) and run it; the section [Verifying downloads](#verifying-downloads) below says how to check its signature. The setup installs the GUI, `GeoDmsRun.exe` and three example configurations into `C:\Program Files\ObjectVision\GeoDms<version>.m`.

Open the example that turns the CBS neighbourhood map of the Netherlands into a grid and back into simplified polygons:

```powershell
$geodms = "C:\Program Files\ObjectVision\GeoDms20.28.0.m"   # the folder the setup installed into
& "$geodms\GeoDmsGuiQt.exe" "$geodms\examples\grid_to_polygon.dms"
```

In the TreeView, double-click `resulting_polygons`. GeoDMS reads the neighbourhood polygons, rasterises them at 25 m, derives simplified polygons from the grid and shows them in a map view; any item it calculated on the way can be opened the same way. The first time, the example downloads the CBS geopackage (about 160 MB) from PDOK into the folder `RegionalUnits\cbs` of the SourceDataDir, which is `C:\SourceData` unless another folder is configured.

The same calculation without the GUI:

```powershell
& "$geodms\GeoDmsRun.exe" "$geodms\examples\grid_to_polygon.dms" /checks
```

GeoDmsRun calculates the container `checks`, whose integrity checks compare the simplified polygons with the source map, and prints a line that starts with `grid_to_polygon: 14729 buurten, 14729 with a polygon`. Exit code 0 means that every check held. Once the geopackage is there, the run takes less than a minute and up to 10 GB of memory.

### Linux

Install the `.l` package from the release page as described on [GeoDMS on Linux](https://github.com/ObjectVision/GeoDMS/wiki/GeoDMS-on-Linux), and start with the example that needs no download:

```bash
/opt/ObjectVision/GeoDms20.28.0.l/GeoDmsRun /opt/ObjectVision/GeoDms20.28.0.l/examples/function.dms /checks
```

It declares a typed function, applies it to a road and a rail table, and checks the results; exit code 0 means that every check held. `/opt/ObjectVision/GeoDms20.28.0.l/geodms <config>.dms` opens a configuration in the GUI.

## Python

The `geodms` module runs the engine inside a 64-bit CPython 3.12, 3.13 or 3.14 process, on Windows and on Linux with glibc 2.39 or newer. The package on PyPI contains the engine and needs no GeoDMS setup:

```
pip install geodms
```

This script calculates an item of `function.dms`. Run it in the folder [examples](examples), which holds that configuration:

```python
import geodms
engine = geodms.Engine()
config = engine.load_config("function.dms")
congestion = config.const_root().find("/congestion")
print(congestion.asDataItem().get_values_as_float_list())   # [0.5, 1.0, 0.5, 1.0]
```

The setups contain the module as well, the GLOBIO setup only for CPython 3.9. The module of a Windows setup should not share a process with another GDAL, such as that of QGIS or rasterio; the package from PyPI can. [Python bindings](https://github.com/ObjectVision/GeoDMS/wiki/Python-bindings) says how Python finds the module of a setup, and describes the whole API.

Many projects do not need the module and exchange data files instead. A configuration reads and writes [parquet](https://github.com/ObjectVision/GeoDMS/wiki/Parquet), which pandas, pyarrow and GeoPandas read and write as well. Python can then run GeoDmsRun as a separate process and read its results, or the model can start a Python script itself through [exec_ec](https://github.com/ObjectVision/GeoDMS/wiki/Exec_ec) and read its output back. [GeoDMS through Python](https://github.com/ObjectVision/GeoDMS/wiki/GeoDMS-through-Python) compares these two routes with the module.

## Documentation

- The [GeoDMS Academy](https://github.com/ObjectVision/GeoDMS_Academy/wiki) teaches the language step by step, from installation to land-use allocation and network calculations.
- The [wiki](https://github.com/ObjectVision/GeoDMS/wiki), also published as [geodms.nl](https://geodms.nl), is the reference for the language, the operators, the GUI and GeoDmsRun, with worked [configuration examples](https://github.com/ObjectVision/GeoDMS/wiki/Configuration-examples).
- The methods and the models built with GeoDMS, such as land-use allocation, accessibility, the network model for Europe, RSopen, CRISP, GLOBIO and the BAG tools, are documented in their own repositories, mostly in a wiki, which the wiki page [Project wikis](https://github.com/ObjectVision/GeoDMS/wiki/Project-wikis) lists with their key pages.

## GeoDMS as a tool for AI agents

GeoDMS is scriptable end to end: `GeoDmsRun.exe` installs unattended, calculates any item of a configuration headlessly, prints statistics, explains individual values, dumps configuration trees, and reports through exit codes, a tool contract that coding agents can drive directly. Ready-made agent skills (Claude Code / Codex `SKILL.md` format) for running GeoDMS, polygon simplification, discrete land-use allocation and travel-time calculation are catalogued at [GeoDMS AI skills](https://github.com/ObjectVision/GeoDMS/wiki/GeoDMS-AI-skills); the command-line reference is [User Guide GeoDMS Run](https://github.com/ObjectVision/GeoDMS/wiki/User-Guide-GeoDMS-Run).

An agent without a shell can use GeoDMS through the [GeoDMS MCP server](https://github.com/ObjectVision/GeoDMS/wiki/GeoDMS-MCP-server), the package `geodms-mcp` on PyPI: tools to load a configuration and keep it loaded, list its tree, add items and change expressions, compute an item, read its values and explain a value. Each loaded configuration lives in a worker process of its own that runs in [restricted mode](https://github.com/ObjectVision/GeoDMS/wiki/Restricted-mode), with no command lines and no writes outside its own folders and the export folder.

## Verifying downloads

All GeoDMS installers and packages are signed with the **Object Vision B.V.**
GlobalSign EV Code Signing certificate.  Only run or install a package after
confirming it carries a valid signature from Object Vision B.V.

### Windows

The `.exe` installer is Authenticode-signed.  Windows will show a publisher
dialog during installation; confirm the publisher reads **Object Vision B.V.**
before proceeding.

To verify before running:

```powershell
# PowerShell: should print "Valid" and show O=Object Vision B.V.
Get-AuthenticodeSignature "GeoDms<version>.m-Setup-x64.exe" | Format-List
```

Or right-click the file → Properties → Digital Signatures → select the
signature → Details → confirm the signer is **Object Vision B.V.**

### Linux

Each Linux release includes a SHA-256 checksum file and a CMS/PKCS#7 detached
signature (`.p7s`) signed with the Object Vision B.V. GlobalSign EV Code Signing
certificate.  Download both alongside the tarball and verify before extracting:

```bash
openssl cms -verify -binary -purpose any \
  -in      GeoDms<ver>-linux-x64.tar.gz.sha256.p7s -inform DER \
  -content GeoDms<ver>-linux-x64.tar.gz.sha256 \
  -CAfile  <(curl -fsSL http://secure.globalsign.com/cacert/codesigningrootr45.crt \
             | openssl x509 -inform DER)

sha256sum -c GeoDms<ver>-linux-x64.tar.gz.sha256
```

For a full explanation of the certificate chain, how to obtain the signing root
from alternative sources, and how to inspect the signer identity, see
[`nsi/VERIFY-LINUX.md`](nsi/VERIFY-LINUX.md).

## Compilation

Build instructions for GeoDMS can be found at our [wiki compilation page](https://github.com/ObjectVision/GeoDMS/wiki/Compiling-the-GeoDMS) or our [website](https://geodms.nl/docs/compiling-the-geodms.html).
For a technical overview of the GeoDMS software, see [readme-dms.MD](readme-dms.MD) in the root folder of the source code.

## Dependencies

GeoDMS is built with the libraries that [vcpkg.json](vcpkg.json) declares, such as GDAL, GEOS, Boost and CGAL, and the libraries they use in turn, among them PROJ and Apache Arrow, all of which vcpkg builds from source. The GUI uses Qt 6. The compiler on Windows is Microsoft's MSVC, from Visual Studio, and on Linux GCC. The wiki page [Compiling the GeoDMS](https://github.com/ObjectVision/GeoDMS/wiki/Compiling-the-GeoDMS) gives the versions, and [doc/licensing.md](doc/licensing.md) the licences.

The letter in the name of a setup says how it was built and which libraries it contains:

| Setup | Built with | Libraries it contains |
|---|---|---|
| `.m`, Windows | MSBuild | the vcpkg ports of `vcpkg.json`, and Qt from the Qt installer |
| `.c`, Windows | CMake | the same as `.m` |
| `.g`, Windows, for use with GLOBIO | MSBuild | GDAL, PROJ, GEOS and most other libraries from the conda packages of the GLOBIO environment ([vcpkg-globio/environment.yml](vcpkg-globio/environment.yml)); a few vcpkg ports, and Qt from the Qt installer |
| `.l`, Linux | CMake | Qt and the libraries that Qt uses, copied from the packages of Ubuntu; the vcpkg ports are linked into the GeoDMS libraries |

The Windows setups also install the files of Microsoft's Visual C++ runtime, such as `vcruntime140.dll` and `msvcp140.dll`, which Microsoft allows to be redistributed with a program built by Visual Studio. They are the only part of a setup that is not open source. The GLOBIO environment also contains Intel's MKL and OpenMP runtime, which are not open source either; the `.g` setup installs neither. Each setup installs a table, `licenses/README.txt`, of which installed file comes from which library, at which version and under which licence.

The ODBC storage uses the ODBC interface of the operating system, `odbc32` on Windows and unixODBC on Linux, with the driver or data source that a configuration names; only for a `.mdb` file without a driver does it fill in Microsoft's Access driver. Of the tests in this repository, only [testcases/stor_odbc_dbf.dms](testcases/stor_odbc_dbf.dms) needs a driver of Microsoft, the Access dBASE driver, so it runs on Windows only.

## How to cite

The file [CITATION.cff](CITATION.cff) holds the citation metadata of GeoDMS; on GitHub, the link _Cite this repository_ in the About panel of the repository page gives it as APA and BibTeX. Add the GeoDMS version you used to the citation, as it appears in the name of the installation folder, since results can differ between versions.

## Terms of use

GeoDMS is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version. The licence text is in [license.txt](license.txt) and on [gnu.org](https://www.gnu.org/licenses/gpl-3.0.en.html). [doc/licensing.md](doc/licensing.md) says which files carry another licence, where the licence texts of the bundled libraries are, and that the wiki and the GeoDMS Academy are licensed under CC BY-SA 4.0.

## Contributing

Bug reports, questions and pull requests are welcome, in English or Dutch. [CONTRIBUTING.md](CONTRIBUTING.md) says how to report a problem, how to propose a change and what a contribution must meet, including contributions made with AI tools. Everyone who takes part follows the [code of conduct](CODE_OF_CONDUCT.md).

## Contact

Feel free to contact us for support on land use modelling, transport modelling or geographic scientific computing.

Object Vision b.v.
Email:    [info(at)objectvision.nl](mailto:info@objectvision.nl)
Phone:    +31-20-598.9083
Location: 1081 HV  AMSTERDAM - the Netherlands - De Boelelaan 1085 room R223
Website:  [https://objectvision.nl](https://objectvision.nl)
