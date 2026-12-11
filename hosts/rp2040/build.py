"""Build RP2040 host PC tools (hostlist_gen, sim_rp2040), generate hostlist.txt,
and optionally build the real RP2040 .uf2 firmware when Pico SDK + ARM GCC are installed.

Usage:
    python build.py                  # build hostlist_gen + sim_rp2040 and regenerate hostlist.txt
    python build.py --uf2            # also build build/sofia-rp2040.uf2 via Pico SDK CMake
    python build.py --uf2 --board pico_w
"""
import glob
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
FW_DIR = os.path.join(HERE, 'firmware')
BUILD_DIR = os.path.join(HERE, 'build')
SOFIA_2C = os.path.abspath(os.path.join(HERE, '..', '..', '..', 'sofia-script', '2-c'))
CC = os.environ.get('CC', 'gcc')
EXE = '.exe' if os.name == 'nt' else ''

COMMON_FLAGS = ['-std=c11', '-Wall', '-Wextra', '-O1', '-g',
                f'-I{FW_DIR}', f'-I{os.path.join(SOFIA_2C, "include")}']

MCU_PROFILE_DEFS = [
    '-DSF_NO_OS=1',
    '-DSF_NO_FILE=1',
    '-DSF_NO_JSON=0',
    '-DSF_STOPCHECK=1',
    '-DSF_GC_FIRST=16384',
    '-DSF_MAX_DEPTH=128',
    '-DSF_MAX_CCALLS=32',
    '-DSF_JSON_DEPTH=32',
    '-include', os.path.join(FW_DIR, 'rp_seed.h'),
]


def run(cmd, cwd=HERE):
    print('+', ' '.join(cmd), flush=True)
    r = subprocess.run(cmd, cwd=cwd)
    if r.returncode != 0:
        sys.exit(r.returncode)


def build_pc_tools(out_dir=BUILD_DIR, regen_hostlist=True):
    os.makedirs(out_dir, exist_ok=True)
    sofia_src = sorted(glob.glob(os.path.join(SOFIA_2C, 'src', '*.c')))

    if regen_hostlist:
        # 1. hostlist_gen (links rp_regs.h + sofia-script/2-c)
        os.makedirs(BUILD_DIR, exist_ok=True)
        hl_exe = os.path.join(BUILD_DIR, 'hostlist_gen' + EXE)
        run([CC] + COMMON_FLAGS + [
            os.path.join(FW_DIR, 'hostlist_gen.c'),
            os.path.join(FW_DIR, 'rp_crc.c'),
        ] + sofia_src + ['-o', hl_exe, '-lm'])

        # Generate hostlist.txt right next to rp2040.py
        hl_txt = os.path.join(HERE, 'hostlist.txt')
        run([hl_exe, hl_txt])

    # 2. sim_rp2040 (links exact firmware modules + MCU profile Sofia VM)
    sim_exe = os.path.join(out_dir, 'sim_rp2040' + EXE)
    fw_core = [
        os.path.join(FW_DIR, 'sim_rp2040.c'),
        os.path.join(FW_DIR, 'rp_alloc.c'),
        os.path.join(FW_DIR, 'rp_crc.c'),
        os.path.join(FW_DIR, 'rp_flash.c'),
        os.path.join(FW_DIR, 'rp_proto.c'),
        os.path.join(FW_DIR, 'rp_host.c'),
    ]
    extra_libs = ['-lm'] if os.name == 'nt' else ['-lm', '-lpthread']
    run([CC] + COMMON_FLAGS + MCU_PROFILE_DEFS + fw_core + sofia_src + ['-o', sim_exe] + extra_libs)
    print(f'Built PC tools: {sim_exe}', flush=True)


def build_uf2(board='pico'):
    sdk = os.environ.get('PICO_SDK_PATH', '')
    arm_gcc = shutil.which('arm-none-eabi-gcc')
    cmake = shutil.which('cmake')
    if not sdk or not os.path.isdir(sdk):
        print('ERROR: PICO_SDK_PATH is not set or does not exist.', file=sys.stderr)
        print('  Install Raspberry Pi Pico SDK and set PICO_SDK_PATH, e.g.:', file=sys.stderr)
        print('  git clone --recurse-submodules https://github.com/raspberrypi/pico-sdk.git C:\\pico-sdk', file=sys.stderr)
        sys.exit(2)
    if not arm_gcc:
        print('ERROR: arm-none-eabi-gcc not found in PATH.', file=sys.stderr)
        print('  Install Arm GNU Toolchain (arm-none-eabi) and add its bin/ to PATH.', file=sys.stderr)
        sys.exit(2)
    if not cmake:
        print('ERROR: cmake not found in PATH.', file=sys.stderr)
        sys.exit(2)

    uf2_build = os.path.join(BUILD_DIR, f'uf2-{board}')
    os.makedirs(uf2_build, exist_ok=True)
    gen = ['-G', 'Ninja'] if shutil.which('ninja') else []
    run([cmake] + gen + [
        '-S', FW_DIR,
        '-B', uf2_build,
        f'-DPICO_BOARD={board}',
        f'-DSOFIA_2C_DIR={SOFIA_2C}',
    ])
    run([cmake, '--build', uf2_build])

    src_uf2 = os.path.join(uf2_build, 'sofia_rp2040.uf2')
    dst_uf2 = os.path.join(BUILD_DIR, 'sofia-rp2040.uf2')
    if not os.path.isfile(src_uf2):
        print(f'ERROR: expected UF2 not found at {src_uf2}', file=sys.stderr)
        sys.exit(1)

    # Verify ELF flash image size does not overlap Slot A (1.5 MB = 1,572,864 bytes)
    src_bin = os.path.join(uf2_build, 'sofia_rp2040.bin')
    if os.path.isfile(src_bin):
        bin_sz = os.path.getsize(src_bin)
        slot_a = 2 * 1024 * 1024 - 512 * 1024
        print(f'Firmware binary size: {bin_sz:,} bytes (Slot A starts at {slot_a:,} bytes)', flush=True)
        if bin_sz >= slot_a:
            print('ERROR: firmware image overlaps Flash Slot A!', file=sys.stderr)
            sys.exit(1)

    shutil.copy2(src_uf2, dst_uf2)
    print(f'Built UF2 firmware: {dst_uf2}', flush=True)


def main(argv):
    do_uf2 = '--uf2' in argv
    board = 'pico'
    if '--board' in argv:
        idx = argv.index('--board')
        if idx + 1 < len(argv):
            board = argv[idx + 1]
    out_dir = None
    if '--out' in argv:
        idx = argv.index('--out')
        if idx + 1 < len(argv):
            out_dir = os.path.abspath(argv[idx + 1])

    if out_dir:
        build_pc_tools(out_dir=out_dir, regen_hostlist=False)
        if do_uf2:
            build_uf2(board=board)
        src_uf2 = os.path.join(BUILD_DIR, 'sofia-rp2040.uf2')
        if not os.path.isfile(src_uf2):
            print(f'ERROR: pre-built UF2 not found at {src_uf2}; run `python build.py --uf2` first', file=sys.stderr)
            sys.exit(1)
        shutil.copy2(src_uf2, os.path.join(out_dir, 'sofia-rp2040.uf2'))
        print(f'Staged release artifacts in {out_dir}', flush=True)
        return

    build_pc_tools()
    if do_uf2:
        build_uf2(board=board)


if __name__ == '__main__':
    main(sys.argv[1:])
