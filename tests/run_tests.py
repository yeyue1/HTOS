#!/usr/bin/env python3
"""Build and run HTOS host tests consistently on Windows and Linux."""

from __future__ import annotations

import argparse
import os
import shlex
import subprocess
from pathlib import Path

TEST_DIRECTORY = Path(__file__).resolve().parent
TEST_SPECS = {
    "test_example.out": {"sources": ["test_example.c", "unity.c"]},
    "test_list.out": {"sources": ["test_list.c", "unity.c", "../kernel/core/htlist.c"]},
    "test_queue.out": {
        "sources": [
            "test_queue.c",
            "unity.c",
            "../kernel/ipc/htqueue.c",
            "../kernel/ipc/htsemaphore.c",
            "../kernel/core/htlist.c",
        ]
    },
    "test_mem.out": {"sources": ["test_mem.c", "unity.c", "../kernel/mm/htmem.c"]},
    "test_task.out": {
        "sources": [
            "test_task.c",
            "unity.c",
            "../kernel/core/httask.c",
            "../kernel/core/htlist.c",
            "../kernel/core/htutils.c",
            "../kernel/sched/htschedpolicy.c",
            "stubs/host_cmsis.c",
        ],
        "extra_flags": [
            "-DHTOS_HOST_TEST",
            "-DconfigUSE_STATS_FORMATTING_FUNCTIONS=1",
            "-Wno-pointer-to-int-cast",
            "-Wno-int-to-pointer-cast",
            "-Istubs",
        ],
    },
    "test_utils.out": {
        "sources": ["test_utils.c", "unity.c", "../kernel/core/htutils.c", "stubs/host_cmsis.c"],
    },
    "test_watchdog.out": {
        "sources": ["test_watchdog.c", "unity.c", "../kernel/diag/htwatchdog.c"],
    },
    "test_latency.out": {
        "sources": [
            "test_latency.c",
            "unity.c",
            "../kernel/diag/htlatency.c",
            "stubs/host_cmsis.c",
        ],
        "extra_flags": [
            "-DconfigUSE_LATENCY_STATS=1",
            "-Istubs",
        ],
    },
    "test_schedpolicy.out": {
        "sources": [
            "test_schedpolicy.c",
            "unity.c",
            "../kernel/sched/htschedpolicy.c",
            "../kernel/sched/htschedfair.c",
            "../kernel/sched/htschededf.c",
            "../kernel/core/htlist.c",
        ],
        "extra_flags": [
            "-DconfigUSE_SCHED_POLICY_FAIR_SHARE=1",
            "-DconfigUSE_SCHED_POLICY_EDF=1",
        ],
    },
    "test_scheduler.out": {
        "sources": [
            "test_scheduler.c",
            "unity.c",
            "../kernel/core/htscheduler.c",
            "../kernel/core/htos.c",
            "../kernel/core/httask.c",
            "../kernel/core/htlist.c",
            "../kernel/core/htutils.c",
            "../kernel/sched/htschedpolicy.c",
            "../kernel/ipc/htqueue.c",
            "../kernel/ipc/htsemaphore.c",
            "../kernel/ipc/htstreambuf.c",
            "../kernel/ipc/hteventgroup.c",
            "../kernel/mm/htmem.c",
            "stubs/host_cmsis.c",
        ],
        "extra_flags": [
            "-DHTOS_HOST_TEST",
            "-DconfigUSE_STREAM_BUFFERS=1",
            "-DconfigUSE_EVENT_GROUPS=1",
            "-Wno-pointer-to-int-cast",
            "-Wno-int-to-pointer-cast",
            "-Istubs",
        ],
    },
    "test_timer.out": {
        "sources": [
            "test_timer.c",
            "unity.c",
            "../kernel/ipc/httimer.c",
            "../kernel/ipc/hteventgroup.c",
            "../kernel/ipc/htqueue.c",
            "../kernel/core/htlist.c",
        ],
        "extra_flags": [
            "-DconfigUSE_TIMERS=1",
            "-DconfigUSE_EVENT_GROUPS=1",
        ],
    },
    "test_eventgroup.out": {
        "sources": [
            "test_eventgroup.c",
            "unity.c",
            "../kernel/ipc/hteventgroup.c",
            "../kernel/core/htlist.c",
        ],
        "extra_flags": [
            "-DconfigUSE_EVENT_GROUPS=1",
        ],
    },
    "test_streambuf.out": {
        "sources": [
            "test_streambuf.c",
            "unity.c",
            "../kernel/ipc/htstreambuf.c",
            "../kernel/core/htlist.c",
        ],
        "extra_flags": [
            "-DconfigUSE_STREAM_BUFFERS=1",
        ],
    },
    "test_pool.out": {
        "sources": [
            "test_pool.c",
            "unity.c",
            "../kernel/mm/htpool.c",
        ],
        "extra_flags": [
            "-DconfigUSE_BLOCK_POOL=1",
        ],
    },
    "test_coredump.out": {
        "sources": [
            "test_coredump.c",
            "unity.c",
            "../components/coredump/htosAdaptation.c",
            "../third_party/mcoredump/src/coredump.c",
            "../third_party/mcoredump/src/faultdump.c",
            "../third_party/mcoredump/src/mcd_arm.c",
            "../third_party/mcoredump/arch/armv7m.c",
            "../kernel/core/htos.c",
            "../kernel/core/htscheduler.c",
            "../kernel/core/httask.c",
            "../kernel/core/htlist.c",
            "../kernel/core/htutils.c",
            "../kernel/sched/htschedpolicy.c",
            "../kernel/ipc/htqueue.c",
            "../kernel/ipc/htsemaphore.c",
            "../kernel/mm/htmem.c",
            "stubs/host_cmsis.c",
        ],
        "extra_flags": [
            "-DHTOS_HOST_TEST",
            "-DMCD_OS_HTOS=1",
            "-DMCD_FORCE_ARM32=1",
            "-DMCD_SKIP_ADDR_RANGE_CHECK=1",
            "-DPKG_MCOREDUMP_MEMORY_SIZE=4096",
            "-I../third_party/mcoredump/inc",
            "-I../third_party/mcoredump/arch",
            "-I../third_party/mcoredump/src",
            "-I../components/coredump",
            "-Wno-unused-parameter",
            "-Wno-pointer-to-int-cast",
            "-Wno-int-to-pointer-cast",
        ],
    },
    "test_shell.out": {
        "sources": [
            "test_shell.c",
            "unity.c",
            "../components/shell/shell_port.c",
            "../components/shell/shell_cmd_list.c",
            "../third_party/lettershell/src/shell.c",
            "../third_party/lettershell/src/shell_ext.c",
            "../kernel/core/htos.c",
            "../kernel/core/htscheduler.c",
            "../kernel/core/httask.c",
            "../kernel/core/htlist.c",
            "../kernel/core/htutils.c",
            "../kernel/sched/htschedpolicy.c",
            "../kernel/sched/htschedfair.c",
            "../kernel/sched/htschededf.c",
            "../kernel/ipc/htqueue.c",
            "../kernel/ipc/htsemaphore.c",
            "../kernel/mm/htmem.c",
            "../kernel/diag/htlatency.c",
            "stubs/host_cmsis.c",
        ],
        "extra_flags": [
            "-DHTOS_HOST_TEST",
            "-DHTOS_USE_SHELL=1",
            "-DconfigUSE_STATS_FORMATTING_FUNCTIONS=1",
            "-DconfigUSE_LATENCY_STATS=1",
            "-DconfigUSE_SCHED_POLICY_FAIR_SHARE=1",
            "-DconfigUSE_SCHED_POLICY_EDF=1",
            "-DconfigUSE_TICKLESS_IDLE=1",
            "-I../components/shell",
            "-I../third_party/lettershell/src",
            "-Wno-pedantic",
            "-Wno-unused-parameter",
            "-Wno-sign-compare",
            "-Wno-strict-prototypes",
            "-Wno-pointer-to-int-cast",
            "-Wno-int-to-pointer-cast",
        ],
    },
    "test_tickless.out": {
        "sources": [
            "test_tickless.c",
            "unity.c",
            "../kernel/core/htos.c",
            "../kernel/core/htscheduler.c",
            "../kernel/core/httask.c",
            "../kernel/core/htlist.c",
            "../kernel/core/htutils.c",
            "../kernel/sched/htschedpolicy.c",
            "../kernel/ipc/htqueue.c",
            "../kernel/ipc/htsemaphore.c",
            "../kernel/mm/htmem.c",
            "stubs/host_cmsis.c",
        ],
        "extra_flags": [
            "-DHTOS_HOST_TEST",
            "-DconfigUSE_TICKLESS_IDLE=1",
            "-DconfigGENERATE_RUN_TIME_STATS=1",
            "-Wno-pointer-to-int-cast",
            "-Wno-int-to-pointer-cast",
        ],
    },
}


