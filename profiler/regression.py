# Copyright (C) 2025-2026 Object Vision B.V.
# License: GNU GPL 3

import os
import platform
import importlib
import warnings
import sys
from packaging.version import Version, InvalidVersion

_FLAVOR_SUFFIXES = ("c", "m", "l")

def _try_parse_version(s:str):
    """Return packaging.Version(s), or None if s is not a semantic version
    (e.g. the "local" pseudo-version). None means "newer than anything"
    in the comparisons below. A trailing flavor suffix (".c"/".m"/".l")
    is stripped before parsing — otherwise PEP 440 would interpret ".c"
    as a release-candidate marker (e.g. "20.0.0.c" -> 20.0.0rc0)."""
    if "." in s:
        head, tail = s.rsplit(".", 1)
        if tail in _FLAVOR_SUFFIXES:
            s = head
    try:
        return Version(s)
    except InvalidVersion:
        return None
import glob
from bs4 import BeautifulSoup
import webbrowser
import subprocess
from datetime import datetime

def get_empty_table_row_col_html() -> str:
    return '<td style="border-right: 0px; border-bottom: 1px solid @@@COLOR@@@; box-shadow: 0 1px 0 #FFFFFF; padding: 0px;"></td>\n'

def get_table_row_col_color(status:str) -> str:
    if status == "OK":
        return "#90ee90"
    if status == "TIMEOUT":
        return "#ccddee"
    return "#ff6f6f"

def get_days_hours_minutes_seconds_from_duration(duration:int):
    # split duration [s] into components
    time = duration
    day = time // (24 * 3600)
    time = time % (24 * 3600)
    hour = time // 3600
    time %= 3600
    minutes = time // 60
    time %= 60
    seconds = time
    return day, hour, minutes, seconds

def format_duration(duration:int) -> str:
    """Format a duration [s] as a zero-padded H:MM:SS string, prefixed with
    a day count only when it is non-zero (e.g. "3:23:09" or "1d 2:30:19")."""
    day, hour, minutes, seconds = get_days_hours_minutes_seconds_from_duration(duration)
    time_part = f"{int(hour)}:{int(minutes):02d}:{int(seconds):02d}"
    return f"{int(day)}d {time_part}" if day else time_part

def get_indicator_part_from_parsed_results(parsed_results:dict)->list:
    indicator_part = ""
    set_indicator_flag = False
    for indicator in parsed_results:
        if indicator == "result":
            continue
        value = parsed_results[indicator][0]
        status = parsed_results[indicator][1]
        if not status:
            set_indicator_flag = True
        indicator_part += f"{indicator}: <B style='color:red;'>{value}</B><BR>" if not status else f"{indicator}: <B>{value}</B><BR>"
    return [indicator_part, set_indicator_flag]

def get_table_regression_test_row(result_paths:dict, summary_row:list) -> str:
    regression_test_row = get_table_row_title_html_template()
    testname = summary_row[0]
    testclass = testname.replace(" ", "_")
    regression_test_row = regression_test_row.replace("@@@TESTNAME@@@", testname)
    regression_test_row = regression_test_row.replace("@@@TESTCLASS@@@", testclass)
    for summary_col_row in summary_row[1:]:
        if not summary_col_row:
            regression_test_row += get_empty_table_row_col_html()
            continue
        table_col_header = get_table_row_col_html_template(result_paths, summary_col_row["log_filename"], summary_col_row["profile_figure_filename"])
        status = summary_col_row["status"]
        color = get_table_row_col_color(status)
        table_col_header = table_col_header.replace("@@@TESTCLASS@@@", testclass)
        table_col_header = table_col_header.replace("@@@STATUS@@@", status)
        table_col_header = table_col_header.replace("@@@COLOR@@@", color)
        day, hour, minutes, seconds = get_days_hours_minutes_seconds_from_duration(summary_col_row["duration"])

        #2025 05 21 : 12.24.32
        command = summary_col_row["command"]#.replace("GeoDmsRun.exe", "GeoDmsGuiQt.exe")
        command = command.replace("'", '"')
        command = command.replace("\"", "")
        table_col_header = table_col_header.replace("@@@GEODMS_CMD@@@", command)
        start_time_value = summary_col_row["start_time"]
        table_col_header = table_col_header.replace("@@@STARTTIME@@@", start_time_value.strftime("%Y %m %d %H:%M:%S") if start_time_value else "n/a")
        table_col_header = table_col_header.replace("@@@DAYS@@@", str(int(day)))
        table_col_header = table_col_header.replace("@@@HOURS@@@", str(int(hour)))
        table_col_header = table_col_header.replace("@@@MINS@@@", str(int(minutes)))
        table_col_header = table_col_header.replace("@@@SECONDS@@@", str(int(seconds)))
        table_col_header = table_col_header.replace("@@@HIGHESTCOMMIT@@@", f"{summary_col_row["highest_commit"]:.3f}")
        table_col_header = table_col_header.replace("@@@MAXTHREADS@@@", str(summary_col_row["max_threads"]))
        table_col_header = table_col_header.replace("@@@TOTALREAD@@@", f"{summary_col_row["total_read"]:.5f}")
        table_col_header = table_col_header.replace("@@@TOTALWRITE@@@", f"{summary_col_row["total_write"]:.5f}")
        table_col_header = table_col_header.replace("@@@LOG@@@", summary_col_row["log_filename"])
        table_col_header = table_col_header.replace("@@@PROFILE_FIGURE@@@", summary_col_row["profile_figure_filename"])

        # indicators        
        indicator_part, indicator_flag = get_indicator_part_from_parsed_results(summary_col_row["results"][1])
        table_col_header = table_col_header.replace("@@@INDICATOR_FLAG@@@", '<span class="material-symbols-outlined" style="cursor:pointer;" title="Indicators changed">warning</span>' if indicator_flag else "") 
        table_col_header = table_col_header.replace("@@@INDICATORS@@@", indicator_part)

        regression_test_row += table_col_header

    return f'<tr style="background-color: #EEEEFF">{regression_test_row}</tr>\n'

