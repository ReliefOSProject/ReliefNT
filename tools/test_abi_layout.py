#!/usr/bin/env python3
"""Freeze UAPI wire layouts and constant values; fail on any ABI drift.

The golden file records, for every struct/union defined in the exported
UAPI surface: sizeof, align and every member offset, plus the numeric
value of the load-bearing constants (ioctl numbers, magics, versions).
The historical snapshot is immutable. The baseline explicitly records retired
driver, GPU, VT and evdev controls and the one retained uname selector.

Layout data comes from clang's record-layout dump of a probe TU that
instantiates every discovered wire struct, so new structs are picked up
automatically (and require explicit ABI review to pass).
"""
from pathlib import Path
import argparse
import json
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
GOLDEN = ROOT / "tools/tests/abi_layout_golden.json"

# Headers that hold user/kernel wire contracts (pre- and post-split).
WIRE_HEADERS = [
    "uapi/reliefos/auth_user.h", "uapi/reliefos/fs_abi.h",
    "reliefos/audio.h", "reliefos/auth.h",
    "reliefos/elf_abi.h", "reliefos/inputm.h",
    "reliefos/net.h", "reliefos/signal.h",
    "reliefos/startup.h", "reliefos/system.h",
    # split targets, once they exist
    "uapi/reliefos/audio_abi.h", "uapi/reliefos/auth_abi.h",
    "uapi/reliefos/inputm_abi.h", "uapi/reliefos/prctl.h",
    "uapi/reliefos/net_abi.h",
    "uapi/reliefos/system_abi.h",
    "uapi/reliefos/signal_abi.h",
]

# Numeric constants whose value is ABI (ioctl/magic/version/enum encodings).
CONSTANTS = [
    "RELIEFOS_PR_SET_UNAME_LINUX",
    "RELIEFOS_AUTH_ROLE_NONE", "RELIEFOS_AUTH_ROLE_USER", "RELIEFOS_AUTH_ROLE_ADMIN",
    "RELIEFOS_AUTH_USER_DISABLED", "RELIEFOS_AUTH_UPDATE_ROLE", "RELIEFOS_AUTH_UPDATE_FLAGS",
    "RELIEFOS_PERF_MAX_CPUS",
    "RELIEFOS_TASK_AFFINITY_GET", "RELIEFOS_TASK_AFFINITY_SET",
    "RELIEFOS_INPUTM_MAX_PROVIDERS", "RELIEFOS_INPUTM_MAX_CANDIDATES",
    "RELIEFOS_FS_TYPE_FILE", "RELIEFOS_FS_TYPE_DIR",
]

INCLUDES = ["-I", str(ROOT / "include/uapi"), "-I", str(ROOT / "include"),
            "-I", str(ROOT / "include/uapi")]


def wire_header_paths():
    """Existing wire headers; optional split targets are skipped until present."""
    paths = []
    for relative in WIRE_HEADERS:
        path = ROOT / "include" / relative
        if path.is_file():
            paths.append(path)
    return paths


def discover_structs(paths):
    """Every struct/union *definition* in the wire headers (skip forward decls).

    Maps name -> "struct"/"union" kind so the probe uses the right keyword.
    """
    found = {}
    definition = re.compile(r"^\s*struct\s+(reliefos_\w+)\s*\{", re.M)
    union_definition = re.compile(r"^\s*union\s+(reliefos_\w+)\s*\{", re.M)
    for path in paths:
        text = path.read_text()
        for match in definition.finditer(text):
            found.setdefault(match.group(1), "struct")
        for match in union_definition.finditer(text):
            found.setdefault(match.group(1), "union")
    return found


def probe_source(structs):
    lines = ['#include <reliefos/%s>' % p.name for p in
             sorted({p for p in wire_header_paths()})]
    # Include by wire path so uapi/reliefos files resolve as <reliefos/...> too.
    # A sizeof assertion forces clang to complete each record's layout here;
    # -fdump-record-layouts only reports records whose layout was computed.
    for name in sorted(structs):
        kind = structs[name]
        lines.append('_Static_assert(sizeof(%s %s) > 0, "layout %s");'
                     % (kind, name, name))
    lines.append("#include <stdio.h>")
    lines.append("int main(void) {")
    for const in CONSTANTS:
        lines.append('  printf("%%s=%%lld\\n", "%s", (long long)(%s));' % (const, const))
    lines.append("  return 0; }")
    return "\n".join(lines) + "\n"


# clang names anonymous members after the absolute path of the header they live
# in ("(unnamed at /abs/path/include/uapi/reliefos/net_control.h:18:5)"). That is
# build-location trivia, not ABI: collapse the directory prefix to the
# repository-relative include path so the golden file is location independent.
_DECL_PATH = re.compile(r"/[^() ]*/include/")


def normalize_decl(decl):
    decl = _DECL_PATH.sub("include/", decl)
    # Clang versions differ in whether an anonymous union enclosing an
    # anonymous struct appears in that struct's qualified display name.
    return re.sub(r"::\(unnamed (?:struct|union)\)(?=::\(unnamed at )", "", decl)


