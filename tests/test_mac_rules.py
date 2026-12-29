"""Rules that XNU keeps for a Mac, and that our kernel must have for macOS's own programs.

The kernel is compiled as an embedded one, without ``XNU_TARGET_OS_OSX``: a rule of a Mac is
there only where the condition names our variant too. The tests skip when ``third_party/xnu``
is absent.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import re
from pathlib import Path

import pytest

XNU = Path(__file__).resolve().parents[1] / "third_party/xnu"
OURS = "DARWIN_TV_KEXT_ABI_MACOSX"

# (file, function, words inside the rule)
RULES = [
    # Q197, patch 0258: a daemon that has no persona may take the user's
    (
        "osfmk/bank/bank.c",
        "bank_task_is_persona_adoption_allowed",
        "persona_get_id(persona) == PERSONA_ID_NONE",
    ),
    # patch 0259: what an ordinary program may do and may not (tests/guest/mac_rights_guest.c)
    ("bsd/kern/kern_time.c", "settimeofday", "suser(kauth_cred_get(), &p->p_acflag)"),
    ("bsd/netinet/in_pcb.c", "in_pcbbind", "PRIV_NETINET_RESERVEDPORT"),
    ("bsd/netinet6/in6_pcb.c", "in6_pcbbind", "PRIV_NETINET_RESERVEDPORT"),
    ("bsd/kern/process_policy.c", "process_policy", "curp != target_proc"),
    (
        "bsd/kern/kern_memorystatus_notify.c",
        "sysctl_memorystatus_vm_pressure_level",
        "PRIV_VM_PRESSURE",
    ),
    # patch 0260: a semaphore's name is the same for every program
    ("bsd/kern/posix_sem.c", "psem_get_teamid", "return NULL"),
]


@pytest.mark.parametrize(("path", "function", "words"), RULES, ids=[rule[1] for rule in RULES])
def test_the_rule_of_a_mac_is_in_our_kernel(path: str, function: str, words: str) -> None:
    source = XNU / path
    if not source.is_file() or OURS not in (XNU / "osfmk/ipc/ipc_policy.c").read_text():
        pytest.skip("no third_party/xnu with our variant")
    body = re.search(rf"^{function}\b.*?^}}", source.read_text(), re.DOTALL | re.MULTILINE)
    assert body is not None
    before = body[0][: body[0].index(words)]
    opened = [line for line in before.splitlines() if re.match(r"#\s*(if|else|elif|endif)", line)]
    assert opened, "the rule is no longer under a condition: this test can go"
    # the branch of an `#else` is under the condition of its `#if`
    condition = next(line for line in reversed(opened) if re.match(r"#\s*if", line))
    assert OURS in condition


def test_a_command_line_is_as_long_as_on_a_mac() -> None:
    header = XNU / "bsd/sys/syslimits.h"
    if not header.is_file() or OURS not in (XNU / "osfmk/ipc/ipc_policy.c").read_text():
        pytest.skip("no third_party/xnu with our variant")
    first = re.search(r"#if (.*)\n#define ARG_MAX +\(1024 \* 1024\)", header.read_text())
    assert first is not None and OURS in first[1]