def clean() -> int:
    for value in [*TEST_SPECS, "test_results.txt"]:
        path = TEST_DIRECTORY / value
        if path.exists():
            path.unlink()
    for object_file in TEST_DIRECTORY.glob("*.o"):
        object_file.unlink()
    return 0


def build_tests(compiler: str) -> int:
    default_flags = "-Wall -Wextra -Wpedantic -Werror -std=c11"
    flags = shlex.split(os.environ.get("CFLAGS", default_flags), posix=os.name != "nt")
    linker_flags = shlex.split(os.environ.get("LDFLAGS", ""), posix=os.name != "nt")
    is_clang = "clang" in Path(compiler).name.lower()

    for target, spec in TEST_SPECS.items():
        extra_flags = list(spec.get("extra_flags", []))
        if target == "test_shell.out":
            extra_flags.append("-Wno-cast-function-type-mismatch" if is_clang else "-Wno-cast-function-type")
        command = [
            compiler,
            *flags,
            *extra_flags,
            "-I.",
            "-I../kernel/include",
            "-I../kernel/private",
            "-I../arch/host",
            "-Istubs",
            "-o",
            target,
            *spec["sources"],
            *linker_flags,
        ]
        print("Building:", " ".join(command))
        completed = subprocess.run(command, cwd=TEST_DIRECTORY, check=False)
        if completed.returncode != 0:
            return completed.returncode
    return 0


