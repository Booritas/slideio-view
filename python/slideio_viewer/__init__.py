"""Python client for a running SlideIO Viewer."""

from __future__ import annotations

from .client import Instance, ViewerClient, ViewerError, connect, instance_directory, list_instances

__version__ = "0.1.0"

__all__ = [
    "Instance",
    "ViewerClient",
    "ViewerError",
    "__version__",
    "connect",
    "instance_directory",
    "list_instances",
]
