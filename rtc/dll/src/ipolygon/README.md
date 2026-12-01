# Boost.Polygon, as GeoDMS uses it

The files in this folder are a copy of the headers of [Boost.Polygon](https://www.boost.org/libs/polygon), the folder `boost/polygon/` of Boost 1.69 or 1.70, whose Boost.Polygon headers are the same. Intel Corporation wrote the library, which is why most files carry its copyright notice of 2008. It is distributed under the Boost Software License 1.0, in `LICENSE_1_0.txt` beside this file. GeoDMS includes this copy, as `ipolygon/polygon.hpp` in `geo/dll/src/geom/BoostPolygon.h` and `geo/dll/src/BoostPolygon.cpp`, and not the Boost.Polygon headers that vcpkg installs with the rest of Boost.

## What GeoDMS changed

The main change makes the work buffers of the polygon set operations reusable over iterated calls. In Boost, the boolean operations on polygon sets (union, intersection, difference, symmetric difference), the step that cleans a polygon set and the Minkowski sum allocate their temporary containers anew in every call. In this copy they take those containers from the caller, in structures such as `clean_resources`, `execute_resources` and `convolve_resources`. A GeoDMS operator creates such a structure once for a loop over polygons, such as the polygons of a tile, of one block of a parallel loop, or that overlap one element, and passes it to every call in that loop, so that the containers keep their capacity from one call to the next instead of being allocated and freed for each polygon.

Compared with Boost 1.70, apart from whitespace and line endings, 13 of the 62 headers differ. The table names the changes that matter for a reader of the code; a comparison with the headers of Boost 1.70 that ignores whitespace shows every line.

| File | Change |
|---|---|
| `polygon_set_concept.hpp`, `polygon_set_traits.hpp`, `detail/boolean_op.hpp` | The work buffers are passed in by the caller, as described above. |
| `polygon_set_data.hpp` | The work buffers are passed in by the caller. Assigning the result of a boolean operation or a geometry to a polygon set goes through `operator_is(geometry, resources)` instead of `operator=`. `extents()` no longer cleans the set first, `resize()` has no default arguments, and a new `move()` shifts the whole set by a point. |
| `detail/polygon_set_view.hpp` | The work buffers are passed in by the caller. The result of a boolean operation is no longer computed on the first call of `begin()` or `end()`: it has to be evaluated, with its work buffers, before it is read, which a Debug build asserts. The operation is a template argument of `execute`. |
| `detail/scan_arbitrary.hpp` | The work buffers are passed in by the caller, the operation is a template argument of `execute`, and `execute_clean` cleans a single polygon set. |
| `detail/minkowski.hpp` | The work buffers are passed in by the caller of the Minkowski sum. Its functions also take a flag that inserts their result as a hole, so that it is subtracted from the polygon set instead of added to it. Two new functions convolve a kernel with a whole polygon set and shift a point sequence by a single point. |
| `detail/polygon_arbitrary_formation.hpp` | Where Boost would dereference the end of the scan line data at a hole without a tail, the copy reports the warning `BoostPolygon: Unexpected tailless hole detected at (x, y)` ([#918](https://github.com/ObjectVision/GeoDMS/issues/918)). The differences of coordinates in the computation of an intersection are taken in high precision, not in the coordinate type. |
| `point_concept.hpp` | The difference of two coordinates is taken after converting to the wider difference type. |
| `point_data.hpp`, `interval_data.hpp` | Boost leaves the coordinates uninitialised in the default constructor when it is compiled with MSVC; the copy sets them to zero there too. |
| `transform.hpp` | Two `bool` values are cast to `int` explicitly. |
| `detail/voronoi_structures.hpp` | One include uses angle brackets instead of quotes, which only changes where the compiler looks for the file. |

`gtl.hpp`, which includes the whole library under the old name GTL, was removed ([#757](https://github.com/ObjectVision/GeoDMS/issues/757)), and `LICENSE_1_0.txt` was added.

Four of the changed files use GeoDMS's own macros, functions and types: `polygon_arbitrary_formation.hpp` (`reportF`, `MG_DEBUGCODE`), `polygon_set_data.hpp` (`MG_DEBUGCODE`), `detail/polygon_set_view.hpp` (`dms_assert`) and `detail/minkowski.hpp` (`dms_assert`, `SizeT`). The copy therefore compiles only within GeoDMS.

## Boost after 1.70

Up to Boost 1.91, Boost.Polygon changed only five Voronoi headers and `gtl.hpp`: an include of `<algorithm>`, named structs instead of anonymous ones behind a `typedef`, an assignment operator that is left to the compiler, and a new include guard. GeoDMS does not use the Voronoi part of Boost.Polygon; its `voronoi` operator uses CGAL. Taking a newer Boost.Polygon means carrying all of GeoDMS's changes over to it, which the comparison with Boost 1.70 lists.
