*Draft: covers the fixes of 23 December 2026 from the code audit, #1344, #1446, #1452, #1456 and #1458. Still to be added: the other changes since 21.0.0, the status of the release and the table of setups.*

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

- The Python module gives the direct suppliers of an item with `suppliers()`, each with the kind of the relation: domain, values unit, calculation rule, explicit supplier, IntegrityCheck, or a property such as `StorageName` that starts with `=` and reads the item. An optional `SupplierVisitFlag` limits the search to some of them ([#1452](https://github.com/ObjectVision/GeoDMS/issues/1452), [#1458](https://github.com/ObjectVision/GeoDMS/issues/1458), [Python bindings](https://github.com/ObjectVision/GeoDMS/wiki/Python-bindings)).
- In the Python module, `==` between two item objects is true when they refer to the same item, and an item can be used as the key of a `dict` or in a `set`; until now each object was only equal to itself ([#1452](https://github.com/ObjectVision/GeoDMS/issues/1452)).
- The code analysis of the GUI also marks the items that an `ExplicitSuppliers` property reads when it starts with `=` ([#1458](https://github.com/ObjectVision/GeoDMS/issues/1458)).

## Changes that can affect an existing configuration

These results were wrong and change:

- `mod` of floating point values with a quotient of 2^24 or more (float32) or 2^53 or more (float64) gave a meaningless remainder and now gives the right one ([Mod](https://github.com/ObjectVision/GeoDMS/wiki/Mod)).
- `centroid`, `mid`, `centroid_or_mid`, `point_in_polygon`, `point_in_ranked_polygon`, `point_in_all_polygons` and `dms_split_polygon` were wrong for `spoint` and `ipoint` shapes wider than half the range of the type, and `centroid` from a quarter of it. Now these types give the results of `dpoint`, with `centroid` and `mid` in whole coordinates ([#1456](https://github.com/ObjectVision/GeoDMS/issues/1456)).
- `mid`, and `centroid_or_mid` where it gives the `mid`, can differ from before for any polygon with integer coordinates, because they no longer cut off decimals along the way: mostly by one unit, and by more for an irregular shape. The result is now at most one unit from the exact middle ([Mid](https://github.com/ObjectVision/GeoDMS/wiki/Mid)).
- A polygon with integer coordinates and a null vertex gives a null `area`, `centroid`, `mid` and `centroid_or_mid`, as one with `fpoint` or `dpoint` coordinates already did ([Area](https://github.com/ObjectVision/GeoDMS/wiki/Area)).
- `center_bound` of a polygon and `boundcenter` of a unit were wrong for integer types when the two bounds add up to more than the type holds: the center of an `spoint` box from 20000 to 30000 was -7768 ([#1456](https://github.com/ObjectVision/GeoDMS/issues/1456)).
- `dyna_point` and its variants made far too many points along a segment of `wpoint` or `upoint` coordinates that runs towards 0 ([#1456](https://github.com/ObjectVision/GeoDMS/issues/1456)).
- The map view places the label of a polygon with integer coordinates where `centroid_or_mid` puts it, and the Area column of its legend no longer misses an area that does not fit in the type of the coordinates.
- `unique_with_null` of a sorted floating point attribute gave a row for each null and now gives one row for all nulls.
- `dms_buffer_multi_polygon` with 0 segments per quarter circle cut every corner off straight and now takes 0 as 1, as GEOS does; that only changes corners that turn by 135 degrees or more. With integer coordinates, a very sharp corner lacked its round tip and now has it ([dms_buffer_multi_polygon](https://github.com/ObjectVision/GeoDMS/wiki/dms_buffer_multi_polygon)).
- `nth_element_weighted` with a null target weight gave a value and now gives null ([Nth_element_weighted](https://github.com/ObjectVision/GeoDMS/wiki/Nth_element_weighted)).

These operators no longer take unsigned coordinates (`wpoint` or `upoint`); convert the geometry first, as in `area(dpolygon(geometry), float64)` ([#1456](https://github.com/ObjectVision/GeoDMS/issues/1456)):

- Every operator that calculates with polygons, such as `area`, `centroid`, `mid`, `centroid_or_mid`, `center_bound`, `point_in_polygon`, `poly2grid`, `voronoi` and the overlay, dissolve, buffer and simplify operators of all geometry libraries. `area`, `centroid`, `mid`, `centroid_or_mid` and the `point_in_polygon` family were wrong for most of such polygons ([polygon operators](https://github.com/ObjectVision/GeoDMS/wiki/polygon-operators)).
- The `connect` family, including `connect_info`, `dist_info` and `connect_matrix`, and `join_near_values` ([connect](https://github.com/ObjectVision/GeoDMS/wiki/Connect), [join_near_values](https://github.com/ObjectVision/GeoDMS/wiki/join_near_values)).
- `boundcenter` of a `wpoint` or `upoint` unit ([boundcenter](https://github.com/ObjectVision/GeoDMS/wiki/Boundcenter)).

Raster domains with `wpoint` or `upoint` coordinates, also as the target of `poly2grid`, the other operators on arcs, such as `arc_length` and `dyna_point`, and the conversions to and from `wpolygon` and `upolygon` still take them.

These arguments gave a meaningless result and are now an error:

- `rnd_uniform` with a seed per element and a values unit without a valid range ([Rnd_uniform](https://github.com/ObjectVision/GeoDMS/wiki/Rnd_uniform)).
- A classify function on a value-count table that is not in ascending order or has a null or a count of zero ([weeded_counts](https://github.com/ObjectVision/GeoDMS/wiki/weeded_counts)).
- A separator of `asList` or a string to `expand` that has more than one value, or none ([AsList](https://github.com/ObjectVision/GeoDMS/wiki/AsList)).
- A negative or null zone barrier of `griddist_zonal` ([griddist_zonal](https://github.com/ObjectVision/GeoDMS/wiki/griddist_zonal)).

This output has another type:

- `gdalwrite.vect` writes a uint32 attribute as a 64-bit integer field instead of a 32-bit one. A `.gdb` stores such a field as a float64, with a warning; it holds every uint32 value exactly.