def get_table_row_title_html_template() -> str:
    return '<td style="border-right: 0px; border-bottom: 1px solid #BEBEE6; box-shadow: 0 1px 0 #FFFFFF; padding: 0px;white-space:nowrap">\
                <button onclick="expand_test_row(\'@@@TESTCLASS@@@\')" style="border:0px transparent; background-color: transparent;">@@@TESTNAME@@@</button>\
            </td>\n'

def get_table_row_col_html_template(result_paths:dict, log_fn:str=None, profile_fig_fn:str=None) -> str:
    absolute_log_fn = f"{result_paths["results_base_folder"]}/{log_fn[3:]}"
    absolute_profile_fn = f"{result_paths["results_base_folder"]}/{profile_fig_fn[3:]}"
    
    log_part = "" if not os.path.isfile(absolute_log_fn) else '<a href="@@@LOG@@@" target="_blank"><span class="material-symbols-outlined">article</span></a>'
    profile_part = "" if not os.path.isfile(absolute_profile_fn) else '<a href="@@@PROFILE_FIGURE@@@" target="_blank"><span class="material-symbols-outlined">timeline</span></a>'
    geodms_part = '<a href="@@@GEODMS_CMD@@@" onclick="copy_href(event, this)"><span class="material-symbols-outlined">globe</span></a>'
    return f'<td style="border-right: 0px; border-bottom: 1px solid @@@COLOR@@@; background-color:@@@COLOR@@@; box-shadow: 0 1px 0 #FFFFFF; padding: 0px; white-space: nowrap">\
    <details class=@@@TESTCLASS@@@>\
    <summary>@@@STATUS@@@</summary>\
    start: @@@STARTTIME@@@<BR>\
    duration: <B>@@@DAYS@@@</B>d<B> @@@HOURS@@@</B>h<B> @@@MINS@@@</B>m<B> @@@SECONDS@@@</B>s<BR>\
    highest Commit: <B>@@@HIGHESTCOMMIT@@@[GB]</B><BR>\
    max threads: <B>@@@MAXTHREADS@@@</B><BR>\
    total read: <B>@@@TOTALREAD@@@[GB]</B><BR>\
    total write: <B>@@@TOTALWRITE@@@[GB]</B><BR>\
    @@@INDICATORS@@@\
    </details>\
    {log_part} {geodms_part} {profile_part} @@@INDICATOR_FLAG@@@\
    </td>\n'

