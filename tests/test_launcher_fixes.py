"""Launcher options restored from the community build: the Fixes page, Ultra Performance and the Saves page."""
from paths import ROOT
import importlib.util
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


class RestoredLauncherOptionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.input_dir = tempfile.TemporaryDirectory()
        os.environ['BB_INPUT_CONFIG'] = str(Path(cls.input_dir.name) / 'input.ini')
        sys.path.insert(0, str(ROOT / 'launcher'))
        cls.launcher = load('uncharted_launcher', 'launcher/uncharted_launcher.py')

    @classmethod
    def tearDownClass(cls):
        os.environ.pop('BB_INPUT_CONFIG', None)
        cls.input_dir.cleanup()

    def settings(self, **values):
        return {**self.launcher.APP_DEFAULTS, **values}

    def test_fixes_on_automatic_leave_the_per_game_defaults_alone(self):
        env = self.launcher.game_environment(self.settings())
        for name in ('BB_SCALAR_COPY64_SYNC', 'BB_READBACK_SMALL_GATE', 'BB_COPY64_EOP_READBACK',
                     'BB_VRAM_LEGACY', 'BB_THREAD_PRIO'):
            self.assertNotIn(name, env)

    def test_fixes_set_their_variables(self):
        env = self.launcher.game_environment(self.settings(fix_small_gate='on', fix_u2_mesh='off', fix_vram='on'))
        self.assertEqual((env['BB_READBACK_SMALL_GATE'], env['BB_COPY64_EOP_READBACK']), ('1', '1'))
        self.assertEqual((env['BB_SCALAR_COPY64_SYNC'], env['BB_SCALAR_COPY64_DEFER']), ('0', '0'))
        self.assertEqual(env['BB_VRAM_LEGACY'], '0')

    def test_extra_variables_override_a_fix(self):
        env = self.launcher.game_environment(self.settings(fix_small_gate='on',
                                                           extra_env='BB_READBACK_SMALL_GATE=0'))
        self.assertEqual(env['BB_READBACK_SMALL_GATE'], '0')

    def test_ultra_performance_renders_a_third_with_the_runtime_minimum_height(self):
        sizes = {window: self.launcher.render_sizes(self.settings(window_size=window, fullscreen=False,
                                                                  render_resolution='ultra-performance'))
                 for window in ('2560x1440', '1920x1080')}
        self.assertEqual(sizes['2560x1440'], ('848x480', '2560x1440'))
        self.assertEqual(sizes['1920x1080'], ('672x384', '1920x1080'))

    def test_backup_before_launch_follows_the_setting(self):
        with tempfile.TemporaryDirectory() as user, \
                patch.object(self.launcher.uncharted_saves, 'auto_backup', return_value=Path('a.zip')) as made:
            self.assertIsNone(self.launcher.backup_before_launch(self.settings(user_dir=user, auto_backup=False)))
            made.assert_not_called()
            self.launcher.backup_before_launch(self.settings(user_dir=user, backup_keep='5'))
            self.assertEqual(made.call_args.args[:2], (Path(user), 5))


if __name__ == '__main__':
    unittest.main()
