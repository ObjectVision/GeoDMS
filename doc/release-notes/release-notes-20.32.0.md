GeoDms 20.32.0 is in preparation. These notes collect its changes since 20.31.0 as they are made; the opening paragraph and the table of assets follow when the release is made.

## Writing text and csv files

- `concat(a, b, ...)` is an operator instead of a function in the prelude. It writes each element in one pass, instead of making a column for each `+` in between, and a tiled result is made one tile at a time, when a consumer asks for that tile. Its arguments may now also be numbers, booleans and points, written as `string(x)` writes them, so that a row of a csv needs no `string()` per field. A null piece still writes nothing (#1321, [TableComposer](https://github.com/ObjectVision/GeoDMS/wiki/TableComposer-(write-ascii-file))).
- The new operator `concat_table(a, b, ..., separator)` gives the text of `asList(concat(a, b, ...), separator)`, without the column of rows in between: it reads the tiles of its arguments in order, a few at a time, and lets each go when its rows are written. Like `asList`, it leaves out an empty row with its separator (#1321).
- GeoDMS rewrites `asList(concat(a, b, ...), separator)` into `concat_table`, also when `asList` reads an item whose calculation rule is the `concat`, so that a configuration written for older versions gets it without a change (#1321).

## Reading and writing data

- When `gdalwrite.vect` writes a layer and calculates its other columns along, it again takes the ExplicitSuppliers of the items those columns are calculated from into account. From 20.19.1 to 20.31.0 a column calculated from the read-back of a file that another export or a command writes could read that file before it was written. The column was then left out of the layer with only an error in the log, or, when a file of an earlier run was still there, written from that old file without an error (#1426, [Gdalwrite.vect](https://github.com/ObjectVision/GeoDMS/wiki/Gdalwrite.vect)).

