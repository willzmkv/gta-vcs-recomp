"""Unit tests for VCS QA tools & static architecture checks (Master Plan Task 6.5)."""
import os
import sys
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))

import bugreport  # noqa: E402
import check_platform_rules  # noqa: E402
import env_switch_check  # noqa: E402
import i18n  # noqa: E402
import menu_deadend_check  # noqa: E402
import shaderc  # noqa: E402
import toolchain as tc  # noqa: E402


class TestQaTools(unittest.TestCase):
    def test_bugreport_scrub_parity(self):
        self.assertEqual(bugreport.self_test(), 0)

    def test_i18n_lang_files(self):
        self.assertEqual(i18n.check_all(), 0)

    def test_platform_rhi_isolation(self):
        self.assertEqual(check_platform_rules.check_rhi_isolation(), [])

    def test_menu_no_deadends(self):
        self.assertEqual(menu_deadend_check.check_settings_pages(), [])
        self.assertEqual(menu_deadend_check.check_launcher_screens(), [])

    def test_env_switches_discovered(self):
        switches = env_switch_check.scan_switches()
        self.assertIn("VCS_LUA", switches)
        self.assertIn("VCS_TEXMOD", switches)
        self.assertIn("VCS_TEXTMOD", switches)
        self.assertIn("VCS_SFXMOD", switches)
        self.assertIn("VCS_BUGSHOT", switches)

    def test_shaderc_lists_render_and_launcher(self):
        shaders = shaderc.all_shaders()
        self.assertGreater(len(shaders), 20)
        groups = {s.group for s in shaders}
        self.assertEqual(groups, {"render", "launcher"})

    def test_game_inputs_hash_deterministic(self):
        h1 = tc.game_inputs_hash()
        h2 = tc.game_inputs_hash()
        self.assertEqual(len(h1), 64)
        self.assertEqual(h1, h2)


if __name__ == "__main__":
    unittest.main()
