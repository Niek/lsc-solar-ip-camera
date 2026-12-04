#!/usr/bin/env python3
"""Prepare SD files for an LSC solar camera from the bundled tools."""

from build_sd_payload import main

if __name__ == "__main__":
    main(bundled=True)
