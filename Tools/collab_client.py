#!/usr/bin/env python3
"""Workbench companion, normally started by the plugin. See README.md."""
import sys

from ckcollab import client, common

if __name__ == "__main__":
    if sys.stderr is None:  # pythonw: there is no console, keep errors in a file
        common.home_dir().mkdir(parents=True, exist_ok=True)
        sys.stdout = sys.stderr = open(common.home_dir() / "client-errors.log", "a", encoding="utf-8", buffering=1)
    client.main()