def collect_experiment_summaries(version_range:tuple, result_paths:dict, sorted_valid_result_folders:list, regression_test_names:list, regression_test_files:dict) -> list[list]:
    # initialize table
    rows = len(regression_test_names)+1
    cols = len(sorted_valid_result_folders)+1
    summaries = [[None for _ in range(cols)] for _ in range(rows)]

    if "title" in result_paths and "logo" in result_paths:
        summaries[0][0] = f"<img src='{result_paths["logo"]}' alt='TNO logo' width='150' height='75'><br>\
                            {result_paths["title"]}<br>"
    else:
        summaries[0][0] = f"geodms regression test results:<br> {version_range[0]}...{version_range[1]}"

    # fill table with summaries
    for regression_test in regression_test_files.keys():
        row = get_result_row(regression_test, regression_test_names)
        summaries[row][0] = regression_test.replace("_", " ")
        binary_experiment_result_files = regression_test_files[regression_test]
        regression_test_experiments = []
        for experiment_file in reversed(binary_experiment_result_files):
            col = get_result_col(experiment_file, sorted_valid_result_folders)
            if not summaries[0][col]:
                summaries[0][col] = get_col_header(col, sorted_valid_result_folders)
            experiment = profiler.loadExperimentFromPickleFile(None, experiment_file)
            summaries[row][col] = experiment.summary()
            regression_test_experiments.append(experiment)
            log_filename = get_log_filename(sorted_valid_result_folders[col-1][0], regression_test)
            profile_fig_filename = get_profile_figure_filename(sorted_valid_result_folders[col-1][0], regression_test)
            summaries[row][col]["profile_figure_filename"] = f"../{profile_fig_filename}"
            summaries[row][col]["log_filename"] = f"../{log_filename}"
            status_code = experiment.result["status_code"] if "status_code" in experiment.result else 0
            prev_indicators = {}
            if col<len(binary_experiment_result_files)-1:
                if summaries[row][col+1]:
                    prev_results = summaries[row][col+1]["results"]
                    prev_indicators = prev_results[1]

            results = get_regression_test_result(status_code, regression_test, f"{result_paths["results_base_folder"]}/{sorted_valid_result_folders[col-1][0]}", experiment.file_comparison, experiment.result.get('indicators'), prev_indicators)
            summaries[row][col]["status"] = results[0]
            summaries[row][col]["results"] = results
        
        target_visualized_experiments_filename = get_profile_figure_filename(result_paths["results_folder"], regression_test)
        if not os.path.exists(target_visualized_experiments_filename):
            visualized_experiments_filename = profiler.VisualizeExperiments(regression_test_experiments, show_figure=False)
            #os.remove(target_visualized_experiments_filename)
            os.rename(visualized_experiments_filename, target_visualized_experiments_filename)

    # get column total duration and success ratio
    for col in range(1, cols):
        total_tests = rows - 1
        total_duration = 0
        succeeded = 0
        for row in range(1, rows):
            if not summaries[row][col]:
                total_tests -= 1
                continue
            summary_row_col = summaries[row][col]
            total_duration += summary_row_col["duration"]
            if summaries[row][col]["status"] == "OK":
                succeeded += 1
        if summaries[0][col] is None:
            summaries[0][col] = get_col_header(col, sorted_valid_result_folders)
        summaries[0][col]["total_duration"] = total_duration
        summaries[0][col]["success_ratio"] = (succeeded, total_tests)
    return summaries

def parse_indicators(indicators:str) -> dict:
    # <description>operator test</description><size>number unique tests: 1356</size><result>OK</result>
    raw_html = indicators
    result_dict = {}
    soup = BeautifulSoup(raw_html)
    for child in soup.children:
        result_dict[child.name] = [child.text, True]
    return result_dict

def get_regression_test_result(status_code:int, regression_test:str, regression_test_folder:str, file_comparison:tuple, indicators:str=None, prev_indicators:dict={}) -> tuple:
    
    if not indicators: # attempt get default indicators from experiment if not specified
        indicators_default_fn_txt = f"{regression_test_folder}/{regression_test}.txt"
        indicators_default_fn_xml = f"{regression_test_folder}/{regression_test}.xml"
        if os.path.isfile(indicators_default_fn_txt):
            with open(indicators_default_fn_txt, "r") as f:
                indicators = f.read()
        elif os.path.isfile(indicators_default_fn_xml):
            with open(indicators_default_fn_xml, "r") as f:
                indicators = f.read()

    if status_code == 99:
        return ("FCFAIL", {})

    if status_code == 15:
        return ("TIMEOUT", {})

    if status_code != 0:
        return (str(status_code), {})

    if not indicators:
        return ("OK", {})
    
    # compare previous with current indicators for flagging differences
    parsed_indicators = parse_indicators(indicators)
    for indicator in parsed_indicators:
        if not indicator in prev_indicators:
            continue
        if parsed_indicators[indicator][0] != prev_indicators[indicator][0]:
            parsed_indicators[indicator][1] = False

    if parsed_indicators["result"]:    
        result_text = parsed_indicators["result"][0]
        if len(result_text)>15:
            
            #if "OK" in result_text:
            print(f"Compressing geodms result_text from '{result_text}' to 'OK'")
            result_text = "OK"
    else:
        warnings.warn(f"Experiment {regression_test} has no 'result' indicator")

    return (result_text, parsed_indicators)

