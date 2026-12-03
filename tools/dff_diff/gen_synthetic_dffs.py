#!/usr/bin/env python3
"""Generate targeted hardware GX .dff (Dolphin FIFO v6) edge-case tests.

Each test exercises a specific Flipper/Hollywood GX hardware path using pure
hardware FIFO packets (BP/CP/XF/DRAW) and standard Dolphin v6 DFF layout so
both `aurora_dff_runner` and `dolphin-emu-nogui` (Vulkan & Software Renderer)
replay the exact same stream.
"""

from __future__ import annotations

import argparse
import math
import os
import struct
from dataclasses import dataclass, field
from pathlib import Path
from typing import List, Tuple

DFF_FILE_ID = 0x0D01F1F0
DFF_VERSION = 6
DFF_MIN_LOADER = 1
FLAG_IS_WII = 1

MEM1_SIZE = 24 * 1024 * 1024
MEM2_SIZE = 64 * 1024 * 1024
TEXMEM_SIZE = 1024 * 1024
FIFO_START = 0x01600000
FIFO_END = 0x01700000

MU_TEXTURE_MAP = 0x01
MU_XF_DATA = 0x02
MU_VERTEX_STREAM = 0x04
MU_TMEM = 0x08


@dataclass
class MemoryUpdate:
    fifo_position: int
    address: int
    data: bytes
    update_type: int


@dataclass
class Frame:
    fifo: bytearray = field(default_factory=bytearray)
    updates: List[MemoryUpdate] = field(default_factory=list)


class FifoBuilder:
    """Emit raw big-endian GameCube/Wii GX FIFO commands."""

    def __init__(self) -> None:
        self.buf = bytearray()

    @property
    def pos(self) -> int:
        return len(self.buf)

    def bp(self, reg: int, val: int) -> None:
        self.buf.append(0x61)
        self.buf.extend(struct.pack(">I", ((reg & 0xFF) << 24) | (val & 0xFFFFFF)))

    def cp(self, reg: int, val: int) -> None:
        self.buf.append(0x08)
        self.buf.append(reg & 0xFF)
        self.buf.extend(struct.pack(">I", val & 0xFFFFFFFF))

    def xf_u32(self, addr: int, values: List[int]) -> None:
        assert 1 <= len(values) <= 16
        self.buf.append(0x10)
        self.buf.extend(struct.pack(">HH", len(values) - 1, addr & 0xFFFF))
        for v in values:
            self.buf.extend(struct.pack(">I", v & 0xFFFFFFFF))

    def xf_f32(self, addr: int, values: List[float]) -> None:
        self.xf_u32(addr, [struct.unpack(">I", struct.pack(">f", float(v)))[0] for v in values])

    def draw_header(self, prim_cmd: int, count: int) -> None:
        self.buf.append(prim_cmd & 0xFF)
        self.buf.extend(struct.pack(">H", count & 0xFFFF))

    def f32(self, v: float) -> None:
        self.buf.extend(struct.pack(">f", float(v)))

    def u16(self, v: int) -> None:
        self.buf.extend(struct.pack(">H", v & 0xFFFF))

    def rgba8(self, r: int, g: int, b: int, a: int) -> None:
        self.buf.extend(bytes((r & 0xFF, g & 0xFF, b & 0xFF, a & 0xFF)))

    def pad32(self) -> None:
        rem = len(self.buf) & 31
        if rem:
            self.buf.extend(b"\x00" * (32 - rem))

    def copy_disp(self, clear: bool = True, clear_rgb: Tuple[int, int, int] = (0, 0, 0),
                  clear_a: int = 255, clear_z: int = 0xFFFFFF, xfb_phys: int = 0x01200000) -> None:
        r, g, b = clear_rgb
        self.bp(0x53, 0x595000)  # vertical copy filter [0, 0, 21, 22, 21, 0, 0]
        self.bp(0x54, 0x000015)
        self.bp(0x4E, 0x000100)  # yscale = 1.0 (256 / 256)
        self.bp(0x4F, ((clear_a & 0xFF) << 8) | (r & 0xFF))
        self.bp(0x50, ((g & 0xFF) << 8) | (b & 0xFF))
        self.bp(0x51, clear_z & 0xFFFFFF)
        self.bp(0x49, 0x000000)  # src top-left (0, 0)
        self.bp(0x4A, ((480 - 1) << 10) | (640 - 1))  # src w=640, h=480
        self.bp(0x4D, (640 * 2) >> 5)  # stride = 40 (640px * 2B YUYV / 32)
        self.bp(0x4B, (xfb_phys >> 5) & 0xFFFFFF)
        # BP 0x52: bit 14 = CopyDisp (0x4000), bit 11 = clear (0x0800), bits 0..1 = clamp top+bottom (3)
        cmd = 0x4003 | (0x0800 if clear else 0)
        self.bp(0x52, cmd)


def make_base_state() -> Tuple[List[int], List[int], List[int], List[int]]:
    """Build clean baseline BP/CP/XF state for 640x480 orthographic rendering."""
    bp = [0] * 256
    cp = [0] * 256
    xf_mem = [0] * 4096
    xf_regs = [0] * 88

    # BP defaults
    # GENMODE (0x00): bits 0..3 = numtexgens (0), bits 4..6 = numcolchans (1), bits 10..13 = numtevstages-1 (0)
    bp[0x00] = (1 << 4)
    # Scissor (0x20/0x21): bits 0..10 = Y (top/bottom), bits 12..22 = X (left/right), offset by +342
    bp[0x20] = (342 << 12) | 342
    bp[0x21] = ((342 + 640 - 1) << 12) | (342 + 480 - 1)
    bp[0x59] = (342 >> 1) | ((342 >> 1) << 10)  # scissor offset: x=(342>>1) bits 0..9, y=(342>>1) bits 10..19
    # RAS1_TREF0 (0x28): stage 0 [0..11] + stage 1 [12..23]; hw colorchan 0 = COLOR0A0, texmap=7, coord=7, enable=0
    tref_s0 = (0 << 7) | (0 << 6) | (7 << 3) | 7
    tref_s1 = (0 << 7) | (0 << 6) | (7 << 3) | 7
    bp[0x28] = tref_s0 | (tref_s1 << 12)
    bp[0x40] = 0x000000  # zmode: disabled
    bp[0x41] = 0x000018  # cmode0: color_update=1 (bit 3), alpha_update=1 (bit 4)
    bp[0x42] = 0x000000  # cmode1
    bp[0x43] = 0x000000  # pe_ctrl: RGB8_Z24, zcomp_before_tex=0
    bp[0x4E] = 0x000100  # dispCopyYScale = 1.0
    bp[0x4F] = 0x00FF00  # clear AR (a=255, r=0)
    bp[0x50] = 0x000000  # clear GB (g=0, b=0)
    bp[0x51] = 0xFFFFFF  # clear Z
    bp[0x53] = 0x595000  # copy filter
    bp[0x54] = 0x000015
    bp[0xF3] = (7 << 16) | (7 << 19)  # alpha compare: ALWAYS & ALWAYS
    bp[0xF6] = (0 << 0) | (1 << 2)    # KSEL0 (swap table 0 identity: R=0,G=1)
    bp[0xF7] = (2 << 0) | (3 << 2)    # KSEL1 (swap table 0 identity: B=2,A=3)
    bp[0xFE] = 0xFFFFFF  # BP mask

    # TEV stage 0 default: pass RASC / RASA (d = 10 for color, d = 5 for alpha, clamp=1)
    # color_env: seld=10 (RASC), selc=15 (ZERO), selb=15, sela=15, clamp=1 (bit 19)
    bp[0xC0] = (1 << 19) | (15 << 12) | (15 << 8) | (15 << 4) | 10
    # alpha_env: seld=5 (RASA), selc=7 (ZERO), selb=7, sela=7, clamp=1 (bit 19)
    bp[0xC1] = (1 << 19) | (7 << 13) | (7 << 10) | (7 << 7) | (5 << 4)

    # XF identity matrices at pnMtx[0] (0x000), GX_IDENTITY (0x0F0), GX_PTIDENTITY (0x5F4), nrm[0] (0x400)
    def put_mat3x4(base: int, rows: List[float]) -> None:
        for i, v in enumerate(rows):
            xf_mem[base + i] = struct.unpack("<I", struct.pack("<f", v))[0]

    ident = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0]
    put_mat3x4(0x000, ident)
    put_mat3x4(0x0F0, ident)
    put_mat3x4(0x5F4, ident)
    # Normal matrix 0 (3x3 identity)
    nrm_ident = [1, 0, 0, 0, 1, 0, 0, 0, 1]
    for i, v in enumerate(nrm_ident):
        xf_mem[0x400 + i] = struct.unpack("<I", struct.pack("<f", v))[0]

    # XF registers
    xf_regs[0x08] = 0x00000001  # INVERTEXSPEC: 1 color, 0 normals, 0 tex
    xf_regs[0x09] = 0x00000001  # NUMCHANS = 1
    xf_regs[0x0E] = 0x00000001  # COLOR0CNTRL: matsrc=VTX (1), light=0
    xf_regs[0x10] = 0x00000001  # ALPHA0CNTRL: matsrc=VTX (1), light=0
    xf_regs[0x12] = 0x00000000  # DUALTEX = 0
    xf_regs[0x18] = 0x00000000  # MATRIXINDEXA = 0
    xf_regs[0x19] = 0x00000000  # MATRIXINDEXB = 0

    def f2u(v: float) -> int:
        return struct.unpack("<I", struct.pack("<f", v))[0]

    # Viewport: 640x480, near=0, far=1 (with +342 screen offset)
    xf_regs[0x1A] = f2u(320.0)
    xf_regs[0x1B] = f2u(-240.0)
    xf_regs[0x1C] = f2u(16777215.0)
    xf_regs[0x1D] = f2u(342.0 + 320.0)
    xf_regs[0x1E] = f2u(342.0 + 240.0)
    xf_regs[0x1F] = f2u(16777215.0)

    # Orthographic projection mapping x=[0..640] -> [-1..1], y=[0..480] -> [1..-1], z=[0..-1] -> [-1..0]
    # GX_ORTHOGRAPHIC: proj[0]=2/(r-l), proj[1]=-(r+l)/(r-l), proj[2]=2/(t-b), proj[3]=-(t+b)/(t-b),
    #                  proj[4]=-1/(f-n), proj[5]=-f/(f-n)
    l, r, t, b, n, f = 0.0, 640.0, 0.0, 480.0, 0.0, 1.0
    xf_regs[0x20] = f2u(2.0 / (r - l))
    xf_regs[0x21] = f2u(-(r + l) / (r - l))
    xf_regs[0x22] = f2u(2.0 / (t - b))
    xf_regs[0x23] = f2u(-(t + b) / (t - b))
    xf_regs[0x24] = f2u(-1.0 / (f - n))
    xf_regs[0x25] = f2u(-f / (f - n))
    xf_regs[0x26] = 1  # GX_ORTHOGRAPHIC

    xf_regs[0x3F] = 0  # NUMTEX = 0
    for i in range(8):
        xf_regs[0x50 + i] = 61  # GX_PTIDENTITY

    # CP defaults: VCD_LO = POS direct (1 << 9) | CLR0 direct (1 << 13)
    cp[0x50] = (1 << 9) | (1 << 13)
    cp[0x60] = 0
    # VAT0_A: pos_cnt=1 (XYZ), pos_fmt=4 (F32), clr0_cnt=1 (RGBA), clr0_fmt=5 (RGBA8), bytedequant=1 (bit 30)
    cp[0x70] = (1 << 0) | (4 << 1) | (1 << 13) | (5 << 14) | (1 << 30)
    cp[0x80] = (1 << 31)  # VAT0_B: vcache_enhance=1
    cp[0x90] = 0

    return bp, cp, xf_mem, xf_regs


