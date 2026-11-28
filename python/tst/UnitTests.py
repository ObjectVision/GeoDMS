# Copyright (C) 2024-2026 Object Vision B.V.
# License: GNU GPL 3

# GeoDMS python-bindings unit test: load a configuration, navigate the item tree,
# change an expression and (re)calculate a dependent result, and read values back.
#
# Runs non-interactively (suitable for batch/CI): it resolves the geodms module from
# the GEODMS_PYDIR environment variable when set (else from the dev-tree bin dir relative
# to this script), prints PASS/FAIL, and exits 0 on success / 1 on failure.
#
# With --installed it tests the geodms package installed in this Python, such as a wheel
# (#1355): it then adds no folder to sys.path, PATH or the DLL search path, so the package
# has to find its own DLLs and resources.
import os
import sys
import sysconfig

print('Geodms python test module')
print(f"{sys.version}")

script_dir = os.path.dirname(os.path.abspath(__file__))
installed = '--installed' in sys.argv[1:]
if installed:
    print("testing the installed geodms package")
else:
    geodms_path = os.environ.get('GEODMS_PYDIR') or os.path.abspath(os.path.join(script_dir, '..', '..', 'bin', 'Release', 'x64'))
    print(f"geodms module dir: {geodms_path}")
    sys.path.append(geodms_path)
    if hasattr(os, 'add_dll_directory') and os.path.isdir(geodms_path):
        os.add_dll_directory(geodms_path)
    os.environ['PATH'] += os.pathsep + geodms_path

config_file = os.path.join(script_dir, 'basic_data_test.dms')


def check(condition: bool, message: str):
    if not condition:
        raise AssertionError(message)
    print(f"  OK: {message}")