def get_log_filename(result_folder:str, regression_test:str):
    return f"{result_folder}/log/{regression_test}.txt"

def get_profile_figure_filename(result_folder:str, regression_test:str):
    return f"{result_folder}/{regression_test}.html"

def get_col_header(col:int, sorted_valid_result_folders:list) -> dict:
    result_folder_name, _,_ = sorted_valid_result_folders[col-1]
    major, minor, patch, flavor, architecture, sf, multithreading, local_machine_name, time, hash = parse_folder_name(result_folder_name)
    display_version = f"{major}.{minor}.{patch}" + (f".{flavor}" if flavor else "")
    return {"version":display_version, "build":"Release", "platform":architecture, "multi_tasking":multithreading, "computer_name":local_machine_name, "time":time, "hash":hash}

def get_result_col(experiment_file:str, sorted_valid_result_folders:list):
    col = 1
    experiment_filename = os.path.basename(experiment_file)
    foldername_from_experiment_file = experiment_filename.split("__")[0]
    for foldername, _,_ in sorted_valid_result_folders:
        if foldername == foldername_from_experiment_file:
            return col
        col+=1

    raise(Exception(f"col out of range regression: {col}"))

def get_result_row(regression_test:str, regression_test_names:list):
    row = 1
    for testname in regression_test_names:
        if testname == regression_test:
            return row
        row+=1
    return row

def collect_experiment_filenames_per_experiment(regression_tests:list, result_paths:dict, sorted_valid_result_folders:list) -> dict:
    regression_tests_experiment_filenames = {}
    for regression_test in regression_tests:
        regression_tests_experiment_filenames[regression_test] = []
        for experiment_folder, _, _ in sorted_valid_result_folders:
            experiment_folder_path = f"{result_paths["results_base_folder"]}/{experiment_folder}"
            experiment_filenames = get_all_experiments_from_experiment_folder(experiment_folder_path)
            for experiment_filename in experiment_filenames:
                experiment_name = get_experiment_name_from_experiment_filename(experiment_filename)
                if not experiment_name == regression_test:
                    continue
                regression_tests_experiment_filenames[regression_test].append(experiment_filename)
    return regression_tests_experiment_filenames

def get_all_regression_tests_by_name(result_paths:dict, valid_result_folders:list):
    regression_tests = []
    for result_folder in valid_result_folders:
        experiment_folder_path = f"{result_paths["results_base_folder"]}/{result_folder}"
        experiment_filenames = get_all_experiments_from_experiment_folder(experiment_folder_path)
        for experiment_filename in experiment_filenames:
            experiment_name = get_experiment_name_from_experiment_filename(experiment_filename)
            if experiment_name in regression_tests:
                continue
            regression_tests.append(experiment_name)
    return regression_tests

def sort_valid_result_folders_new_to_old(valid_result_folders:list) -> list:
    sorted_valid_result_folders = []
    for result_folder in valid_result_folders:
        time = get_datetime_from_folder_name(result_folder)
        version = Version(get_semantic_version_from_folder_name(result_folder))
        sorted_valid_result_folders.append((result_folder, time, version))
        sorted_valid_result_folders.sort(reverse=True, key=lambda x: (x[1], x[2]))
    return sorted_valid_result_folders

def get_all_experiments_from_experiment_folder(experiment_folder_path:str):
    return glob.glob(f"{experiment_folder_path}/*.bin")

def get_experiment_name_from_experiment_filename(experiment_filename:str) -> str:
    return experiment_filename.split("__")[1][:-4]

