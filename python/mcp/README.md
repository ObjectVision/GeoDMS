# geodms-mcp: GeoDMS as tools for an AI agent

geodms-mcp is an [MCP](https://modelcontextprotocol.io) server that lets an AI agent, such as
Claude Code or Claude Desktop, work with GeoDMS configurations without a shell. The agent can
load a configuration (`.dms`), list its tree, read what an item is, add items and change
expressions, compute an item and get its statistics or values, hold intermediate results for the
calls that follow, and ask how one value came about. The server talks to its client over stdio.

The server keeps each configuration that the agent loads loaded, in a worker process of its own,
so that the items the agent adds stay there from call to call and nothing is loaded again. The
worker imports the `geodms` module of the installed GeoDMS whose `GeoDmsRun` the server found.
Every worker

- runs in the restricted mode of GeoDMS: it runs no command line, so `exec_ec` fails, and it
  writes only in a LocalData folder of its own and in the export folder that the server was
  started with, also when the write is the storage of an item that the requested item depends on;
- gets a LocalData folder of its own, made for the worker and removed after it;
- is held to a memory limit (8 GB of commit on Windows, of resident memory on Linux), and each
  call to a wall-clock limit (300 s). A call that reaches one returns `LIMIT(commit)`,
  `LIMIT(memory)` or `LIMIT(time)` instead of a result. The server then starts a new worker,
  loads the configuration again, adds the same items, changes the same expressions and holds the
  same results again, so that the agent keeps its items and handles; what was calculated before,
  held results included, is calculated again when it is asked for.

GeoDMS is sure to keep a calculated result of more than 128 bytes only while something holds it, unless
the configuration marks the item with KeepData, so without a handle the next call that reads it usually
calculates it again. `hold_result` holds it in the worker
under a name such as `h1`, until `release_handle` releases it or the configuration is closed, and
the calls in between, and the calculation of every item from it, use it. A held result is
`current`, or `stale` once `set_expr` changed something it depends on, and then the next read
calculates it again. The held results count against the memory limit, and every result lists
them with their state, next to the memory of the worker.

Only configurations under the folders named with `--config-root` can be loaded, and at most two
at a time unless `--max-sessions` says otherwise.

## Tools

| Tool | What it does |
|---|---|
| `version` | the GeoDMS version that the server runs, its folders, its limits and the loaded configurations |
| `load_config` | loads a configuration, or loads it afresh, and returns the errors and warnings of loading it |
| `close_config` | closes a loaded configuration, with the items that were added to it and its held results |
| `list_items` | per item below a given item: path, kind, value type, domain unit, values unit, expression and failure reason |
| `item_info` | the same for one item, with its properties and the description of the storages and items its value comes from |
| `compute` | calculates an item and returns its statistics: count, minimum, maximum, sum, average, nulls and the like |
| `get_values` | calculates an attribute or parameter and returns its values as text, at most 1000 per call |
| `explain_value` | the Value Info page of one value: its expression and the values it came from |
| `add_item` | adds a container, unit, attribute or parameter, with an expression, to the loaded configuration, and with a storage in the export folder when it should be written there |
| `set_expr` | changes the expression of an item of the loaded configuration |
| `hold_result` | calculates an attribute, parameter or unit and holds its result under a name such as `h1` |
| `list_handles` | the held results of a configuration, with their state |
| `release_handle` | releases a held result |

A call on a configuration that is not loaded loads it first. Added items and changed expressions
are not written to the `.dms` file.

## Installing

The server needs a GeoDMS of the same version, installed by its setup, and a Python for which
that GeoDMS has its `geodms` module: CPython 3.12, 3.13 or 3.14. Pin the version of that GeoDMS:

    pip install geodms-mcp==20.30.0

PyPI has the full releases only. For a pre-release, install the wheel from the assets of its
GitHub release, `pip install geodms_mcp-<version>-py3-none-any.whl`. pip installs the MCP Python
SDK (`mcp`) from PyPI with it. The server finds `GeoDmsRun` on `PATH`,
or else in the installation folder of the GeoDMS of its own version; `--geodmsrun` names another.
The `geodms` module is taken from the folder of that `GeoDmsRun`.

## Starting it from a client

In Claude Code:

    claude mcp add geodms -- geodms-mcp --config-root C:/prj/mymodel --export-dir C:/LocalData/mymodel_export

In the configuration file of Claude Desktop:

    "mcpServers": {
      "geodms": {
        "command": "geodms-mcp",
        "args": ["--config-root", "C:/prj/mymodel", "--export-dir", "C:/LocalData/mymodel_export"]
      }
    }

Options: `--config-root FOLDER` (required, may be given more than once), `--export-dir FOLDER`,
`--geodmsrun EXE`, `--work-dir FOLDER` (where the folder of each worker is made), `--max-commit-gb N`
(per loaded configuration) and `--timeout-sec N` (per call; 0 switches a limit off),
`--max-sessions N` (configurations loaded at a time, 2 by default), `--keep-work` (keep the folder
of each worker, with its log).

The documentation is on the wiki: https://github.com/ObjectVision/GeoDMS/wiki/GeoDMS-MCP-server
