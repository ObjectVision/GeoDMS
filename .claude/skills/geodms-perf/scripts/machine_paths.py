# Copyright (C) 2026 Object Vision B.V.
# License: GNU GPL 3

# Where this machine keeps the GeoDMS-Test harness and full.py's result folders, for the scripts beside it.
#
# TST_DIR       the GeoDMS-Test working copy: %TstDir% (the name full.py and batch\RunGUITests.bat give it),
#               by default the folder tst beside the repository that holds this skill, which is where
#               batch\run_unit_suite.bat looks for it as well
# RESULTS_BASE  the folder that holds full.py's <label> result folders: %ResultsBaseDir%, else the
#               ResultsBaseDir of <TST_DIR>/batch/local_settings.json resolved as full.py resolves it, else
#               the default that full.py itself has for it
import os, json

def _slash(p):
    return p.replace('\\', '/').rstrip('/')

# This file is <repo>/.claude/skills/geodms-perf/scripts/machine_paths.py, or the same under <repo>/.agents.
_REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..', '..'))

TST_DIR = _slash(os.environ.get('TstDir') or os.path.normpath(os.path.join(_REPO, '..', 'tst')))

_FULLPY_RESULTS_BASE = 'C:/LocalData/GeoDMS_Test_Results'  # the ResultsBaseDir among full.py's own defaults

def _results_base():
    if os.environ.get('ResultsBaseDir'):
        return _slash(os.environ['ResultsBaseDir'])
    settings = f"{TST_DIR}/batch/local_settings.json"
    if not os.path.isfile(settings):
        return _FULLPY_RESULTS_BASE
    with open(settings, encoding='utf-8') as f:
        s = json.load(f)
    if 'ResultsBaseDir' not in s:
        return _FULLPY_RESULTS_BASE
    # a blank one keeps the results in the working copy (regression.get_result_paths)
    return _slash(s['ResultsBaseDir']) if s['ResultsBaseDir'] else f"{TST_DIR}/Regression/GeoDMSTestResults"

RESULTS_BASE = _results_base()

def harness_on_path(sys_path):
    """Put the harness's batch folders first on sys_path; the pickled Experiment class is batch/generic/profiler.py."""
    if not os.path.isfile(f"{TST_DIR}/batch/generic/profiler.py"):
        raise SystemExit(f"no GeoDMS-Test harness at {TST_DIR}: set TstDir to its working copy")
    sys_path[:0] = [f"{TST_DIR}/batch/generic", f"{TST_DIR}/batch"]
