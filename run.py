#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Prepares an Uncharted executable of the Nathan Drake Collection and starts bb-probe.exe.

BB_GAME_DIR   the game folder (CUSA02343, CUSA02320, ...; the one with eboot.bin)
BB_GAME_DIR_U1 / _U2 / _U3   optional: the folder of a game that was dumped on its own; used for
              that game instead of BB_GAME_DIR (its executable may be that folder's eboot.bin)
BB_EXE        u1 / u2 / u3 or an executable name (default u1: eboot.bin, the collection menu)
BB_USER_DIR   saves and shader caches (default user/ beside this script)
BB_SKIP_COLLECTION_MENU=1  u1 starts at Drake's Fortune's title, not the collection menu
Extra arguments go to bb-probe. When the game starts another executable of the collection
(sceSystemServiceLoadExec), that one is prepared and started in its place.
The player's options come from bbport.ini (BB_CONFIG; scripts/port_options.py): each start of the game they
are turned into the BB_* variables the game reads. A variable that is already set when this script starts wins
(tests, the launcher's Environment field). The in-game menu's "Apply and restart" ends the game with
RESTART_EXIT: the game is started again here, with the options as bbport.ini has them now.
"""
import ctypes
import hashlib
import os
from pathlib import Path
import subprocess
import sys


class _QuietStream:
    """stdout/stderr that never fail: started without a usable console (the launcher, Steam, a game switch
    from the collection menu), a print raised OSError [Errno 22] and the game switch stopped (upstream #830).
    clean: what is written goes through privacy.clean first (set once our output is known to be a pipe or a file)."""

    def __init__(self, stream):
        self.stream = stream
        self.clean = None

    def write(self, text):
        try:
            if self.clean:
                text = self.clean(text)
            return self.stream.write(text) if self.stream else len(text)
        except (OSError, ValueError):
            return len(text)

    def flush(self):
        try:
            if self.stream:
                self.stream.flush()
        except (OSError, ValueError):
            pass

    def __getattr__(self, name):
        return getattr(self.stream, name)

    def __bool__(self):
        return bool(self.stream)


# No stream at all (pythonw): left as None, which print() already skips and main()'s `if stream:` checks.
sys.stdout = _QuietStream(sys.stdout) if sys.stdout else sys.stdout
sys.stderr = _QuietStream(sys.stderr) if sys.stderr else sys.stderr

PORT = Path(__file__).resolve().parent
sys.path.insert(0, str(PORT / 'scripts'))
import cheats
import port_options
import privacy
from prepare import collection_folder
EXECUTABLES = {'u1': 'eboot.bin', 'u2': 'big2-ps4_Shipping.elf', 'u3': 'big3-ps4_Shipping.elf'}
DATA_CHECKS = {'big2-ps4_Shipping.elf': 'u2data/build/main/pak22_ps4.txt',
               'big3-ps4_Shipping.elf': 'u3data/build/main/pak23_ps4.txt'}
LOADEXEC_EXIT = 101  # runtime_services.c: the game asked for another executable
RESTART_EXIT = 102   # probe.c runtime_restart: the in-game menu's "Apply and restart" (and loading another save)
# A start straight into play (docs/START.md, docs/BENCHMARK.md): for the first start only.
START_INTO_PLAY = ('BB_START_CHECKPOINT', 'BB_START_CONTINUE', 'BB_BENCHMARK')


def output_cleaned():
    """Our output goes to a pipe or a file (the launchers read it; it ends up in last_run.log, which players post):
    then everything printed here, by the scripts and by the game goes through privacy.clean (the Windows user name
    and the home folder out). A console gets it as it is."""
    try:
        return bool(sys.stdout) and not sys.stdout.isatty()
    except (OSError, ValueError):
        return False


def run_child(command, **options):
    """subprocess.run(command, **options).returncode for the scripts and the game. With output_cleaned(), the child's
    output comes through a pipe to here, cleaned line by line, its stderr joined to its stdout as the launchers
    have them (one handle for both); lines that cannot be written (a launcher that stopped reading) are dropped,
    so the child never stops on a full pipe."""
    if not output_cleaned():
        return subprocess.run(command, **options).returncode
    join = not (sys.stderr and sys.stderr.isatty())
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT if join else None, **options)
    out = getattr(sys.stdout, 'buffer', None)
    with process.stdout:
        for raw in iter(process.stdout.readline, b''):
            try:
                sys.stdout.flush()   # (what was printed here first stays first)
                out.write(privacy.clean_bytes(raw))
                out.flush()
            except (OSError, ValueError, AttributeError):
                pass
    return process.wait()


def fail(message):
    print(message, file=sys.stderr)
    sys.exit(1)


def no_console():
    """Started without a console (the launcher): console programs must not open their own."""
    return 0 if ctypes.windll.kernel32.GetConsoleWindow() else subprocess.CREATE_NO_WINDOW


def run_script(name, *args):
    # Inside the packaged executable (PyInstaller) the executable runs scripts itself.
    script = ['--script'] if getattr(sys, 'frozen', False) else []
    command = [sys.executable, *script, str(PORT / 'scripts' / name), *map(str, args)]
    # stdin given: the output handles are passed explicitly (a windowed child would get none).
    code = run_child(command, stdin=subprocess.DEVNULL, creationflags=no_console())
    if code:
        sys.exit(code)


def find_executable(name):
    """bin/ (packaged), else out/ (built with build.sh)."""
    for candidate in (PORT / 'bin' / name, PORT / 'out' / name):
        if candidate.is_file():
            return candidate
    return None


def executable_name(value):
    return EXECUTABLES.get(value.lower(), value) if value else EXECUTABLES['u1']


def locate(env, name):
    """(folder, executable file) for one of the collection's executables. A game dumped on its own
    (BB_GAME_DIR_U1/U2/U3) comes from its folder, where the game may be that folder's eboot.bin."""
    key = next((k for k, v in EXECUTABLES.items() if v == name), '')
    own = env.get(f'BB_GAME_DIR_{key.upper()}', '') if key else ''
    folder = own or env.get('BB_GAME_DIR', '')
    if not folder:
        return None, name
    folder = Path(folder)
    # Not in a collection folder: there eboot.bin is Uncharted 1, and an incomplete dump without
    # big2/big3 started Uncharted 1 on half its files (a player's log, 2026-11-01).
    if own and not (folder / name).is_file() and (folder / 'eboot.bin').is_file() \
            and not collection_folder(folder):
        name = 'eboot.bin'
    return folder, name


def game_cheats(enabled, exe):
    """BB_CHEATS ("u1:health,u2:ammo") reduced to the running executable's own entries ("health")."""
    key = next((k for k, name in EXECUTABLES.items() if name == exe), None)
    return ','.join(c.split(':', 1)[1] for c in enabled.split(',') if key and c.startswith(f'{key}:'))


def prepare_stamp(game, exe):
    """What the files in out/ are made from, as source.txt holds it: the executable's path and the hash of the scripts
    that make them. A path alone matched files a newer release made (out/ stays through a version switch, and a switch
    back brings scripts older than them), and an interrupted run left the earlier run's source.txt in place."""
    scripts = hashlib.sha256()
    for script in sorted((PORT / 'scripts').glob('*.py')):
        scripts.update(script.name.encode('utf-8') + b'\0' + script.read_bytes() + b'\0')
    return f'{game / exe}\nscripts {scripts.hexdigest()}\n'


def prepare(game, exe, out):
    """boot-linked.bin for one executable, kept until the executable or the scripts change. source.txt is written
    last and removed before a new run: files from a run that was stopped (Stop, a crash, a power cut) are never used.
    (link_modules.py also writes boot-linked.bin under a temporary name and renames it once it is on disk.)"""
    out.mkdir(parents=True, exist_ok=True)
    linked = out / 'boot-linked.bin'
    stamp, source = out / 'source.txt', prepare_stamp(game, exe)
    sources = [game / exe, *(PORT / 'scripts').glob('*.py'), *(PORT / 'patches').glob('redzone.json'),
               *(game / 'sce_module').glob('*.prx')]
    try:
        current = stamp.read_text(encoding='utf-8', errors='replace') == source
    except OSError:
        current = False
    if current and linked.is_file() and all(linked.stat().st_mtime >= s.stat().st_mtime for s in sources):
        return
    print(f'Preparing {exe} ...')
    stamp.unlink(missing_ok=True)
    run_script('prepare.py', game, '--out', out, '--exe', exe)
    run_script('link_modules.py', game, '--out', out, '--exe', exe)
    temp = out / 'source.txt.tmp'
    with open(temp, 'w', encoding='utf-8') as f:
        f.write(source)
        f.flush()
        os.fsync(f.fileno())
    os.replace(temp, stamp)


def isa_rewrite_args(probe, out):
    """['--isa-rewrite', table] when this CPU lacks instructions the game uses (Intel Sandy and Ivy Bridge:
    BMI1, MOVBE, LZCNT, F16C), else []. bb-probe rewrites those instructions at load time from a table of
    their places (scripts/isa_rewrite.py, needs the Python package iced-x86). BB_FORCE_LEGACY_CPU=1
    does it on any CPU (tests)."""
    check = subprocess.run([str(probe), '--cpu-features'], stdin=subprocess.DEVNULL, capture_output=True,
                           text=True, errors='replace', creationflags=no_console())
    if check.returncode:   # AVX, SSE4.2 or POPCNT missing: bb-probe has shown why
        sys.stderr.write(check.stderr)
        sys.exit(check.returncode)
    missing = check.stdout.strip()
    if not missing.startswith('CPU: missing'):
        return []
    print(f"{missing}; the game's instructions of those sets are rewritten at load time", flush=True)
    table, linked = out / 'isa-rewrite.bin', out / 'boot-linked.bin'
    if not table.is_file() or table.stat().st_mtime < max(linked.stat().st_mtime, (PORT / 'scripts' / 'isa_rewrite.py').stat().st_mtime):
        try:
            run_script('isa_rewrite.py', linked, '--out', out)
        except SystemExit:
            if missing == 'CPU: missing MOVBE' and not os.environ.get('BB_FORCE_LEGACY_CPU'):
                return []   # AMD FX without iced-x86: bb-probe emulates its MOVBE in the fault handler, as before
            fail(f'{missing}\nThe game needs its instructions rewritten for this processor, which needs the Python '
                 'package iced-x86 (pip install iced-x86) in the Python that runs this script.')
    return ['--isa-rewrite', table]


# Render target memory the games need per extra 1080p worth of pixels (measured; docs/resolution.md), and
# how much the GPU pool (2988 MiB, 3052 in Uncharted 3) can grow before its 32-bit size overflows 4 GiB.
RT_MIB_PER_1080P = 300
RT2_MIB_PER_1080P = 150
RT2_MAX_MIB = 256   # 4K needs about 250 more in the second heap
POOL_HEADROOM_MIB = 1000
TEX_HEAP_MIB = 1260


def game_res(env):
    """BB_GAME_RES=WxH: the game renders and displays at that size (runtime_display.c patches its
    display configuration). Its render target heaps grow with the pixel count: BB_GAME_RT_MB and
    BB_GAME_RT2_MB are the extra MiB of the two heaps, BB_GAME_FREE_MB the unreserved GPU memory
    given up to keep the pool below the 4 GiB the game's arena can address, BB_DMEM_MB the system
    direct memory (retail PS4: 5056 MiB) that holds the bigger pool. All can be set by hand."""
    value = env.get('BB_GAME_RES', '').lower().replace('×', 'x')
    try:
        width, height = (int(part) for part in value.split('x'))
    except ValueError:
        env.pop('BB_GAME_RES', None)
        return
    if not (640 <= width <= 7680 and 360 <= height <= 4320) or (width, height) == (1920, 1080):
        env.pop('BB_GAME_RES', None)
        return
    env['BB_GAME_RES'] = f'{width}x{height}'
    scale = max(0.0, width * height / (1920 * 1080) - 1)

    def grow(name, per_pixel_mib):
        if not env.get(name, '').lstrip('-').isdigit():
            env[name] = str(-(-int(scale * per_pixel_mib) // 64) * 64)   # the game wants its heaps in multiples of 2 MiB
        return int(env[name])
    if not env.get('BB_GAME_RT2_MB', '').lstrip('-').isdigit():
        env['BB_GAME_RT2_MB'] = str(min(RT2_MAX_MIB, -(-int(scale * RT2_MIB_PER_1080P) // 64) * 64))
    rt, rt2 = grow('BB_GAME_RT_MB', RT_MIB_PER_1080P), int(env['BB_GAME_RT2_MB'])
    if not env.get('BB_GAME_FREE_MB', '').isdigit():
        env['BB_GAME_FREE_MB'] = '0'   # the game's later 144 MiB allocation needs the unreserved remainder
    # Past the pool's headroom (4K) the render targets no longer fit the GPU pool (4 GiB): the texture heap
    # (1260 MiB) moves out of it into the game's other memory (BB_GAME_TEX_SYS=1, on by default then), or with
    # BB_GAME_TEX_SYS=0 gives up the rest of its size.
    over = max(0, -(-(rt + rt2 - int(env['BB_GAME_FREE_MB']) - POOL_HEADROOM_MIB) // 64) * 64)
    if env.get('BB_GAME_TEX_SYS') not in ('0', '1'):
        env['BB_GAME_TEX_SYS'] = '1' if over else '0'
    tex_sys = env['BB_GAME_TEX_SYS'] == '1'
    if not env.get('BB_GAME_TEX_MB', '').isdigit():
        env['BB_GAME_TEX_MB'] = '0' if tex_sys else str(over)
    # "Render To GPU" (512 MiB, outside the GPU pool) ran out at 4K when a movie started; raised above 1440p.
    if not env.get('BB_GAME_RGPU_MB', '').isdigit():
        env['BB_GAME_RGPU_MB'] = '256' if width * height > 2560 * 1440 else '0'
    # The movie player's four frame buffers (4 MiB each for 1920x1088): a movie frame is fitted into the game's
    # size, luma rows padded to 64, plus the picture info.
    if not env.get('BB_GAME_MOVIE_MB', '').isdigit():
        frame_bytes = (-(-width // 16) * 16) * (-(-height // 64) * 64) * 3 // 2 + 65536
        env['BB_GAME_MOVIE_MB'] = str(max(4, -(-frame_bytes // (2 << 20)) * 2))
    pool = rt + rt2 - int(env['BB_GAME_FREE_MB']) - int(env['BB_GAME_TEX_MB'])
    extra = pool + int(env['BB_GAME_RGPU_MB'])
    if not env.get('BB_DMEM_MB') and extra > 0:
        env['BB_DMEM_MB'] = str(min(16384, 5056 + extra))
    print(f"Game resolution {width}x{height}: render target heaps +{rt} +{rt2} MiB, unreserved GPU memory -"
          f"{env['BB_GAME_FREE_MB']} MiB, texture heap -{env['BB_GAME_TEX_MB']} MiB"
          f"{' (out of the GPU pool)' if tex_sys else ''}, render-to-GPU heap "
          f"+{env['BB_GAME_RGPU_MB']} MiB, direct memory {env.get('BB_DMEM_MB', 5056)} MiB"
          + ('; above what the game can address (4 GiB GPU pool)'
             if pool - (TEX_HEAP_MIB if tex_sys else 0) > POOL_HEADROOM_MIB else ''), flush=True)


def adopt_saves_cache(old, new):
    """Up to 0.3.6.31 the shader cache lived in the saves folder (old); now it lives in the install (new). Copy what
    the install lacks from the saves folder once: the game folders (<title id>-<build>) and the shader locations
    (shader_locations_<title id>.txt). Without them the first start rebuilds every shader and, with no saved
    locations, may read all the game files (many minutes on a hard drive). The saves folder keeps its copy for
    older versions. Each folder is copied aside and renamed, so a cut copy is redone next time."""
    import shutil
    try:
        if not old.is_dir() or old.resolve() == new.resolve():
            return
        new.mkdir(parents=True, exist_ok=True)
        for item in sorted(old.iterdir()):
            target = new / item.name
            if target.exists():
                continue
            if item.is_dir() and '.' not in item.name:
                print(f'Shader cache: copying {item.name} from the saves folder ...', flush=True)
                partial = new / f'{item.name}.copying'
                shutil.rmtree(partial, ignore_errors=True)
                shutil.copytree(item, partial)
                partial.rename(target)
            elif item.is_file() and item.name.startswith('shader_locations_') and item.suffix == '.txt':
                shutil.copy2(item, target)
                print(f'Shader cache: copied {item.name} from the saves folder', flush=True)
    except OSError as error:
        print(f'Shader cache: could not copy from the saves folder ({error}); the shaders are built again',
              flush=True)


def main():
    args = sys.argv[1:]
    os.chdir(PORT)
    # Paths and titles can hold characters the console code page (GBK, ...) lacks: never fail on a print.
    # Pipes (the launcher reads them as UTF-8) get UTF-8; a real console keeps its own encoding.
    for stream in (sys.stdout, sys.stderr):
        if stream:
            stream.reconfigure(errors='replace', **({} if stream.isatty() else {'encoding': 'utf-8'}))
    # (a pipe or a file: last_run.log, which players post; the user name and home folder out)
    if output_cleaned():
        for stream in (sys.stdout, sys.stderr):
            if isinstance(stream, _QuietStream):
                stream.clean = privacy.clean
    env = os.environ
    # Game titles carry "™": the scripts must not fall back to the Windows code page.
    env['PYTHONUTF8'] = '1'
    env['PYTHONIOENCODING'] = 'utf-8'
    data = Path(env.get('BB_DATA_DIR', PORT))
    out_root = data / 'out'
    env.setdefault('BB_CONFIG', str(data / 'bbport.ini'))
    # Keyboard, mouse and controller bindings (the launcher's Controls page).
    env.setdefault('BB_INPUT_CONFIG', str(data / 'input.ini'))
    # The collection's renderer (all three games): the camera velocity pass of the motion blur
    # (its constants give the motion vectors), the compute pass after the scene is lit, before
    # the post-processing, where DLSS/FSR/TAA and frame generation take it, and the pass that
    # writes the finished picture before the UI (docs/upscaler.md).
    env.setdefault('BB_VELOCITY_PS', 'f4b18264')
    env.setdefault('BB_UPSCALE_BEFORE_CS', 'aec539f0')
    env.setdefault('BB_HUDLESS_PS', '484cdbf5')
    # Full-screen passes that rebuild positions from the jittered scene depth get the upscaler's
    # jitter too: U1's sun shadow pass (kj2223's fork; without it its shadows flickered), U1's
    # boat details and U3's London bar surfaces drawn against secondary scene depth (Alex,
    # upstream 0.3.12; they flickered too).
    env.setdefault('BB_JITTER_PS', 'f614041e,b2a42acf,1a08df2d')
    # Keep HTILE fast clears of retired depth images for Uncharted 1 only, unless the player chose.
    player_htile_keep = env.get('BB_HTILE_KEEP_CLEARS')
    if not env.get('BB_FSR411_DIR') and not (PORT / 'fsr4_411').is_dir() and (data / 'fsr4_411').is_dir():
        env['BB_FSR411_DIR'] = str(data / 'fsr4_411')

    probe = Path(env['BB_PROBE']) if env.get('BB_PROBE') else find_executable('bb-probe.exe')
    if not probe or not probe.is_file():
        fail('bb-probe.exe not found: build it with build.sh (MSYS2 CLANG64) or use a packaged build.')
    # Development builds run from the MSYS2 tree: its CLANG64 DLLs (SDL3, FFmpeg, ...). The package's own bb-probe keeps
    # its own beside it and never loads any from C:\msys64 (any account of the PC can make that folder).
    if probe.resolve().parent != (PORT / 'bin').resolve() and not (probe.parent / 'SDL3.dll').is_file():
        clang64 = Path(env.get('MSYS2_ROOT', r'C:\msys64')) / 'clang64' / 'bin'
        if clang64.is_dir():
            env['PATH'] = f'{clang64}{os.pathsep}{env.get("PATH", "")}'

    game_res(env)
    exe = executable_name(env.get('BB_EXE', ''))
    # A start straight into play (BB_START_CHECKPOINT, BB_START_CONTINUE) or a benchmark (BB_BENCHMARK, docs/START.md,
    # docs/BENCHMARK.md) of Uncharted 1 goes past the collection menu the game's own way, as the launcher's U1 card.
    if exe == EXECUTABLES['u1'] and any(env.get(name, '') not in ('', '0') for name in START_INTO_PLAY):
        env.setdefault('BB_SKIP_COLLECTION_MENU', '1')
    user_dir = Path(env.get('BB_USER_DIR', data / 'user')).resolve()
    user_dir.mkdir(parents=True, exist_ok=True)
    # GPU caches (shaders, pipelines) beside the saves; read before main(), so set here.
    env.setdefault('BB_GPU_USER_DIR', str(user_dir))
    # The shader cache stays beside this install even when the saves (BB_USER_DIR) are elsewhere: each version of the
    # port keeps its own (BB_GPU_CACHE_DIR overrides).
    if 'BB_GPU_CACHE_DIR' not in env:
        env['BB_GPU_CACHE_DIR'] = str((data / 'user' / 'cache').resolve())
        adopt_saves_cache(user_dir / 'cache', Path(env['BB_GPU_CACHE_DIR']))
    loadexec = out_root / 'loadexec.txt'
    env['BB_LOADEXEC_FILE'] = str(loadexec)
    guest_argv = None
    # The graphics card's memory when the launcher knows it (Render resolution: Automatic).
    vram = int(env['BB_GPU_VRAM_MIB']) if env.get('BB_GPU_VRAM_MIB', '').isdigit() else None
    # Aim and turret blur (the game reads a tiny render result, the focus depth, on the CPU): read back by the
    # runtime's default since Mevlock's 0.3.6 (BB_READBACK_SMALL, all three games).
    player_walk = env.get('BB_WALK_MIN')
    player_small = env.get('BB_READBACK_SMALL_BUFFERS')
    player_copy = env.get('BB_SCALAR_COPY64_SYNC')
    player_gate = env.get('BB_READBACK_SMALL_GATE')
    player_copy_eop = env.get('BB_COPY64_EOP_READBACK')
    while True:
        # The options as the store has them now (changed in the in-game menu since the last start), as the
        # variables the game reads. `env` itself never takes an option's variable: what is set there came from
        # outside and wins at every start.
        try:
            options = port_options.load(env['BB_CONFIG'])
        except port_options.StoreUnreadable as error:
            # (never the defaults instead: the game would start with them and save them over the player's options)
            fail(f'The settings could not be read: {error}. Close what holds the file and start again.')
        child, fixed = port_options.environment(env, options, PORT, vram)
        if fixed:
            print('Options fixed by the environment: ' + ', '.join(fixed), flush=True)
        # Custom build: the per-game defaults of the community build's fixes (launcher Fixes page; a variable set
        # from outside wins).
        # PS4 thread priorities: off for all three games by the runtime default since 0.3.11 (the job wait
        # fixes the 4-core crash they were for; U1 also stopped on job asserts with them on: #620, #594).
        # Walk key: Uncharted 1 ignores stick bytes within about 43 of the centre on each axis, so a walk
        # below 55% (or its diagonals) did not move Nathan (fork #13).
        if player_walk is None:
            if exe == EXECUTABLES['u1']:
                child['BB_WALK_MIN'] = '55'
            else:
                child.pop('BB_WALK_MIN', None)
        # Weapons need the small results the GPU writes (a few bytes the CPU reads back) to reach
        # guest memory: without it guns draw black and untextured (and, reported for U3, characters
        # sink into the ground: #601, #590). On for U2 and U3: the bytes land on the landing thread
        # once the GPU is done with them, so nothing waits (U3 Cartagena square: 60 FPS with and without).
        if player_small is None:
            child['BB_READBACK_SMALL_BUFFERS'] = '1' if exe in (EXECUTABLES['u2'], EXECUTABLES['u3']) else '0'
        # The mesh raycaster copies land in guest memory too (iSubMesh after checkpoints; U1 crashes
        # in the Customs House and cutscenes without it). On for U1 and U2: -9 to -16% at 110-130 FPS
        # in U1, so none at 60. Off in U3: it cost 94 -> 54 FPS in Cartagena square.
        if player_copy is None:
            copy_on = exe in (EXECUTABLES['u1'], EXECUTABLES['u2'])
            child['BB_SCALAR_COPY64_SYNC'] = '2' if copy_on else '0'
            child['BB_SCALAR_COPY64_DEFER'] = '1' if copy_on else '0'
        # Sinking characters in U3 (drakolordx7's community build; fork #4/#25, #622, #692, #751): with the
        # raycaster copies left on the GPU, the records the game reads stay stale. The 64-dword copy shader's
        # small results are read back before the next end-of-pipe fence (BB_COPY64_EOP_READBACK) and every
        # small compute result is gated on that fence (BB_READBACK_SMALL_GATE=1). U3 only.
        if player_gate is None:
            if exe == EXECUTABLES['u3']:
                child['BB_READBACK_SMALL_GATE'] = '1'
            else:
                child.pop('BB_READBACK_SMALL_GATE', None)
        if player_copy_eop is None:
            if exe == EXECUTABLES['u3']:
                child['BB_COPY64_EOP_READBACK'] = '1'
            else:
                child.pop('BB_COPY64_EOP_READBACK', None)
        # Chained end-of-shader labels (toggle2 8) and met display-label waits without a drain
        # (toggle2 16) were measured in U2 only: off for U1 and U3 until they are.
        if exe in (EXECUTABLES['u1'], EXECUTABLES['u3']):
            child.setdefault('BB_TOGGLE2', '24')
        game, file = locate(env, exe)
        if not game:
            fail('Set BB_GAME_DIR to the game folder (the one with eboot.bin).')
        if not (game / file).is_file():
            fail(f'No {file} in {game}: the game dump is incomplete (extract the game again) or the wrong folder '
                 'is chosen for this game.')
        # The level list Uncharted 2 and 3 read before their first frame (LevelMgr::CachePakFilenames, U2 0x569130):
        # without it U2 crashed reading address 0x10 at 0x569e27 (issue #59). BB_DATA_CHECK=0: no check.
        level_list = DATA_CHECKS.get(file)
        if level_list and env.get('BB_DATA_CHECK') != '0' and collection_folder(game):
            path = game / level_list
            if not path.is_file() or b'level-name' not in path.read_bytes():
                fail(f'No {level_list} in {game} (or it lists no levels): the game dump is incomplete or damaged; '
                     'extract the game again.')
        out = out_root / Path(exe).stem.split('-')[0]
        prepare(game, file, out)
        run_script('content_profile.py', game, '--out', out, '--sku', env.get('BB_CONTENT_SKU', 'full'))
        # The trophy set of this game (its texts in the console language, the icons) for the runtime.
        trophy_dir = out / 'trophy'
        key = next((k for k, v in EXECUTABLES.items() if v == exe), '')
        if key:
            language = child.get('BB_LANGUAGE', '1')
            run_script('trophies.py', game, '--out', trophy_dir, '--exe', key,
                       '--lang', language if language.isdigit() else '1',
                       *(['--own'] if env.get(f'BB_GAME_DIR_{key.upper()}') else []))
        child['BB_EXE'] = exe
        if player_htile_keep is None:
            child['BB_HTILE_KEEP_CLEARS'] = '1' if exe == EXECUTABLES['u1'] else '0'
        # (BB_CHEATS: every game's, "u1:health,u2:ammo"; the game gets its own)
        child['BB_CHEATS'] = game_cheats(child.get('BB_CHEATS', ''), exe)
        # Unlock all rewards (launcher Game page, BB_UNLOCK_REWARDS=1): every game, code patches + kept switches.
        enabled = [c for c in child['BB_CHEATS'].split(',') if c] + (['rewards'] if child.get('BB_UNLOCK_REWARDS') == '1'
                                                                       else [])
        # Extra quality (launcher Display): Uncharted 2 and 3's full-resolution textures and hi-res local shadow switches
        enabled += ((['fullres'] if child.get('BB_FULL_RES_TEXTURES') == '1' else []) +
                    (['hiresshadow'] if child.get('BB_HIRES_SHADOWS') == '1' else []) +
                    # Depth of field: Off everywhere
                    (['nodof'] if child.get('BB_DOF') == '0' and child.get('BB_DOF_ENGINE', '1') != '0' else []))
        # The table of this game's cheats, on or off (the in-game menu switches them while the game runs).
        cheat_table = cheats.build(game / exe, out, enabled)
        # Developer mode: where its debug text switch is (F7 turns the text on and off, runtime_pad.c).
        child['BB_DEV_TEXT_SWITCH'] = (cheats.dev_text_switch(game / exe)
                                       if {'devmode', 'devmode_quiet'} & set(enabled) else '')
        command = [str(probe), str(out / 'boot-linked.bin'), '--content-profile', str(out / 'content.bin'),
                   '--app0', str(game), '--user', str(user_dir), '--timeout', env.get('BB_TIMEOUT', '0')]
        command += isa_rewrite_args(probe, out)
        if cheat_table:
            command += ['--cheats', str(cheat_table)]
        if guest_argv:
            command += ['--guest-argv', str(guest_argv)]
        if key and (trophy_dir / 'trophies.txt').is_file():
            command += ['--trophies', str(trophy_dir)]
        loadexec.unlink(missing_ok=True)
        # No stdin: an inherited pipe (shells such as Git Bash) cost the game its console output.
        code = run_child([*command, *args], stdin=subprocess.DEVNULL, env=child, creationflags=no_console())
        # The start straight into play was this start's: a restart or another game of the collection starts the
        # normal way (a player who began a new game since is not taken back into the old save, another game does not
        # continue its own save unasked). The overlay's Load asks for its save itself (pending-load.txt).
        for name in START_INTO_PLAY:
            env.pop(name, None)
        if code == RESTART_EXIT:
            # The same game again (the process has ended: its GPU device and memory are free), with the options
            # read again at the top of the loop.
            print('Restarting the game', flush=True)
            continue
        if code != LOADEXEC_EXIT or not loadexec.is_file():
            return code
        lines = loadexec.read_text(encoding='utf-8', errors='replace').splitlines()
        target = Path(lines[0].replace('\\', '/')).name if lines else ''
        if not target:
            fail('The game asked for another executable without a name.')
        print(f'Switching to {target}')
        exe = target
        # Back from U2/U3 the collection menu shows again (the skip is for the first start).
        env.pop('BB_SKIP_COLLECTION_MENU', None)
        # The window of the game the player picked takes the focus (window.cpp).
        env['BB_RAISE_WINDOW'] = '1'
        # The arguments given to sceSystemServiceLoadExec are the whole argv, argv[0] included
        # (the collection menu passes "eboot.bin", "ispartofuccollection"). Put after the path, the
        # program name became U2's and U3's first argument, which they load as a level: a white
        # screen. Without arguments the path is argv[0].
        guest_argv = out_root / 'guest-argv.txt'
        guest_argv.write_text('\n'.join(lines[1:] or lines[:1]) + '\n', encoding='utf-8')


if __name__ == '__main__':
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