def run_tests() -> int:
    failures = 0
    sections: list[str] = []

    for target in TEST_SPECS:
        executable = (TEST_DIRECTORY / target).resolve()
        heading = f"=== Running {target} ==="
        print(heading)
        completed = subprocess.run(
            [str(executable)],
            check=False,
            capture_output=True,
            text=True,
        )
        output = completed.stdout + completed.stderr
        print(output, end="" if output.endswith("\n") else "\n")
        sections.append(f"{heading}\n{output}")
        if completed.returncode != 0:
            failure_line = f"{target} exited with code {completed.returncode}"
            print(failure_line)
            sections.append(failure_line)
            failures += 1

    (TEST_DIRECTORY / "test_results.txt").write_text("\n".join(sections), encoding="utf-8")
    if failures:
        print(f"{failures} test executable(s) failed")
        return 1

    print("All tests passed")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--build", action="store_true", help="build and run all host tests")
    action.add_argument("--build-only", action="store_true", help="build host tests without running them")
    action.add_argument("--clean", action="store_true", help="remove generated host-test files")
    parser.add_argument("--cc", default=os.environ.get("CC", "gcc"), help="C compiler executable")
    arguments = parser.parse_args()

    if arguments.clean:
        return clean()

    build_result = build_tests(arguments.cc)
    if build_result != 0 or arguments.build_only:
        return build_result
    return run_tests()


if __name__ == "__main__":
    raise SystemExit(main())
