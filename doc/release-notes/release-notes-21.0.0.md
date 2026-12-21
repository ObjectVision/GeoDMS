**Pre-release.** GeoDms 21.0.0 contains all changes since 20.31.0, the latest full release. It no longer has the operators that GeoDms 20 refused as obsolete. The main points are `concat` as an operator that writes the rows of a csv in one pass, with the new operator `concat_table`; `gdalwrite.vect` layers that again wait for their ExplicitSuppliers and take far less memory to write; grids and world files that other programs read as GeoDMS meant them; runs that report an allocation refused at the commit limit instead of stopping or hanging; and a direct function call that now evaluates the IntegrityChecks in the function body. Please read the last section before upgrading: some changes can affect an existing configuration. The linked issues and wiki pages give the details.

| Flavour or package | Asset |
|---|---|
| `.m`: Windows, MSBuild | `GeoDms21.0.0.m-Setup-x64.exe` |
| `.c`: Windows, CMake | `GeoDms21.0.0.c-Setup-x64.exe` |
| `.g`: Windows, GLOBIO compatibility | `GeoDms21.0.0.g-Setup-x64.exe` |
| `.l`: Linux, Ubuntu 24.04 | `GeoDms21.0.0.l-linux-x64.deb`, `.tar.gz` (+ `.sha256`, `.sha256.p7s`) |
| Python 3.12, 3.13 and 3.14 wheels, 64-bit Windows | `geodms-21.0.0-cp312-cp312-win_amd64.whl`, `-cp313-cp313-`, `-cp314-cp314-` |
| Python 3.12, 3.13 and 3.14 wheels, 64-bit Linux | `geodms-21.0.0-cp312-cp312-manylinux_2_39_x86_64.whl`, `-cp313-cp313-`, `-cp314-cp314-` |
| Python 3.9 wheel for the GLOBIO 4 environment, 64-bit Windows | `geodms_globio-21.0.0-cp39-cp39-win_amd64.whl` |
| MCP server for AI agents, Python 3.12, 3.13 or 3.14, with a GeoDMS setup of the same version on 64-bit Windows or Linux | `geodms_mcp-21.0.0-py3-none-any.whl` |

A pre-release is not published on PyPI; install a wheel from the assets with `pip install <file>`.

## Writing text and csv files