def get_valid_result_folders(version:str, result_paths:dict) -> list:
    valid_result_folders = []
    if not os.path.isdir(result_paths["results_base_folder"]):
        return valid_result_folders
    target = _try_parse_version(version)
    result_folder_candidates = os.listdir(result_paths["results_base_folder"])
    for candidate in result_folder_candidates:
        if not folder_is_results_folder(candidate):
            continue
        major, minor, patch, flavor, architecture, sf, multithreading, local_machine_name, time, hash = parse_folder_name(candidate)
        # Non-semver `version` (e.g. "local") is treated as newer than any
        # historical numeric version, so all candidates are valid for compare.
        if target is None or Version(f"{major}.{minor}.{patch}") <= target:
            # Skip folders with no stored experiments (*.bin) -- they only
            # produce empty report columns. These are typically abandoned runs
            # or old preset-named folders (e.g. 20_0_1_x64-linux-cmake_... and
            # 20_0_1_x64-windows-{cmake,msbuild}_... instead of 20_0_1_{l,c,m}_...),
            # which carry 0 experiments.
            if not glob.glob(f"{result_paths['results_base_folder']}/{candidate}/*.bin"):
                continue
            valid_result_folders.append(candidate)

    return valid_result_folders

def folder_is_results_folder(result_folder_name:str) -> bool:
    # the last part before any ts/hash is the computer name, here HOST
    # valid legacy:    17_4_5_x64_SF_C1C2C3_HOST                  (7 parts)
    # valid flavored:  20_0_0_c_x64_SF_C1C2C3_HOST                (8 parts)
    # legacy + ts/hash:   17_4_5_x64_SF_C1C2C3_HOST_<ts>_<hash>      (9)
    # flavored + ts/hash: 20_0_0_c_x64_SF_C1C2C3_HOST_<ts>_<hash>    (10)
    split_result_folder_name = result_folder_name.split("_")
    if len(split_result_folder_name) not in (7, 8, 9, 10):
        return False
    major, minor, patch = split_result_folder_name[0:3]
    return major.isdigit() and minor.isdigit() and patch.isdigit()

def parse_folder_name(result_folder_name:str) -> list:
    """Always returns 10 elements:
    [major, minor, patch, flavor, arch, sf, multitask, machine, time, hash].
    Legacy 7/9-part names get an empty flavor inserted at index 3."""
    parts = result_folder_name.split("_")
    n = len(parts)
    if n == 7:
        major, minor, patch, arch, sf, mt, machine = parts
        return [major, minor, patch, "", arch, sf, mt, machine, "", ""]
    if n == 8:
        major, minor, patch, flavor, arch, sf, mt, machine = parts
        return [major, minor, patch, flavor, arch, sf, mt, machine, "", ""]
    if n == 9:
        major, minor, patch, arch, sf, mt, machine, time, hash = parts
        return [major, minor, patch, "", arch, sf, mt, machine, time, hash]
    if n == 10:
        return parts
    return parts

def get_datetime_from_folder_name(result_folder_name:str) -> datetime:
    parts = result_folder_name.split("_")
    commit_time = datetime(1970, 1, 1)
    if len(parts) in (9, 10):
        commit_time = datetime.strptime(parts[-2], r'%Y%m%d%H%M%S')
    return commit_time

def get_semantic_version_from_folder_name(result_folder_name:str):
    major, minor, patch, *_ = parse_folder_name(result_folder_name)
    return f"{major}.{minor}.{patch}"

def get_display_version_from_folder_name(result_folder_name:str) -> str:
    """Numeric version + optional flavor suffix, e.g. "20.0.0.c" or "17.9.5"."""
    major, minor, patch, flavor, *_ = parse_folder_name(result_folder_name)
    return f"{major}.{minor}.{patch}" + (f".{flavor}" if flavor else "")

def get_version_range(valid_result_folders:list) -> tuple:
    """Returns (newest_display, oldest_display) where the strings include any
    flavor suffix so reports for different flavors land in distinct files."""
    if not valid_result_folders:
        return ("", "")
    newest_numeric = get_semantic_version_from_folder_name(valid_result_folders[0])
    oldest_numeric = newest_numeric
    newest_display = get_display_version_from_folder_name(valid_result_folders[0])
    oldest_display = newest_display
    for result_folder_name in valid_result_folders:
        version = get_semantic_version_from_folder_name(result_folder_name)
        display = get_display_version_from_folder_name(result_folder_name)
        if Version(version) > Version(newest_numeric):
            newest_numeric = version
            newest_display = display
        if Version(version) < Version(oldest_numeric):
            oldest_numeric = version
            oldest_display = display
    return (newest_display, oldest_display)

def get_full_regression_test_environment_string(local_machine_parameters:dict, geodms_paths:dict, regression_test_paths:dict, result_paths:dict) -> str:
    full_regression_test_string = ""
    for key in local_machine_parameters:
        value = local_machine_parameters[key]
        full_regression_test_string = f"{full_regression_test_string};{key}={value}"

    for key in geodms_paths:
        value = geodms_paths[key]
        full_regression_test_string = f"{full_regression_test_string};{key}={value}"
    
    for key in regression_test_paths:
        value = regression_test_paths[key]
        full_regression_test_string = f"{full_regression_test_string};{key}={value}"
    
    for key in result_paths:
        value = result_paths[key]
        full_regression_test_string = f"{full_regression_test_string};{key}={value}"

    return full_regression_test_string[1:]

