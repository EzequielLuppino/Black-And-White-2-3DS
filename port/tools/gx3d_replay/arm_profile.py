#!/usr/bin/env python3
import os
"""ARM instruction profile of the geometry engine (gx3d_replay's bare build).

    arm_profile.py ELF gxrec.bin [--records N] [--top K]

Runs replay_entry in Unicorn (an ARM1176 with VFP, as the 3DS's ARM11) over the
recording's first N records (default all), counting every executed instruction
by function. The emulator charges guest time by instructions, so the counts
are the engine's cost there, function by function. Needs unicorn and
pyelftools.
"""
import argparse
import bisect
import struct
import sys
from collections import Counter

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_BLOCK, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UcError
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_LR,
                               UC_ARM_REG_SP, UC_ARM_REG_PC, UC_ARM_REG_C1_C0_2, UC_ARM_REG_FPEXC,
                               UC_CPU_ARM_1176)

REC_BASE = 0x20000000
STACK_TOP = 0x1F000000
STACK_SIZE = 4 << 20
SENTINEL = 0x1E000000


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("elf")
    ap.add_argument("rec")
    ap.add_argument("--records", type=int, default=0)
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--loops", type=int, default=1)
    ap.add_argument("--threaded", action="store_true")
    ap.add_argument("--stage-b", dest="stage_b", action="store_true")
    ap.add_argument("--entry", default="replay_entry", help="the function to run (r0: the file's address)")
    ap.add_argument("--r1", type=int, default=None, help="r1 instead of the recording's length")
    ap.add_argument("--r2", type=int, default=None, help="r2 instead of --loops")
    ap.add_argument("--r3", type=int, default=None, help="r3, the entry's fourth argument")
    ap.add_argument("--per", type=int, default=0, help="divide by this instead of the return value")
    ap.add_argument("--blocks", type=int, default=0, help="also the N hottest blocks, with source lines")
    ap.add_argument("--callers", default="", help="comma list of functions: count their calls (and bytes, r2) by caller")
    ap.add_argument("--cache", action="store_true",
                    help="also an L1 data cache as the Old 3DS's ARM11 (16 KB, 4 ways, 32-byte lines, LRU; reads "
                         "allocate, writes don't), its misses by function")
    a = ap.parse_args()

    rec = open(a.rec, "rb").read()
    words = len(rec) // 4
    if a.records and a.entry == "replay_entry":
        # cut after N records (the header is 2 + 40 words)
        i, n = 2 + 0xA0 // 4, 0
        while i + 2 <= words and n < a.records:
            i += 2 + struct.unpack_from("<I", rec, (i + 1) * 4)[0]
            n += 1
        words = i
        rec = rec[:words * 4]

    uc = Uc(UC_ARCH_ARM, UC_MODE_ARM, UC_CPU_ARM_1176)
    elf = ELFFile(open(a.elf, "rb"))
    for seg in elf.iter_segments():
        if seg["p_type"] != "PT_LOAD" or seg["p_memsz"] == 0:
            continue
        start = seg["p_vaddr"] & ~0xFFF
        end = (seg["p_vaddr"] + seg["p_memsz"] + 0xFFF) & ~0xFFF
        uc.mem_map(start, end - start)
        uc.mem_write(seg["p_vaddr"], seg.data())
    syms = []
    for sec in elf.iter_sections():
        if sec.name == ".symtab":
            for s in sec.iter_symbols():
                if s["st_info"]["type"] == "STT_FUNC" and s["st_value"]:
                    syms.append((s["st_value"] & ~1, s["st_size"], s.name))
    syms.sort()
    addrs = [s[0] for s in syms]
    entry = [s for s in syms if s[2] == a.entry][0][0]

    uc.mem_map(REC_BASE, (len(rec) + 0xFFFF) & ~0xFFFF)
    uc.mem_write(REC_BASE, rec)
    uc.mem_map(STACK_TOP - STACK_SIZE, STACK_SIZE)
    uc.mem_map(SENTINEL, 0x1000)
    # VFP on: CP10/CP11 full access, FPEXC.EN
    uc.reg_write(UC_ARM_REG_C1_C0_2, uc.reg_read(UC_ARM_REG_C1_C0_2) | (0xF << 20))
    uc.reg_write(UC_ARM_REG_FPEXC, 0x40000000)

    blocks = Counter()
    watch = {}
    for name in [n for n in a.callers.split(",") if n]:
        for s_ in syms:
            if s_[2] == name:
                watch[s_[0]] = name
    calls = Counter()
    nbytes = Counter()

    def fname(addr):
        k = bisect.bisect_right(addrs, addr) - 1
        return syms[k][2] if k >= 0 else "?"

    def on_block(uc_, address, size, user):
        blocks[(address, size)] += 1
        if address in watch:
            caller = fname(uc_.reg_read(UC_ARM_REG_LR))
            calls[(watch[address], caller)] += 1
            nbytes[(watch[address], caller)] += uc_.reg_read(UC_ARM_REG_R2)

    cur = [0]
    rmiss = Counter()
    wmiss = Counter()
    nacc = [0]
    wlines = Counter()   # write misses that start another line (the write buffer merges a line's stores)
    lastw = [-1]
    if a.cache:
        SETS = 128
        tags = [[] for _ in range(SETS)]   # (most recent last)

        def on_block(uc_, address, size, user, _ob=on_block):
            cur[0] = address
            _ob(uc_, address, size, user)

        def on_mem(uc_, access, address, size, value, user):
            nacc[0] += 1
            line = address >> 5
            st = tags[line & (SETS - 1)]
            if line in st:
                if st[-1] != line:
                    st.remove(line)
                    st.append(line)
                return
            if access == 16:   # UC_MEM_READ
                rmiss[cur[0]] += 1
                st.append(line)
                if len(st) > 4:
                    del st[0]
            else:
                wmiss[cur[0]] += 1
                if line != lastw[0]:
                    wlines[cur[0]] += 1
                    lastw[0] = line
        uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, on_mem, begin=0x100000, end=0x1FFFFFFF)
    uc.hook_add(UC_HOOK_BLOCK, on_block)
    uc.reg_write(UC_ARM_REG_R0, REC_BASE)
    uc.reg_write(UC_ARM_REG_R1, words if a.r1 is None else a.r1)
    uc.reg_write(UC_ARM_REG_R2, a.loops if a.r2 is None else a.r2)
    uc.reg_write(UC_ARM_REG_R3, (2 if a.stage_b else 1) if a.threaded else 0)
    if a.r3 is not None:
        uc.reg_write(UC_ARM_REG_R3, a.r3)
    uc.reg_write(UC_ARM_REG_LR, SENTINEL)
    uc.reg_write(UC_ARM_REG_SP, STACK_TOP - 64)
    try:
        uc.emu_start(entry, SENTINEL)
    except UcError as e:
        print("stopped:", e, "pc %08x" % uc.reg_read(UC_ARM_REG_PC), file=sys.stderr)
    scenes = uc.reg_read(UC_ARM_REG_R0)

    byfunc = Counter()
    total = 0
    for (addr, size), n in blocks.items():
        k = bisect.bisect_right(addrs, addr) - 1
        name = syms[k][2] if k >= 0 and addr < syms[k][0] + max(syms[k][1], 4) else "?%08x" % addr
        ins = size // 4
        byfunc[name] += ins * n
        total += ins * n
    per = a.per if a.per else max(scenes, 1)
    print("%d scenes, %.2f M instructions a scene (%.1f ms a scene at 268 MHz, one a cycle)"
          % (scenes, total / per / 1e6, total / per / 268111.856))
    for name, n in byfunc.most_common(a.top):
        print("%6.2f%% %9.0f/scene  %s" % (100.0 * n / total, n / per, name))
    if a.cache:
        rf, wf = Counter(), Counter()
        for addr, n in rmiss.items():
            rf[fname(addr)] += n
        for addr, n in wmiss.items():
            wf[fname(addr)] += n
        tr, tw = sum(rf.values()), sum(wf.values())
        print("L1D: %.0f accesses, %.0f read misses, %.0f write misses a scene (%.0f of them starting another line)"
              % (nacc[0] / per, tr / per, tw / per, sum(wlines.values()) / per))
        for name, n in rf.most_common(a.top):
            print("  read misses %8.0f/scene  write misses %8.0f/scene  %s" % (n / per, wf[name] / per, name))
        print("by write misses:")
        for name, n in wf.most_common(a.top):
            print("  write misses %8.0f/scene  read misses %8.0f/scene  %s" % (n / per, rf[name] / per, name))
    if a.blocks:
        import subprocess
        hot = sorted(((n * (sz // 4), ad, sz) for (ad, sz), n in blocks.items()), reverse=True)[:a.blocks]
        a2l = subprocess.run([os.path.join(os.environ.get("DEVKITARM", "/opt/devkitpro/devkitARM"), "bin/arm-none-eabi-addr2line"),
                              "-f", "-i", "-e", a.elf] + ["%x" % h[1] for h in hot],
                             capture_output=True, text=True).stdout
        # one address can give several lines (inlined): take the first pair
        print("hot blocks:")
        for (n, ad, sz) in hot:
            out = subprocess.run([os.path.join(os.environ.get("DEVKITARM", "/opt/devkitpro/devkitARM"), "bin/arm-none-eabi-addr2line"),
                                  "-f", "-i", "-e", a.elf, "%x" % ad], capture_output=True, text=True).stdout.split("\n")
            where = " <- ".join("%s %s" % (out[k], out[k + 1].split("/")[-1]) for k in range(0, len(out) - 1, 2))
            print("%9.0f/scene %08x +%d  %s" % (n / per, ad, sz // 4, where[:150]))
    for (callee, caller), n in calls.most_common(30):
        print("call %-22s from %-40s %8.0f/scene, r2 %10.0f/scene" % (callee, caller, n / per, nbytes[(callee, caller)] / per))


if __name__ == "__main__":
    main()