try:
    import geodms as geodms_module
    # From the build output folder, geodms is the extension itself; installed, it is a package
    # whose __init__.py loads the extension as geodms.geodms.
    extension = sys.modules.get('geodms.geodms', geodms_module)
    print(f"geodms extension: {extension.__file__}")
    if installed:
        check(hasattr(geodms_module, '__path__'), "geodms is an installed package, not the extension in a build folder")
    # The file name of an extension for this interpreter: geodms.cp313-win_amd64.pyd on Windows,
    # geodms.cpython-313-x86_64-linux-gnu.so on Linux.
    expected_name = "geodms" + sysconfig.get_config_var("EXT_SUFFIX")
    check(
        os.path.basename(extension.__file__) == expected_name,
        f"loaded the ABI-tagged extension {expected_name}",
    )
    from geodms import *

    print(f"geodms version: {version()}")

    engine = Engine()

    # load a geodms configuration
    config = engine.load_config(config_file)
    root = config.root()
    check(not root.is_null(), "configuration root loaded")

    # find an existing parameter
    param_item = root.find("/parameters/test_param")
    check(not param_item.is_null(), "found /parameters/test_param")

    # a non-existent path yields a null item (not an error)
    missing = root.find("/does/not/exist")
    check(missing.is_null(), "non-existent path returns a null item")

    # #1279: fail_reason() on an item that has not failed returns the empty string it
    # documents, rather than dereferencing a null ErrMsgPtr and taking the process down.
    check(param_item.fail_reason() == "", "fail_reason() of a valid item is empty")

    const_root = config.const_root()
    valid = const_root.find("/red_items_check/valid")
    check(not valid.is_null(), "found /red_items_check/valid")
    check(valid.update_metainfo(), "update_metainfo() of a valid item returns True")
    check(valid.fail_reason() == "", "a valid item has no fail reason after update_metainfo()")

    # #1279: what makes an item red in the GUI -- meta info only, no calculation.
    broken = const_root.find("/red_items_check/broken")
    check(not broken.is_null(), "found /red_items_check/broken")
    check(not broken.update_metainfo(), "update_metainfo() of a broken item returns False")
    reason = broken.fail_reason()
    check("BestaatNiet_xyz" in reason, f"fail_reason() names the unresolved identifier (got {reason!r})")

    # #1279: a walker skips template bodies, which are inert and must not be updated.
    tmpl = const_root.find("/red_items_check/tmpl")
    check(not tmpl.is_null(), "found /red_items_check/tmpl")
    check(tmpl.is_template() and tmpl.in_template(), "the template item itself reports is_template/in_template")
    in_body = const_root.find("/red_items_check/tmpl/in_body")
    check(not in_body.is_null(), "found /red_items_check/tmpl/in_body")
    check(in_body.in_template() and not in_body.is_template(), "an item in a template body reports in_template only")
    check(not valid.in_template(), "an ordinary item is not in a template")

    # change the parameter expression and (re)calculate a dependent result
    param_item.set_expr("3b")
    result_item = root.find("/export/IntegerAtt")
    check(not result_item.is_null(), "found /export/IntegerAtt")
    result_item.update()
    value = result_item.asDataItem().asDataItem().get_value_as_int(0)
    check(value == 3, f"/export/IntegerAtt[0] == 3 after set_expr('3b') (got {value})")

    # read primary data of a configured attribute
    ints = root.find("/reference/IntegerAtt")
    ints.update()
    values = ints.asDataItem().asDataItem().get_values_as_int_list()
    check(values == [0, 1, 256, -100, 9999], f"/reference/IntegerAtt values (got {values})")

    # #1355: the RD point (155000, 463000) in WGS84, which needs PROJ and its proj.db among the
    # resources that the engine finds beside it, also in an installed wheel. The tolerance, a tenth
    # of a millidegree or about 10 m, leaves room for the PROJ 8 of the GLOBIO build and still tells
    # a working conversion from a failed one; the larger value is the latitude in either axis order.
    EXPECTED_LAT, EXPECTED_LON, TOLERANCE_DEG = 52.155172, 5.387204, 1e-4
    row = const_root.find("/proj_check/q_row").asDataItem().get_value_as_float(0)
    col = const_root.find("/proj_check/q_col").asDataItem().get_value_as_float(0)
    lat, lon = max(row, col), min(row, col)
    check(abs(lat - EXPECTED_LAT) < TOLERANCE_DEG and abs(lon - EXPECTED_LON) < TOLERANCE_DEG,
          f"PROJ converts RD (155000, 463000) to WGS84 (got {lat:.6f}, {lon:.6f})")

    # #1370: an item keeps its configuration loaded, also when the script keeps no Config; close() and
    # the end of a with-block close it, and its items raise from then on; load_config refuses while the
    # Config of the loaded configuration exists, and closes one that only loose items still hold.
    def raises(fn, fragment):
        try:
            fn()
        except RuntimeError as e:
            return fragment in str(e)
        return False

    check(raises(lambda: engine.load_config(config_file), "close()"),
          "load_config refuses while the Config of the loaded configuration exists, and names close()")
    config.close()
    check(raises(lambda: root.find("/parameters"), "has been closed"), "an item of a closed configuration raises")
    check(raises(lambda: config.root(), "has been closed"), "a closed Config raises")

    with engine.load_config(config_file) as config:
        ints = config.const_root().find("/reference/IntegerAtt").asDataItem()
        ints.update()
        check(ints.get_values_as_int_list() == [0, 1, 256, -100, 9999], "a configuration loaded in a with-block is read")
    check(raises(lambda: ints.size(), "has been closed"), "the end of the with-block closes the configuration")

    loose = engine.load_config(config_file).const_root().find("/reference/IntegerAtt").asDataItem()
    loose.update()
    check(loose.get_values_as_int_list() == [0, 1, 256, -100, 9999], "an item is read without a variable for its Config")
    config = engine.load_config(config_file)
    check(raises(lambda: loose.size(), "has been closed"),
          "load_config closes a configuration that only loose items hold, and those items raise")
    config.close()

    # #1373: a domain sized by set_count or set_range keeps that range when it is first used, here by
    # count() and by writing values over it.
    with engine.create_config_root('in_memory') as config:
        root = config.root()
        counted = root.create_unit('counted', 'uint32')
        counted.set_count(3)
        check(counted.count() == 3 and counted.get_range() == (0.0, 3.0),
              f"set_count(3) gives 3 elements (got {counted.count()}, {counted.get_range()})")
        ranged = root.create_unit('ranged', 'uint32')
        ranged.set_range(2, 5)
        check(ranged.count() == 3 and ranged.get_range() == (2.0, 5.0),
              f"set_range(2, 5) gives [2, 5) (got {ranged.count()}, {ranged.get_range()})")
        domain = root.create_unit('domain', 'uint32')
        domain.set_count(3)
        attr = root.add_attribute('attr', domain.asConst(), 'float64')
        attr.set_values_from_float_list([1.0, 2.5, -3.0])
        check(attr.size() == 3, "three values are written over a domain whose count was never asked")

        # #1372: the item that a builder returns and the one that asDataItem() gives on the mutable tree
        # are MutableDataItems, which read as a DataItem does; get_value_as_str reads any value type.
        check(attr.get_values_as_float_list() == [1.0, 2.5, -3.0], "a MutableDataItem reads all its values")
        check(attr.get_value_as_float(1) == 2.5, "a MutableDataItem reads one value")
        check(attr.get_values_as_int_list()[2] == -3 and attr.get_value_as_int(0) == 1, "a MutableDataItem reads ints")
        found = root.find('/attr').asDataItem()
        check(type(found).__name__ == 'MutableDataItem' and found.get_value_as_float(1) == 2.5,
              "asDataItem() on the mutable tree gives an item that reads")
        text = attr.get_value_as_str(1)
        check(text == '2.5', f"get_value_as_str of a float64 attribute (got {text!r})")
        check(config.const_root().find('/attr').asDataItem().get_value_as_str(2) == '-3',
              "get_value_as_str through the const tree")
        ints = root.add_attribute('ints', domain.asConst(), 'int32')
        ints.set_values_from_int_list([7, -100, 25000])
        text = ints.get_value_as_str(2)
        check(text == '25000', f"get_value_as_str of an int32 attribute, without a thousand separator (got {text!r})")
        param = root.add_param('param', 'float64')
        param.set_param_float(2.5)
        check(param.get_value_as_str(0) == '2.5' and param.get_value_as_float(0) == 2.5, "a float64 parameter reads as text")
        label = root.add_param('label', 'string')
        label.set_param_str('hello')
        check(label.get_value_as_str(0) == 'hello' and label.asDataItem().LockAndGetStringValue(0) == 'hello',
              "a string parameter reads as before")

    print("UnitTests.py: PASS")
    sys.exit(0)

except Exception as e:
    print(f"UnitTests.py: FAIL: {type(e).__name__}: {e}")
    sys.exit(1)