def import_module_from_path(path):
    module_name = os.path.splitext(os.path.basename(path))[0]  # Extract "module" from "module.py"

    spec = importlib.util.spec_from_file_location(module_name, path)
    if spec is None:
        raise ImportError(f"Can't find spec for {module_name} at {path}")
    
    module = importlib.util.module_from_spec(spec)
    sys.modules[module_name] = module
    globals()[module_name] = module  # Inject into global namespace
    spec.loader.exec_module(module)
    
    return module

def get_geodms_paths(version:str) -> dict:
    assert(version)
    geodms_profiler_env_key = f"%GeodmsProfiler%"
    geodms_profiler = os.path.expandvars(geodms_profiler_env_key)
    geodms_paths = {}
    geodms_paths["GeoDmsPlatform"] = "x64"
    geodms_paths["GeoDmsPath"] = os.path.expandvars(f"%ProgramFiles%/ObjectVision/GeoDms{version}")
    geodms_paths["GeoDmsProfilerPath"] = geodms_profiler if geodms_profiler_env_key!=geodms_profiler else f"{geodms_paths["GeoDmsPath"]}/profiler.py"
    geodms_paths["GeoDmsRunPath"] = f"{geodms_paths["GeoDmsPath"]}/GeoDmsRun.exe"
    geodms_paths["GeoDmsGuiQtPath"] = f"{geodms_paths["GeoDmsPath"]}/GeoDmsGuiQt.exe"
    return geodms_paths

def get_git_repo_latest_commit_timestamp_and_hash(local_git_repo:str) -> list[datetime, str]:
    if local_git_repo == "latest":
        time_object_full = datetime.now()
        time_object = time_object_full.replace(minute=0, second=0, microsecond=0)
        abbreviated_hash = "latest"
        return [time_object, abbreviated_hash]

    # check if repo is clean
    repo_porcelain_status = str(subprocess.check_output(r"git status --porcelain", cwd=local_git_repo))
    if len(repo_porcelain_status)>4:
        raise(Exception("git repo has non-empty porcelain status, use 'latest' or make sure there are no uncommitted changes"))

    # commit time
    commit_time = str(subprocess.check_output(r"git show -s --format=%cd --date=format:%Y%m%d%H%M%S HEAD", cwd=local_git_repo))
    commit_time = commit_time[2:-3]
    time_object = datetime.strptime(commit_time, r'%Y%m%d%H%M%S')

    # abbreviated hash
    abbreviated_hash = str(subprocess.check_output(r"git show -s --format=%h HEAD", cwd=local_git_repo))
    abbreviated_hash = abbreviated_hash[2:-3]

    return [time_object, abbreviated_hash]

def get_result_folder_name(version:str, geodms_paths:dict, MT1:str, MT2:str, MT3:str, local_git_repo:str=None) -> str:
    # datetime format: git show
    folder_name = f"{version.replace(".", "_")}_{geodms_paths["GeoDmsPlatform"]}_SF_{MT1}{MT2}{MT3}_{get_local_machine_name()}"
    if local_git_repo:
        latest_commit_timestamp, abbreviated_hash = get_git_repo_latest_commit_timestamp_and_hash(local_git_repo)
        folder_name = f"{folder_name}_{latest_commit_timestamp.strftime('%Y%m%d%H%M%S')}_{abbreviated_hash}"
    return folder_name

def get_result_paths(geodms_paths:dict, regression_test_paths:dict, version:str, MT1:str, MT2:str, MT3:str) -> dict:
    result_paths = {}
    # Results tree base. Prefer the configured ResultsBaseDir (full.py sets it
    # from the RegressionResultsDir setting, default {LocalDataDir}/GeoDMS-Test)
    # so results live under LocalDataDir, not the source/tst tree. Falls back to
    # TstDir for callers that don't set it (legacy behavior).
    result_base = regression_test_paths.get("ResultsBaseDir") or regression_test_paths["TstDir"]
    result_paths["results_base_folder"] = f"{result_base}/Regression/GeoDMSTestResults"
    result_paths["results_folder"] = f"{result_paths["results_base_folder"]}/{get_result_folder_name(version, geodms_paths, MT1, MT2, MT3)}"
    result_paths["results_log_folder"] = f"{result_paths["results_folder"]}/log"
    return result_paths

