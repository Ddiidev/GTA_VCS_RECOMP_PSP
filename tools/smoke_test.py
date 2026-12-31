#!/usr/bin/env python3
"""Bounded single-process gameplay check; optional visible window and EBOOT-free resource root."""
from pathlib import Path
import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import time

parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument('--root',type=Path,default=Path(__file__).resolve().parents[1],
                    help='Prepared Windows, macOS, or Linux game directory to verify.')
parser.add_argument('--require-vulkan',action='store_true',help='Require game frames and draw calls on Vulkan.')
parser.add_argument('--visible',action='store_true',help='Show one window; audio remains muted.')
parser.add_argument('--without-eboot',action='store_true',help='Expose USRDIR resources without SYSDIR/EBOOT.')
parser.add_argument('--report',type=Path,help='Persistent diagnostic output directory.')
args=parser.parse_args()
root=args.root.resolve()
if sys.platform=='darwin':
    binary=root/'run/VCSNative.app/Contents/MacOS/VCSNative'
elif sys.platform=='win32':
    binary=root/'run/VCSNative.exe'
else:
    binary=root/'run/VCSNative'
report=args.report.resolve() if args.report else root/'work/smoke'
report.mkdir(parents=True, exist_ok=True)
def digest(path): return hashlib.sha256(path.read_bytes()).hexdigest()
def games():
    if sys.platform=='win32':
        output=subprocess.check_output(
            ['pwsh','-NoProfile','-NonInteractive','-Command',
             "Get-Process | Where-Object { $_.ProcessName -like 'VCSNative*' } | Select-Object -ExpandProperty Id"],
            text=True)
        return [int(line.strip()) for line in output.splitlines() if line.strip().isdigit()]
    lines=subprocess.check_output(['ps','-axo','pid=,comm='],text=True).splitlines()
    return [int(fields[0]) for line in lines if len(fields:=line.strip().split(maxsplit=1))==2 and Path(fields[1]).name=='VCSNative']
if games():
    raise SystemExit('A VCSNative process is already running; smoke test not started')
config_path=Path(os.environ.get('PSPRECOMP_CONFIG') or root/'userdata/VCSNative.ini').expanduser().resolve()
def settings():
    paths = {root/'userdata/VCSNative.ini', root/'userdata/ProperShaders.ini', config_path}
    return {path: digest(path) for path in paths if path.is_file()}

settings_before=settings()
saves_before={str(p.relative_to(root/'userdata/SAVEDATA')):digest(p) for p in (root/'userdata/SAVEDATA').rglob('*') if p.is_file()}
# Test the player's actual configuration instead of requiring HD to be on.
# The game treats section and option names case-insensitively, with last value winning.
config_section=''
# Match the host defaults for older INIs without [Textures].
hd_enabled=False
hd_directory=config_path.parent/'HDTextures'
for line in config_path.read_text().splitlines():
    line=line.split('#',1)[0].split(';',1)[0].strip()
    if line.startswith('[') and line.endswith(']'):config_section=line[1:-1].strip().lower()
    elif config_section=='textures' and '=' in line:
        key,value=map(str.strip,line.split('=',1))
        if key.lower()=='enabled':
            if value.lower() in ('true','yes','on','1'): hd_enabled=True
            elif value.lower() in ('false','no','off','0'): hd_enabled=False
        elif key.lower()=='directory':hd_directory=(config_path.parent/value).resolve()
section=''
manifest_keys=set()
manifest_lines = (hd_directory/'textures.ini').read_text().splitlines() if hd_enabled else []
for line in manifest_lines:
    line=line.split('#',1)[0].split(';',1)[0].strip()
    if line.startswith('[') and line.endswith(']'):section=line
    elif section=='[hashes]' and '=' in line:
        key, value = map(str.strip, line.split('=', 1))
        path = Path(value)
        if re.fullmatch('[0-9a-fA-F]{24}', key) and not path.is_absolute() and '..' not in path.parts:
            manifest_keys.add(key.lower())
if hd_enabled and not manifest_keys:
    raise SystemExit('HD texture manifest is empty')
env=os.environ.copy()
if 'PSPRECOMP_CONFIG' in env:
    env['PSPRECOMP_CONFIG'] = str(config_path)
env.update(PSPRECOMP_WINDOW='0',PSPRECOMP_AUDIO='1',SDL_AUDIODRIVER='dummy',SDL_VIDEODRIVER='dummy',
           PSPRECOMP_STOP_VBLANK='3600',PSPRECOMP_GE_GPU_COLOR_PREVIEW='1',
           PSPRECOMP_GE_GPU_DUMP_VBLANK='3300',PSPRECOMP_GE_GPU_DUMP_COUNT='1',
           PSPRECOMP_GE_GPU_DUMP_PATH=str(report/'standalone-frame.ppm'))
