GeoDms 20.31.0 is a full release and contains all changes since 20.30.0, the previous full release. Its main focus is memory and closing time in the Python wheels, on Linux, in the MCP server and in the GLOBIO flavour. The linked issues and wiki pages give the details.

## Python

- `hold()` on a tree item, a unit or a data item keeps its result between calls in a `DataHandle`, until `release()`, the end of the handle's `with` block or the closing of the configuration. Without a handle, a read of a calculated result of more than 128 bytes usually calculates it again (#1356, [keeping a result between calls](https://github.com/ObjectVision/GeoDMS/wiki/Python-bindings#keeping-a-result-between-calls)).
- `geodms.release_free_memory()` hands the memory that GeoDMS has freed but keeps for its next calculations back to the operating system. Without it, a process that keeps a configuration loaded holds that memory between calls (#1356, [keeping a result between calls](https://github.com/ObjectVision/GeoDMS/wiki/Python-bindings#keeping-a-result-between-calls)).
