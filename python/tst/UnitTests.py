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

    def raises_as(fn, exc_type, fragments):
        try:
            fn()
        except exc_type as e:
            text = str(e)
            return all(fragment in text for fragment in fragments) and 'internal error' not in text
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

    # #1356: a loaded configuration grows from call to call, as the worker of the MCP server uses it: items
    # are added with the builders, calculated, read and explained, and an expression is changed, all in the
    # configuration as it was loaded once. take_messages() returns what the engine reported since the
    # previous call.
    with engine.load_config(config_file) as config:
        root = config.root()
        take_messages()  # what loading reported
        kinds = {path: root.find(path).kind() for path in ['/parameters', '/reference', '/reference/IntegerAtt',
                                                          '/parameters/test_param', '/red_items_check/tmpl']}
        check(kinds == {'/parameters': 'container', '/reference': 'unit', '/reference/IntegerAtt': 'attribute',
                        '/parameters/test_param': 'parameter', '/red_items_check/tmpl': 'template'},
              f"kind() names what an item is (got {kinds})")
        reference = root.find('/reference').asUnitItem()
        check(reference.value_type() == 'uint32' and reference.asConst().value_type() == 'uint32',
              "value_type() of a unit, mutable and read-only")
        integers = [0, 1, 256, -100, 9999]  # /reference/IntegerAtt

        total = root.add_param('total', 'int32')
        total.set_expr('sum(reference/IntegerAtt)')
        check(total.update() and total.get_value_as_int(0) == sum(integers),
              f"an added parameter is calculated from the loaded configuration (got {total.get_value_as_int(0)})")
        doubled = root.find('/reference').add_attribute('doubled', reference.asConst(), 'int32')
        doubled.set_expr('IntegerAtt * 2i')
        check(doubled.update() and doubled.get_values_as_int_list() == [2 * v for v in integers],
              f"an added attribute is calculated (got {doubled.get_values_as_int_list()})")
        stats = doubled.statistics()
        check(stats.get('Count') == '5' and stats.get('Minimum') == '-200' and 'Sum' in stats and 'Average' in stats,
              f"statistics() of an added attribute (got {stats})")
        check(all(k == k.strip() and v == v.strip() for k, v in stats.items()), "statistics() trims names and values")
        total.set_expr('sum(reference/doubled)')
        check(total.update() and total.get_value_as_int(0) == 2 * sum(integers),
              f"after set_expr the parameter is calculated again (got {total.get_value_as_int(0)})")
        page = doubled.value_info(3)
        check('<BODY' in page.upper() and 'IntegerAtt' in page, "value_info() gives the Value Info page of one value")
        check(raises_as(lambda: doubled.value_info(5), IndexError, ['5']), "value_info() of a row outside the domain raises")

        export = root.find('/export')
        check(export.get_property('StorageType') == 'gdalwrite.vect', "get_property() reads a property as text")
        check(raises_as(lambda: export.get_property('NoSuchProperty'), KeyError, ['NoSuchProperty']),
              "get_property() of an unknown property raises a KeyError")
        check('export_using_python' in root.find('/export/IntegerAtt').source_descr('write_only'),
              "source_descr('write_only') names the storage that an item writes")
        check(raises_as(lambda: export.source_descr('nonsense'), ValueError, ['nonsense']),
              "source_descr() of an unknown mode raises a ValueError")

        total.set_expr('sum(reference/IntegerAtt')  # a syntax error
        check(not total.update(), "update() of an expression with a syntax error returns False")
        messages = take_messages()
        check(any(severity in 'EF' for severity, text in messages),
              f"take_messages() returns the error that the engine reported (got {messages})")
        check(take_messages() == [], "take_messages() clears what it returned")

    # #1356: a DataHandle keeps a result calculated between calls. Without one, the engine frees a calculated
    # result of more than 128 bytes when the call that read it returns, so that every read calculates it
    # again; here a sort of 10 million values. The handle reports a result as stale when something it depends
    # on changes, and the next read calculates it again; the interest count counts its handles; closing the
    # configuration releases them.
    import time

    def seconds(fn):
        started = time.perf_counter()
        fn()
        return time.perf_counter() - started

    with engine.create_config_root('held') as config:
        root = config.root()
        cell = root.create_unit('cell', 'uint32')
        cell.set_expr('range(uint32, 0u, 10000000u)')
        r = root.add_attribute('r', cell.asConst(), 'float64')
        r.set_expr('rnd_uniform(1u, cell, range(float64, 0.0, 1.0))')
        srt = root.add_attribute('sorted', cell.asConst(), 'float64')
        srt.set_expr('sort(r)')
        after = root.add_attribute('after_sort', cell.asConst(), 'float64')
        after.set_expr('sorted * 2.0')
        total = root.add_param('total', 'float64')
        total.set_expr('sum(after_sort)')

        unheld = [seconds(lambda: srt.get_value_as_float(7)) for _ in range(2)]
        started = time.perf_counter()
        h = srt.hold()
        hold_seconds = time.perf_counter() - started
        check(h.is_held() and h.state() == 'current' and h.is_current() and h.full_name() == '/sorted',
              f"hold() calculates the result and holds it (state {h.state()!r})")
        held = [seconds(lambda: srt.get_value_as_float(7)), seconds(lambda: srt.get_value_as_float(8)),
                seconds(lambda: total.get_value_as_float(0))]
        print(f"  a sort of 10 million values: read without a handle {unheld[0]:.3f} s and {unheld[1]:.3f} s, "
              f"hold() {hold_seconds:.3f} s, two reads and the sum of an item calculated from it while held "
              f"{held[0]:.3f}, {held[1]:.3f} and {held[2]:.3f} s")
        # The first read calculates the sort, since nothing did before it. hold() calculates it again only when
        # the engine freed it after the reads without a handle, which it usually does but not always: on Linux
        # the second read and hold() once took 0.000 s. So the reads while held are set against the first read.
        check(max(held) < unheld[0] / 4,
              f"a held result, and an item calculated from it, are read without calculating it again "
              f"({max(held):.3f} s against {unheld[0]:.3f} s for the first read, which calculated it)")
        check(h.refresh() is False and h.state() == 'current', "refresh() of a current result calculates nothing")
        check(h.item().full_name() == '/sorted' and h.item().asDataItem().size() == 10000000, "item() gives the held item")

        count = h.interest_count()
        second = srt.hold()
        check(count >= 1 and h.interest_count() == count + 1, f"a second handle adds one interest ({count} -> {h.interest_count()})")
        second.release()
        check(h.interest_count() == count and second.state() == 'released' and not second.is_held(),
              "release() takes its interest away again")
        second.release()
        check(second.release_reason() == 'released by release() or at the end of its with-block' and h.is_current(),
              "releasing a released handle does nothing, and the other handle still holds the result")

        before = srt.get_value_as_float(7)
        r.set_expr('rnd_uniform(2u, cell, range(float64, 0.0, 1.0))')
        check(h.state() == 'stale' and not h.is_current(), f"a change of a supplier makes the held result stale (got {h.state()!r})")
        changed = srt.get_value_as_float(7)
        check(changed != before and h.state() == 'current',
              f"the next read calculates it again from the changed supplier ({before} -> {changed}) and it is current again")
        srt.set_expr('sort(r * 2.0)')
        check(h.state() == 'stale', "a change of the held item itself makes it stale")
        check(h.refresh() is True and h.is_current() and srt.get_value_as_float(7) == 2 * changed,
              "refresh() calculates a stale result again")

        later = after.hold(calculate=False)
        check(later.state() == 'not calculated', f"hold(calculate=False) calculates nothing (got {later.state()!r})")
        after.get_value_as_float(0)
        check(later.state() == 'current', "a result held without calculating it is kept from its first read on")

        with srt.hold() as scoped:
            check(scoped.is_current(), "a handle in a with-block")
        check(scoped.state() == 'released', "the end of the with-block releases it")

        check(raises_as(lambda: root.add_container('box').hold(), TypeError, ['/box', 'container']),
              "hold() of a container raises a TypeError")
        check(raises_as(lambda: engine.default_unit('float64').hold(), TypeError, ['default unit']),
              "hold() of a default unit raises a TypeError")
        bad_hold = root.add_param('bad_hold', 'float64')
        bad_hold.set_expr('no_such_item + 1')
        check(raises_as(lambda: bad_hold.hold(), RuntimeError, ['no_such_item']), "hold() of an item that fails raises with the reason")
        check(raises_as(lambda: after.set_expr('sorted * no_such_item'), RuntimeError, ['no_such_item']) and later.state() == 'failed',
              f"a held result whose expression is changed into one that fails is failed (got {later.state()!r})")

        # The range of a unit is calculated when something waits for it, not by PrepareDataUsage alone.
        sel = root.create_unit('sel', 'uint32')
        sel.set_expr('select_with_org_rel(r > 0.5)')
        held_unit = sel.hold()
        check(held_unit.state() == 'current', f"hold() of a unit calculates it (got {held_unit.state()!r})")
        check(0 < sel.count() < 10000000 and held_unit.refresh() is False, "the held unit has its count and stays current")
        take_messages()
    check(h.state() == 'released' and h.release_reason() == 'the configuration was closed' and later.state() == 'released'
          and held_unit.state() == 'released',
          "closing the configuration releases its handles")
    check(raises(lambda: h.item(), 'released'), "item() of a released handle raises")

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

        # #1403: get_range() of a float unit gives its range whether or not anything has prepared the unit
        # yet; a setter on a unit of a value type that it does not fit raises a TypeError that names the
        # unit and its value type; a reader with an index outside the domain raises an IndexError.
        by_expr = root.create_unit('by_expr', 'float64')
        by_expr.set_expr('range(float64, 0.5, 3.0)')
        check(by_expr.get_range() == (0.5, 3.0),
              f"get_range() of a float unit sized with set_expr, before anything used it (got {by_expr.get_range()})")
        by_range = root.create_unit('by_range', 'float64')
        by_range.set_range(0.5, 3.0)
        check(by_range.count() == 0 and by_range.get_range() == (0.5, 3.0),
              f"get_range() of a float unit sized with set_range, after count() (got {by_range.get_range()})")

        int_unit = root.create_unit('int_unit', 'int32')
        check(raises_as(lambda: int_unit.set_count(3), TypeError, ['set_count', 'int_unit', 'uint32']),
              "set_count on an int32 unit raises a TypeError that names the unit and the value types it fits")
        float_unit = root.create_unit('float_unit', 'float64')
        check(raises_as(lambda: float_unit.set_count(3), TypeError, ['set_count', 'float_unit']),
              "set_count on a float64 unit raises a TypeError")
        bool_unit = root.create_unit('bool_unit', 'bool')
        check(raises_as(lambda: bool_unit.set_range(0, 1), TypeError, ['set_range', 'bool_unit']),
              "set_range on a bool unit raises a TypeError")
        check(bool_unit.get_range() == (0.0, 2.0), f"get_range() of a bool unit (got {bool_unit.get_range()})")
        point_unit = root.create_unit('point_unit', 'fpoint')
        check(raises_as(lambda: point_unit.get_range(), TypeError, ['get_range', 'point_unit', 'fpoint']),
              "get_range on an fpoint unit raises a TypeError")
        check(raises_as(lambda: engine.void_unit().get_range(), TypeError, ['get_range', 'void']),
              "get_range on the void unit raises a TypeError")

        flags = root.add_attribute('flags', domain.asConst(), 'bool')
        flags.set_expr('const(true, domain)')
        for item in [attr, flags]:
            for reader in ['get_value_as_str', 'get_value_as_float', 'get_value_as_int']:
                check(raises_as(lambda: getattr(item, reader)(7), IndexError, [reader, item.name(), '3 elements']),
                      f"{reader}(7) of {item.name()}, which has 3 elements, raises an IndexError")
        check(flags.get_value_as_int(2) == 1, "a bool attribute reads true within its domain")

        # #1404: a parameter setter on an item that is not a parameter of a value type it fits raises a
        # TypeError that names the item; a builder raises with the engine's message instead of returning a
        # null item; update() returns False for an item that fails, and every kind of item has fail_reason(),
        # update_metainfo() and update().
        text_param = root.add_param('text_param', 'string')
        number_param = root.add_param('number_param', 'float64')
        point_param = root.add_param('point_param', 'spoint')
        check(raises_as(lambda: text_param.set_param_float(1.5), TypeError, ['set_param_float', 'text_param', 'string']),
              "set_param_float on a string parameter raises a TypeError that names the parameter and its value type")
        check(raises_as(lambda: text_param.set_param_int(3), TypeError, ['set_param_int', 'text_param', 'string']),
              "set_param_int on a string parameter raises a TypeError")
        check(raises_as(lambda: number_param.set_param_str('abc'), TypeError, ['set_param_str', 'number_param', 'float64']),
              "set_param_str on a float64 parameter raises a TypeError")
        check(raises_as(lambda: point_param.set_param_float(1.0), TypeError, ['set_param_float', 'point_param', 'spoint']),
              "set_param_float on an spoint parameter raises a TypeError")
        check(raises_as(lambda: attr.set_param_float(2.0), TypeError, ['set_param_float', 'attr', '3 elements']),
              "set_param_float on an attribute of 3 elements raises a TypeError")
        check(attr.get_values_as_float_list() == [1.0, 2.5, -3.0], "a refused set_param_float leaves the attribute as it was")
        flag_param = root.add_param('flag_param', 'bool')
        flag_param.set_param_int(1)
        check(flag_param.get_value_as_int(0) == 1, "set_param_int sets a bool parameter")
        count_param = root.add_param('count_param', 'int32')
        count_param.set_param_int(-7)
        check(count_param.get_value_as_int(0) == -7, "set_param_int sets an int32 parameter")
        number_param.set_param_float(0.25)
        number_param.set_param_float(0.5)
        check(number_param.get_value_as_float(0) == 0.5, "set_param_float sets a float64 parameter again")

        check(raises_as(lambda: root.add_container('a b'), RuntimeError, ['Illegal character', 'a b']),
              "add_container with a space in the name raises")
        check(raises_as(lambda: root.create_unit('x y', 'uint32'), RuntimeError, ['Illegal character', 'x y']),
              "create_unit with a space in the name raises")
        check(raises_as(lambda: root.add_attribute('p q', domain.asConst(), 'float64'), RuntimeError, ['Illegal character', 'p q']),
              "add_attribute with a space in the name raises")
        check(raises_as(lambda: root.add_data_item('r s', domain.asConst(), engine.default_unit('float64')), RuntimeError,
                        ['Illegal character', 'r s']),
              "add_data_item with a space in the name raises")
        check(raises_as(lambda: root.create_unit('domain', 'float64'), RuntimeError, ['already created', 'uint32']),
              "create_unit with the name of a unit of another value type raises")
        check(raises_as(lambda: root.add_param('domain', 'float64'), RuntimeError, ['already created', 'uint32']),
              "add_param with the name of a unit raises")
        sub = root.add_container('sub')
        check(not sub.is_null() and sub.full_name() == '/sub', "add_container still gives the container")

        bad = root.add_param('bad', 'float64')
        bad.set_expr('no_such_item + 1')
        check(bad.update() is False, "update() of an item that fails returns False")
        check(bad.update() is False, "a second update() of an item that failed returns False as well")
        check('no_such_item' in bad.fail_reason(), f"fail_reason() of a data item (got {bad.fail_reason()!r})")
        check(bad.update_metainfo() is False and bad.asDataItem().fail_reason() == bad.fail_reason(),
              "update_metainfo() and fail_reason() of a data item, mutable and read-only")
        check(number_param.update() is True and number_param.fail_reason() == '', "update() of an item that succeeds returns True")
        check(domain.update() is True and domain.update_metainfo() is True and domain.fail_reason() == ''
              and domain.asConst().fail_reason() == '' and domain.asConst().update() is True,
              "a unit, mutable and read-only, has update(), update_metainfo() and fail_reason()")
        check(sub.update() is True, "update() of a container returns True")

    # #1356: the engine keeps the tile buffers that a calculation freed, for reuse by the next calculation,
    # until the process ends; release_free_memory() hands them back and says how many bytes that was, so a
    # second call at once has next to nothing left to hand back. A calculation after it takes memory again
    # and gives the same result.
    with engine.create_config_root('released') as config:
        root = config.root()
        cell = root.create_unit('cell', 'uint32')
        cell.set_expr('range(uint32, 0u, 1000000u)')
        x = root.add_attribute('x', cell.asConst(), 'float64')
        x.set_expr('float64(id(cell)) * 0.5')
        y = root.add_attribute('y', cell.asConst(), 'float64')
        y.set_expr('sort(x * -1.0)')
        release_free_memory()  # what the tests above left, so that the count below is that of the sort
        before = y.get_value_as_float(0)  # sorts the whole attribute, and frees it again when the call returns
        released = release_free_memory()
        again = release_free_memory()
        check(released >= 8 * 1000000, f"release_free_memory() hands back the freed tiles of a calculation (got {released} bytes)")
        check(again <= released // 10, f"a second release_free_memory() at once hands back next to nothing (got {again} bytes after {released})")
        after = y.get_value_as_float(0)
        check(before == after == -499999.5, f"a calculation after release_free_memory() gives the same result ({before} and {after})")

    # #1413: a calculation that a script asks for is a data request, as one on the command line of GeoDmsRun,
    # and does not get the warning 'operator modus is not suitable for processing ...' that is meant for
    # meta-scripting. Meta-scripting that an item needs still gets it, once, when its meta info is determined.
    # Each request runs in a configuration of its own, so that it calculates /m itself.
    def suitability_warnings(request):
        with engine.load_config(config_file) as config:
            root = config.root().find('/meta_scripting_check')
            take_messages()  # what loading reported
            result = request(root)
            return result, [text for severity, text in take_messages() if 'is not suitable for processing' in text]

    data_requests = {
        'update()': (lambda root: root.find('a').update(), True),
        'get_value_as_int()': (lambda root: root.find('m').asDataItem().get_value_as_int(0), 0),
        'get_values_as_int_list()': (lambda root: root.find('a').asDataItem().get_values_as_int_list()[9], 3),
        'statistics()': (lambda root: root.find('a').asDataItem().statistics().get('Count'), '10'),
        'hold()': (lambda root: root.find('m').hold().release(), None),
    }
    for name, (request, expected) in data_requests.items():
        result, warnings = suitability_warnings(request)
        check(result == expected and warnings == [],
              f"{name} of an item calculated with modus gives no meta-scripting warning (got {result!r}, {warnings})")
    result, warnings = suitability_warnings(lambda root: root.find('meta/gen').update())
    check(result and len(warnings) == 1 and 'UpdateMetaInfo' in warnings[0],
          f"update() of items that meta-scripting with modus makes warns once, for the meta info (got {warnings})")

    # #1408: update() of an attribute, a parameter or a unit calculates its data, as a data request of GeoDmsRun
    # does, and returns False with the reason when that fails; before, it returned True for an item whose data
    # could not be calculated, and the error came with the first read. A reader of an item that failed raises
    # with that reason instead of returning a value.
    with engine.load_config(os.path.join(script_dir, 'update_calculates.dms')) as config:
        root = config.root()
        d = root.find('/fails_in_data/d').asDataItem()
        check(d.update() is False and 'ValidateCount' in d.fail_reason(),
              f"update() of a parameter whose data cannot be calculated returns False with the reason (got {d.fail_reason()!r})")
        check(d.update() is False, "a second update() of that parameter returns False as well")
        check(raises(lambda: d.get_value_as_int(0), 'ValidateCount'), "a reader of a parameter that failed raises with the reason")
        z = root.find('/fails_in_data/z').asDataItem()
        check(z.update() is False and 'ValidateCount' in z.fail_reason(),
              "update() of an attribute whose data cannot be calculated returns False with the reason")
        calculates = root.find('/calculates')
        for name in ('c', 'w', 'u', 'sub'):
            item = calculates.find(name)
            check(item.update() is True and item.fail_reason() == '', f"update() of /calculates/{name}, which calculates, returns True")
        check(calculates.find('c').asDataItem().get_value_as_int(0) == 45, "the parameter reads after update()")
        check(calculates.update() is True, "update() of a container returns True")
        for name in ('a', 'b'):
            item = root.find('/fails_integrity_check/' + name).asDataItem()
            check(item.update() is False and 'IntegrityCheck' in item.fail_reason(),
                  f"update() of /fails_integrity_check/{name} returns False with the failed IntegrityCheck")
            check(raises(lambda: item.get_value_as_float(0), 'IntegrityCheck'),
                  f"a reader of /fails_integrity_check/{name}, which failed its IntegrityCheck, raises")
        check(raises(lambda: root.find('/fails_integrity_check/a').asDataItem().get_values_as_int_list(), 'IntegrityCheck'),
              "a list reader of an item that failed raises")

    # #1416: when the first request for the data is a read or hold(), which do not go through update(), the item
    # read and the supplier whose operator threw carry the failure afterwards as well. Each request runs in a
    # configuration of its own, so that it is the first.
    first_requests = {
        'get_value_as_float()': lambda d: d.get_value_as_float(0),
        'hold()': lambda d: d.hold(),
    }
    for name, request in first_requests.items():
        with engine.load_config(os.path.join(script_dir, 'update_calculates.dms')) as config:
            d = config.root().find('/fails_in_data/d').asDataItem()
            z = config.root().find('/fails_in_data/z').asDataItem()
            check(raises(lambda: request(d), 'ValidateCount'), f"{name} of a parameter whose data cannot be calculated raises")
            check('ValidateCount' in d.fail_reason() and 'ValidateCount' in z.fail_reason(),
                  f"after {name} fails, the parameter and its failing supplier give the reason (got {d.fail_reason()!r}, {z.fail_reason()!r})")

    # #1452: suppliers() gives the items that an item refers to directly, each with the kind of the relation, in
    # the order domain, values, calculation, explicit, integrity_check, without calculating the item. #1458: after
    # them the items that another property reads by starting with '=', with the name of that property as kind.
    with engine.load_config(os.path.join(script_dir, 'suppliers.dms')) as config:
        root = config.const_root()

        # The engine keeps one spelling of a name for the whole process, the first one it meets, such as area for the
        # operator and for an item Area; the names are therefore compared in lower case.
        def lower_case(relations):
            return [(kind, name.lower()) for kind, name in relations]

        def suppliers(path, *relations):
            return lower_case((kind, supplier.full_name()) for supplier, kind in root.find(path).suppliers(*relations))

        def calculation(*paths):
            return [('calculation', path) for path in paths]

        region_values = [('domain', '/Geography/Region')]
        expected_suppliers = {
            '/Analysis/Total': region_values + [('values', '/Units/Hectare')] + calculation('/Analysis/Area', '/Settings/Factor')
                + [('explicit', '/Analysis/Export'), ('integrity_check', '/Analysis/Limit')],
            # the unit after an arrow, the scope of scope(..), and the result of a rule that starts with '='
            '/Geography/Cell/region_name': [('domain', '/Geography/Cell')] + calculation('/Geography/Cell/region_rel', '/Geography/Region/name'),
            '/Geography/Cell/region_rel': [('domain', '/Geography/Cell'), ('values', '/Geography/Region')],
            '/scoped': calculation('/Settings/Factor', '/Settings/Offset'),
            '/indirect': calculation('/Settings/RuleItem', '/Settings/Factor'),
            '/indirect_twice': calculation('/Settings/RuleOfRule', '/Settings/RuleItem', '/Settings/Factor'),
            '/checked': [('integrity_check', '/Settings/CheckRule'), ('integrity_check', '/Settings/Offset')],
            '/by_name': calculation('/Settings', '/Settings/Offset'),
            '/alias': calculation('/Settings/Factor'),
            '/literal': [],
            '/with_log': calculation('/Settings/Factor', '/Settings/Offset'),
            '/Units/Hectare': calculation('/Units/Metre'),
            # a template with its arguments, a parameter of the instance and an item of its body
            '/instance': calculation('/AddTwo', '/Settings/Factor', '/Settings/Offset'),
            '/instance/x': calculation('/Settings/Factor'),
            '/instance/y': calculation('/Settings/Offset'),
            '/instance/result': calculation('/instance/x', '/instance/y'),
            '/AddTwo/result': [],
            # a function with its argument, and what its body reads from outside its arguments
            '/scaled': calculation('/Functions/Scale', '/Settings/Factor', '/Functions/captured'),
            '/scaled_in_scope': calculation('/Functions/Scale', '/Settings/Factor', '/Functions/captured'),
            '/scaled_by_rel': [('domain', '/Geography/Cell')] + calculation('/Geography/Cell/region_rel', '/Functions/ScaleAll',
                '/Geography/Region', '/Analysis/Export', '/Functions/captured'),
            '/log_in_scope': calculation('/Settings/Factor', '/Settings/Offset'),
            '/log_by_rel': [('domain', '/Geography/Cell')] + calculation('/Geography/Cell/region_rel', '/Analysis/Export'),
            '/mapped': calculation('/Functions/Scale', '/MapSource'),
            '/mapped/p': [],
            # the lists of a for_each, and an item that it made
            '/generated': calculation('/Rules/name', '/Rules/expr', '/Geography/Region'),
            '/generated/r2': region_values + calculation('/Analysis/Export', '/Settings/Factor'),
            # a container that refers to another one, and an item in it that names an item of the other one
            '/reference': calculation('/origin'),
            '/reference/extra': calculation('/origin/calculated'),
            '/fails_in_data/d': calculation('/fails_in_data/z'),
            # an item that a StorageName names twice, a StorageName that results in another one, and one that reads nothing
            '/Properties/stored': calculation('/Settings/Factor') + [('storage_name', '/Texts/Place'), ('storage_name', '/Texts/Year')],
            '/Properties/stored_by_rule': calculation('/Settings/Factor') + [('storage_name', '/Texts/NameRule'), ('storage_name', '/Texts/Place')],
            '/Properties/stored_by_fixed_name': calculation('/Settings/Factor'),
            '/Properties/after_listed': calculation('/Settings/Factor')
                + [('explicit', '/Texts/Listed'), ('explicit', '/Analysis/Export'), ('explicit', '/Settings/Offset')],
            '/Properties/sized': calculation('/Analysis/Export', '/Settings/Offset')
                + [('size_expectation', '/Texts/SizeRule'), ('size_upperbound', '/Texts/SizeRule')],
            # a Descr is text to read, not something that the item is made from
            '/Properties/described': calculation('/Settings/Factor'),
            # in the order of the names of the properties; the items below the container do not have them
            '/Properties/store': [('sql_string', '/Texts/Year'), ('sql_string', '/Texts/Place'), ('storage_name', '/Texts/Place')],
            '/Properties/store/below': calculation('/Settings/Factor'),
            '/Properties/Store_T/result': [],
            '/Properties/store_instance/result': calculation('/Settings/Factor') + [('storage_name', '/Properties/store_instance/file_name')],
        }
        for path, expected in expected_suppliers.items():
            found = suppliers(path)
            check(found == lower_case(expected), f"suppliers() of {path} (got {found})")
        # limited to some of the relations; ImplSuppliers is what an indirect rule or property reads, which evaluates it once more
        svf = SupplierVisitFlag
        limited_suppliers = [
            ('/Analysis/Total', svf.Domain, region_values),
            ('/Analysis/Total', svf.Values, [('values', '/Units/Hectare')]),
            ('/Analysis/Total', svf.DomainValues, region_values + [('values', '/Units/Hectare')]),
            ('/Analysis/Total', svf.NamedSuppliers, calculation('/Analysis/Area', '/Settings/Factor')),
            ('/Analysis/Total', svf.ExplicitSuppliers, [('explicit', '/Analysis/Export')]),
            ('/Analysis/Total', svf.Checker, [('integrity_check', '/Analysis/Limit')]),
            ('/Analysis/Total', svf.ImplSuppliers, []),
            ('/Analysis/Total', svf.Domain | svf.ExplicitSuppliers, region_values + [('explicit', '/Analysis/Export')]),
            ('/indirect', svf.NamedSuppliers, calculation('/Settings/Factor')),
            ('/indirect', svf.ImplSuppliers, calculation('/Settings/RuleItem')),
            ('/indirect', svf.NamedSuppliers | svf.ImplSuppliers, calculation('/Settings/RuleItem', '/Settings/Factor')),
            ('/checked', svf.Checker, [('integrity_check', '/Settings/Offset')]),
            ('/checked', svf.ImplSuppliers, []),
            ('/checked', svf.Checker | svf.ImplSuppliers, expected_suppliers['/checked']),
            ('/Analysis/Total', None, expected_suppliers['/Analysis/Total']),
            ('/Properties/stored', svf.ImplSuppliers, [('storage_name', '/Texts/Place'), ('storage_name', '/Texts/Year')]),
            ('/Properties/stored', svf.NamedSuppliers, calculation('/Settings/Factor')),
            ('/Properties/after_listed', svf.ExplicitSuppliers, [('explicit', '/Analysis/Export'), ('explicit', '/Settings/Offset')]),
            ('/Properties/after_listed', svf.ImplSuppliers, []),
            ('/Properties/after_listed', svf.ExplicitSuppliers | svf.ImplSuppliers,
                [('explicit', '/Texts/Listed'), ('explicit', '/Analysis/Export'), ('explicit', '/Settings/Offset')]),
        ]
        for path, relations, expected in limited_suppliers:
            found = suppliers(path, relations)
            check(found == lower_case(expected), f"suppliers({relations!r}) of {path} (got {found})")
        try:
            suppliers('/Analysis/Total', 1)
        except TypeError:
            check(True, "suppliers() with a number instead of a SupplierVisitFlag raises a TypeError")
        else:
            check(False, "suppliers(1) must raise a TypeError")
        check(root.find('/fails_in_data/d').fail_reason() == '', "suppliers() does not calculate the item")
        check(raises(lambda: suppliers('/broken'), 'no_such_item'), "suppliers() of an item whose meta info failed raises with the reason")
        check(raises(lambda: suppliers('/Properties/stored_by_broken_name'), 'no_such_name'),
              "suppliers() of an item with a StorageName that names an item that does not exist raises with the reason")
        mutable = config.root().find('/scoped').suppliers()
        check(mutable[0][0].asConst().full_name().lower() == '/settings/factor', "suppliers() of a mutable item gives mutable items")

        # == and hash() of the item objects go by the item of the engine, whichever object refers to it
        total, same_total = root.find('/Analysis/Total'), root.find('/Analysis/Total')
        region, mutable_total = root.find('/Geography/Region'), config.root().find('/Analysis/Total')
        check(total is not same_total and total == same_total and hash(total) == hash(same_total), "two objects of the same item are equal")
        check(total.suppliers() == same_total.suppliers(), "the results of two calls of suppliers() are equal")
        check(len({supplier for path in ('/scoped', '/scaled') for supplier, _ in root.find(path).suppliers()}) == 4,
              "a set has the common supplier of two items once")
        same_items = [(total, mutable_total), (total, total.asDataItem()), (mutable_total.asDataItem(), total),
            (region, region.asUnitItem()), (total.asDataItem().domain_unit(), region), (config.root().find('/Geography/Region').asUnitItem(), region)]
        for index, (lhs, rhs) in enumerate(same_items):
            check(lhs == rhs and rhs == lhs and not lhs != rhs and hash(lhs) == hash(rhs), f"objects of two classes for the same item are equal ({index})")
        no_item = root.find('/no_such_item')
        check(no_item == root.find('/nor_this_one') and hash(no_item) == hash(root.find('/nor_this_one')), "two null items are equal")
        for other in (root.find('/Analysis/Limit'), region, no_item, '/Analysis/Total', None, 1):
            check(total != other and not total == other, f"an item differs from {type(other).__name__} {other}")
    check(total == same_total and total != region and len({total, same_total, region}) == 2, "items of a closed configuration can still be compared")

    # #1407: a configuration given by a relative name with a folder part is read from that folder, relative to
    # the current folder, and not from that folder inside that folder. A decoy in sub/sub tells the two apart.
    import tempfile
    with tempfile.TemporaryDirectory() as tmp:
        os.makedirs(os.path.join(tmp, 'sub', 'sub'))
        for folder, which in ((os.path.join(tmp, 'sub'), 1), (os.path.join(tmp, 'sub', 'sub'), 2)):
            with open(os.path.join(folder, 'cfg.dms'), 'w') as f:
                f.write("container cfg\n{\n\tparameter<int32> which := %di;\n}\n" % which)
        old_cwd = os.getcwd()
        os.chdir(tmp)
        try:
            names = ['sub/cfg.dms', './sub/cfg.dms'] + (['sub\\cfg.dms'] if os.name == 'nt' else [])
            for name in names:
                with engine.load_config(name) as config:
                    which = config.root().find('/which').asDataItem().get_value_as_int(0)
                    check(which == 1, f"load_config('{name}') reads sub/cfg.dms (got which={which})")
        finally:
            os.chdir(old_cwd)

    # #1403: a message reaches the callback during the call that caused it. The callback writes to the
    # stderr of the process, so a child process runs the call, with its stdout and stderr in one pipe. The
    # call is update_metainfo() of a broken item, which reports the error without raising, and whose C
    # function, unlike that of update(), does not process the message queue itself, so that only the call
    # guard of the binding can print the message in time.
    child = (
        "import os, sys\n"
        f"pydir = {None if installed else geodms_path!r}\n"
        "if pydir:\n"
        "    sys.path.append(pydir)\n"
        "    if hasattr(os, 'add_dll_directory'):\n"
        "        os.add_dll_directory(pydir)\n"
        "    os.environ['PATH'] += os.pathsep + pydir\n"
        "from geodms import *\n"
        "engine = Engine()\n"
        "with engine.create_config_root('messages') as config:\n"
        "    config.root().add_param('bad', 'float64').set_expr('no_such_item + 1')\n"
        "    bad = config.root().find('bad')\n"
        "    print('before the call', flush=True)\n"
        "    bad.update_metainfo()\n"
        "    print('after the call', flush=True)\n"
    )
    import subprocess
    run = subprocess.run([sys.executable, '-c', child], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True, errors='replace', timeout=300)
    lines = run.stdout.splitlines()
    between = lines[lines.index('before the call') + 1:lines.index('after the call')] \
        if 'before the call' in lines and 'after the call' in lines else []
    # in a Debug build the CRT copy of the message comes first on the same line, before '[geodms]'
    check(any('[geodms]' in line and 'no_such_item' in line for line in between),
          f"the message of a failing call is printed before the call returns (child output: {lines})")

    print("UnitTests.py: PASS")
    sys.exit(0)

except Exception as e:
    print(f"UnitTests.py: FAIL: {type(e).__name__}: {e}")
    sys.exit(1)