def get_local_machine_name() -> str:
    return platform.node()

def header_stuff_to_be_removed_in_future(local_machine_parameters:dict, result_paths:dict, MT1:str, MT2:str, MT3:str):
    """
    needed for:
    regression/cfg/stam.dms /results/VersionInfo/results_folder results/VersionInfo/all /results/VersionInfo/ComputerName /results/VersionInfo/RegionalSettings
    operator/cfg/operator.dms /results/Regression/results_folder /results/Regression/t010_operator_test
    """
    local_machine_name = get_local_machine_name()
    date_format = "YYYYMMDD"
    status_flags = f"{MT1}{MT2}{MT3}"

    if not os.path.exists(local_machine_parameters["tmpFileDir"]):
        os.makedirs(local_machine_parameters["tmpFileDir"])

    with open(f"{local_machine_parameters["tmpFileDir"]}/computername.txt", "w") as f:
        f.write(local_machine_name)

    with open(f"{local_machine_parameters["tmpFileDir"]}/date_format.txt", "w") as f:
        f.write(date_format)

    with open(f"{local_machine_parameters["tmpFileDir"]}/statusflags.txt", "w") as f:
        f.write(status_flags)

    with open(f"{local_machine_parameters["tmpFileDir"]}/results_folder.txt", "w") as f:
        f.write(result_paths["results_folder"])
    return

def get_table_title_html_template() -> str:
    return '<td style="border-right: 0px; border-bottom: 1px solid #BEBEE6; box-shadow: 0 1px 0 #FFFFFF; padding: 0px;"><H4>@@@TITLE@@@</H4></td>\n'

def get_table_col_header_html_template() -> str:
    #<td style="border-right: 0px; border-bottom: 1px solid #BEBEE6; box-shadow: 0 1px 0 #FFFFFF; padding: 5px;"><I>version</I>: <B>17.4.6</B><BR><I>build</I>: <B>Release</B><BR><I>platform</I>: <B>x64</B><BR><I>multi tasking</I>: <B>S1S2S3</B><BR> 			<I>operating system</I>: <B>Windows 10</B><BR> 			<I>computername</I>: <B>HOST</B><BR> </td>
    return '<td style="border-right: 0px; border-bottom: 1px solid #BEBEE6; box-shadow: 0 1px 0 #FFFFFF; padding: 0px;"><B>@@@VERSION@@@</B><BR>\
    <B>@@@GITSHORTHASH@@@<B><BR>\
    <B>@@@TOTALTIME@@@</B><BR>\
    <B>@@@SUCCESSRATIO@@@</B></td>\n'

    #'<td style="border-right: 0px; border-bottom: 1px solid #BEBEE6; box-shadow: 0 1px 0 #FFFFFF; padding: 0px;"><B>@@@VERSION@@@</B><BR>\
    #<B>Release</B><BR>\
    #<B>@@@PLATFORM@@@</B><BR>\
    #<B>@@@MULTITASKING@@@</B><BR>\
    #<B>@@@COMPUTER_NAME@@@</B><BR> </td>\n'

def get_table_header_row(summary_row:list) -> str:
    table_header_row = get_table_title_html_template()
    table_header_row = table_header_row.replace("@@@TITLE@@@", summary_row[0])
    for summary_col_header in summary_row[1:]:
        table_col_header = get_table_col_header_html_template()
        table_col_header = table_col_header.replace("@@@GITSHORTHASH@@@", summary_col_header["hash"])
        table_col_header = table_col_header.replace("@@@VERSION@@@", summary_col_header["version"])
        table_col_header = table_col_header.replace("@@@PLATFORM@@@", summary_col_header["platform"])
        table_col_header = table_col_header.replace("@@@TOTALTIME@@@", format_duration(summary_col_header["total_duration"]))
        table_col_header = table_col_header.replace("@@@SUCCESSRATIO@@@", f"{summary_col_header["success_ratio"][0]}/{summary_col_header["success_ratio"][1]}")
        table_col_header = table_col_header.replace("@@@COMPUTER_NAME@@@", summary_col_header["computer_name"])
        table_header_row += table_col_header
        
    return f'<tr style="background-color: #ffffff">{table_header_row}</tr>'

