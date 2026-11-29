# Copyright (C) 1998-2026 Object Vision B.V.
# License: GNU GPL 3
"""The GeoDMS MCP server (#1356); see server.py."""

try:
    from ._version import __version__  # written into the wheel by tools/make-mcp-wheel.py
except ImportError:  # run from the source tree
    __version__ = '0+source'
