"""Check the macOS launch and smoke-test contracts without starting a game."""
import contextlib
import io
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
import launch


class LaunchTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix='VCS launch ')
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.binary = self.root / 'run/VCSNative.app/Contents/MacOS/VCSNative'
        self.resources = self.binary.parent / 'PSP_DATA/PSP_GAME/USRDIR'
        self.resources.mkdir(parents=True)
        self.binary.write_bytes(b'test')
        self.data = self.root / 'userdata'
        (self.data / 'SAVEDATA').mkdir(parents=True)
        (self.data / 'VCSNative.ini').write_text('[Textures]\nEnabled=false\n')
        self.report = self.root / 'work/smoke'
        self.metadata = self.root / 'game/bootstrap/metadata.json'
        self.metadata.parent.mkdir(parents=True)
        self.revision = 'ULES00502 1.02'
        self.metadata.write_text(json.dumps({'game': self.revision}))
        self.backend = 'Vulkan'
        self.final = 'GE Vulkan: active=Vulkan frames=1200 draws=9500'
        self.extra = ''
        self.game = Mock(pid=429, returncode=4)
        self.game.poll.side_effect = lambda: self.game.returncode
        self.processes = Mock(return_value='')
        self.start = Mock(side_effect=self.start_process)

    def test_launch_uses_host_defaults_unless_an_explicit_root_was_supplied(self):
        binary = str(self.binary)
        lock = Mock(LOCK_EX=2, LOCK_NB=4)
        with patch.object(launch, 'ROOT', self.root), patch.object(sys, 'platform', 'darwin'), \
                patch.dict(sys.modules, {'fcntl': lock}), patch.object(sys, 'argv', ['launch.py']), \
                patch.object(os, 'open', return_value=10), patch.object(os, 'set_inheritable'), \
                patch.object(os, 'chdir'), patch.object(os, 'execv') as execute, \
                patch.object(subprocess, 'run', return_value=Mock(returncode=1)) as check:
            launch.main()
            execute.assert_called_once_with(binary, [binary])
            sys.argv.append(str(self.resources.parents[1]))
            launch.main()
            execute.assert_called_with(binary, [binary, '--game-root', sys.argv[1]])
            check.return_value.returncode = 0
            with self.assertRaises(SystemExit):
                launch.main()
            self.assertEqual(execute.call_count, 2)

    def start_process(self, command, *, stdout, env, **kwargs):
        self.assertEqual(command[:2], [sys.executable, str(self.root / 'launch.py')])
        game = Path(command[2]) / 'PSP_GAME'
        self.assertEqual((game / 'USRDIR').resolve(), self.resources)
        self.assertFalse((game / 'SYSDIR').exists())
        self.assertEqual(env['SDL_AUDIODRIVER'], 'dummy')
        self.assertEqual(env['PSPRECOMP_STOP_VBLANK'], '3600')
        stdout.write(f'Game image: built-in {self.revision} (relocated at import)\n'
                     f'GE backend active:    {self.backend}\n{self.final}\n{self.extra}\n'
                     'VBlank diagnostic stop at 3600\n')
        return self.game

    def smoke(self, *extra):
        script = ROOT / 'tools/smoke_test.py'
        argv = [str(script), '--root', str(self.root), '--without-eboot', '--require-vulkan', *extra]
        with patch.object(sys, 'platform', 'darwin'), patch.object(sys, 'argv', argv), \
                patch.dict(os.environ, {}, clear=True), patch.object(subprocess, 'Popen', self.start), \
                patch.object(subprocess, 'check_output', self.processes), contextlib.redirect_stdout(io.StringIO()):
            runpy.run_path(str(script), run_name='__main__')
        return json.loads((self.report / 'smoke.json').read_text())

    def test_both_supported_revisions_with_prepared_resources_only(self):
        for revision in ('ULES00502 1.02', 'ULUS10160 1.03'):
            self.metadata.write_text(json.dumps({'game': revision}))
            self.revision = revision
            result = self.smoke()
            self.assertEqual(result['game'], revision)
            self.assertEqual(result['vulkan_frames'], 1200)
            self.assertTrue(result['saves_unchanged'] and result['settings_unchanged'])
            self.assertEqual(self.start.call_args.kwargs['env']['SDL_VIDEODRIVER'], 'dummy')

    def test_wrong_revision_and_software_fallback_are_not_successes(self):
        self.revision = 'ULUS10160 1.03'
        with self.assertRaisesRegex(SystemExit, 'Unexpected built-in image'):
            self.smoke()
        self.revision = 'ULES00502 1.02'
        for self.backend, self.final in (('software', ''), ('Vulkan', 'GE Vulkan: active=software frames=2 draws=3'),
                                         ('Vulkan', 'GE Vulkan: active=Vulkan frames=0 draws=0')):
            with self.assertRaisesRegex(SystemExit, 'Expected Vulkan rendering'):
                self.smoke()

    def test_visible_diagnostic_keeps_custom_hd_directory_and_player_settings(self):
        pack = self.root / 'custom textures'
        pack.mkdir()
        (pack / 'textures.ini').write_text('[hashes]\n000000000000000000000001=image.png\n')
        (self.data / 'VCSNative.ini').write_text('[Textures]\nEnabled=on\nDirectory=../custom textures\n')
        self.extra = '[HD textures] enabled entries=1 directory=custom textures'
        result = self.smoke('--visible')
        self.assertTrue(result['hd_manifest_loaded'] and result['settings_unchanged'])
        env = self.start.call_args.kwargs['env']
        self.assertNotIn('SDL_VIDEODRIVER', env)
        self.assertIn('Directory=' + str(pack), Path(env['PSPRECOMP_CONFIG']).read_text())

    def test_legacy_ini_and_manifest_use_the_hosts_defaults_and_key_rules(self):
        ini = self.data / 'VCSNative.ini'
        ini.write_text('[Display]\nEnabled=true\n')
        self.assertFalse(self.smoke()['hd_enabled_config'])
        ini.write_text('[textures]\nENABLED=yes\nenabled=invalid\n')
        pack = self.data / 'HDTextures'
        pack.mkdir()
        (pack / 'textures.ini').write_text(
            '[hashes]\n00000000000000000000000a=one.png\n00000000000000000000000A=two.png\n'
            '00000000000000000000000b=../outside.png\ninvalid=ignored.png\n')
        self.extra = '[HD textures] enabled entries=1 directory=HDTextures'
        self.assertEqual(self.smoke()['hd_manifest_entries'], 1)

    def test_process_that_appears_after_launch_only_stops_our_child(self):
        self.processes.side_effect = ['', '  429 VCSNative\n  821 VCSNative\n']
        self.game.returncode = None
        with self.assertRaisesRegex(SystemExit, 'Another game appeared'):
            self.smoke()
        self.game.terminate.assert_called_once()
        self.game.kill.assert_not_called()

    def test_wrong_resource_directory_is_rejected_before_launch(self):
        (self.report / 'resources-only/PSP_GAME/SYSDIR').mkdir(parents=True)
        with self.assertRaisesRegex(SystemExit, 'without SYSDIR'):
            self.smoke()
        self.start.assert_not_called()

    def test_existing_process_blocks_start_and_timeout_stops_only_the_owned_child(self):
        self.processes.return_value = '  820 /Applications/VCSNative.app/Contents/MacOS/VCSNative\n'
        with self.assertRaisesRegex(SystemExit, 'already running'):
            self.smoke()
        self.start.assert_not_called()
        self.processes.side_effect = ['', '  429 VCSNative\n']
        self.game.returncode = None
        with patch.object(time, 'monotonic', side_effect=[0, 181]), self.assertRaisesRegex(SystemExit, 'timeout'):
            self.smoke()
        self.game.terminate.assert_called_once()
        self.game.wait.assert_called_once_with(timeout=5)


if __name__ == '__main__':
    unittest.main()
