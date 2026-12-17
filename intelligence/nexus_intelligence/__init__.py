"""NEXUS DB Python intelligence package."""

from __future__ import annotations

import platform
from dataclasses import dataclass

__version__: str = "0.1.0"


@dataclass(frozen=True, slots=True)
class PackageInfo:
    """Immutable metadata describing the intelligence package."""

    name: str
    version: str
    python_version: str


def get_package_info() -> PackageInfo:
    """Return structured metadata for the NEXUS intelligence package."""
    return PackageInfo(
        name="nexus-intelligence",
        version=__version__,
        python_version=platform.python_version(),
    )