def write_dff(path: Path, bp: List[int], cp: List[int], xf_mem: List[int],
              xf_regs: List[int], frames: List[Frame], game_id: str = "SYNTH1",
              tex_mem: bytes | None = None) -> None:
    if tex_mem is None:
        tex_mem = b"\x00" * TEXMEM_SIZE
    assert len(tex_mem) == TEXMEM_SIZE

    out = bytearray()
    out.extend(b"\x00" * 128)  # header placeholder
    frame_list_off = len(out)
    out.extend(b"\x00" * (len(frames) * 64))

    bp_off = len(out)
    out.extend(struct.pack("<256I", *bp))
    cp_off = len(out)
    out.extend(struct.pack("<256I", *cp))
    xf_mem_off = len(out)
    out.extend(struct.pack("<4096I", *xf_mem))
    xf_regs_off = len(out)
    out.extend(struct.pack("<88I", *xf_regs))
    tex_mem_off = len(out)
    out.extend(tex_mem)

    raw_frames = bytearray()
    for fr in frames:
        fifo_bytes = bytes(fr.fifo)
        if len(fifo_bytes) & 31:
            fifo_bytes += b"\x00" * (32 - (len(fifo_bytes) & 31))
        fifo_off = len(out)
        out.extend(fifo_bytes)

        mu_list_off = len(out)
        if fr.updates:
            out.extend(b"\x00" * (len(fr.updates) * 24))
            raw_mus = bytearray()
            for mu in fr.updates:
                d_off = len(out)
                out.extend(mu.data)
                raw_mus.extend(struct.pack("<IIQIB3x", mu.fifo_position, mu.address, d_off, len(mu.data), mu.update_type))
            out[mu_list_off : mu_list_off + len(raw_mus)] = raw_mus

        raw_frames.extend(
            struct.pack("<QIIIQI32x", fifo_off, len(fifo_bytes), FIFO_START, FIFO_END, mu_list_off, len(fr.updates))
        )

    out[frame_list_off : frame_list_off + len(raw_frames)] = raw_frames

    gid = game_id.encode("ascii")[:8].ljust(8, b"\x00")
    hdr = struct.pack(
        "<IIIQIQIQIQIQIIQIII8s24x",
        DFF_FILE_ID,
        DFF_VERSION,
        DFF_MIN_LOADER,
        bp_off, 256,
        cp_off, 256,
        xf_mem_off, 4096,
        xf_regs_off, 88,
        frame_list_off, len(frames),
        FLAG_IS_WII,
        tex_mem_off, TEXMEM_SIZE,
        MEM1_SIZE, MEM2_SIZE,
        gid,
    )
    assert len(hdr) == 128
    out[0:128] = hdr
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(out)


def encode_rgba8_tiled(w: int, h: int, rgba_fn) -> bytes:
    """Encode a w x h texture into GX_TF_RGBA8 4x4 twin-cache-line tiles."""
    assert w % 4 == 0 and h % 4 == 0
    out = bytearray()
    for ty in range(0, h, 4):
        for tx in range(0, w, 4):
            ar = bytearray()
            gb = bytearray()
            for y in range(4):
                for x in range(4):
                    r, g, b, a = rgba_fn(tx + x, ty + y)
                    ar.extend((a & 0xFF, r & 0xFF))
                    gb.extend((g & 0xFF, b & 0xFF))
            out.extend(ar)
            out.extend(gb)
    return bytes(out)


def encode_ci8_tiled(w: int, h: int, idx_fn) -> bytes:
    """Encode a w x h texture into GX_TF_CI8 8x4 tiles."""
    assert w % 8 == 0 and h % 4 == 0
    out = bytearray()
    for ty in range(0, h, 4):
        for tx in range(0, w, 8):
            for y in range(4):
                for x in range(8):
                    out.append(idx_fn(tx + x, ty + y) & 0xFF)
    return bytes(out)


def pack_rgb5a3(r: int, g: int, b: int, a: int) -> int:
    if a >= 0xE0:
        return 0x8000 | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3)
    return ((a >> 5) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4)


def emit_quad_direct(fb: FifoBuilder, x0: float, y0: float, x1: float, y1: float, z: float,
                     c0: Tuple[int, int, int, int], c1=None, c2=None, c3=None) -> None:
    c1 = c1 or c0
    c2 = c2 or c0
    c3 = c3 or c0
    fb.draw_header(0x80, 4)  # GX_QUADS, vtxfmt 0
    for (x, y, c) in ((x0, y0, c0), (x1, y0, c1), (x1, y1, c2), (x0, y1, c3)):
        fb.f32(x); fb.f32(y); fb.f32(z)
        fb.rgba8(*c)


def emit_quad_direct_uv(fb: FifoBuilder, x0: float, y0: float, x1: float, y1: float, z: float,
                        c: Tuple[int, int, int, int],
                        u0: float = 0.0, v0: float = 0.0, u1: float = 1.0, v1: float = 1.0) -> None:
    fb.draw_header(0x80, 4)
    for (x, y, u, v) in ((x0, y0, u0, v0), (x1, y0, u1, v0), (x1, y1, u1, v1), (x0, y1, u0, v1)):
        fb.f32(x); fb.f32(y); fb.f32(z)
        fb.rgba8(*c)
        fb.f32(u); fb.f32(v)


def bind_texture_bp(fb: FifoBuilder, slot: int, phys_addr: int, w: int, h: int, fmt: int,
                    linear: bool = False, tlut_tmem_addr: int | None = None, tlut_fmt: int = 2) -> None:
    # Mode0: wrap_s=clamp(0), wrap_t=clamp(0), mag_filter=bit4, min_filter=bits5..7 (0=near, 4=linear)
    m0 = (1 << 4) | (4 << 5) if linear else 0
    i0 = ((w - 1) & 0x3FF) | (((h - 1) & 0x3FF) << 10) | ((fmt & 0xF) << 20)
    i1 = 0x0D8000  # tmem_even=0, cache 64x64, ram
    i2 = 0x0D8400
    i3 = (phys_addr >> 5) & 0xFFFFFF
    base = 0x80 if slot < 4 else 0xA0
    s = slot & 3
    fb.bp(base + 0x00 + s, m0)
    fb.bp(base + 0x04 + s, 0)
    fb.bp(base + 0x08 + s, i0)
    fb.bp(base + 0x0C + s, i1)
    fb.bp(base + 0x10 + s, i2)
    fb.bp(base + 0x14 + s, i3)
    if tlut_tmem_addr is not None:
        # BP 0x98+s: bits 0..9 = tmem offset in 512B blocks, bits 10..11 = tlut_fmt (0=IA8, 1=RGB565, 2=RGB5A3)
        fb.bp(base + 0x18 + s, ((tlut_fmt & 3) << 10) | ((tlut_tmem_addr >> 9) & 0x3FF))


def enable_tex0_pipeline(fb: FifoBuilder, w: int, h: int, tev_modulate: bool = False) -> None:
    # VCD: POS direct (1<<9), CLR0 direct (1<<13), TEX0 direct (1<<0 in VCD_HI)
    fb.cp(0x50, (1 << 9) | (1 << 13))
    fb.cp(0x60, 1 << 0)
    # VAT0_A: pos XYZ F32, clr0 RGBA8, tex0 ST F32 (bit 21 = cnt ST, bits 22..24 = fmt 4 F32)
    fb.cp(0x70, (1 << 0) | (4 << 1) | (1 << 13) | (5 << 14) | (1 << 21) | (4 << 22) | (1 << 30))
    fb.xf_u32(0x1008, [0x00000011])  # INVERTEXSPEC: 1 color, 1 tex
    fb.xf_u32(0x103F, [1])           # NUMTEX = 1
    # TEXMTXINFO[0]: proj=0 (2x4), input_form=0 (AB11), texgen_type=0 (REGULAR), src_row=5 (TEX0)
    fb.xf_u32(0x1040, [5 << 7])
    fb.bp(0x00, (1 << 4) | 1)        # genMode: 1 texgen, 1 colchan, 1 tevstage
    fb.bp(0x30, (w - 1) & 0xFFFF)    # SU_SSIZE0
    fb.bp(0x31, (h - 1) & 0xFFFF)    # SU_TSIZE0
    # RAS1_TREF0: stage 0 texmap=0, texcoord=0, enable=1 (bit 6), hw colorchan=0 (COLOR0A0)
    fb.bp(0x28, (0 << 7) | (1 << 6) | (0 << 3) | 0)
    if tev_modulate:
        # color = a*(1-c) + b*c + d -> a=ZERO(15), b=TEXC(8), c=RASC(10), d=ZERO(15)
        fb.bp(0xC0, (1 << 19) | (15 << 12) | (8 << 8) | (10 << 4) | 15)
        # alpha: a=ZERO(7), b=TEXA(4), c=RASA(5), d=ZERO(7)
        fb.bp(0xC1, (1 << 19) | (7 << 13) | (4 << 10) | (5 << 7) | (7 << 4))
    else:
        # color = TEXC (d=8)
        fb.bp(0xC0, (1 << 19) | (15 << 12) | (15 << 8) | (15 << 4) | 8)
        # alpha = TEXA (d=4)
        fb.bp(0xC1, (1 << 19) | (7 << 13) | (7 << 10) | (7 << 7) | (4 << 4))


