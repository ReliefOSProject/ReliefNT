#!/usr/bin/env python3
"""Check real wire layouts and ensure the ABI gate rejects incompatible edits."""
import copy
import unittest

from test_abi_layout import (
    collect, compare_abi, discover_structs, expected_baseline, normalize_decl, wire_header_paths,
)


class ABIChanges(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.expected = expected_baseline()
        cls.current = collect(discover_structs(wire_header_paths()))

    def test_current_wire_contract(self):
        self.assertEqual(compare_abi(self.expected, self.current), [])

    def test_incompatible_abi_edits_are_rejected(self):
        for case in ("constant", "prefix-offset", "prefix-type", "tail-offset",
                     "tail-type", "size", "extra-member"):
            with self.subTest(case=case):
                current = copy.deepcopy(self.current)
                api = current["layout"]["reliefos_audio_format"]
                if case == "constant":
                    current["consts"]["RELIEFOS_PR_SET_UNAME_LINUX"] = 1
                elif case == "prefix-offset":
                    api["members"][2][0] += 8
                elif case == "prefix-type":
                    api["members"][2][1] = "uint64_t struct_size"
                elif case == "tail-offset":
                    api["members"][-1][0] += 8
                elif case == "tail-type":
                    api["members"][-1][1] = "uint64_t sample_count"
                elif case == "size":
                    api["size"] += 8
                else:
                    api["members"].append([72, "uint32_t extra_field"])
                self.assertTrue(compare_abi(self.expected, current), case)

    def test_unchanged_anonymous_type_across_clang_versions(self):
        prefix = "struct reliefos_net_control::"
        suffix = "(unnamed at /checkout/include/uapi/reliefos/net_control.h:23:9) connections"
        self.assertEqual(normalize_decl(prefix + "(unnamed union)::" + suffix),
                         normalize_decl(prefix + suffix))

    def test_live_uapi_changes_are_still_rejected(self):
        for key in ("offset", "type", "size", "align"):
            with self.subTest(key=key):
                current = copy.deepcopy(self.current)
                record = current["layout"]["reliefos_net_socket_connect"]
                if key == "offset":
                    record["members"][0][0] += 4
                elif key == "type":
                    record["members"][0][1] = "uint64_t socket"
                else:
                    record[key] += 4
                self.assertTrue(compare_abi(self.expected, current), key)


if __name__ == "__main__":
    unittest.main()
