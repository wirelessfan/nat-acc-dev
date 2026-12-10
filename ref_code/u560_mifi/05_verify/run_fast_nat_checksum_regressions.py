#!/usr/bin/env python3
"""Executable ARM32 Fast NAT incremental-checksum regressions (not hardware coverage).

Requires Python 3.9+, pyelftools, unicorn==2.1.4, and arm-none-eabi-gcc.
Setup outside repository:
  python -m venv --system-site-packages <temp-venv>
  <venv-python> -m pip install pyelftools unicorn==2.1.4
Run from any directory:
  <venv-python> <repo>/tools/tests/run_fast_nat_checksum_regressions.py
Compiler discovery: --cc, PATH, then tools/gnu_gcc/arm_gcc/mingw/bin.
All generated C/ELF files live in an automatically removed temporary directory.

Reads the actual production helpers and u560_fast_nat_rewrite_frame() afresh
from Platform/Network/lwip/port/u560_fast_nat_tx.c. The C harness recomputes
every checksum with an independent byte-wise reference implementation and
compares whole frames after the rewrite. Unicorn memory hooks prove the
rewrite never reads or writes the transport payload, which is the point of
the RFC 1624 word-delta update. Covers TCP and UDP, inbound/outbound, IP and
TCP option lengths, zero/odd/even payloads, TTL boundaries, UDP disabled
checksum, UDP negative zero, TCP zero checksum, translated and input
computed-zero vectors, identity/zero/all-ones NAT values, raw-endian NAT
stores, and frame alignments. The RFC 1624 worked example is asserted
directly against the production helpers. No driver, ownership, DMA,
concurrency, or hardware coverage.
"""
import argparse
import random
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

# Reusing extraction helpers must not create repository-local build artifacts.
sys.dont_write_bytecode = True
from run_tx_regressions import extract

ROOT = Path(__file__).resolve().parents[2]
PORT = ROOT / 'Platform/Network/lwip/port'
TX = PORT / 'u560_fast_nat_tx.c'

HELPER_VECTOR = r'''/* Direct RFC 1624 word-level vectors against the production helpers. */
int test_helper_vector(void)
{
    uint32_t sum;

    /* RFC 1624 section 3: HC = 0xdd2f, m = 0x5555, m' = 0x3285 -> HC' = 0x0000. */
    sum = u560_checksum_replace_word((uint32_t)(uint16_t)~0xdd2fU, 0x5555U, 0x3285U);
    CHECK(u560_checksum_finish(sum) == 0x0000U);

    /* Replacing a word with itself leaves the checksum unchanged. */
    sum = u560_checksum_replace_word((uint32_t)(uint16_t)~0x1234U, 0x1234U, 0x1234U);
    CHECK(u560_checksum_finish(sum) == 0x1234U);

    /* Chained replacements accumulate exactly like one expanded sum. */
    sum = (uint32_t)(uint16_t)~0xabcdU;
    sum = u560_checksum_replace_word(sum, 0x1111U, 0x2222U);
    sum = u560_checksum_replace_word(sum, 0x3333U, 0x4444U);
    CHECK(u560_checksum_finish(sum) == u560_checksum_finish(
              (uint32_t)(uint16_t)~0xabcdU + (uint16_t)~0x1111U + 0x2222U +
              (uint16_t)~0x3333U + 0x4444U));
    return 0;
}
'''


def production():
    types = ''.join(extract(path, name, 'typedef') for path, name in [
        (PORT / 'u560_fast_nat_priv.h', 'u560_fast_nat_dir_t'),
        (PORT / 'u560_fast_nat_priv.h', 'u560_fast_nat_tuple_t'),
        (ROOT / 'Platform/Network/nat/inc/nat.h', 'ipv4_nat_fast_entry_t'),
        (PORT / 'u560_fast_nat_priv.h', 'u560_fast_nat_route_t'),
        (PORT / 'include/u560_fast_nat.h', 'u560_fast_nat_stats_snapshot')])
    bodies = ''.join(extract(TX, name) for name in [
        'u560_load_be16', 'u560_store_be16', 'u560_store_u16_raw', 'u560_store_nat_ip4',
        'u560_checksum_replace_word', 'u560_checksum_finish',
        'u560_fast_nat_set_eth_addrs', 'u560_fast_nat_update_checksums',
        'u560_fast_nat_rewrite_frame'])
    return types, bodies


