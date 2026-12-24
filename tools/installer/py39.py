"""Let the tools of the repository run under the ``python3`` of a Mac.

The repository is written for Python 3.11. The only Python that a Mac has, once the command line
tools are installed, is 3.9.6. What the tools of the kit use of the later versions is little, and
is given here: ``datetime.UTC``, and ``slots`` and ``kw_only`` of ``dataclasses.dataclass`` (which
change nothing of what the tools do), and ``strict`` of ``zip``. Import this module before the
tools. On 3.11 and later it changes nothing.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import builtins
import dataclasses
import datetime
import sys
from collections.abc import Callable, Iterator
from typing import Any


def _strict_zip(columns: tuple[Any, ...]) -> Iterator[tuple[Any, ...]]:
    lists = [list(column) for column in columns]
    if len({len(column) for column in lists}) > 1:
        raise ValueError("zip() arguments have different lengths")
    yield from _zip(*lists)


_zip = builtins.zip


def _zip_with_strict(*columns: Any, strict: bool = False) -> Any:
    return _strict_zip(columns) if strict else _zip(*columns)


def _dataclass_without_new_options(original: Callable[..., Any]) -> Callable[..., Any]:
    def dataclass(cls: Any = None, **options: Any) -> Any:
        options.pop("slots", None)
        options.pop("kw_only", None)
        return original(**options) if cls is None else original(cls, **options)

    return dataclass


def install() -> bool:
    """Add what is missing; True when something was."""
    changed = False
    if not hasattr(datetime, "UTC"):
        datetime.UTC = datetime.timezone.utc  # type: ignore[misc] # noqa: UP017
        changed = True
    if sys.version_info < (3, 10):  # noqa: UP036 -- a Mac has 3.9
        dataclasses.dataclass = _dataclass_without_new_options(  # type: ignore[assignment]
            dataclasses.dataclass
        )
        builtins.zip = _zip_with_strict  # type: ignore[assignment,misc]
        changed = True
    return changed


install()
