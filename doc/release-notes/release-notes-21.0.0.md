The results of the regression tests of 21.0.0, compared with 20.31.0, are in the [test report](https://www.geodms.nl/tests/reports/21_0_0_l___20_31_0_c.html) on www.geodms.nl.

GeoDms 21.0.0 contains all changes since 20.31.0, the previous full release, and no longer has the operators that GeoDms 20 refused as obsolete. Please read the last section before upgrading. The linked issues and wiki pages give the details.

| Flavour or package | Asset |
|---|---|
| `.m`: Windows, MSBuild | `GeoDms21.0.0.m-Setup-x64.exe` |
| `.c`: Windows, CMake | `GeoDms21.0.0.c-Setup-x64.exe` |
| `.g`: Windows, GLOBIO compatibility | `GeoDms21.0.0.g-Setup-x64.exe` |
| `.l`: Linux, Ubuntu 24.04 | `GeoDms21.0.0.l-linux-x64.deb`, `.tar.gz` (+ `.sha256`, `.sha256.p7s`) |
| Python 3.12, 3.13 and 3.14 wheels, 64-bit Windows | `geodms-21.0.0-cp312-cp312-win_amd64.whl`, `-cp313-cp313-`, `-cp314-cp314-` |
| Python 3.12, 3.13 and 3.14 wheels, 64-bit Linux | `geodms-21.0.0-cp312-cp312-manylinux_2_39_x86_64.whl`, `-cp313-cp313-`, `-cp314-cp314-` |
| Python 3.9 wheel for the GLOBIO 4 environment, 64-bit Windows | `geodms_globio-21.0.0-cp39-cp39-win_amd64.whl` |
| MCP server for AI agents, with a GeoDMS setup of the same version | `geodms_mcp-21.0.0-py3-none-any.whl` |

The Python packages are also on PyPI: `pip install geodms`, `pip install geodms-globio` and `pip install geodms-mcp`.

## Main changes

- `concat` is an operator that writes each row in one pass and accepts numbers, booleans and points; the new operator `concat_table` writes a whole csv without first building a column with all its rows (#1321, [concat_table](https://github.com/ObjectVision/GeoDMS/wiki/concat_table)).
- `gdalwrite.vect` again waits for the ExplicitSuppliers of the columns it calculates, and writes a layer with far less memory: a run of a PBL model that needed more than 105 GB in 20.31.0 now peaks at 31 GB (#1426, #1427, #1428, [Gdalwrite.vect](https://github.com/ObjectVision/GeoDMS/wiki/Gdalwrite.vect)).
- Grids written as tif get a greyscale header and a world file at the right origin, so other programs read them as GeoDMS meant them (#1421, #1422, #1423).
- MMD files that a sync client keeps in the cloud are downloaded before they are read, with retries (#1433).
- `geos_polygon` and related operators repair an invalid polygon, with a warning (#1406).
- A direct function call evaluates the IntegrityChecks in the function body, and an IntegrityCheck may name its own item (#1431, #1432, [IntegrityCheck](https://github.com/ObjectVision/GeoDMS/wiki/IntegrityCheck)).
- An error in a configuration in the XML notation stops the load (#1434, #1442).
- An allocation refused at the commit limit is reported instead of stopping or hanging the run, and four rare races are fixed (#1418, #1429, #1435, #1437).
- On Linux: memory goes back to the system when it runs short, the main thread has a 64 MB stack as on Windows, so deep configurations no longer crash, and the Debian package names all the libraries it needs (#1409, #1445).
- GeoDmsRun and the Python binding read a relative configuration name from the current folder (#1407).
- Default View on a `class_breaks` attribute opens the classification editor, and edited class breaks are drawn in every open view (#1438, #1440, #1443).
- In the `.c` build, `proximity` is as fast as in the `.m` build (#1448).
- The deprecation warnings about the `.mmddata` extension of MMD files and about the ValueComposition of geometry stay warnings until GeoDms 25; they do not become errors in 21 (#1038, #1240, #1349).

## Known issue

- Writing the output of the network model in test t406.6 is slower than in 20.31.0 (#1446). On Windows each of its seven steps takes about 5 s longer, about 30 % in all, with the same results. On Linux the steps take four to five times as long, so in the test report six of them run into their time limit of 240 s, and t406.7 and t406.8, which use their output, fail as well. The first step, run again without the limit, gave the same output as in 20.31.0.

## Changes that can affect an existing configuration

- `subset`, `dijkstra_s`, `dijkstra_m`, `dijkstra_m64`, the `claim_*` names, the sub-item `PartNr` (use `part_rel`) and `geos_polygon_connectivity` for other points than `dpoint` no longer exist; `tools/migrate_v17_to_v20_cfg.py` replaces `subset`, `nr_OrgEntity` and the `dijkstra_*` names (#1177).
- `concat_table` and `concat_table_sep_first` are new operator names, and `concat` is no longer a prelude function: rename any function of your own with these names (#1321).
- The geos polygon operators give other results for invalid polygons (#1406).
- A tif or `gdalwrite.grid` grid over a domain without a projection, or with a flipped axis, gets another world file; a tif without a palette gets another header with the same values (#1422, #1423).
- A direct function call fails when an IntegrityCheck in the function body is false for its arguments. A direct call is refused when the body has an IntegrityCheck on a unit, or a check that is an indirect expression (#1431).
- An XML configuration with a read error, or a function without a result, now stops at load time (#1434, #1442).
- In a `gdalwrite.vect` layer, a column calculated from an item outside the layer that names another column of the layer in its ExplicitSuppliers is an invalid recursion (#1427).
- A relative configuration name with a folder part is read relative to the current folder (#1407).
- GeoDmsGuiQt with a test script (`/T`) exits with 1 on an error that would open a dialog (#1380, #1424).