def test_01_clear_color(out_dir: Path) -> None:
    bp, cp, xm, xr = make_base_state()
    # Frame 0 clears EFB to crimson (204, 51, 68); Frame 1 copies that crimson EFB out.
    f0 = FifoBuilder()
    f0.copy_disp(clear=True, clear_rgb=(204, 51, 68), clear_a=255)
    f0.pad32()
    f1 = FifoBuilder()
    f1.copy_disp(clear=True, clear_rgb=(204, 51, 68), clear_a=255)
    f1.pad32()
    write_dff(out_dir / "01_clear_color.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf)], "SYN001")


def test_02_direct_vtxcolor_tri(out_dir: Path) -> None:
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.copy_disp(clear=True, clear_rgb=(24, 32, 48))
    f0.pad32()

    f1 = FifoBuilder()
    f1.draw_header(0x90, 3)  # GX_TRIANGLES, vtxfmt 0
    f1.f32(320.0); f1.f32(60.0); f1.f32(-0.5); f1.rgba8(255, 40, 40, 255)
    f1.f32(540.0); f1.f32(420.0); f1.f32(-0.5); f1.rgba8(40, 255, 60, 255)
    f1.f32(100.0); f1.f32(420.0); f1.f32(-0.5); f1.rgba8(40, 80, 255, 255)
    f1.copy_disp(clear=True, clear_rgb=(24, 32, 48))
    f1.pad32()
    write_dff(out_dir / "02_direct_vtxcolor_tri.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf)], "SYN002")


def test_03_tev_kcolor_combine(out_dir: Path) -> None:
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.copy_disp(clear=True, clear_rgb=(16, 16, 24))
    f0.pad32()

    f1 = FifoBuilder()
    # Load KCOLOR0 (BP 0xE0/0xE1 with bit 23 = 1 for KONST): R=220, G=140, B=40, A=255
    f1.bp(0xE0, (1 << 23) | (255 << 12) | 220)
    f1.bp(0xE1, (1 << 23) | (140 << 12) | 40)
    # Load TEVREG0 (BP 0xE2/0xE3, bit 23 = 0): R=40, G=180, B=220, A=255
    f1.bp(0xE2, (255 << 12) | 40)
    f1.bp(0xE3, (180 << 12) | 220)
    # KSEL0 (BP 0xF6): stage 0 kcsel = 12 (K0, bits 4..8), kasel = 28 (K0_A, bits 9..13)
    # stage 1 kcsel = 12 (bits 14..18), kasel = 28 (bits 19..23)
    f1.bp(0xF6, (0 << 0) | (1 << 2) | (12 << 4) | (28 << 9) | (12 << 14) | (28 << 19))

    # Quad 1 (top-left): 1-stage ADD RASC + KCOLOR0 (clamped)
    f1.bp(0x00, (1 << 4))  # 1 colchan, 1 TEV stage
    # d=RASC(10), a=KCOLOR(14), b=ZERO(15), c=ZERO(15), op=ADD(0), clamp=1 -> a*(1-0)+d = K0 + RASC
    f1.bp(0xC0, (1 << 19) | (14 << 12) | (15 << 8) | (15 << 4) | 10)
    f1.bp(0xC1, (1 << 19) | (7 << 13) | (7 << 10) | (7 << 7) | (5 << 4))
    emit_quad_direct(f1, 40, 40, 300, 220, -0.5, (60, 80, 120, 255), (180, 40, 40, 255), (20, 160, 200, 255), (80, 80, 80, 255))

    # Quad 2 (top-right): 1-stage SUB (d - a) = RASC - KCOLOR0 (clamped to 0)
    # op=SUB -> bit 18 = 1
    f1.bp(0xC0, (1 << 19) | (1 << 18) | (14 << 12) | (15 << 8) | (15 << 4) | 10)
    emit_quad_direct(f1, 340, 40, 600, 220, -0.5, (255, 255, 255, 255), (255, 200, 100, 255), (100, 255, 255, 255), (200, 150, 80, 255))

    # Quad 3 (bottom-left): 2-stage TEV: stage 0 blends TEVREG0 & KCOLOR0 by RASC; stage 1 scales 2x with -0.5 bias!
    f1.bp(0x00, (1 << 10) | (1 << 4))  # 2 TEV stages (numtevstages = 1 -> 2 stages), 1 colchan
    tref_none = (0 << 7) | (7 << 3) | 7
    f1.bp(0x28, tref_none | (tref_none << 12))
    # Stage 0: a=C0(2), b=KCOLOR(14), c=RASC(10), d=ZERO(15), dest=CPREV(0)
    f1.bp(0xC0, (1 << 19) | (2 << 12) | (14 << 8) | (10 << 4) | 15)
    f1.bp(0xC1, (1 << 19) | (7 << 13) | (7 << 10) | (7 << 7) | (5 << 4))
    # Stage 1: d=CPREV(0), a=ZERO(15), b=ZERO(15), c=ZERO(15), bias=SUBHALF(2 << 16), scale=2x(1 << 20), clamp=1
    f1.bp(0xC2, (1 << 20) | (1 << 19) | (2 << 16) | (15 << 12) | (15 << 8) | (15 << 4) | 0)
    f1.bp(0xC3, (1 << 19) | (7 << 13) | (7 << 10) | (7 << 7) | (0 << 4))
    emit_quad_direct(f1, 40, 260, 300, 440, -0.5, (0, 0, 0, 255), (255, 255, 255, 255), (255, 128, 0, 255), (64, 192, 255, 255))

    # Quad 4 (bottom-right): 1-stage HALF scale (3 << 20) + ADDHALF bias (1 << 16)
    f1.bp(0x00, (1 << 4))
    f1.bp(0xC0, (3 << 20) | (1 << 19) | (1 << 16) | (15 << 12) | (15 << 8) | (15 << 4) | 10)
    emit_quad_direct(f1, 340, 260, 600, 440, -0.5, (255, 0, 0, 255), (0, 255, 0, 255), (0, 0, 255, 255), (255, 255, 0, 255))

    f1.copy_disp(clear=True, clear_rgb=(16, 16, 24))
    f1.pad32()
    write_dff(out_dir / "03_tev_kcolor_combine.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf)], "SYN003")


def test_04_blend_alpha_depth(out_dir: Path) -> None:
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    # Hardware GX CopyDisp clear respects ZMODE.updateenable (BP 0x40 bit 4)!
    f0.bp(0x40, (1 << 0) | (3 << 1) | (1 << 4))
    f0.copy_disp(clear=True, clear_rgb=(20, 20, 30))
    f0.pad32()

    f1 = FifoBuilder()
    # Enable depth test (LEQUAL = 3) + depth update (bit 4)
    f1.bp(0x40, (1 << 0) | (3 << 1) | (1 << 4))
    # Opaque near red quad at z=-0.3
    emit_quad_direct(f1, 80, 80, 360, 340, -0.3, (220, 50, 50, 255))
    # Opaque far blue quad at z=-0.7 (should be occluded where overlapping red!)
    emit_quad_direct(f1, 200, 140, 480, 400, -0.7, (50, 90, 230, 255))

    # Alpha blend (SRCALPHA=4 in bits 8..10, INVSRCALPHA=5 in bits 5..7, blend_enable=bit 0)
    f1.bp(0x41, (1 << 0) | (1 << 3) | (1 << 4) | (5 << 5) | (4 << 8))
    # Translucent green quad at z=-0.1 (in front of both) with alpha gradient 0..255 + alpha compare > 80
    # BP 0xF3: ref0=80, ref1=0, comp0=GREATER(4 << 16), comp1=ALWAYS(7 << 19), logic=AND(0 << 22)
    f1.bp(0xF3, 80 | (4 << 16) | (7 << 19))
    emit_quad_direct(f1, 140, 40, 540, 240, -0.1,
                     (40, 240, 80, 0), (40, 240, 80, 255), (40, 240, 80, 255), (40, 240, 80, 0))

    # Additive blend (ONE=1, ONE=1) on bottom-right
    f1.bp(0xF3, (7 << 16) | (7 << 19))  # alpha compare ALWAYS
    f1.bp(0x41, (1 << 0) | (1 << 3) | (1 << 4) | (1 << 5) | (1 << 8))
    emit_quad_direct(f1, 280, 260, 560, 440, -0.1, (120, 80, 40, 255))

    f1.copy_disp(clear=True, clear_rgb=(20, 20, 30))
    f1.pad32()
    write_dff(out_dir / "04_blend_alpha_depth.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf)], "SYN004")


def test_05_indexed_tex_rgba8(out_dir: Path) -> None:
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.copy_disp(clear=True, clear_rgb=(25, 25, 35))
    f0.pad32()

    tex_phys = 0x00400000
    pos_phys = 0x00420000
    uv_phys = 0x00421000
    w, h = 64, 64

    def pat(x: int, y: int) -> Tuple[int, int, int, int]:
        checker = ((x >> 3) ^ (y >> 3)) & 1
        r = (x * 4) & 0xFF
        g = (y * 4) & 0xFF
        b = 220 if checker else 40
        return (r, g, b, 255)

    tex_bytes = encode_rgba8_tiled(w, h, pat)
    verts = [(120.0, 60.0, -0.5), (520.0, 60.0, -0.5), (520.0, 420.0, -0.5), (120.0, 420.0, -0.5)]
    uvs = [(0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0)]
    pos_bytes = b"".join(struct.pack(">fff", *v) for v in verts)
    uv_bytes = b"".join(struct.pack(">ff", *u) for u in uvs)

    f1 = FifoBuilder()
    updates = [
        MemoryUpdate(0, tex_phys, tex_bytes, MU_TEXTURE_MAP),
        MemoryUpdate(0, pos_phys, pos_bytes, MU_VERTEX_STREAM),
        MemoryUpdate(0, uv_phys, uv_bytes, MU_VERTEX_STREAM),
    ]
    enable_tex0_pipeline(f1, w, h, tev_modulate=False)
    # Override VCD to INDEX16 for POS (3 << 9) and TEX0 (3 << 0 in VCD_HI), NONE for CLR0
    f1.cp(0x50, 3 << 9)
    f1.cp(0x60, 3 << 0)
    f1.cp(0xA0, pos_phys)
    f1.cp(0xB0, 12)  # pos stride = 12 bytes
    f1.cp(0xA4, uv_phys)
    f1.cp(0xB4, 8)   # tex0 stride = 8 bytes
    f1.xf_u32(0x1008, [0x00000010])  # INVERTEXSPEC: 0 color, 1 tex
    f1.xf_u32(0x1009, [0])           # NUMCHANS = 0
    f1.bp(0x00, 0x000001)            # genMode: 1 texgen, 0 colchan, 1 tevstage
    f1.bp(0x28, (7 << 7) | (1 << 6) | (0 << 3) | 0)  # colorchan = COLOR_NULL (7)
    bind_texture_bp(f1, 0, tex_phys, w, h, fmt=6, linear=True)  # GX_TF_RGBA8 = 6

    f1.draw_header(0x80, 4)
    for idx in (0, 1, 2, 3):
        f1.u16(idx)  # pos idx
        f1.u16(idx)  # tex0 idx

    f1.copy_disp(clear=True, clear_rgb=(25, 25, 35))
    f1.pad32()
    write_dff(out_dir / "05_indexed_tex_rgba8.dff", bp, cp, xm, xr,
              [Frame(f0.buf), Frame(f1.buf, updates)], "SYN005")


def test_06_palette_ci8_tmem(out_dir: Path) -> None:
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.copy_disp(clear=True, clear_rgb=(18, 22, 28))
    f0.pad32()

    tex_phys = 0x00400000
    tlut_phys = 0x00410000
    tlut_tmem = 0x040000  # 256 KiB into TMEM (slot 0x200, fits in 10-bit BP 0x65/0x98 field)
    w, h = 64, 64

    # 256-entry RGB5A3 palette (rainbow gradient + distinct stripes)
    pal = bytearray()
    for i in range(256):
        r = int(127.5 + 127.5 * math.sin(i * 0.05))
        g = int(127.5 + 127.5 * math.sin(i * 0.05 + 2.094))
        b = int(127.5 + 127.5 * math.sin(i * 0.05 + 4.188))
        pal.extend(struct.pack(">H", pack_rgb5a3(r, g, b, 255)))
    tex_bytes = encode_ci8_tiled(w, h, lambda x, y: (x * 2 + y * 2) & 0xFF)

    f1 = FifoBuilder()
    updates = [
        MemoryUpdate(0, tex_phys, tex_bytes, MU_TEXTURE_MAP),
        MemoryUpdate(0, tlut_phys, bytes(pal), MU_TMEM),
    ]
    enable_tex0_pipeline(f1, w, h, tev_modulate=False)
    # Load TLUT via BP 0x64 (src >> 5) and BP 0x65 (tmem_off_512B | (num_32B_lines << 10))
    f1.bp(0x64, (tlut_phys >> 5) & 0xFFFFFF)
    num_lines = len(pal) // 32  # 512 / 32 = 16
    f1.bp(0x65, ((tlut_tmem >> 9) & 0x3FF) | (num_lines << 10))
    bind_texture_bp(f1, 0, tex_phys, w, h, fmt=9, linear=False, tlut_tmem_addr=tlut_tmem, tlut_fmt=2)  # GX_TF_CI8=9

    emit_quad_direct_uv(f1, 100, 60, 540, 420, -0.5, (255, 255, 255, 255))
    f1.copy_disp(clear=True, clear_rgb=(18, 22, 28))
    f1.pad32()
    write_dff(out_dir / "06_palette_ci8_tmem.dff", bp, cp, xm, xr,
              [Frame(f0.buf), Frame(f1.buf, updates)], "SYN006")


def test_07_efb_copy_tex(out_dir: Path) -> None:
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.copy_disp(clear=True, clear_rgb=(30, 15, 45))
    f0.pad32()

    efb_copy_phys = 0x00440000
    cw, ch = 128, 128

    f1 = FifoBuilder()
    # 1) Draw a colorful quad in the top-left 128x128 region of the EFB
    emit_quad_direct(f1, 0, 0, 128, 128, -0.5,
                     (255, 60, 60, 255), (60, 255, 60, 255), (60, 60, 255, 255), (255, 255, 60, 255))
    # 2) BP 0x52 CopyTex (bit 14 = 0) of [0,0,128,128] -> RGBA8 (real fmt 6 -> rotated raw4 = 0xC) + clear EFB!
    f1.bp(0x4F, (255 << 8) | 12)
    f1.bp(0x50, (12 << 8) | 20)
    f1.bp(0x51, 0xFFFFFF)
    f1.bp(0x49, 0x000000)
    f1.bp(0x4A, ((ch - 1) << 10) | (cw - 1))
    f1.bp(0x4B, (efb_copy_phys >> 5) & 0xFFFFFF)
    # stride in 32B units: for RGBA8, 2 cache lines (64B) per 4px tile -> (cw/4)*2 = 64
    f1.bp(0x4D, (cw // 4) * 2)
    # raw4 for GX_TF_RGBA8 (6): real = (raw4>>1) | ((raw4&1)<<3) => raw4 = 0xC (12)
    # clear = bit 11 (0x800), clamp = 3
    f1.bp(0x52, 0x0803 | (0xC << 3))

    # 3) Draw two textured quads sampling the EFB copy texture!
    enable_tex0_pipeline(f1, cw, ch, tev_modulate=False)
    bind_texture_bp(f1, 0, efb_copy_phys, cw, ch, fmt=6, linear=True)
    emit_quad_direct_uv(f1, 60, 80, 300, 380, -0.5, (255, 255, 255, 255))
    emit_quad_direct_uv(f1, 340, 80, 580, 380, -0.5, (255, 255, 255, 255), 1.0, 0.0, 0.0, 1.0)

    f1.copy_disp(clear=True, clear_rgb=(30, 15, 45))
    f1.pad32()
    write_dff(out_dir / "07_efb_copy_tex.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf)], "SYN007")


def encode_rgb565_tiled(w: int, h: int, rgb_fn) -> bytes:
    """Encode w x h texture into GX_TF_RGB565 (4x4 tiles, 2B/px)."""
    assert w % 4 == 0 and h % 4 == 0
    out = bytearray()
    for ty in range(0, h, 4):
        for tx in range(0, w, 4):
            for y in range(4):
                for x in range(4):
                    r, g, b = rgb_fn(tx + x, ty + y)
                    v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)
                    out.extend(struct.pack(">H", v))
    return bytes(out)


def encode_rgb5a3_tiled(w: int, h: int, rgba_fn) -> bytes:
    """Encode w x h texture into GX_TF_RGB5A3 (4x4 tiles, 2B/px)."""
    assert w % 4 == 0 and h % 4 == 0
    out = bytearray()
    for ty in range(0, h, 4):
        for tx in range(0, w, 4):
            for y in range(4):
                for x in range(4):
                    out.extend(struct.pack(">H", pack_rgb5a3(*rgba_fn(tx + x, ty + y))))
    return bytes(out)


def encode_ia8_tiled(w: int, h: int, ia_fn) -> bytes:
    """Encode w x h texture into GX_TF_IA8 (4x4 tiles, big-endian A:8 I:8)."""
    assert w % 4 == 0 and h % 4 == 0
    out = bytearray()
    for ty in range(0, h, 4):
        for tx in range(0, w, 4):
            for y in range(4):
                for x in range(4):
                    intensity, alpha = ia_fn(tx + x, ty + y)
                    out.extend((alpha & 0xFF, intensity & 0xFF))
    return bytes(out)


def encode_i4_tiled(w: int, h: int, i_fn) -> bytes:
    """Encode w x h texture into GX_TF_I4 (8x8 tiles, 4bpp)."""
    assert w % 8 == 0 and h % 8 == 0
    out = bytearray()
    for ty in range(0, h, 8):
        for tx in range(0, w, 8):
            for y in range(8):
                for x in range(0, 8, 2):
                    hi = (i_fn(tx + x, ty + y) >> 4) & 0xF
                    lo = (i_fn(tx + x + 1, ty + y) >> 4) & 0xF
                    out.append((hi << 4) | lo)
    return bytes(out)


def encode_ci4_tiled(w: int, h: int, idx_fn) -> bytes:
    """Encode w x h texture into GX_TF_CI4 (8x8 tiles, 4bpp)."""
    assert w % 8 == 0 and h % 8 == 0
    out = bytearray()
    for ty in range(0, h, 8):
        for tx in range(0, w, 8):
            for y in range(8):
                for x in range(0, 8, 2):
                    hi = idx_fn(tx + x, ty + y) & 0xF
                    lo = idx_fn(tx + x + 1, ty + y) & 0xF
                    out.append((hi << 4) | lo)
    return bytes(out)


def encode_cmpr_tiled(w: int, h: int, block_fn) -> bytes:
    """Encode w x h texture into GX_TF_CMPR (8x8 macrotiles of four 4x4 DXT1 subblocks).

    block_fn(bx, by) returns (c0_rgb565, c1_rgb565, indices_u32).
    """
    assert w % 8 == 0 and h % 8 == 0
    out = bytearray()
    for ty in range(0, h, 8):
        for tx in range(0, w, 8):
            for sy in (0, 4):
                for sx in (0, 4):
                    c0, c1, idx = block_fn((tx + sx) // 4, (ty + sy) // 4)
                    out.extend(struct.pack(">HHI", c0 & 0xFFFF, c1 & 0xFFFF, idx & 0xFFFFFFFF))
    return bytes(out)


def float_to_fog20(val: float) -> int:
    """Encode IEEE-754 float into GX 20-bit fog float (sign:1, exp:8, mant_hi:11)."""
    u = struct.unpack(">I", struct.pack(">f", float(val)))[0]
    return (u >> 12) & 0xFFFFF


def set_perspective_proj(fb: FifoBuilder, fovy_deg: float, aspect: float, near: float, far: float) -> None:
    f = 1.0 / math.tan(math.radians(fovy_deg) * 0.5)
    p0 = f / aspect
    p1 = 0.0
    p2 = f
    p3 = 0.0
    p4 = -near / (far - near)
    p5 = -(far * near) / (far - near)
    fb.xf_f32(0x1020, [p0, p1, p2, p3, p4, p5])
    fb.xf_u32(0x1026, [0])  # GX_PERSPECTIVE = 0


def test_08_logic_op_xor(out_dir: Path) -> None:
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.copy_disp(clear=True, clear_rgb=(40, 40, 40))
    f0.pad32()

    f1 = FifoBuilder()
    # Opaque base quad
    emit_quad_direct(f1, 80, 80, 440, 380, -0.5, (200, 120, 60, 255))
    # Logic op XOR (cmode0: logicop_enable = bit 1, color_update = bit 3, alpha_update = bit 4, logicmode = XOR(6) << 12)
    f1.bp(0x41, (1 << 1) | (1 << 3) | (1 << 4) | (6 << 12))
    emit_quad_direct(f1, 200, 120, 560, 420, -0.5, (255, 255, 255, 255))

    f1.copy_disp(clear=True, clear_rgb=(40, 40, 40))
    f1.pad32()
    write_dff(out_dir / "08_logic_op_xor.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf)], "SYN008")


def test_09_tev_wrap_comp(out_dir: Path) -> None:
    """Test unclamped s11 TEV overflow + TEV_COMP_R8_GT / TEV_COMP_RGB8_GT compare ops."""
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.copy_disp(clear=True, clear_rgb=(16, 18, 22))
    f0.pad32()

    f1 = FifoBuilder()
    # KCOLOR0 = (180, 120, 80, 255), TEVREG0 = (200, 200, 200, 255), TEVREG1 = (128, 128, 128, 255)
    f1.bp(0xE0, (1 << 23) | (255 << 12) | 180)
    f1.bp(0xE1, (1 << 23) | (120 << 12) | 80)
    f1.bp(0xE2, (255 << 12) | 200)
    f1.bp(0xE3, (200 << 12) | 200)
    f1.bp(0xE4, (255 << 12) | 128)
    f1.bp(0xE5, (128 << 12) | 128)
    f1.bp(0xF6, (0 << 0) | (1 << 2) | (12 << 4) | (28 << 9) | (12 << 14) | (28 << 19))

    # Quad 1 (top-left): 2-stage UNCLAMPED (clamp=0) overflow into stage 1 subtract!
    # Stage 0: CPREV = (RASC + C0) * 2 (unclamped! stays >255 in s11!)
    # Stage 1: CPREV = CPREV - C0 (clamped) -> if stage 0 falsely clamped to 255, result is much darker!
    f1.bp(0x00, (1 << 10) | (1 << 4))
    tref_none = (0 << 7) | (7 << 3) | 7
    f1.bp(0x28, tref_none | (tref_none << 12))
    # Stage 0: a=C0(2), b=ZERO(15), c=ZERO(15), d=RASC(10), clamp=0, scale=2x(1<<20)
    f1.bp(0xC0, (1 << 20) | (0 << 19) | (2 << 12) | (15 << 8) | (15 << 4) | 10)
    f1.bp(0xC1, (1 << 19) | (7 << 13) | (7 << 10) | (7 << 7) | (5 << 4))
    # Stage 1: d=CPREV(0) - a=C0(2), op=SUB(1<<18), clamp=1
    f1.bp(0xC2, (1 << 19) | (1 << 18) | (2 << 12) | (15 << 8) | (15 << 4) | 0)
    f1.bp(0xC3, (1 << 19) | (7 << 13) | (7 << 10) | (7 << 7) | (0 << 4))
    emit_quad_direct(f1, 40, 40, 300, 220, -0.5,
                     (20, 40, 60, 255), (250, 180, 120, 255), (140, 240, 80, 255), (80, 120, 220, 255))

    # Quad 2 (top-right): Unclamped negative intermediate (clamp=0 in stage 0, then ADD C0 in stage 1)
    # Stage 0: d=RASC(10) - a=C0(2), clamp=0 (negative values preserved in s11!)
    f1.bp(0xC0, (0 << 19) | (1 << 18) | (2 << 12) | (15 << 8) | (15 << 4) | 10)
    # Stage 1: d=CPREV(0) + a=C0(2), op=ADD(0), clamp=1 -> recovers original RASC exactly!
    f1.bp(0xC2, (1 << 19) | (2 << 12) | (15 << 8) | (15 << 4) | 0)
    emit_quad_direct(f1, 340, 40, 600, 220, -0.5,
                     (40, 80, 200, 255), (220, 60, 40, 255), (60, 220, 100, 255), (180, 180, 60, 255))

    # Quad 3 (bottom-left): TEV_COMP_R8_GT (bias=3, scale=0 (R8), op=0 (GT))
    # d + ((a.r > b.r) ? c : 0): a=RASC(10), b=C1(4, 128), c=K0(14), d=ZERO(15)
    f1.bp(0x00, (1 << 4))
    f1.bp(0xC0, (1 << 19) | (3 << 16) | (10 << 12) | (4 << 8) | (14 << 4) | 15)
    emit_quad_direct(f1, 40, 260, 300, 440, -0.5,
                     (0, 60, 200, 255), (255, 60, 200, 255), (255, 200, 40, 255), (0, 200, 40, 255))

    # Quad 4 (bottom-right): TEV_COMP_RGB8_GT (bias=3, scale=3 (RGB8 per-channel), op=0 (GT))
    # Per-channel (a > b) ? c : 0: a=RASC(10), b=C1(4, 128), c=C0(2, 200), d=ZERO(15)
    f1.bp(0xC0, (3 << 20) | (1 << 19) | (3 << 16) | (10 << 12) | (4 << 8) | (2 << 4) | 15)
    emit_quad_direct(f1, 340, 260, 600, 440, -0.5,
                     (0, 0, 255, 255), (255, 0, 0, 255), (255, 255, 0, 255), (0, 255, 255, 255))

    f1.copy_disp(clear=True, clear_rgb=(16, 18, 22))
    f1.pad32()
    write_dff(out_dir / "09_tev_wrap_comp.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf)], "SYN009")


def test_10_tev_swap_table(out_dir: Path) -> None:
    """Test TEV swap tables 1..3 on both RAS (rswap) and TEX (tswap)."""
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.copy_disp(clear=True, clear_rgb=(20, 20, 20))
    f0.pad32()

    tex_phys = 0x00400000
    w, h = 64, 64
    tex_bytes = encode_rgba8_tiled(w, h, lambda x, y: (x * 4, y * 4, 255 - x * 4, 180))

    f1 = FifoBuilder()
    updates = [MemoryUpdate(0, tex_phys, tex_bytes, MU_TEXTURE_MAP)]
    enable_tex0_pipeline(f1, w, h, tev_modulate=False)
    bind_texture_bp(f1, 0, tex_phys, w, h, fmt=6, linear=False)

    # Swap table 0 (0xF6/0xF7): RGBA = (0,1,2,3)
    # Swap table 1 (0xF8/0xF9): BGRA = (2,1,0,3)
    # Swap table 2 (0xFA/0xFB): GBRR = (1,2,0,0)
    # Swap table 3 (0xFC/0xFD): AAAR = (3,3,3,0)
    f1.bp(0xF8, (2 << 0) | (1 << 2))
    f1.bp(0xF9, (0 << 0) | (3 << 2))
    f1.bp(0xFA, (1 << 0) | (2 << 2))
    f1.bp(0xFB, (0 << 0) | (0 << 2))
    f1.bp(0xFC, (3 << 0) | (3 << 2))
    f1.bp(0xFD, (3 << 0) | (0 << 2))

    # Quad 1 (top-left): TEXC with tswap=1 (BGRA)
    f1.bp(0xC0, (1 << 19) | (15 << 12) | (15 << 8) | (15 << 4) | 8)
    f1.bp(0xC1, (1 << 19) | (7 << 13) | (7 << 10) | (7 << 7) | (4 << 4) | (1 << 2))
    emit_quad_direct_uv(f1, 40, 40, 300, 220, -0.5, (255, 255, 255, 255))

    # Quad 2 (top-right): TEXC with tswap=2 (GBRR)
    f1.bp(0xC1, (1 << 19) | (7 << 13) | (7 << 10) | (7 << 7) | (4 << 4) | (2 << 2))
    emit_quad_direct_uv(f1, 340, 40, 600, 220, -0.5, (255, 255, 255, 255))

    # Quad 3 (bottom-left): RASC with rswap=1 (BGRA)
    f1.bp(0xC0, (1 << 19) | (15 << 12) | (15 << 8) | (15 << 4) | 10)
    f1.bp(0xC1, (1 << 19) | (7 << 13) | (7 << 10) | (7 << 7) | (5 << 4) | 1)
    emit_quad_direct_uv(f1, 40, 260, 300, 440, -0.5, (230, 80, 30, 255))

    # Quad 4 (bottom-right): TEXC with tswap=3 (AAAR -> uniform grayscale 180)
    f1.bp(0xC0, (1 << 19) | (15 << 12) | (15 << 8) | (15 << 4) | 8)
    f1.bp(0xC1, (1 << 19) | (7 << 13) | (7 << 10) | (7 << 7) | (4 << 4) | (3 << 2))
    emit_quad_direct_uv(f1, 340, 260, 600, 440, -0.5, (255, 255, 255, 255))

    f1.copy_disp(clear=True, clear_rgb=(20, 20, 20))
    f1.pad32()
    write_dff(out_dir / "10_tev_swap_table.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf, updates)], "SYN010")


def test_11_indtex_warp(out_dir: Path) -> None:
    """Test hardware indirect texturing (INDTEX stage 0 + IND_MTX0 warping RGBA8 checkerboard)."""
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.copy_disp(clear=True, clear_rgb=(18, 22, 30))
    f0.pad32()

    color_phys = 0x00400000
    warp_phys = 0x00410000
    w, h = 64, 64

    color_bytes = encode_rgba8_tiled(
        w, h,
        lambda x, y: (240, 210, 60, 255) if (((x >> 3) ^ (y >> 3)) & 1) else (40, 100, 220, 255),
    )
    # Sine wave displacement map stored as IA8 (S=A, T=I on hardware indirect fetch for IA8!)
    warp_bytes = encode_ia8_tiled(
        w, h,
        lambda x, y: (
            int(128 + 100 * math.sin(y * 2.0 * math.pi / h)),
            int(128 + 100 * math.cos(x * 2.0 * math.pi / w)),
        ),
    )

    f1 = FifoBuilder()
    updates = [
        MemoryUpdate(0, color_phys, color_bytes, MU_TEXTURE_MAP),
        MemoryUpdate(0, warp_phys, warp_bytes, MU_TEXTURE_MAP),
    ]
    enable_tex0_pipeline(f1, w, h, tev_modulate=False)
    # Enable 1 indirect stage in GENMODE (bits 16..18 = 1)
    f1.bp(0x00, (1 << 16) | (1 << 4) | 1)
    # Bind color texture to slot 0 (wrap=REPEAT=1), warp texture to slot 1 (wrap=REPEAT=1)
    bind_texture_bp(f1, 0, color_phys, w, h, fmt=6, linear=True)
    f1.bp(0x80, (1 << 0) | (1 << 2) | (1 << 4) | (4 << 5))  # REPEAT S/T, linear
    bind_texture_bp(f1, 1, warp_phys, w, h, fmt=3, linear=True)  # GX_TF_IA8 = 3
    f1.bp(0x81, (1 << 0) | (1 << 2) | (1 << 4) | (4 << 5))
    # BP 0x25 (IND_SSIZE0): scale=0 (1x) for stage 0
    f1.bp(0x25, 0)
    # BP 0x27 (RAS1_IREF): bi0=1 (texmap 1), bc0=0 (texcoord 0), others=7
    f1.bp(0x27, (1 << 0) | (0 << 3) | (7 << 6) | (7 << 9) | (7 << 12) | (7 << 15) | (7 << 18) | (7 << 21))
    # IND_MTX0 (BP 0x06..0x08): diagonal 0.5 (ma=512, mb=0, mc=0, md=512, me=0, mf=0), scale = 17+2 = 19 (2^2=4 -> 2px-16px warp)
    # scale exponent in hw is (s_raw - 17); set s_raw = 19 (0b10011 -> s0=3, s1=0, s2=1)
    f1.bp(0x06, (3 << 22) | (0 << 11) | 512)
    f1.bp(0x07, (0 << 22) | (512 << 11) | 0)
    f1.bp(0x08, (1 << 22) | (0 << 11) | 0)
    # BP 0x10 (TevStageIndirect[0]): bt=0, fmt=0 (8-bit), bias=STU(7 -> bits 4..6 = 3 for ST),
    # matrix_index=1 (MTX0, bits 9..10), matrix_id=0 (indirect, bits 11..12), sw=0, tw=0
    f1.bp(0x10, (0 << 0) | (0 << 2) | (3 << 4) | (1 << 9) | (0 << 11))

    emit_quad_direct_uv(f1, 80, 40, 560, 440, -0.5, (255, 255, 255, 255))
    f1.copy_disp(clear=True, clear_rgb=(18, 22, 30))
    f1.pad32()
    write_dff(out_dir / "11_indtex_warp.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf, updates)], "SYN011")


def test_12_fog_linear_exp(out_dir: Path) -> None:
    """Test hardware perspective Linear (left) and Exp (right) fog (BP 0xEE..0xF2)."""
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.bp(0x40, (1 << 0) | (3 << 1) | (1 << 4))
    f0.copy_disp(clear=True, clear_rgb=(180, 200, 225))
    f0.pad32()

    f1 = FifoBuilder()
    f1.bp(0x40, (1 << 0) | (3 << 1) | (1 << 4))
    near, far = 1.0, 50.0
    set_perspective_proj(f1, 60.0, 640.0 / 480.0, near, far)

    # GXSetFog(GX_FOG_PERSP_LIN, startz=5.0, endz=30.0, nearz=1.0, farz=50.0, color=(180,200,225))
    startz, endz = 5.0, 30.0
    a_val = (far * near) / ((far - near) * (endz - startz))
    b_val = far / (far - near)
    c_val = startz / (endz - startz)
    b_shf = 1
    while b_val > 1.0:
        b_val *= 0.5
        b_shf += 1
    while b_val > 0.0 and b_val < 0.5:
        b_val *= 2.0
        b_shf -= 1
    b_mag = int(round(b_val * 8388638.0)) & 0xFFFFFF
    f1.bp(0xEE, float_to_fog20(a_val))
    f1.bp(0xEF, b_mag)
    f1.bp(0xF0, b_shf & 0x1F)
    f1.bp(0xF2, (180 << 16) | (200 << 8) | 225)
    f1.bp(0xE8, 0)  # fog range adjust disabled

    # Left receding strip: Linear perspective fog (fsel=2, proj=0)
    f1.bp(0xF1, (2 << 21) | (0 << 20) | float_to_fog20(c_val))
    f1.draw_header(0x80, 4)
    f1.f32(-2.2); f1.f32(-1.4); f1.f32(-3.0);  f1.rgba8(220, 40, 40, 255)
    f1.f32(-0.15); f1.f32(-1.4); f1.f32(-3.0); f1.rgba8(220, 40, 40, 255)
    f1.f32(-0.15); f1.f32(1.4); f1.f32(-35.0); f1.rgba8(40, 200, 60, 255)
    f1.f32(-2.2); f1.f32(1.4); f1.f32(-35.0);  f1.rgba8(40, 200, 60, 255)

    # Right receding strip: Exp perspective fog (fsel=4, proj=0)
    f1.bp(0xF1, (4 << 21) | (0 << 20) | float_to_fog20(c_val))
    f1.draw_header(0x80, 4)
    f1.f32(0.15); f1.f32(-1.4); f1.f32(-3.0); f1.rgba8(220, 40, 40, 255)
    f1.f32(2.2); f1.f32(-1.4); f1.f32(-3.0);  f1.rgba8(220, 40, 40, 255)
    f1.f32(2.2); f1.f32(1.4); f1.f32(-35.0);  f1.rgba8(40, 200, 60, 255)
    f1.f32(0.15); f1.f32(1.4); f1.f32(-35.0); f1.rgba8(40, 200, 60, 255)

    f1.copy_disp(clear=True, clear_rgb=(180, 200, 225))
    f1.pad32()
    write_dff(out_dir / "12_fog_linear_exp.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf)], "SYN012")


def test_13_xf_lighting_spec(out_dir: Path) -> None:
    """Test hardware XF lighting: positional diffuse light 0 + specular light 1 + ambient/material regs."""
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.bp(0x40, (1 << 0) | (3 << 1) | (1 << 4))
    f0.copy_disp(clear=True, clear_rgb=(12, 14, 22))
    f0.pad32()

    f1 = FifoBuilder()
    f1.bp(0x40, (1 << 0) | (3 << 1) | (1 << 4))
    set_perspective_proj(f1, 45.0, 640.0 / 480.0, 0.5, 50.0)

    # VCD: POS direct (1<<9), NRM direct (1<<11)
    f1.cp(0x50, (1 << 9) | (1 << 11))
    f1.cp(0x60, 0)
    # VAT0_A: pos XYZ F32 (1<<0 | 4<<1), nrm XYZ F32 (0<<9 | 4<<10), bytedequant=1
    f1.cp(0x70, (1 << 0) | (4 << 1) | (0 << 9) | (4 << 10) | (1 << 30))
    f1.xf_u32(0x1008, [0x00000004])  # INVERTEXSPEC: 0 colors, 1 normal (1<<2), 0 tex
    f1.xf_u32(0x1009, [1])           # NUMCHANS = 1

    # Light 0 (XF 0x0600..0x060F): warm orange positional diffuse light at (-2.0, 2.0, -1.5)
    l0 = [0, 0, 0, 0xFFB060FF] + [
        struct.unpack(">I", struct.pack(">f", v))[0]
        for v in (1.0, 0.0, 0.0, 1.0, 0.05, 0.02, -2.0, 2.0, -1.5, 0.0, 0.0, -1.0)
    ]
    f1.xf_u32(0x0600, l0)

    # Light 1 (XF 0x0610..0x061F): cool cyan diffuse light at (+2.5, -1.5, -2.0)
    l1 = [0, 0, 0, 0x60C8FFFF] + [
        struct.unpack(">I", struct.pack(">f", v))[0]
        for v in (1.0, 0.0, 0.0, 1.0, 0.08, 0.02, 2.5, -1.5, -2.0, 0.0, 0.0, -1.0)
    ]
    f1.xf_u32(0x0610, l1)

    # AMBIENT0 (0x100A) = (32, 36, 48, 255), MATERIAL0 (0x100C) = (230, 230, 235, 255)
    f1.xf_u32(0x100A, [0x202430FF])
    f1.xf_u32(0x100C, [0xE6E6EBFF])
    # COLOR0CNTRL (0x100E): matsrc=REG(0), enablelighting=1(bit1), lightMask0_3=0x3(bits2..5),
    # ambsource=REG(0), diffusefunc=CLAMP(2<<7), attnfunc=SPOT(1<<9)
    f1.xf_u32(0x100E, [(0 << 0) | (1 << 1) | (0x3 << 2) | (0 << 6) | (2 << 7) | (1 << 9)])
    # ALPHA0CNTRL (0x1010): matsrc=REG(0), enablelighting=0
    f1.xf_u32(0x1010, [0])

    # Render a 12x12 lit hemisphere mesh centered at (0, 0, -4.0), radius 1.4
    segs = 12
    f1.draw_header(0x80, segs * segs * 4)
    def sphere_pt(iu: int, iv: int):
        u = -0.5 + iu / segs
        v = -0.5 + iv / segs
        phi = u * math.pi * 0.85
        theta = v * math.pi * 0.85
        nx = math.sin(phi) * math.cos(theta)
        ny = math.sin(theta)
        nz = math.cos(phi) * math.cos(theta)
        return (nx * 1.4, ny * 1.4, -4.0 + nz * 1.4, nx, ny, nz)

    for iv in range(segs):
        for iu in range(segs):
            for (du, dv) in ((0, 0), (1, 0), (1, 1), (0, 1)):
                px, py, pz, nx, ny, nz = sphere_pt(iu + du, iv + dv)
                f1.f32(px); f1.f32(py); f1.f32(pz)
                f1.f32(nx); f1.f32(ny); f1.f32(nz)

    f1.copy_disp(clear=True, clear_rgb=(12, 14, 22))
    f1.pad32()
    write_dff(out_dir / "13_xf_lighting_spec.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf)], "SYN013")


def test_14_tex_formats_cmpr_ia(out_dir: Path) -> None:
    """Test 6 GX texture formats in a 3x2 grid: CMPR, RGB565, RGB5A3, IA8, I4, CI4+IA8 TLUT."""
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.copy_disp(clear=True, clear_rgb=(24, 24, 30))
    f0.pad32()

    w, h = 64, 64
    # 1) CMPR (DXT1, fmt=14)
    def cmpr_blk(bx: int, by: int):
        if (bx + by) & 1:
            return (0xF800, 0x07E0, 0x0055AAFF)  # red -> green 4-color gradient
        return (0x001F, 0xFFE0, 0x1B1B1B1B)      # blue < yellow (3-color + transparent)
    b_cmpr = encode_cmpr_tiled(w, h, cmpr_blk)
    # 2) RGB565 (fmt=4)
    b_565 = encode_rgb565_tiled(w, h, lambda x, y: (x * 4, y * 4, 255 - ((x + y) * 2)))
    # 3) RGB5A3 (fmt=5) with opaque + translucent checkerboard
    b_5a3 = encode_rgb5a3_tiled(w, h, lambda x, y: (240, y * 4, x * 4, 255 if ((x >> 3) ^ (y >> 3)) & 1 else 110))
    # 4) IA8 (fmt=3)
    b_ia8 = encode_ia8_tiled(w, h, lambda x, y: ((x * 4) & 0xFF, (y * 4) & 0xFF))
    # 5) I4 (fmt=0)
    b_i4 = encode_i4_tiled(w, h, lambda x, y: ((x * 2 + y * 2) & 0xFF))
    # 6) CI4 (fmt=8) + 16-entry RGB565 TLUT (tlut_fmt=1)
    b_ci4 = encode_ci4_tiled(w, h, lambda x, y: ((x >> 2) + (y >> 3)) & 0xF)
    pal16 = bytearray()
    for i in range(16):
        r = (i * 17) & 0xFF
        g = ((15 - i) * 17) & 0xFF
        b = ((i * 37) & 0xFF)
        pal16.extend(struct.pack(">H", ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)))

    addrs = [0x00400000 + i * 0x10000 for i in range(7)]
    updates = [
        MemoryUpdate(0, addrs[0], b_cmpr, MU_TEXTURE_MAP),
        MemoryUpdate(0, addrs[1], b_565, MU_TEXTURE_MAP),
        MemoryUpdate(0, addrs[2], b_5a3, MU_TEXTURE_MAP),
        MemoryUpdate(0, addrs[3], b_ia8, MU_TEXTURE_MAP),
        MemoryUpdate(0, addrs[4], b_i4, MU_TEXTURE_MAP),
        MemoryUpdate(0, addrs[5], b_ci4, MU_TEXTURE_MAP),
        MemoryUpdate(0, addrs[6], bytes(pal16), MU_TMEM),
    ]

    f1 = FifoBuilder()
    enable_tex0_pipeline(f1, w, h, tev_modulate=False)
    # Enable standard alpha blending so RGB5A3/IA8/CMPR alpha is visible!
    f1.bp(0x41, (1 << 0) | (1 << 3) | (1 << 4) | (5 << 5) | (4 << 8))
    # Load 16-entry TLUT (32B = 1 line) into TMEM 0x040000
    tlut_tmem = 0x040000
    f1.bp(0x64, (addrs[6] >> 5) & 0xFFFFFF)
    f1.bp(0x65, ((tlut_tmem >> 9) & 0x3FF) | (1 << 10))

    specs = [
        (addrs[0], 14, None, 0),
        (addrs[1], 4, None, 0),
        (addrs[2], 5, None, 0),
        (addrs[3], 3, None, 0),
        (addrs[4], 0, None, 0),
        (addrs[5], 8, tlut_tmem, 1),
    ]
    for idx, (addr, fmt, tmem, tfmt) in enumerate(specs):
        col = idx % 3
        row = idx // 3
        x0 = 35 + col * 195
        y0 = 35 + row * 215
        bind_texture_bp(f1, 0, addr, w, h, fmt=fmt, linear=False, tlut_tmem_addr=tmem, tlut_fmt=tfmt)
        emit_quad_direct_uv(f1, x0, y0, x0 + 180, y0 + 195, -0.5, (255, 255, 255, 255))

    f1.copy_disp(clear=True, clear_rgb=(24, 24, 30))
    f1.pad32()
    write_dff(out_dir / "14_tex_formats_cmpr_ia.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf, updates)], "SYN014")


def test_15_tex_wrap_mirror_mip(out_dir: Path) -> None:
    """Test CLAMP / REPEAT / MIRROR wrap modes + RGBA8 mipmap levels (0..3) with distinct per-mip colors."""
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.copy_disp(clear=True, clear_rgb=(16, 20, 26))
    f0.pad32()

    tex_phys = 0x00400000
    # 64x64 mip0 (red/blue checker), 32x32 mip1 (green), 16x16 mip2 (yellow), 8x8 mip3 (magenta)
    mip0 = encode_rgba8_tiled(64, 64, lambda x, y: (230, 50, 50, 255) if ((x >> 3) ^ (y >> 3)) & 1 else (50, 90, 230, 255))
    mip1 = encode_rgba8_tiled(32, 32, lambda x, y: (40, 220, 80, 255))
    mip2 = encode_rgba8_tiled(16, 16, lambda x, y: (240, 220, 40, 255))
    mip3 = encode_rgba8_tiled(8, 8, lambda x, y: (220, 50, 220, 255))
    tex_bytes = mip0 + mip1 + mip2 + mip3

    f1 = FifoBuilder()
    updates = [MemoryUpdate(0, tex_phys, tex_bytes, MU_TEXTURE_MAP)]
    enable_tex0_pipeline(f1, 64, 64, tev_modulate=False)
    bind_texture_bp(f1, 0, tex_phys, 64, 64, fmt=6, linear=True)

    # Top row: 3 wrap modes with UVs in [-0.5, 2.5] (mip0 only)
    for idx, wrap in enumerate((0, 1, 2)):  # 0=CLAMP, 1=REPEAT, 2=MIRROR
        f1.bp(0x80, (wrap << 0) | (wrap << 2) | (1 << 4) | (4 << 5))
        f1.bp(0x84, 0)  # maxLod = 0
        x0 = 30 + idx * 200
        emit_quad_direct_uv(f1, x0, 25, x0 + 180, 205, -0.5, (255, 255, 255, 255), -0.5, -0.5, 2.5, 2.5)

    # Bottom half: perspective receding floor with LIN_MIP_LIN (min_filter=6 << 5) and maxLod=3 (bits 8..15 = 0x30)
    set_perspective_proj(f1, 55.0, 640.0 / 480.0, 0.5, 80.0)
    f1.bp(0x80, (1 << 0) | (1 << 2) | (1 << 4) | (6 << 5))  # REPEAT, mag=LIN, min=LIN_MIP_LIN(6)
    f1.bp(0x84, (0x30 << 8) | 0x00)  # min_lod=0, max_lod=3.0 (4.4 fixed -> 0x30)
    f1.draw_header(0x80, 4)
    f1.f32(-6.0); f1.f32(-1.8); f1.f32(-2.0);  f1.rgba8(255, 255, 255, 255); f1.f32(0.0);  f1.f32(0.0)
    f1.f32(6.0);  f1.f32(-1.8); f1.f32(-2.0);  f1.rgba8(255, 255, 255, 255); f1.f32(8.0);  f1.f32(0.0)
    f1.f32(6.0);  f1.f32(-0.1); f1.f32(-40.0); f1.rgba8(255, 255, 255, 255); f1.f32(8.0);  f1.f32(24.0)
    f1.f32(-6.0); f1.f32(-0.1); f1.f32(-40.0); f1.rgba8(255, 255, 255, 255); f1.f32(0.0);  f1.f32(24.0)

    f1.copy_disp(clear=True, clear_rgb=(16, 20, 26))
    f1.pad32()
    write_dff(out_dir / "15_tex_wrap_mirror_mip.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf, updates)], "SYN015")


def test_16_dual_tex_postmtx(out_dir: Path) -> None:
    """Test XF_DUALTEX=1 + non-identity post-texture matrix (rotation + scale + offset)."""
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.copy_disp(clear=True, clear_rgb=(20, 24, 30))
    f0.pad32()

    tex_phys = 0x00400000
    w, h = 64, 64
    tex_bytes = encode_rgba8_tiled(
        w, h,
        lambda x, y: (x * 4, y * 4, 220 if ((x >> 3) ^ (y >> 3)) & 1 else 30, 255),
    )

    f1 = FifoBuilder()
    updates = [MemoryUpdate(0, tex_phys, tex_bytes, MU_TEXTURE_MAP)]
    enable_tex0_pipeline(f1, w, h, tev_modulate=False)
    bind_texture_bp(f1, 0, tex_phys, w, h, fmt=6, linear=True)
    f1.bp(0x80, (1 << 0) | (1 << 2) | (1 << 4) | (4 << 5))  # REPEAT

    # Enable DUALTEX (0x1012 = 1)
    f1.xf_u32(0x1012, [1])
    # Load post-tex matrix 0 at xfMem[0x500]: 30-deg rotation + 2x scale + (0.25, 0.15) translation
    c, s = math.cos(math.radians(30.0)) * 2.0, math.sin(math.radians(30.0)) * 2.0
    f1.xf_f32(0x0500, [c, -s, 0.25, 0.0, s, c, 0.15, 0.0, 0.0, 0.0, 1.0, 0.0])
    # Left quad: postMtxInfo[0] = index 0, normalize = 0
    f1.xf_u32(0x1050, [0])
    emit_quad_direct_uv(f1, 40, 60, 300, 420, -0.5, (255, 255, 255, 255))

    # Right quad: postMtxInfo[0] = index 0, normalize = 1 (bit 8)
    f1.xf_u32(0x1050, [1 << 8])
    emit_quad_direct_uv(f1, 340, 60, 600, 420, -0.5, (255, 255, 255, 255))

    f1.copy_disp(clear=True, clear_rgb=(20, 24, 30))
    f1.pad32()
    write_dff(out_dir / "16_dual_tex_postmtx.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf, updates)], "SYN016")


def test_17_zfreeze_plane(out_dir: Path) -> None:
    """Test hardware zFreeze (BP 0x00 bit 19) using a sloped reference triangle depth plane."""
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.bp(0x40, (1 << 0) | (3 << 1) | (1 << 4))
    f0.copy_disp(clear=True, clear_rgb=(22, 22, 28))
    f0.pad32()

    f1 = FifoBuilder()
    f1.bp(0x40, (1 << 0) | (3 << 1) | (1 << 4))
    # 1) Draw a flat blue reference quad at z = -0.5 across the center
    emit_quad_direct(f1, 80, 80, 560, 400, -0.5, (50, 90, 220, 255))

    # 2) Draw a sloped reference triangle (color_update=0, depth_update=0) with z=-0.2 on left, z=-0.8 on right
    # Hardware captures its screen-space depth plane equation for zFreeze!
    f1.bp(0x40, 0)  # zmode off
    f1.bp(0x41, 0)  # color/alpha update off
    f1.draw_header(0x90, 3)
    f1.f32(80.0);  f1.f32(80.0);  f1.f32(-0.2); f1.rgba8(0, 0, 0, 255)
    f1.f32(560.0); f1.f32(80.0);  f1.f32(-0.8); f1.rgba8(0, 0, 0, 255)
    f1.f32(80.0);  f1.f32(400.0); f1.f32(-0.2); f1.rgba8(0, 0, 0, 255)

    # 3) Enable zFreeze (BP 0x00 bit 19), re-enable color_update + depth test LEQUAL,
    #    and draw a bright yellow quad at z = -0.9 (which WOULD fail LEQUAL against -0.5 without zFreeze,
    #    but WITH zFreeze its left half uses z in [-0.2..-0.5] and passes!)
    f1.bp(0x00, (1 << 19) | (1 << 4))
    f1.bp(0x40, (1 << 0) | (3 << 1) | (1 << 4))
    f1.bp(0x41, (1 << 3) | (1 << 4))
    emit_quad_direct(f1, 100, 100, 540, 380, -0.9, (240, 210, 40, 255))

    f1.bp(0x00, (1 << 4))  # turn zFreeze back off
    f1.copy_disp(clear=True, clear_rgb=(22, 22, 28))
    f1.pad32()
    write_dff(out_dir / "17_zfreeze_plane.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf)], "SYN017")


def test_18_depth_inverted_range(out_dir: Path) -> None:
    """Test inverted depth range (nearZ=1.0 > farZ=0.0 in XF_VIEWPORT) with GEQUAL depth test."""
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.bp(0x40, (1 << 0) | (6 << 1) | (1 << 4))  # GEQUAL = 6, depth update on
    f0.copy_disp(clear=True, clear_rgb=(18, 22, 28), clear_z=0)
    f0.pad32()

    f1 = FifoBuilder()
    f1.bp(0x40, (1 << 0) | (6 << 1) | (1 << 4))  # GEQUAL = 6
    # Inverted viewport depth: nearZ=1.0, farZ=0.0 -> zRange = (far - near)*16777215 = -16777215, farZ = 0
    f1.xf_f32(0x101A, [320.0, -240.0, -16777215.0, 342.0 + 320.0, 342.0 + 240.0, 0.0])

    # Near red quad at z=-0.2 (z_ndc=-0.8 -> z_screen = (-0.8)*(-16777215) + 0 = 0.8 * max)
    emit_quad_direct(f1, 80, 80, 400, 360, -0.2, (230, 60, 60, 255))
    # Far blue quad at z=-0.7 (z_ndc=-0.3 -> z_screen = 0.3 * max -> fails GEQUAL behind red, passes over clear_z=0!)
    emit_quad_direct(f1, 240, 120, 560, 400, -0.7, (60, 120, 240, 255))

    f1.copy_disp(clear=True, clear_rgb=(18, 22, 28), clear_z=0)
    f1.pad32()
    write_dff(out_dir / "18_depth_inverted_range.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf)], "SYN018")


def test_19_dst_alpha_blend(out_dir: Path) -> None:
    """Test GX_BM_SUBTRACT + Constant Dst Alpha (BP 0x42) + GX_BL_DSTALPHA / INVDSTALPHA."""
    bp, cp, xm, xr = make_base_state()
    # Set EFB pixel format to RGBA6_Z24 (BP 0x43 = 1) so EFB has a real destination alpha channel!
    bp[0x43] = 1
    f0 = FifoBuilder()
    f0.copy_disp(clear=True, clear_rgb=(30, 30, 40), clear_a=64)
    f0.pad32()

    f1 = FifoBuilder()
    f1.bp(0x43, 1)  # GX_PF_RGBA6_Z24
    # Base bright quad with alpha=96 written via constant alpha (BP 0x42 = (1<<8) | 96)
    f1.bp(0x42, (1 << 8) | 96)
    emit_quad_direct(f1, 60, 60, 580, 420, -0.5, (200, 180, 160, 255))
    f1.bp(0x42, 0)  # disable constant alpha

    # Left overlay: GX_BL_DSTALPHA (6) / GX_BL_INVDSTALPHA (7) -> blends using stored EFB alpha (96/255)!
    f1.bp(0x41, (1 << 0) | (1 << 3) | (1 << 4) | (7 << 5) | (6 << 8))
    emit_quad_direct(f1, 90, 90, 300, 390, -0.5, (40, 220, 80, 255))

    # Right overlay: GX_BM_SUBTRACT (bit 11 = 1, blend_enable = 1) -> dst - src
    f1.bp(0x41, (1 << 11) | (1 << 0) | (1 << 3) | (1 << 4) | (1 << 5) | (1 << 8))
    emit_quad_direct(f1, 340, 90, 550, 390, -0.5, (140, 80, 20, 255))

    f1.copy_disp(clear=True, clear_rgb=(30, 30, 40), clear_a=64)
    f1.pad32()
    write_dff(out_dir / "19_dst_alpha_blend.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf)], "SYN019")


def test_20_point_line_size(out_dir: Path) -> None:
    """Test hardware GX_POINTS (0xB8) and GX_LINES (0xA8) with BP 0x22 SU_LPSIZE."""
    bp, cp, xm, xr = make_base_state()
    f0 = FifoBuilder()
    f0.copy_disp(clear=True, clear_rgb=(16, 18, 26))
    f0.pad32()

    f1 = FifoBuilder()
    # Points of size 6, 18, 36, 60 (in 1/6th px -> 1px, 3px, 6px, 10px)
    for i, psz in enumerate((6, 18, 36, 60)):
        f1.bp(0x22, (psz << 8) | 6)
        f1.draw_header(0xB8, 3)  # GX_POINTS, vtxfmt 0
        y = 90.0 + i * 70.0
        for j, c in enumerate(((255, 80, 80, 255), (80, 255, 100, 255), (80, 140, 255, 255))):
            f1.f32(100.0 + j * 80.0); f1.f32(y); f1.f32(-0.5); f1.rgba8(*c)

    # Lines of width 6, 18, 36, 60 (in 1/6th px -> 1px, 3px, 6px, 10px)
    for i, lsz in enumerate((6, 18, 36, 60)):
        f1.bp(0x22, (6 << 8) | lsz)
        f1.draw_header(0xA8, 2)  # GX_LINES, vtxfmt 0
        y = 90.0 + i * 70.0
        f1.f32(340.0); f1.f32(y);        f1.f32(-0.5); f1.rgba8(255, 220, 60, 255)
        f1.f32(580.0); f1.f32(y + 40.0); f1.f32(-0.5); f1.rgba8(60, 220, 255, 255)

    f1.copy_disp(clear=True, clear_rgb=(16, 18, 26))
    f1.pad32()
    write_dff(out_dir / "20_point_line_size.dff", bp, cp, xm, xr, [Frame(f0.buf), Frame(f1.buf)], "SYN020")


TESTS = [
    test_01_clear_color,
    test_02_direct_vtxcolor_tri,
    test_03_tev_kcolor_combine,
    test_04_blend_alpha_depth,
    test_05_indexed_tex_rgba8,
    test_06_palette_ci8_tmem,
    test_07_efb_copy_tex,
    test_08_logic_op_xor,
    test_09_tev_wrap_comp,
    test_10_tev_swap_table,
    test_11_indtex_warp,
    test_12_fog_linear_exp,
    test_13_xf_lighting_spec,
    test_14_tex_formats_cmpr_ia,
    test_15_tex_wrap_mirror_mip,
    test_16_dual_tex_postmtx,
    test_17_zfreeze_plane,
    test_18_depth_inverted_range,
    test_19_dst_alpha_blend,
    test_20_point_line_size,
]


def main() -> None:
    ap = argparse.ArgumentParser(description="Generate synthetic GX hardware .dff test suite.")
    ap.add_argument("out_dir", type=Path, help="Output directory for generated .dff files")
    args = ap.parse_args()
    args.out_dir.mkdir(parents=True, exist_ok=True)
    for fn in TESTS:
        fn(args.out_dir)
        print(f"Generated {fn.__name__}")


if __name__ == "__main__":
    main()