def parse_record_layouts(dump, wanted):
    """clang -fdump-record-layouts text -> {record: {size, align, members}}."""
    records = {}
    current = None
    start = re.compile(r"^\s*\d+ \| (?:struct|union) (reliefos_\w+)\s*$")
    member = re.compile(r"^\s*(\d+) \| (.+)$")
    finish = re.compile(r"^\s*\| \[sizeof=(\d+), align=(\d+)\]")
    for line in dump.splitlines():
        match = start.match(line)
        if match:
            current = match.group(1)
            if current in wanted:
                records[current] = {"members": []}
            else:
                current = None
            continue
        if current is None:
            continue
        match = finish.match(line)
        if match:
            records[current]["size"] = int(match.group(1))
            records[current]["align"] = int(match.group(2))
            current = None
            continue
        match = member.match(line)
        if match:
            records[current]["members"].append([int(match.group(1)),
                                                normalize_decl(match.group(2).strip())])
    return records


def collect(structs):
    with tempfile.TemporaryDirectory(prefix="reliefos-abi-") as directory:
        temp = Path(directory)
        source = temp / "probe.c"
        source.write_text(probe_source(structs))
        consts = {}
        if CONSTANTS:
            binary = temp / "probe"
            subprocess.run(["clang", *INCLUDES, str(source), "-o", str(binary)],
                           check=True, capture_output=True)
            output = subprocess.run([str(binary)], check=True, capture_output=True,
                                    text=True).stdout
            for line in output.splitlines():
                key, _, value = line.partition("=")
                consts[key] = int(value)
        dump = subprocess.run(
            ["clang", "-fsyntax-only", "-Xclang", "-fdump-record-layouts",
             *INCLUDES, str(source)],
            check=True, capture_output=True, text=True).stdout
        layout = parse_record_layouts(dump, set(structs))
        missing = sorted(set(structs) - set(layout))
        if missing:
            raise SystemExit(f"layout dump missed structs: {missing}")
        return {"consts": consts, "layout": layout}


def expected_baseline():
    """Keep the retained wire ABI exact across the Linux device migration."""
    baseline = json.loads(GOLDEN.read_text())
    # The private management ioctl was removed after its callers migrated to sockets
    # and procfs. Keep the historical snapshot intact for ABI review.
    del baseline["consts"]["RELIEFOS_NET_CONTROL_IOCTL"]
    for record in tuple(baseline["layout"]):
        if record.startswith(("reliefos_net_control", "reliefos_startup_")) or record in {
            "reliefos_dynamic_launch", "reliefos_elf_abi_note",
        }:
            del baseline["layout"][record]
    for name in ("RELIEFOS_PTY_NCCS", "RELIEFOS_PTY_PATH_LEN", "RELIEFOS_DRIVER_MODULE_MAGIC", "RELIEFOS_DRIVER_ABI_VERSION",
                 "RELIEFOS_DRIVER_CONTROL_IOCTL", "RELIEFOS_EVIOCSVT", "RELIEFOS_VT_GETGENERATION",
                 "RELIEFOS_IOCTL_GPU_INFO", "RELIEFOS_IOCTL_GPU_CREATE", "RELIEFOS_IOCTL_GPU_RENDER",
                 "RELIEFOS_IOCTL_GPU_DESTROY", "RELIEFOS_IOCTL_GPU_DIAGNOSTICS"):
        del baseline["consts"][name]
    for name in tuple(baseline["layout"]):
        if name == "reliefos_pty_winsize" or name.startswith(("reliefos_driver_", "reliefos_gpu_", "reliefos_device_")):
            del baseline["layout"][name]
    baseline["consts"]["RELIEFOS_PR_SET_UNAME_LINUX"] = 0x52550001
    return baseline


def compare_abi(golden, current):
    """Report all wire changes, ignoring only compiler display-name trivia."""
    failures = []
    for record in sorted(set(golden["layout"]) | set(current["layout"])):
        want, have = golden["layout"].get(record), current["layout"].get(record)
        if want is None:
            failures.append(f"{record}: new record (requires ABI review)")
        elif have is None:
            failures.append(f"{record}: disappeared")
        elif want != have:
            for key in ("size", "align"):
                if want.get(key) != have.get(key):
                    failures.append(f"{record}: {key} {want.get(key)} -> {have.get(key)}")
            want_members = {(offset, normalize_decl(decl)) for offset, decl in want["members"]}
            have_members = {(offset, normalize_decl(decl)) for offset, decl in have["members"]}
            for offset, decl in sorted(want_members - have_members):
                failures.append(f"{record}: member lost/moved: {offset} {decl}")
            for offset, decl in sorted(have_members - want_members):
                failures.append(f"{record}: member added/moved: {offset} {decl}")
    for const in sorted(set(golden["consts"]) | set(current["consts"])):
        want, have = golden["consts"].get(const), current["consts"].get(const)
        if want != have:
            failures.append(f"constant {const}: {want} -> {have}")
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.parse_args()
    current = collect(discover_structs(wire_header_paths()))
    failures = compare_abi(expected_baseline(), current)
    if failures:
        print("ABI DRIFT detected (this is what the test is for):")
        for line in failures:
            print("  " + line)
        raise SystemExit(1)
    print(f"PASS ABI layout: {len(current['layout'])} records, "
          f"{len(current['consts'])} constants, Linux device interfaces")


if __name__ == "__main__":
    main()
