#!/usr/bin/env python3
"""A packaged executable must never be published before its world cache."""
from pathlib import Path
import plistlib
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'tools'))
import prepare_run


def macho(cpu=0x0100000c, filetype=2, platform=1, stack=0x4000000):
    header = struct.pack('<8I', 0xfeedfacf, cpu, 0, filetype, 2, 48, 0, 0)
    version = struct.pack('<6I', 0x32, 24, platform, 15 << 16, 0, 0)
    main = struct.pack('<IIQQ', 0x80000028, 24, 80, stack)
    return header + version + main + b'code'


class PackagingTests(unittest.TestCase):
    def test_cache_readiness_and_failed_preparation_preserve_previous_binary(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp)
            build=root/'build'
            source=build/'bin/Release/VCSNative'
            source.parent.mkdir(parents=True);source.write_bytes(macho() + b'new game')
            (root/'config').mkdir();(root/'assets/game/PSP_GAME/USRDIR').mkdir(parents=True)
            (root/'assets/data').mkdir();(root/'assets/data/VCSProject2DFX_Lights.bin').write_bytes(b'lights')
            for name in ('VCSNative.sdl.ini','ProperShaders.sdl.ini'):
                (root/'config'/name).write_text('template')
            (root/'userdata').mkdir();(root/'userdata/VCSNative.ini').write_text('user preferences')
            target=root/('run/VCSNative.app/Contents/MacOS/VCSNative' if sys.platform=='darwin' else 'run/VCSNative')
            target.parent.mkdir(parents=True);target.write_bytes(b'old game')
            def fail(*args):
                self.assertEqual(target.read_bytes(),b'old game')
                raise RuntimeError('interrupted world-cache preparation')
            def ready(source_path,destination):
                self.assertEqual(target.read_bytes(),b'old game')
                destination.mkdir(parents=True)
                for name in ('MAINLA.wld','BEACH.wld'):(destination/name).write_bytes(b'cache')
                return destination
            original_replace=Path.replace
            def publish(path,destination):
                self.assertTrue((target.parent/'NativeWorld/MAINLA.wld').is_file())
                self.assertTrue((target.parent/'NativeWorld/BEACH.wld').is_file())
                self.assertTrue((target.parent/'PSP_DATA').is_dir())
                self.assertEqual((target.parent/'VCSNative.ini').read_text(),'user preferences')
                return original_replace(path,destination)
            with patch.object(prepare_run,'ROOT',root),patch.object(sys,'argv',['prepare_run.py',str(build)]):
                with patch.object(prepare_run,'prepare_world_catalog',side_effect=fail):
                    with self.assertRaisesRegex(RuntimeError,'interrupted'):prepare_run.main()
                self.assertEqual(target.read_bytes(),b'old game')
                with patch.object(prepare_run,'prepare_world_catalog',side_effect=ready),patch.object(Path,'replace',publish):
                    prepare_run.main()
                self.assertEqual(target.read_bytes(),source.read_bytes())
                self.assertEqual((target.parent/'PSP_DATA').resolve(), (root/'assets/game').resolve())
                self.assertEqual((root/'userdata/VCSNative.ini').read_text(),'user preferences')

    def test_macos_rejects_wrong_target_before_touching_the_installation(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / 'build/bin/Release/VCSNative'
            source.parent.mkdir(parents=True)
            with patch.object(prepare_run, 'ROOT', root), patch.object(sys, 'platform', 'darwin'), \
                    patch.object(sys, 'argv', ['prepare_run.py']):
                for data in (b'\x7fELF', macho(cpu=0x01000007), macho(filetype=1),
                             macho(platform=2), macho()[:64], macho()[:80]):
                    source.write_bytes(data)
                    with self.assertRaisesRegex(SystemExit, 'arm64 executable'):
                        prepare_run.main()
                source.write_bytes(macho(stack=0))
                with self.assertRaisesRegex(SystemExit, '64 MiB'):
                    prepare_run.main()
                self.assertFalse((root / 'run').exists())
                self.assertFalse((root / 'userdata').exists())

    def test_macos_flat_dump_and_rebuild_preserve_player_data(self):
        with tempfile.TemporaryDirectory(prefix='VCS test ') as tmp:
            root = Path(tmp)
            build = root / 'build/bin/Release'
            build.mkdir(parents=True)
            (build / 'VCSNative').write_bytes(macho())
            assets = root / 'assets/game'
            (assets / 'USRDIR').mkdir(parents=True)
            (assets / 'USRDIR/sentinel').write_bytes(b'original')
            (root / 'assets/data').mkdir()
            (root / 'assets/data/VCSProject2DFX_Lights.bin').write_bytes(b'lights')
            (root / 'config').mkdir()
            for name in ('VCSNative.sdl.ini', 'ProperShaders.sdl.ini'):
                (root / 'config' / name).write_text('template')

            def catalog(game, destination):
                self.assertEqual((game / 'PSP_GAME/USRDIR/sentinel').read_bytes(), b'original')
                destination.mkdir(exist_ok=True)
                return destination

            contents = root / 'run/VCSNative.app/Contents'
            mac = contents / 'MacOS'
            with patch.object(prepare_run, 'ROOT', root), patch.object(sys, 'platform', 'darwin'), \
                    patch.object(sys, 'argv', ['prepare_run.py']), \
                    patch.object(prepare_run, 'prepare_world_catalog', side_effect=catalog):
                prepare_run.main()
                (root / 'userdata/ProperShaders.ini').write_text('preferences')
                (root / 'userdata/SAVEDATA/slot').write_bytes(b'save')
                prepare_run.main()
                info = plistlib.loads((contents / 'Info.plist').read_bytes())
                self.assertEqual(info['CFBundleExecutable'], 'VCSNative')
                self.assertTrue(info['NSHighResolutionCapable'])
                for directory in (mac, build):
                    self.assertEqual((directory / 'PSP_DATA/PSP_GAME').resolve(), assets.resolve())
                    self.assertEqual((directory / 'ProperShaders.ini').read_text(), 'preferences')
                    self.assertEqual((directory / 'SAVEDATA/slot').read_bytes(), b'save')
                self.assertEqual(list(assets.iterdir()), [assets / 'USRDIR'])

if __name__=='__main__':unittest.main()
