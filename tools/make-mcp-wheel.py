# Copyright (C) 2026 Object Vision B.V.
# License: GNU GPL 3

"""Make the wheel of the GeoDMS MCP server, geodms_mcp-<version>-py3-none-any.whl (#1356).

The server is pure Python (python/mcp/geodms_mcp) and runs an installed GeoDMS, through its GeoDmsRun
and the geodms module beside it, so its wheel holds no engine and fits every platform. The name, the dependencies and the rest of the
metadata come from python/mcp/pyproject.toml, the long description from python/mcp/README.md and the
version from rtc/dll/src/RtcVersionNumbers.h, the version of the GeoDMS that the server is meant to
run; the wheel gets a geodms_mcp/_version.py that says it.

The wheel is written with the standard library alone, so that making it needs no network and no
build backend, and with fixed time stamps, so that the same sources give the same bytes.
tools/make-and-test-wheels.ps1 calls it and then tests the wheel over stdio
(python/mcp/tests/test_stdio.py).

    python tools/make-mcp-wheel.py [--out distr] [--version 20.30.0]
"""
import argparse
import base64
import hashlib
import io
import os
import re
import sys
import tomllib
import zipfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SOURCE = os.path.join(REPO, "python", "mcp")
PACKAGE = "geodms_mcp"
ZIP_TIME = (1980, 1, 1, 0, 0, 0)  # the earliest time a zip can hold; fixed, so that the wheel is reproducible


def read_version():
    text = open(os.path.join(REPO, "rtc", "dll", "src", "RtcVersionNumbers.h"), encoding="utf-8").read()
    return ".".join(re.search(rf"#define DMS_VERSION_{p}\s+(\d+)", text).group(1) for p in ("MAJOR", "MINOR", "PATCH"))


def dist_file_name(name):
    return re.sub(r"[-_.]+", "_", name).lower()


def metadata(project, version, readme):
    lines = [
        "Metadata-Version: 2.4",
        f"Name: {project['name']}",
        f"Version: {version}",
        f"Summary: {project['description']}",
        f"License-Expression: {project['license']}",
        "License-File: license.txt",
        f"Requires-Python: {project['requires-python']}",
    ]
    lines += [f"Requires-Dist: {d}" for d in project.get("dependencies", [])]
    lines += [f"Project-URL: {k}, {v}" for k, v in project.get("urls", {}).items()]
    lines += [f"Classifier: {c}" for c in project.get("classifiers", [])]
    lines += ["Description-Content-Type: text/markdown", "", readme]
    return "\n".join(lines)


def entry_points(project):
    scripts = project.get("scripts", {})
    return "[console_scripts]\n" + "".join(f"{k} = {v}\n" for k, v in scripts.items())


def record_line(name, data):
    digest = base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode("ascii")
    return f"{name},sha256={digest},{len(data)}"


def package_files():
    folder = os.path.join(SOURCE, PACKAGE)
    names = sorted(f for f in os.listdir(folder) if f.endswith(".py") and f != "_version.py")
    if "server.py" not in names:
        sys.exit(f"make-mcp-wheel: {folder} has no server.py")
    return [(f"{PACKAGE}/{f}", open(os.path.join(folder, f), "rb").read()) for f in names]


def build(out_dir, version):
    project = tomllib.load(open(os.path.join(SOURCE, "pyproject.toml"), "rb"))["project"]
    readme = open(os.path.join(SOURCE, project["readme"]), encoding="utf-8").read()
    dist = dist_file_name(project["name"])
    info = f"{dist}-{version}.dist-info"

    files = package_files()
    files.append((f"{PACKAGE}/_version.py", f"__version__ = '{version}'\n".encode("utf-8")))
    files.append((f"{info}/METADATA", metadata(project, version, readme).encode("utf-8")))
    files.append((f"{info}/WHEEL", ("Wheel-Version: 1.0\n"
                                    "Generator: GeoDMS tools/make-mcp-wheel.py\n"
                                    "Root-Is-Purelib: true\n"
                                    "Tag: py3-none-any\n").encode("utf-8")))
    files.append((f"{info}/entry_points.txt", entry_points(project).encode("utf-8")))
    files.append((f"{info}/licenses/license.txt", open(os.path.join(REPO, "license.txt"), "rb").read()))
    record = "".join(record_line(n, d) + "\n" for n, d in files) + f"{info}/RECORD,,\n"
    files.append((f"{info}/RECORD", record.encode("utf-8")))

    os.makedirs(out_dir, exist_ok=True)
    wheel = os.path.join(out_dir, f"{dist}-{version}-py3-none-any.whl")
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, "w", zipfile.ZIP_DEFLATED) as z:
        for name, data in files:
            entry = zipfile.ZipInfo(name, ZIP_TIME)
            entry.external_attr = 0o644 << 16
            entry.compress_type = zipfile.ZIP_DEFLATED
            z.writestr(entry, data)
    with open(wheel, "wb") as f:
        f.write(buffer.getvalue())
    return wheel


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--out", default=os.path.join(REPO, "distr"), help="folder to write the wheel in (default: distr)")
    parser.add_argument("--version", default=read_version(), help="package version (default: RtcVersionNumbers.h)")
    args = parser.parse_args()
    print(build(args.out, args.version))


if __name__ == "__main__":
    main()
