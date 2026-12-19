"""The system calls of the programs in tools/init are those of the kernel they run on.

The programs carry no library: dtv.h names each system call it makes with its number
from bsd/kern/syscalls.master of the XNU tree, and the inline function of dtv.h puts that
number in x16.  A number that drifted from the kernel's table would be another call.
"""

import re
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
DTV_H = ROOT / "tools" / "init" / "dtv.h"
MASTER = ROOT / "third_party" / "xnu" / "bsd" / "kern" / "syscalls.master"

# `2	AUE_FORK	ALL	{ int fork(void) NO_SYSCALL_STUB; }`: the number, then the name
# of the function before the first parenthesis of the prototype.
MASTER_LINE = re.compile(r"^(?P<number>\d+)\s+AUE_\w+\s+ALL\s+\{[^()]*?\b(?P<name>\w+)\s*\(")
DTV_ENTRY = re.compile(r"^\s*SYS_(?P<name>[A-Z0-9_]+)\s*=\s*(?P<number>\d+)", re.MULTILINE)

# What dtv.h calls by the name of its prototype, where the table names it otherwise.
OTHER_NAME = {"close": "sys_close", "sysctlbyname": "sys_sysctlbyname"}


def master_numbers() -> dict[str, int]:
    numbers: dict[str, int] = {}
    for line in MASTER.read_text().splitlines():
        match = MASTER_LINE.match(line)
        if match:
            numbers.setdefault(match["name"], int(match["number"]))
    return numbers


def test_dtv_h_names_its_system_calls():
    names = {match["name"].lower() for match in DTV_ENTRY.finditer(DTV_H.read_text())}
    assert {"exit", "fork", "execve", "pipe", "wait4", "bsdthread_create", "mmap"} <= names


@pytest.mark.skipif(not MASTER.exists(), reason="the XNU tree is not fetched")
def test_system_call_numbers_are_the_kernel_s():
    table = master_numbers()
    for match in DTV_ENTRY.finditer(DTV_H.read_text()):
        name = match["name"].lower()
        entry = OTHER_NAME.get(name, name)
        assert entry in table, f"{entry} is not in syscalls.master"
        assert int(match["number"]) == table[entry], name