def get_table_rows(result_paths:dict, regression_test_summaries:list[list]) -> str:
    rows = ""    
    for index, summary_row in enumerate(regression_test_summaries):
        if index == 0:
            rows += get_table_header_row(summary_row)
            continue
        rows += get_table_regression_test_row(result_paths, summary_row)
    return rows

def render_regression_test_result_html(version_range:tuple, result_paths:dict, regression_test_summaries:dict) -> str:
    result_html = '<!DOCTYPE html>\
    <html>\
        <link href="https://fonts.googleapis.com/css2?family=Material+Symbols+Outlined" rel="stylesheet" />\
        <head>\
            <meta charset="UTF-8">\
        </head>\
        <body>\
            <script>\
                function copy_href(event, element) {\
                event.preventDefault(); \
                const rawPath = element.getAttribute("href");\
                navigator.clipboard.writeText(rawPath)\
                    .then(() => {\
                    alert("Copied the path: " + rawPath);\
                    })\
                    .catch(err => {\
                    console.error("Failed to copy path: ", err);\
                    });\
                }\
                function expand_test_row(element_class_name) {\
                    console.log("TEST");\
                    var elements = document.getElementsByClassName(element_class_name);\
                    const attribute_name = "open";\
                    console.log(elements);\
                    for (const sum_det_element of elements)\
                    {\
                        if (sum_det_element==null) {\
                            continue; \
                        }\
                        const attribute = sum_det_element.getAttribute(attribute_name);\
                        if (attribute == null) {\
                            sum_det_element.setAttribute(attribute_name, "");\
                            console.log("open");\
                        }\
                        else {\
                            sum_det_element.removeAttribute(attribute_name);\
                            console.log("close");\
                        }\
                    }\
                }\
            </script>\
            <table style="border: 0; background-color: #ddd;">\
                @@@TABLE_CONTENT@@@\
            </Table>\
        </body>\
    </html>'

    #//sum_det_element.setAttribute(attribute_name, "");\
    #//sum_det_element.removeAttribute(attribute_name);\
    table_content = get_table_rows(result_paths, regression_test_summaries)
    result_html = result_html.replace("@@@TABLE_CONTENT@@@", table_content)

    final_html_filename = f"{result_paths['results_base_folder']}/reports/{version_range[0].replace(".","_")}___{version_range[1].replace(".","_")}.html"
    report_dir = f"{result_paths['results_base_folder']}/reports"
    if not os.path.isdir(report_dir):
        os.makedirs(report_dir)
    with open(final_html_filename, "w") as f:
        f.write(result_html)
    return final_html_filename

def collect_and_generate_test_results(version:str, result_paths:dict):
    valid_result_folders        = get_valid_result_folders(version, result_paths)
    version_range               = get_version_range(valid_result_folders)
    # Anchor the report filename and title to the just-run flavor so per-flavor
    # runs produce distinct reports (20_0_0_c vs 20_0_0_m even though both are
    # numerically 20.0.0).
    if version:
        version_range = (version, version_range[1])
    sorted_valid_result_folders = sort_valid_result_folders_new_to_old(valid_result_folders)
    regression_test_names       = get_all_regression_tests_by_name(result_paths, valid_result_folders)
    regression_test_files       = collect_experiment_filenames_per_experiment(regression_test_names, result_paths, sorted_valid_result_folders)
    regression_test_summaries   = collect_experiment_summaries(version_range, result_paths, sorted_valid_result_folders, regression_test_names, regression_test_files)
    final_html_file = render_regression_test_result_html(version_range, result_paths, regression_test_summaries)
    webbrowser.open(final_html_file)
    return

def add_exp(exps:list, name, cmd, exp_fldr, env=None, cwd=None, log_fn=None, indicator_results_file=None, bin_fn=None, file_comparison:tuple=None, store_results=True) -> list:
    exps.append(profiler.Experiment(name=name, command=cmd, experiment_folder=exp_fldr, environment_variables=env, cwd=cwd, geodms_logfile=log_fn, indicator_results_file=indicator_results_file, binary_experiment_file=bin_fn, file_comparison=file_comparison, store_results=store_results))
    return exps

def add_cexp(exps:list, name, cmd, exp_fldr, env=None, cwd=None, log_fn=None, bin_fn=None, file_comparison:tuple=None) -> list:
    exps.append(profiler.Experiment(name=name, command=cmd, experiment_folder=exp_fldr, environment_variables=env, cwd=cwd, geodms_logfile=log_fn, binary_experiment_file=bin_fn, file_comparison=file_comparison))
    return exps

def run_experiments(exps):
    profiler.RunExperiments(exps)