if args.visible:
    env['PSPRECOMP_WINDOW']='1'
    env.pop('SDL_VIDEODRIVER',None)
    visible_config=report/'visible.ini'
    visible_config.write_text(config_path.read_text()+'\n[Display]\nEnabled=true\nFullscreen=false\n'
                              'ResolutionMode=Custom\nWidth=960\nHeight=544\n'
                              '[Textures]\nDirectory='+str(hd_directory)+'\n')
    env['PSPRECOMP_CONFIG']=str(visible_config)
launch=[sys.executable,str(root/'launch.py')]
if args.without_eboot:
    resources = (binary.parent / 'PSP_DATA/PSP_GAME/USRDIR').resolve(strict=True)
    resource_root=report/'resources-only'
    psp=resource_root/'PSP_GAME'
    psp.mkdir(parents=True,exist_ok=True)
    usrdir=psp/'USRDIR'
    if not usrdir.is_symlink() and not usrdir.exists():
        try:
            usrdir.symlink_to(resources, target_is_directory=True)
        except OSError:
            if sys.platform!='win32': raise
            subprocess.run(['cmd','/c','mklink','/J',str(usrdir),str(resources)],check=True,stdout=subprocess.DEVNULL)
    if usrdir.resolve() != resources or (psp/'SYSDIR').exists():
        raise SystemExit('Expected the prepared USRDIR without SYSDIR. Choose a fresh --report directory.')
    launch.append(str(resource_root))
for index,start in enumerate([300,700,1200,1800,2100,2400,2700,3000]):
    prefix='PSPRECOMP_CTRL_PULSE'+(str(index+1) if index else '')
    env.update({prefix+'_BUTTONS':'16384',prefix+'_START_VBLANK':str(start),prefix+'_END_VBLANK':str(start+15)})
start=time.monotonic()
with (report/'smoke.log').open('w') as log:
    process=subprocess.Popen(launch,cwd=root,env=env,stdout=log,stderr=subprocess.STDOUT)
    try:
        while process.poll() is None:
            others = [pid for pid in games() if pid != process.pid]
            if sys.platform=='win32':
                # launch.py spawns VCSNative.exe as a child process on Windows.
                if len(others) > 1:
                    raise SystemExit('Another game appeared; closing only the smoke-test process')
            elif others:
                raise SystemExit('Another game appeared; closing only the smoke-test process')
            if time.monotonic()-start >= 180:
                raise SystemExit('Smoke test timeout')
            time.sleep(1)
    finally:
        if process.poll() is None:
            process.terminate()
            try: process.wait(timeout=5)
            except subprocess.TimeoutExpired: process.kill();process.wait()
saves_after={str(p.relative_to(root/'userdata/SAVEDATA')):digest(p) for p in (root/'userdata/SAVEDATA').rglob('*') if p.is_file()}
log=(report/'smoke.log').read_text()
revision = next((game for game in ('ULUS10160 1.03', 'ULES00502 1.02')
                 if f'Game image: built-in {game} ' in log), None)
metadata = root/'game/bootstrap/metadata.json'
expected = json.loads(metadata.read_text())['game'] if metadata.is_file() else None
backend = next((line.partition(':')[2].strip() for line in log.splitlines()
                if line.startswith('GE backend active:')), None)
vulkan = re.search(r'^GE Vulkan: active=(\S+) frames=(\d+) draws=(\d+)', log, re.MULTILINE)
frames, draws = (int(vulkan[2]), int(vulkan[3])) if vulkan else (0, 0)
result={'exit_code':process.returncode,'seconds':round(time.monotonic()-start,2),
        'binary_sha256':digest(binary), 'game':revision, 'ge_backend':backend,
        'vulkan_frames':frames, 'vulkan_draws':draws,
        'settings_unchanged':settings_before==settings(),
        'saves_unchanged':saves_before==saves_after,
        'hd_manifest_entries':len(manifest_keys),
        'hd_enabled_config':hd_enabled,
        'hd_manifest_loaded':f'enabled entries={len(manifest_keys)} ' in log,
        'remaining_vcs_processes':games(),'stop_vblank':3600,'window':args.visible,'audible_audio':False,
        'without_eboot':args.without_eboot,'builtin_image':revision is not None}
(report/'smoke.json').write_text(json.dumps(result,indent=2)+'\n')
print(json.dumps(result))
if not result['settings_unchanged'] or not result['saves_unchanged']:
    raise SystemExit('Settings or saves changed during the smoke test')
if process.returncode != 4 or 'VBlank diagnostic stop at 3600' not in log:
    raise SystemExit('Game did not reach the diagnostic stop')
if args.without_eboot and (not revision or (expected and revision != expected)):
    raise SystemExit(f'Unexpected built-in image: {revision}, expected {expected or "a supported revision"}')
if args.require_vulkan and (backend != 'Vulkan' or not vulkan or vulkan[1] != 'Vulkan' or not frames or not draws):
    raise SystemExit(f'Expected Vulkan rendering, active renderer: {backend}, frames: {frames}, draws: {draws}')
if hd_enabled and not result['hd_manifest_loaded']:
    raise SystemExit('Enabled HD pack did not load')
