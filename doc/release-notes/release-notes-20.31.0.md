## Python

- `hold()` on a tree item, a unit or a data item keeps its result between calls in a `DataHandle`, until `release()`, the end of the handle's `with` block or the closing of the configuration. Without a handle, a read of a calculated result of more than 128 bytes usually calculates it again (#1356, [keeping a result between calls](https://github.com/ObjectVision/GeoDMS/wiki/Python-bindings#keeping-a-result-between-calls)).
- `geodms.release_free_memory()` hands the memory that GeoDMS has freed but keeps for its next calculations back to the operating system. Without it, a process that keeps a configuration loaded holds that memory between calls (#1356, [keeping a result between calls](https://github.com/ObjectVision/GeoDMS/wiki/Python-bindings#keeping-a-result-between-calls)).