- `concat(a, b, ...)` is an operator instead of a function in the prelude. It writes each element in one pass, instead of making a column for each `+` in between, and a tiled result is made one tile at a time, when a consumer asks for that tile. Its arguments may now also be numbers, booleans and points, written as `string(x)` writes them, so that a row of a csv needs no `string()` per field. A null piece still writes nothing (#1321, [TableComposer](https://github.com/ObjectVision/GeoDMS/wiki/TableComposer-(write-ascii-file))).
- The new operator `concat_table(a, b, ..., separator)` gives the text of `asList(concat(a, b, ...), separator)`, without the column of rows in between: it reads the tiles of its arguments in order, a few at a time, and lets each go when its rows are written. Like `asList`, it leaves out an empty row with its separator (#1321, [concat_table](https://github.com/ObjectVision/GeoDMS/wiki/concat_table)).
- GeoDMS rewrites `asList(concat(a, b, ...), separator)` into `concat_table`, also when `asList` reads an item whose calculation rule is the `concat`, so that a configuration written for older versions gets it without a change (#1321).

## Reading and writing data

- When `gdalwrite.vect` writes a layer and calculates its other columns along, it again takes the ExplicitSuppliers of the items those columns are calculated from into account. From 20.19.1 to 20.31.0 a column calculated from the read-back of a file that another export or a command writes could read that file before it was written. The column was then left out of the layer with only an error in the log, or, when a file of an earlier run was still there, written from that old file without an error (#1426, [Gdalwrite.vect](https://github.com/ObjectVision/GeoDMS/wiki/Gdalwrite.vect)).
- When `gdalwrite.vect` writes a layer, a column that is also requested elsewhere, such as a column of a container that GeoDmsRun was asked for, or that another requested item is calculated from, is again calculated by that request, and the layer is written when the last of those columns is ready; only the other columns are calculated along with the first. From 20.19.1 to 20.31.0 every other column was calculated inside the write of the first, which took so much more memory that a run of a PBL model that peaks at 32 to 39 GB on 20.16.0 passed 105 GB; it now peaks at 31 GB. An item that names one column of a layer in its ExplicitSuppliers now waits for the other columns of that layer too, so it finds the layer written. A column that names another column of its own layer in its ExplicitSuppliers does not wait, because it is written in the same write; there the ExplicitSuppliers only order the calculation (#1428). A column calculated from an item outside its layer, where that item names another column of the layer in its ExplicitSuppliers, is a circular dependency and is reported as an invalid recursion (#1427, [Gdalwrite.vect](https://github.com/ObjectVision/GeoDMS/wiki/Gdalwrite.vect)).
- A grid written with `StorageType = "tif"` and without a palette is marked as a greyscale image (PhotometricInterpretation BlackIsZero), as GDAL writes it. Before, it was marked as RGB although it holds one value per cell, so that Pillow, the Windows image viewers and GDI+ refused the file and GDAL and QGIS called its band Red. A grid is marked as a palette image only when its PaletteData is written as a colour table, and a uint32 PaletteData on a grid of more than 8 bits is refused before the file is made (#1422, [GeoTiff](https://github.com/ObjectVision/GeoDMS/wiki/GeoTiff)).
- The world file (`.tfw`) of a grid written with `tif` or `gdalwrite.grid` starts at the first row and column of the domain. For a domain without a projection, or with a positive y factor or a negative x factor, the origin lay at the last row or column, so the grid read back over a TiledUnit came back almost entirely null, and the two writers placed the origin one row apart. A north-up grid gets the same files as before. A read where neither the domain nor the file has a projection now also checks the overlap, comparing rows and columns, and warns when the domain covers less than half of the file (#1423, [Projection](https://github.com/ObjectVision/GeoDMS/wiki/Projection)).
- `gdalwrite.grid` refuses bool, uint2 and uint4 grids before it deletes an existing file at its path, which it used to delete first; the message points to `StorageType = "tif"`, which writes these types. A raster item named `geometry` is refused as well, instead of ending in an internal error with a file of zeros. `gdal.grid` reads uint2 from a tif of 2 bits per pixel, as it already read bool and uint4 (#1421, [GeoTiff](https://github.com/ObjectVision/GeoDMS/wiki/GeoTiff)).
- An MMD store written by 20.28.0 or earlier, whose data files have no `.mmddata` extension, is read with a deprecation warning until GeoDms 25 instead of 21 (#1349, [MMD](https://github.com/ObjectVision/GeoDMS/wiki/MMD)).
- A file of an MMD store that a sync client such as OneDrive or Nextcloud keeps in the cloud, as a placeholder that is downloaded when it is read, is downloaded with ordinary reads before GeoDMS maps it, and the log says so with its size and the time it took. A read that fails is tried again up to three times, after 2, 4 and 8 seconds, with a warning each time; when the download still fails, the error names the file and says that it is a cloud placeholder. Before, the memory mapping asked the sync client for the whole file at once, and a sync client that refused that request stopped the read with only Windows error 389, "The cloud operation was unsuccessful" (#1433, [MMD](https://github.com/ObjectVision/GeoDMS/wiki/MMD)).

## Polygons

- `geos_polygon` and `geos_split_polygon` repair an invalid polygon, with a warning, and so do `geos_union_polygon` and `geos_split_union_polygon` for a result row with a single polygon, such as a group of one in a partitioning. Until now only a polygon that a union combined with another was repaired (#1390); the others were stored as they were read, so that a ring that crosses itself with two lobes of 25 each got an area of 0 instead of 50 (#1406, [geos_polygon](https://github.com/ObjectVision/GeoDMS/wiki/geos_polygon)).
- Three deprecation warnings about the ValueComposition of geometry become errors in GeoDms 25 instead of 21, and say so: arguments of `iif`, `union` or `union_data` with different ValueCompositions (#1240), a declared ValueComposition that differs from the calculated one, and a geometry argument with another ValueComposition than its operator expects (#1038, [Composition](https://github.com/ObjectVision/GeoDMS/wiki/Composition)).

## Functions

- An IntegrityCheck on an item in the body of a function is evaluated when the function is called in an expression, such as `F(10)`, as it already was in a copy made with `instantiate F(10)`. Before, a direct call gave its value without a message, also when the check was false. A false check now fails the item that makes the call, also when only that item is updated, and the message names the check as written, the item in the body that carries it, and the call: `IntegrityCheck : 'x < 5' of /F/y in the call F(10) is not true`. Only the checks of the body items that the result uses are evaluated, and so are the checks of the containers in the body that hold them (#1431, [IntegrityCheck](https://github.com/ObjectVision/GeoDMS/wiki/IntegrityCheck), [Function definition](https://github.com/ObjectVision/GeoDMS/wiki/Function-definition)). Three limits apply:
  - A direct call of a function with an IntegrityCheck on a unit in its body is refused, with a message that points to `instantiate` or to a check at the call; the definition and a copy made with `instantiate` are not affected.
  - A direct call is also refused when the check of a body item is an indirect expression (a leading `=`).
  - The names in the check of a body item are resolved when the function is defined, so a misspelled name fails the definition.

## Configurations in the XML notation

- A `FunctionSpec` without `result=` and without `variantset` designates the body item named `result`, as a function definition without `:=` does in the DMS notation. A function that has no such body item, and a `DataBlock` element without text, are errors when the XML is read, reported with the file, line and column. Before, the item failed only when it was used (#1434, [XML configuration syntax](https://github.com/ObjectVision/GeoDMS/wiki/XML-configuration-syntax)).
- An error found while an XML file is read stops the load, as a syntax error or an unknown property does in a `.dms` file; before, the rest of that file was left out and the run could end without an error. An unknown entity such as `&foo;` is now such an error. A calculation rule that does not parse and a unit that does not exist are still reported only when an item uses them, as in the DMS notation (#1442).

## Stability and memory

- When an allocation is refused at the commit limit while a calculation ends or starts, GeoDMS reports the failure and goes on. Before, a worker could end in std::terminate, or leave waiting calculations that were never woken. Releasing the resources of a calculation under the scheduler's lock no longer allocates, and a refused allocation under that lock no longer destroys anything (#1418).
- `release_handle` of the MCP server has GeoDMS hand the memory that it freed and keeps for its next calculations, also that of the released result, back to the operating system, and says how much under `freed_bytes`. Before, the server did so only after the memory limit refused an allocation, so the memory of a released result stayed with the worker (#1356, [GeoDMS MCP server](https://github.com/ObjectVision/GeoDMS/wiki/GeoDMS-MCP-server)).
- A result calculated on a pool thread that nothing needs any more is freed as soon as that calculation ends. Before, on Linux, such a result could stay in memory until much later, sometimes until the configuration was closed (#1409).
- On Linux, GeoDMS now hands the memory of freed data blocks back to the system when memory runs short, as it already did on Windows. On a machine with 48 GB of memory, the national RSopen test t641 ran about 20 % faster (RTC-A06).
- On Linux, GeoDmsRun and GeoDmsGuiQt give their main thread the same 64 MB stack as on Windows, so deep configurations, such as a long chain of iterated calculations, no longer crash there. Before, the main thread had the 8 MB that Linux gives by default, and a chain of 7000 steps or more ended in a segmentation fault (PLN-A03).
- When the stack of a thread is nearly used up, updating the meta info, taking interest and calculating a chain of items continue on a new thread. The threshold and the stack of that thread are the settings `StackHandoffThresholdKB` and `HandoffThreadStackSizeMB`, which an environment variable `GEODMS_settings_<name>` can override for one process. GeoDmsRun reports at the end of a run how often each place handed off (PLN-A02, [(Registry) Settings](https://github.com/ObjectVision/GeoDMS/wiki/(Registry)-Settings)).
- An expression or configuration nested too deep for the stack, such as tens of thousands of nested parentheses, fails with the error "nesting too deep" instead of ending the process (PLN-A02, [Expression syntax](https://github.com/ObjectVision/GeoDMS/wiki/Expression-syntax)).
- On Linux, `exec_ec` reports an error when waiting for its program fails, for instance when the process that runs GeoDMS ignores SIGCHLD. Before, it returned 0, as if the program had succeeded (INF-A07).

## Views

- A view no longer writes items for its state under its item in `/Desktops/Default`, such as `View1`: the visibility, sizes and draw mode of its layers and columns, and the references to the attributes of their themes. They were written when a layer or a column was added to the view, and when a layer was hidden, moved or given another theme, and nothing read them back, since the GUI does not save or load a desktop. What remains there is an item per object of the view, the region of interest and world unit of a map or chart, the GroupBy of a table and the selections (#1436).
- Default View on an attribute with DialogType `class_breaks` that cannot be shown on a map opens the Classification and Palette editor on those class breaks, as the Delphi GUI did with "Edit Classification and Palette" (#1443). Before, it reported "Cannot create view" and asked whether to reload the configuration (#1440).

## GUI command line and test scripts

- In a run of GeoDmsGuiQt with a test script (`/T`), an error that would open a modal dialog, such as a configuration that does not load, a view on a failed item or a failed export, is reported in the log and on stderr, and the run exits with 1. Before, the run exited with 0 when the configuration did not load, or waited until someone closed the dialog. Without `/T` nothing changes (#1380, #1424).

## Loading a configuration

- GeoDmsRun and `load_config()` of the Python binding read a configuration given by a relative name, with or without a folder part, relative to the current folder, as GeoDmsGuiQt already did (#1379). Before, a name such as `sub/cfg.dms` was looked for as `sub/sub/cfg.dms`: the load failed with "Cannot open configuration file", or read that other file without a warning when it existed (#1407, [User Guide GeoDMS Run](https://github.com/ObjectVision/GeoDMS/wiki/User-Guide-GeoDMS-Run), [Python bindings](https://github.com/ObjectVision/GeoDMS/wiki/Python-bindings)).
- A LocalDataDir or SourceDataDir set with `GEODMS_directories_LocalDataDir` or `GEODMS_directories_SourceDataDir` may be written with backslashes, as a value in the registry already could. Before, the backslashes stayed in the paths that GeoDMS built from it, and a Debug build stopped on them as soon as it wrote a file there (#1444).

## Integrity checks

- An IntegrityCheck that is only the name of its own Boolean item, or `this`, means that the item must be true, as `<name> == true` does. Before, both forms failed the item with "Invalid Recursion in UpdateMetaInfo" (#1432, [IntegrityCheck](https://github.com/ObjectVision/GeoDMS/wiki/IntegrityCheck)).

## Speed

- In the `.c` build, `proximity` is as fast as in the `.m` build: on the probe of #1448, with a kernel of 201 x 201 cells, it takes 3.2 to 3.4 s, against 13.7 to 15.6 s in 20.32.0.c. The CMake build compiled all of the Geo library with `/fp:strict`, which CGAL asks for, and under that option the inner loop of `proximity` could not use the maximum instruction of the processor. Now only the sources that use CGAL get `/fp:strict`, and the rest of the library is compiled with `/fp:precise`, as in the `.m` build (#1448).

## Installing on Linux

- The Debian package now depends on every system library that its programs, its Python modules and its Qt libraries and plugins link, so that `apt install` also brings them in. Before, it named only the X11 libraries of the GUI and Python, and on a newly installed Ubuntu GeoDmsRun did not start, because libodbc.so.2 was missing; the GUI also missed libgomp.so.1 and libOpenGL.so.0 (#1445, [GeoDMS on Linux](https://github.com/ObjectVision/GeoDMS/wiki/GeoDMS-on-Linux)).

## Operators that GeoDms 20 refused

- `subset` is removed; use `select_with_org_rel`, whose sub-item `org_rel` replaces `nr_OrgEntity`, or `select` with `collect_by_cond` (#1177, [select_with_org_rel](https://github.com/ObjectVision/GeoDMS/wiki/select_with_org_rel)).
- `dijkstra_s`, `dijkstra_m` and `dijkstra_m64` are removed; use `impedance_table`, `impedance_matrix` and `impedance_matrix_od64` (#1177, [Impedance functions](https://github.com/ObjectVision/GeoDMS/wiki/Impedance-functions)).
- The ten `claim_*` names, whose rewrite rules in RewriteExpr.lsp had already been removed, are removed (#1177).
- The result of `connected_parts` and `strongly_connected_components` no longer has the sub-item `PartNr`; use `part_rel` (#1177, [connected_parts](https://github.com/ObjectVision/GeoDMS/wiki/Connected_parts)).
- `geos_polygon_connectivity` exists for `dpoint` only, as the other `geos_` operators already did ([geos_polygon_connectivity](https://github.com/ObjectVision/GeoDMS/wiki/geos_polygon_connectivity)).
- The shipped `library/geometry/Grid2Poly.dms` reads `part_rel` where it read `PartNr`, which GeoDms 20 refused, in `JFSection`, `JFRing` and `ZoneRing` (#1177).

## Changes that can affect an existing configuration

- `subset`, `dijkstra_s`, `dijkstra_m`, `dijkstra_m64`, the `claim_*` names, the sub-item `PartNr` of `connected_parts` and `strongly_connected_components`, and `geos_polygon_connectivity` for other points than `dpoint` no longer exist. GeoDms 20 already refused them with an error that named the replacement; now the name is not found at all. `tools/migrate_v17_to_v20_cfg.py` replaces `subset`, `nr_OrgEntity` and the `dijkstra_*` names (#1177).
- `concat_table` and `concat_table_sep_first` are new operator names, and `concat` is an operator instead of a function in the prelude: rename any function or template of your own with these names (#1321).
- `geos_polygon` and `geos_split_polygon`, and `geos_union_polygon` and `geos_split_union_polygon` of a row with a single polygon, give other results for invalid polygons, which they now repair (#1406).
- A grid written with `tif` or `gdalwrite.grid` over a domain without a projection, or with a positive y factor or a negative x factor, gets another world file, and a read without a projection on either side can now warn about the overlap (#1423).
- A tif written without a palette, or with a PaletteData that is not written as a colour table, such as a uint8 one, has another header and the same values; its Software tag reads GeoDMS (#1422).
- A GeoDmsGuiQt run with a test script (`/T`) exits with 1 where it exited with 0 before: when the configuration does not load, when an error would open a dialog, and when a function definition fails its check (#1380, #1424).
- In a `gdalwrite.vect` layer, a column that is calculated from an item outside that layer that names another column of the layer in its ExplicitSuppliers is now reported as an invalid recursion; 20.31.0 wrote that layer (#1427).
- A direct call of a function whose body has an IntegrityCheck that is false for the arguments of the call now fails, where it gave a value before. A direct call of a function with an IntegrityCheck on a unit in its body, or with an indirect expression in the check of a body item, is now refused. A function with a name in the check of a body item that does not resolve now fails at its definition (#1431).
- A configuration that relied on `gdalwrite.vect` calculating a column from a file that was not yet written now gets the column from the file after it is written (#1426).
- A configuration in the XML notation with a function that has neither `result=` in its `FunctionSpec` nor a body item named `result`, or with a `DataBlock` element without text, now gets an error when the XML is read, also when the item is never used, and the load stops (#1442). A function that has such a body item now gives its value, where it failed before (#1434).
- GeoDmsRun or `load_config()` with a relative configuration name that has a folder part, such as `sub/cfg.dms`, now reads `sub/cfg.dms` relative to the current folder. Where a file `sub/sub/cfg.dms` existed, that file was read before (#1407).
- A configuration in the XML notation with any other read error, such as an unknown element or an unknown entity, now stops at that error. Before, the load went on without the rest of that XML file, and a run that did not use what was left out ended without an error (#1442).