def cases():
    # case_config order: proto, dir, ihlen, thlen(TCP), plen, ttl, seed, mode, align, nmode.
    # mode: 0 normal, 1 UDP disabled checksum, 2 translated computed zero,
    # 3 input computed zero (TCP 0000 / UDP ffff). UDP modes 2/3 need plen >= 2.
    curated = [
        (6, 1, 20, 20, 0, 64, 1, 0, 0, 0), (6, 2, 20, 20, 0, 64, 2, 0, 0, 0),
        (6, 1, 20, 20, 1, 2, 3, 0, 1, 0), (6, 2, 20, 20, 3, 255, 4, 0, 3, 0),
        (6, 1, 60, 60, 1460, 64, 5, 0, 2, 0), (6, 2, 24, 32, 517, 63, 6, 0, 0, 0),
        (6, 1, 20, 20, 1460, 64, 7, 2, 0, 0), (6, 2, 20, 20, 100, 64, 8, 3, 0, 0),
        (6, 1, 20, 20, 0, 64, 9, 3, 2, 0), (6, 1, 40, 20, 10, 64, 10, 0, 0, 1),
        (6, 2, 20, 20, 10, 64, 11, 0, 0, 2), (6, 1, 20, 20, 10, 64, 12, 0, 0, 3),
        (6, 2, 20, 20, 10, 64, 13, 0, 1, 4), (6, 1, 20, 60, 7, 64, 14, 0, 3, 0),
        (17, 1, 20, 8, 0, 64, 15, 0, 0, 0), (17, 2, 20, 8, 0, 64, 16, 0, 0, 0),
        (17, 1, 20, 8, 1, 2, 17, 0, 1, 0), (17, 2, 20, 8, 3, 255, 18, 0, 3, 0),
        (17, 1, 60, 8, 1460, 64, 19, 0, 2, 0), (17, 1, 20, 8, 2, 64, 20, 1, 0, 0),
        (17, 2, 20, 8, 10, 64, 21, 1, 2, 0), (17, 1, 20, 8, 2, 64, 22, 2, 0, 0),
        (17, 2, 20, 8, 100, 64, 23, 2, 1, 0), (17, 1, 20, 8, 2, 64, 24, 3, 0, 0),
        (17, 2, 20, 8, 3, 64, 25, 3, 3, 0), (17, 1, 40, 8, 10, 64, 26, 0, 0, 1),
        (17, 2, 20, 8, 10, 64, 27, 0, 0, 2), (17, 1, 20, 8, 10, 64, 28, 0, 1, 3),
        (17, 2, 20, 8, 10, 64, 29, 0, 0, 4),
    ]
    result = [(f'curated/{i}', values) for i, values in enumerate(curated, 1)]

    rng = random.Random(0x5f1ea7c3)
    ihlens = list(range(20, 61, 4))
    thlens = list(range(20, 61, 4))
    plens = [0, 1, 2, 3, 4, 7, 17, 63, 64, 100, 511, 512, 513, 1000, 1400, 1460]
    for i in range(220):
        proto = rng.choice([6, 17])
        plen = rng.choice(plens)
        mode = rng.choice([0, 0, 2, 3] if proto == 6 else [0, 1, 2, 3])
        if (mode in (2, 3)) and (proto == 17) and (plen < 2):
            plen = rng.choice([p for p in plens if p >= 2])
        values = (proto, rng.choice([1, 2]), rng.choice(ihlens), rng.choice(thlens),
                  plen, rng.randint(2, 255), rng.randrange(1, 1 << 32), mode,
                  rng.randint(0, 3), rng.randint(0, 4))
        result.append((f'random/{i}', values))
    return result


