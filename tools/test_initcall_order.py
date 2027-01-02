#!/usr/bin/env python3
"""Validate the actual linked order of builtin boot initializers."""
import unittest

from test_initcalls import run_initcall_fixture


class InitcallOrder(unittest.TestCase):
    def test_filesystems_and_root_before_devices(self):
        run_initcall_fixture("tools/tests/initcall_order_test.c")


if __name__ == "__main__":
    unittest.main()
