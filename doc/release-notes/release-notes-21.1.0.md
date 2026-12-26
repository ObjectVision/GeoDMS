*Draft: covers the fixes of 23 December 2026 from the code audit, #1344, #1446 and #1452. Still to be added: the other changes since 21.0.0, the status of the release and the table of setups.*

GeoDms 21.1.0 contains the changes since 21.0.0. Please read the last section before upgrading. The linked wiki pages give the details.

## Main changes

- The `dms_` family buffers points and arcs with `dms_buffer_point`, `dms_buffer_multi_point` and `dms_buffer_linestring`, and `dms_buffer` picks the buffer that fits its argument. They take the arguments of the `geos_` buffers and put the points where GEOS puts them ([#1344](https://github.com/ObjectVision/GeoDMS/issues/1344), [dms_buffer](https://github.com/ObjectVision/GeoDMS/wiki/dms_buffer)).
- `dms_simplify_linestring` and `dms_simplify_multi_polygon` remove vertices within a tolerance and keep the same ones as their `geos_` counterparts; the polygon variant also accepts polygons that are not valid ([#1344](https://github.com/ObjectVision/GeoDMS/issues/1344), [dms_simplify_multi_polygon](https://github.com/ObjectVision/GeoDMS/wiki/dms_simplify_multi_polygon)).
- `gdal.vect` closes a polygon ring that a file gives without its last point, and skips an empty ring; until now one such ring stopped the read ([Gdal.vect](https://github.com/ObjectVision/GeoDMS/wiki/Gdal.vect)).
- `gdal.vect` with a SqlString on an OSM file gives the values of the result; they were all null.
- `gdalwrite.vect` writes uint32 values from 2^31 on, such as hashes and OSM ids; such a value stopped the export ([Gdalwrite.vect](https://github.com/ObjectVision/GeoDMS/wiki/Gdalwrite.vect)).
- Writing a layer with many columns through `gdalwrite.vect` no longer takes much longer than in 20.31.0; 21.0.0 asked the file system for every column, many times over, whether the file can be written ([#1446](https://github.com/ObjectVision/GeoDMS/issues/1446)).
- `PropValue` with an attribute of property names gives the value of each of them; it stopped with an internal error ([PropValue](https://github.com/ObjectVision/GeoDMS/wiki/PropValue)).
- The pop-up menu of a map or table view opens at the mouse pointer, also at a display scale of 125 or 150 %.
- The legend of a layer follows the classes that Paste Classbreaks gives it.
- Opening Settings > Local machine Options no longer stores default folders and a default editor. On Linux it stored the Windows folders ([Local machine Options dialog](https://github.com/ObjectVision/GeoDMS/wiki/Local-machine-Options-dialog)).
- Edit > Open in Editor starts Notepad++ when no editor is set, and on Linux the program that the desktop has chosen.

- The Python module gives the direct suppliers of an item with `suppliers()`, each with the kind of the relation: domain, values unit, calculation rule, explicit supplier or IntegrityCheck. An optional `SupplierVisitFlag` limits the search to some of them ([#1452](https://github.com/ObjectVision/GeoDMS/issues/1452), [Python bindings](https://github.com/ObjectVision/GeoDMS/wiki/Python-bindings)).
- In the Python module, `==` between two item objects is true when they refer to the same item, and an item can be used as the key of a `dict` or in a `set`; until now each object was only equal to itself ([#1452](https://github.com/ObjectVision/GeoDMS/issues/1452)).

## Changes that can affect an existing configuration

These results were wrong and change:

- `mod` of floating point values with a quotient of 2^24 or more (float32) or 2^53 or more (float64) gave a meaningless remainder and now gives the right one ([Mod](https://github.com/ObjectVision/GeoDMS/wiki/Mod)).
- `unique_with_null` of a sorted floating point attribute gave a row for each null and now gives one row for all nulls.
- `dms_buffer_multi_polygon` with 0 segments per quarter circle cut every corner off straight and now takes 0 as 1, as GEOS does; that only changes corners that turn by 135 degrees or more. With integer coordinates, a very sharp corner lacked its round tip and now has it ([dms_buffer_multi_polygon](https://github.com/ObjectVision/GeoDMS/wiki/dms_buffer_multi_polygon)).
- `nth_element_weighted` with a null target weight gave a value and now gives null ([Nth_element_weighted](https://github.com/ObjectVision/GeoDMS/wiki/Nth_element_weighted)).

These arguments gave a meaningless result and are now an error:

- `rnd_uniform` with a seed per element and a values unit without a valid range ([Rnd_uniform](https://github.com/ObjectVision/GeoDMS/wiki/Rnd_uniform)).
- A classify function on a value-count table that is not in ascending order or has a null or a count of zero ([weeded_counts](https://github.com/ObjectVision/GeoDMS/wiki/weeded_counts)).
- A separator of `asList` or a string to `expand` that has more than one value, or none ([AsList](https://github.com/ObjectVision/GeoDMS/wiki/AsList)).
- A negative or null zone barrier of `griddist_zonal` ([griddist_zonal](https://github.com/ObjectVision/GeoDMS/wiki/griddist_zonal)).

This output has another type:

- `gdalwrite.vect` writes a uint32 attribute as a 64-bit integer field instead of a 32-bit one. A `.gdb` stores such a field as a float64, with a warning; it holds every uint32 value exactly.