def main():
    from elftools.elf.elffile import ELFFile
    from unicorn import (Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE,
                         UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE)
    from unicorn.arm_const import (UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC,
                                   UC_ARM_REG_R0)

    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--cc', help='arm-none-eabi-gcc executable')
    args = parser.parse_args()
    cc = args.cc or shutil.which('arm-none-eabi-gcc')
    cc = cc or str(ROOT / 'tools/gnu_gcc/arm_gcc/mingw/bin/arm-none-eabi-gcc.exe')

    types, bodies = production()
    source = Path(__file__).with_name('fast_nat_checksum_regressions.c')
    with tempfile.TemporaryDirectory(prefix='u560-fastnat-cksum-') as directory:
        tmp = Path(directory)
        (tmp / 'production_types.h').write_text(types, encoding='utf-8')
        (tmp / 'production.c').write_text(bodies, encoding='utf-8')
        (tmp / 'helper_vector.c').write_text(HELPER_VECTOR, encoding='utf-8')
        (tmp / 'tests.c').write_text(
            f'#line 1 "{source.as_posix()}"\n' + source.read_text(encoding='utf-8'),
            encoding='utf-8')
        elf = tmp / 'tests.elf'
        subprocess.run([cc, '-mcpu=cortex-a7', '-marm', '-O0', '-g', '-std=c11', '-ffreestanding',
                        '-fno-builtin', '-fno-stack-protector', '-nostdlib', '-Wall', '-Wextra',
                        '-Werror', '-Wno-unused-parameter', '-I' + str(tmp),
                        str(tmp / 'tests.c'), '-Wl,-Ttext=0x10000', '-Wl,-e,test_prepare',
                        '-o', str(elf)], check=True)

        uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
        uc.mem_map(0x10000, 0x300000)
        with elf.open('rb') as stream:
            image = ELFFile(stream)
            for segment in image.iter_segments():
                if segment['p_type'] == 'PT_LOAD':
                    uc.mem_write(segment['p_vaddr'], segment.data())
            symbols = {s.name: s['st_value']
                       for s in image.get_section_by_name('.symtab').iter_symbols()}
        sentinel = 0x300000
        uc.hook_add(UC_HOOK_CODE, lambda machine, addr, size, _: machine.emu_stop(),
                    begin=sentinel, end=sentinel)

        def call(function, label):
            uc.reg_write(UC_ARM_REG_SP, 0x2ff000)
            uc.reg_write(UC_ARM_REG_LR, sentinel)
            uc.emu_start(symbols[function], sentinel + 4, timeout=5_000_000, count=3_000_000)
            if uc.reg_read(UC_ARM_REG_PC) != sentinel:
                raise RuntimeError(f'{label}: instruction/time limit exceeded')
            line = uc.reg_read(UC_ARM_REG_R0)
            if line:
                raise AssertionError(f'{label}: {source.name}:{line}')

        call('test_helper_vector', 'helper-vector')

        total = 0
        for label, values in cases():
            uc.mem_write(symbols['case_config'], struct.pack('<10I', *values))
            call('test_prepare', label)
            payload_address = struct.unpack('<I', uc.mem_read(symbols['payload_address'], 4))[0]
            payload_length = struct.unpack('<I', uc.mem_read(symbols['payload_length'], 4))[0]
            violations = []
            handle = None
            if payload_length:
                def on_payload(machine, access, address, size, value, _):
                    violations.append((access, address))
                    return True
                handle = uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, on_payload,
                                      begin=payload_address,
                                      end=payload_address + payload_length - 1)
            try:
                call('test_rewrite', label)
            finally:
                if handle is not None:
                    uc.hook_del(handle)
            if violations:
                raise AssertionError(
                    f'{label}: rewrite accessed payload at ' +
                    ', '.join(hex(a) for _, a in violations[:4]))
            call('test_verify', label)
            total += 1
            print('PASS', label)
        checks = struct.unpack('<I', uc.mem_read(symbols['checks'], 4))[0]
        print(f'PASS: {total} ARM32 rewrite cases + 1 helper vector, {checks} assertions; '
              'independent full-recompute reference, payload untouched, NOT hardware coverage')


if __name__ == '__main__':
    main()
