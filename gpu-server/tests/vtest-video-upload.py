#!/usr/bin/env python3
"""Video-frame uploads through the guest's COPY_TRANSFER3D path, end to end on the real gpud code, the RAMMAP library and vrend, every texel read back and compared.

usage: vtest-video-upload.py build/gpud/host-virgl-inplace/gpud-host-inplace [--frames N] [--ctxs N] [--big] [--control] [--hazard] [--only WxH:kind] [--reread] [--buffers BYTES]

What a guest's Mesa virgl driver (a browser's GPU process uploading decoded video) does to the host, with the words the core sends (the same wire as vtest-attach-runs.py): a new
2D texture per plane and frame (R8, RG8 for NV12's chroma, RGBA8), its guest backing attached as the scattered 4 KiB-page runs the kernel's scatterlist gives, a staging buffer
(PIPE_BUFFER, backing again scattered runs, written by the "CPU" at a sub-allocated offset with the decoder's own row stride) and one SUBMIT_3D per frame holding a COPY_TRANSFER3D per
plane (staging iov -> texture); then the same texture is copied back (FROM_HOST) into a second staging buffer and compared texel for texel, and the guest pages of both staging buffers
are reused by the next frame (the pool hands out the pages that were freed last, as the guest allocator does).  The connections are the contexts of one client (Spotify's GL contexts 22,
23 and 18 plus a compositor): each runs in its own thread with its own resource ids and its own share of guest RAM.

--hazard: the staging pages are overwritten as soon as the frame's fence has signalled, before the read-back is submitted (a guest that reuses its staging buffer when the fence signals): the frame
must still arrive intact.  --control: one expected texel is wrong on purpose; the run must report it (the comparison works).  --only WxH:kind runs one frame shape (i420, nv12, rgba),
--reread reads a mismatching texture again after 300 ms (late data or lost data), --buffers N replaces the frames by round trips of one scattered N-byte buffer through TRANSFER3D (the windows
alone).  Every submission is a SUBMIT_CMD2 with a fence, waited for as the core does, and the run checks the `gpud res create|attach|unref|xfer` lines gpud logs (vtest/gpud_res_trace.h):
every kind present, the transfers decoded as sent, each kind within its bucket.

Host software GL (Zink on lavapipe, or llvmpipe with the default renderer) is only the native fixture renderer, never guest acceptance.  The fake core's sceKernelMunmap (compositor/tests/
rammap-fake-core.h) must keep a window's range held; with a real munmap this test lost data and crashed in about one run in four (see gpu-server/DESIGN.md)."""
import argparse
import errno
import importlib.util
import os
from pathlib import Path
import random
import select
import re
import struct
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('vtest_import', Path(__file__).with_name('vtest-import.py'))
wire = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wire)
SUBMIT2, SYNC_CREATE, SYNC_WAIT = 24, 19, 23
GET_PARAM, CREATE, UNREF_GLOBAL, ATTACH_RUNS, GET_STATUS = 15, 0x102, wire.RES_UNREF, 0x10A, 0x109
PARAM_ATTACH_RUNS = 0x10A1
PARAM_TRANSFER_STATUS = 0x10A6               # a status word before every TRANSFER_GET / TRANSFER_PUT result
TRANSFER_GET, TRANSFER_PUT = 4, 5
CCMD_COPY_TRANSFER3D = 45
COPY_SYNC, COPY_FROM_HOST = 1, 2
F_R8, F_RG8, F_RGBA8, F_BUFFER = 64, 65, 67, 64
F_RGB10 = 8                                   # VIRGL_FORMAT_R10G10B10A2_UNORM: the 426x320 / 480x360 frames of Spotify's video (collector pf209, `gpud res create`)
BIND_RENDER_TARGET = 1 << 1
BIND_SAMPLER_VIEW = 1 << 3
BIND_SPOTIFY_VIDEO = 0x14000a                 # render target | sampler view | scanout | shared: the bind flags those frames are created with
PAGE = 4096
WATCH_BURST, WATCH_PER_S = 400, 10             # vtest/gpud_res_watch.h: the lines of a watched texture (R10G10B10A2 with the scanout bind: Spotify's video) have a bucket of their own
RAM = 1 << 30
REGION = 128 << 20            # guest RAM share of one connection
STAGING = 1 << 20             # Mesa's staging buffer, sub-allocated bump-wise


def cmd0(op, length):
    return op | (length << 16)


def run_words(runs):
    out = []
    for off, length in runs:
        out += [off & 0xffffffff, off >> 32, length]
    return out


class Pages:
    """The guest's page allocator: random pages of the connection's share, the freed ones handed out first again (LIFO), physically adjacent pages merged into one run (the scatterlist)."""

    def __init__(self, base, size, seed):
        self.free = list(range(base // PAGE, (base + size) // PAGE))
        self.rng = random.Random(seed)
        self.rng.shuffle(self.free)

    def alloc(self, nbytes):
        pages = [self.free.pop() for _ in range((nbytes + PAGE - 1) // PAGE)]
        pages.sort()
        runs = []
        for p in pages:
            if runs and runs[-1][0] + runs[-1][1] == p * PAGE:
                runs[-1][1] += PAGE
            else:
                runs.append([p * PAGE, PAGE])
        return [tuple(r) for r in runs]

    def release(self, runs):
        for off, length in runs:
            self.free.extend(range(off // PAGE, (off + length) // PAGE))


class Guest:
    def __init__(self, fd):
        self.fd = fd

    def write(self, runs, off, data):
        """Writes `data` at byte `off` of a resource whose backing is `runs`."""
        pos = 0
        for roff, rlen in runs:
            if off < pos + rlen and data:
                start = off - pos if off > pos else 0
                n = min(rlen - start, len(data))
                os.pwrite(self.fd, data[:n], roff + start)
                data, off = data[n:], off + n
            pos += rlen
        assert not data, 'write past the backing'

    def read(self, runs, off, n):
        out, pos = [], 0
        for roff, rlen in runs:
            if off < pos + rlen and n:
                start = off - pos if off > pos else 0
                k = min(rlen - start, n)
                out.append(os.pread(self.fd, k, roff + start))
                off, n = off + k, n - k
            pos += rlen
        assert not n, 'read past the backing'
        return b''.join(out)


def plane_bytes(rng, w, h, bpp):
    return rng.randbytes(w * h * bpp)


class Client(threading.Thread):
    def __init__(self, idx, path, guest, args, results):
        super().__init__(name='ctx%d' % idx)
        self.idx, self.path, self.guest, self.args, self.results = idx, path, guest, args, results
        self.conn = wire.Conn(path, 'video-upload-%d' % idx, capset=2)
        self.pages = Pages(idx * REGION + (16 << 20), REGION - (16 << 20), 1000 + idx)
        self.rng = random.Random(7 * idx + 1)
        self.next_id = 1000 + idx * 100000
        self.bad = 0
        self.first = ''
        self.planes = 0
        self.errors = []
        self.sync, self.value = None, 0

    def rid(self):
        self.next_id += 1
        return self.next_id

    def status(self, cmd, words):
        self.conn.send(cmd, words)
        return self.conn.recv(cmd, 1)[0]

    def submit(self, words):
        """SUBMIT_CMD2 with a fence, as the core sends a guest GL submission, and the wait on the fence that retires it (the guest reuses its staging memory only after that), then the status."""
        if self.sync is None:
            self.conn.send(SYNC_CREATE, [0, 0])
            self.sync, = self.conn.recv(SYNC_CREATE, 1)
        self.value += 1
        self.conn.send(SUBMIT2, [1, 1, 9, len(words), 9 + len(words), 1, 0, 0, 0] + words + [self.sync, self.value, 0])
        self.conn.send(SYNC_WAIT, [0, 20000, self.sync, self.value, 0])
        self.conn.recv(SYNC_WAIT, 0)
        fd = self.conn.recv_fd()
        ready, _, _ = select.select([fd], [], [], 20)
        if not ready:
            os.close(fd)
            raise RuntimeError('fence %d never signalled' % self.value)
        os.read(fd, 1)
        os.close(fd)
        self.conn.send(GET_STATUS)
        return self.conn.recv(GET_STATUS, 1)[0]

    def create(self, target, fmt, bind, w, h, nbytes):
        rid = self.rid()
        if self.status(CREATE, [rid, target, fmt, bind, w, h, 1, 1, 0, 0, 0]) != 0:
            raise RuntimeError('CREATE %d failed' % rid)
        runs = self.pages.alloc(nbytes)
        for start in range(0, len(runs), 128):
            chunk = runs[start:start + 128]
            rc = self.status(ATTACH_RUNS, [rid, len(runs), start, len(chunk)] + run_words(chunk))
            if rc != 0:
                raise RuntimeError('ATTACH_RUNS %d -> %d' % (rid, rc))
        return rid, runs

    def release(self, rid, runs):
        self.conn.send(UNREF_GLOBAL, [rid])
        self.pages.release(runs)

    def frame(self, kind, w, h, frame):
        cw, ch = (w + 1) // 2, (h + 1) // 2
        planes = {'i420': [(w, h, 1, F_R8), (cw, ch, 1, F_R8), (cw, ch, 1, F_R8)],
                  'nv12': [(w, h, 1, F_R8), (cw, ch, 2, F_RG8)],
                  'rgba': [(w, h, 4, F_RGBA8)],
                  'rgb10': [(w, h, 4, F_RGB10)]}[kind]
        # the sub-allocated staging buffer of the frame: every plane at an offset aligned to 16, the decoder's row stride (the width, or padded to 16/64)
        pad = self.rng.choice((0, 16, 64))
        offs, strides, total = [], [], 0
        for pw, ph, bpp, _ in planes:
            stride = ((pw * bpp + pad - 1) // pad * pad) if pad else pw * bpp
            total = (total + 15) // 16 * 16
            offs.append(total)
            strides.append(stride)
            total += stride * ph
        stg, stg_runs = self.create(0, F_BUFFER, 16, max(total, 64), 1, max(total, 64))
        want = []
        tex = []
        words = []
        for i, (pw, ph, bpp, fmt) in enumerate(planes):
            data = plane_bytes(self.rng, pw, ph, bpp)
            want.append(data)
            if self.args.control and i == 0 and frame == 1:
                bad = bytearray(data)
                bad[(ph // 2) * pw * bpp + (pw // 2) * bpp] ^= 0x55
                want[-1] = bytes(bad)
            rows = [data[y * pw * bpp:(y + 1) * pw * bpp] for y in range(ph)]
            buf = b''.join(r + b'\xEE' * (strides[i] - len(r)) for r in rows)
            self.guest.write(stg_runs, offs[i], buf)
            # Mesa: a staged texture gets one page of backing, a SHARED one (the video frames) the whole size
            t, truns = self.create(2, fmt, BIND_SPOTIFY_VIDEO if fmt == F_RGB10 else BIND_SAMPLER_VIEW, pw, ph, pw * ph * bpp if fmt == F_RGB10 else 1)
            tex.append((t, truns))
            words += [cmd0(CCMD_COPY_TRANSFER3D, 14), t, 0, 0, strides[i], 0, 0, 0, 0, pw, ph, 1, stg, offs[i], COPY_SYNC]
        if self.submit(words) != 0:
            raise RuntimeError('frame %d upload submit refused' % frame)
        if self.args.hazard:
            for off, length in stg_runs:   # the guest reuses its staging buffer as the fence signals
                os.pwrite(self.guest.fd, b'\xAA' * length, off)
        back_total = sum(pw * bpp * ph for pw, ph, bpp, _ in planes)
        rb, rb_runs = self.create(0, F_BUFFER, 16, max(back_total, 64), 1, max(back_total, 64))
        words, pos, rb_offs = [], 0, []
        for i, (pw, ph, bpp, fmt) in enumerate(planes):
            rb_offs.append(pos)
            words += [cmd0(CCMD_COPY_TRANSFER3D, 14), tex[i][0], 0, 0, pw * bpp, 0, 0, 0, 0, pw, ph, 1, rb, pos, COPY_SYNC | COPY_FROM_HOST]
            pos += pw * bpp * ph
        if self.submit(words) != 0:
            raise RuntimeError('frame %d read-back submit refused' % frame)
        for i, (pw, ph, bpp, fmt) in enumerate(planes):
            got = self.guest.read(rb_runs, rb_offs[i], pw * bpp * ph)
            self.planes += 1
            if got != want[i]:
                self.bad += 1
                if not self.first:
                    k = next(j for j in range(len(got)) if got[j] != want[i][j])
                    bad_bytes = sum(1 for a, b in zip(got, want[i]) if a != b)
                    pos = rb_offs[i] + k
                    where, at = 0, 0
                    for where, (roff, rlen) in enumerate(rb_runs):
                        if pos < at + rlen:
                            break
                        at += rlen
                    zeros = sum(1 for a, b in zip(got, want[i]) if a == 0 and b != 0)
                    self.first = ('%s %dx%d plane %d frame %d first texel byte %d got 0x%02x want 0x%02x (%d bad bytes, %d of them zero); read-back run %d/%d (guest 0x%x +%d, %d bytes, %d into it)' % (
                        kind, w, h, i, frame, k, got[k], want[i][k], bad_bytes, zeros, where, len(rb_runs), rb_runs[where][0], at, rb_runs[where][1], pos - at))
                    if self.args.reread:
                        # was the data late, or never there: read the same texture again after a pause
                        time.sleep(0.3)
                        pw2, ph2, bpp2, _ = planes[i]
                        rb2, rb2_runs = self.create(0, F_BUFFER, 16, max(pw2 * bpp2 * ph2, 64), 1, max(pw2 * bpp2 * ph2, 64))
                        rc = self.submit([cmd0(CCMD_COPY_TRANSFER3D, 14), tex[i][0], 0, 0, pw2 * bpp2, 0, 0, 0, 0, pw2, ph2, 1, rb2, 0, COPY_SYNC | COPY_FROM_HOST])
                        again = self.guest.read(rb2_runs, 0, pw2 * bpp2 * ph2)
                        self.first += '; read again after 300 ms (submit rc=%d): %s' % (rc, 'COMPLETE (the first read-back came before the data)' if again == want[i] else 'still wrong (%d bad bytes)' % sum(1 for a, b in zip(again, want[i]) if a != b))
                        self.release(rb2, rb2_runs)
        for rid, runs in [(stg, stg_runs), (rb, rb_runs)] + tex:
            self.release(rid, runs)

    def vtest_frame(self, w, h, fmt, bind, n):
        """What the core does for a guest's TRANSFER_TO_HOST_3D / FROM_HOST_3D of a texture with its whole backing (a SHARED one: Mesa maps the buffer and queues a transfer, no staging): vtest TRANSFER_PUT with
        the frame's bytes at the buffer's row pitch (a pitch padded as a GBM buffer's is), then TRANSFER_GET of the same box; the rows must come back as they went."""
        if not hasattr(self, 'put_ready'):
            self.conn.send(GET_PARAM, [PARAM_TRANSFER_STATUS])
            self.conn.recv(GET_PARAM, 2)
            self.put_ready = True
        rid, runs = self.create(2, fmt, bind, w, h, w * h * 4)
        row = w * 4
        for pitch in (row, (row + 63) // 64 * 64, (row + 255) // 256 * 256):
            rows = [self.rng.randbytes(row) for _ in range(h)]
            blob = b''.join(r + b'\xEE' * (pitch - row) for r in rows)[:pitch * (h - 1) + row]
            padded = blob + b'\0' * (-len(blob) % 4)
            box = [rid, 0, pitch, 0, 0, 0, 0, w, h, 1, len(blob)]
            self.conn.send(TRANSFER_PUT, box + list(struct.unpack('=%dI' % (len(padded) // 4), padded)))
            st = struct.unpack('=I', self.recv_exact(4))[0]
            self.conn.send(TRANSFER_GET, box)
            gst = struct.unpack('=I', self.recv_exact(4))[0]
            self.planes += 1
            if st or gst:
                self.bad += 1
                self.first = self.first or '%dx%d fmt %d bind %#x pitch %d: PUT status %d, GET status %d' % (w, h, fmt, bind, pitch, st, gst)
                continue
            got = self.recv_exact(len(blob))
            back = [got[y * pitch:y * pitch + row] for y in range(h)]
            if back != rows:
                self.bad += 1
                y = next(i for i in range(h) if back[i] != rows[i])
                self.first = self.first or '%dx%d fmt %d bind %#x pitch %d: row %d of %d differs after a PUT/GET round trip (%d rows differ)' % (
                    w, h, fmt, bind, pitch, y, h, sum(1 for a, b in zip(back, rows) if a != b))
        self.release(rid, runs)

    def recv_exact(self, n):
        data = bytearray()
        while len(data) < n:
            part = self.conn.s.recv(n - len(data))
            if not part:
                raise RuntimeError('vtest EOF')
            data.extend(part)
        return bytes(data)

    def clear_frame(self, w, h, fmt, bind, n):
        """The render half of Spotify's overlay frames, on the host's GL: a surface of the texture as the framebuffer, a CLEAR to a colour whose 10-bit (or 8-bit) channels are known, then the texture
        copied back (COPY_TRANSFER3D FROM_HOST) and every texel compared with the packed colour: R in the low bits for R10G10B10A2, bytes R G B A for R8G8B8A8."""
        tex, truns = self.create(2, fmt, bind | BIND_RENDER_TARGET, w, h, w * h * 4)
        rb, rb_runs = self.create(0, F_BUFFER, 16, w * h * 4, 1, w * h * 4)
        if fmt == F_RGB10:
            chan = [self.rng.randrange(1024), self.rng.randrange(1024), self.rng.randrange(1024), self.rng.randrange(4)]
            colour = [chan[0] / 1023.0, chan[1] / 1023.0, chan[2] / 1023.0, chan[3] / 3.0]
            texel = chan[0] | chan[1] << 10 | chan[2] << 20 | chan[3] << 30
            want = struct.pack('=I', texel) * (w * h)
        else:
            chan = [self.rng.randrange(256) for _ in range(4)]
            colour = [c / 255.0 for c in chan]
            want = bytes(chan) * (w * h)
        self.surfaces = getattr(self, 'surfaces', 0) + 1
        surf = 7000 + self.surfaces
        words = [1 | (8 << 8) | (5 << 16), surf, tex, fmt, 0, 0,                                         # CREATE_OBJECT SURFACE: handle, resource, format, level, layers
                 5 | (3 << 16), 1, 0, surf,                                                           # SET_FRAMEBUFFER_STATE: one colour buffer, no depth
                 7 | (8 << 16), 0x4] + [struct.unpack('=I', struct.pack('=f', c))[0] for c in colour] + [0, 0, 0]   # CLEAR PIPE_CLEAR_COLOR0
        if self.submit(words) != 0:
            raise RuntimeError('clear submit refused (fmt %d)' % fmt)
        if self.submit([cmd0(CCMD_COPY_TRANSFER3D, 14), tex, 0, 0, w * 4, 0, 0, 0, 0, w, h, 1, rb, 0, COPY_SYNC | COPY_FROM_HOST]) != 0:
            raise RuntimeError('read-back refused (fmt %d)' % fmt)
        got = self.guest.read(rb_runs, 0, w * h * 4)
        self.planes += 1
        if got != want:
            self.bad += 1
            k = next(j for j in range(len(got)) if got[j] != want[j])
            self.first = self.first or 'clear fmt %d %dx%d bind %#x: texel %d reads 0x%s, expected 0x%s (%d texels differ)' % (
                fmt, w, h, bind, k // 4, got[k // 4 * 4:k // 4 * 4 + 4][::-1].hex(), want[:4][::-1].hex(), sum(1 for i in range(0, len(got), 4) if got[i:i + 4] != want[i:i + 4]))
        if self.submit([3 | (8 << 8) | (1 << 16), surf]) != 0:        # DESTROY_OBJECT SURFACE
            raise RuntimeError('surface destroy refused (fmt %d)' % fmt)
        self.release(tex, truns)
        self.release(rb, rb_runs)

    def buffer_roundtrip(self, nbytes, n):
        """TRANSFER3D to the host and back on one scattered PIPE_BUFFER: the in-place windows alone, no texture and no staging (what a failure of the texture case is compared with)."""
        rid, runs = self.create(0, F_BUFFER, 16, nbytes, 1, nbytes)
        data = self.rng.randbytes(nbytes)
        self.guest.write(runs, 0, data)
        xfer = [rid, 0, 0, 0, 0, 0, 0, 0, nbytes, 1, 1, 0]
        if self.submit([cmd0(43, 13)] + xfer + [1]) != 0:
            raise RuntimeError('buffer %d TO_HOST refused' % n)
        for off, length in runs:
            os.pwrite(self.guest.fd, b'\0' * length, off)
        if self.submit([cmd0(43, 13)] + xfer + [2]) != 0:
            raise RuntimeError('buffer %d FROM_HOST refused' % n)
        got = self.guest.read(runs, 0, nbytes)
        self.planes += 1
        if got != data:
            self.bad += 1
            if not self.first:
                k = next(j for j in range(nbytes) if got[j] != data[j])
                self.first = 'buffer %d bytes in %d runs round trip %d: first bad byte %d (%d bad bytes)' % (nbytes, len(runs), n, k, sum(1 for a, b in zip(got, data) if a != b))
        self.release(rid, runs)

    def run(self):
        try:
            if self.args.clears:
                for n in range(self.args.frames):
                    for (w, h) in ((426, 320), (480, 360), (1898, 1029)):
                        for fmt, bind in ((F_RGB10, BIND_SPOTIFY_VIDEO), (F_RGB10, BIND_SAMPLER_VIEW | BIND_RENDER_TARGET), (F_RGBA8, BIND_SPOTIFY_VIDEO)):
                            self.clear_frame(w, h, fmt, bind, n)
                return
            if self.args.puts:
                for n in range(self.args.frames):
                    for (w, h) in ((426, 320), (480, 360), (1898, 1029), (640, 360), (1000, 562)):
                        for fmt, bind in ((F_RGB10, BIND_SPOTIFY_VIDEO), (F_RGBA8, BIND_SPOTIFY_VIDEO), (F_RGB10, BIND_SAMPLER_VIEW)):
                            self.vtest_frame(w, h, fmt, bind, n)
                return
            if self.args.buffers:
                for n in range(self.args.frames):
                    self.buffer_roundtrip(self.args.buffers, n)
                return
            sizes = [(640, 360), (854, 480), (426, 240), (1280, 720), (480, 270), (1000, 562), (320, 180), (426, 320), (480, 360)]
            if self.args.big:
                sizes.append((1920, 1080))
            kinds = ('i420', 'nv12', 'rgba', 'rgb10')
            if self.args.only:
                size, kind = self.args.only.split(':')
                sizes, kinds = [tuple(int(v) for v in size.split('x'))], (kind,)
            for n in range(self.args.frames):
                for (w, h) in sizes:
                    for kind in kinds:
                        self.frame(kind, w, h, n)
            if not self.conn.alive():
                self.errors.append('connection dead')
        except Exception as e:  # noqa: BLE001 - reported with the case
            self.errors.append(repr(e))
        finally:
            self.results.append(self)


def short_backing(path, guest, args):
    """Mesa gives every staged (not SHARED) texture a one-page backing (virgl_resource_create_front: alloc_size = 1, "this size is not passed to the host"; pf209: 201 of 201 such textures, never a
    partial attach).  A TRANSFER3D that names the texture's own bytes, which the guest never sends, must be refused whole and touch nothing beyond that page: the pages after it hold a
    sentinel, a read past the page would be a refusal that did not happen (TO_HOST) and a write past it would change the sentinel (FROM_HOST)."""
    c = Client(99, path, guest, args, [])          # its connection and submit(); never started as a thread
    base = RAM - (8 << 20)                         # outside every connection's share
    size = 2 << 20
    sentinel = b'\x5a' * size
    guest.write([(base, size)], 0, sentinel)
    rid = 900000
    if c.status(CREATE, [rid, 2, F_RGBA8, BIND_SAMPLER_VIEW, 256, 256, 1, 1, 0, 0, 0]) != 0 or c.status(ATTACH_RUNS, [rid, 1, 0, 1] + run_words([(base, PAGE)])) != 0:
        return False, 'could not create the 256x256 texture with a one-page backing'
    answers = []
    for name, direction in (('TO_HOST', 1), ('FROM_HOST', 2)):
        try:
            rc = c.submit([cmd0(43, 13), rid, 0, 0, 0, 0, 0, 0, 0, 256, 256, 1, 0, direction])      # 256x256 RGBA = 262144 bytes of a 4096-byte backing
        except Exception as e:  # noqa: BLE001 - gpud dying on it is not a refusal
            return False, 'the %s TRANSFER3D past the backing took the connection down (%r)' % (name, e)
        answers.append('%s -> %s' % (name, rc))
        if rc == 0:
            return False, 'a 262144-byte TRANSFER3D of a 4096-byte backing was accepted (%s)' % name
        if direction == 1:
            c = Client(98, path, guest, args, [])      # vrend latches a context error: the next case on a fresh connection
            c.status(CREATE, [rid + 1, 2, F_RGBA8, BIND_SAMPLER_VIEW, 256, 256, 1, 1, 0, 0, 0])
            if c.status(ATTACH_RUNS, [rid + 1, 1, 0, 1] + run_words([(base, PAGE)])) != 0:
                return False, 'could not create the second texture'
            rid += 1
    after = guest.read([(base, size)], 0, size)
    if after != sentinel:
        k = next(j for j in range(size) if after[j] != sentinel[j])
        return False, 'guest memory changed at +%d of the backing (%s)' % (k, ', '.join(answers))
    return True, '262144-byte TRANSFER3D of a 4096-byte backing refused both ways (%s), 2 MiB of guest memory around it untouched' % ', '.join(answers)

def run(exe, args):
    with tempfile.TemporaryDirectory(prefix='winevenus-video-upload-', dir=ROOT / 'build/gpud') as scratch:
        path = Path(scratch)
        guest = path / 'guest-ram'
        with open(guest, 'wb') as f:
            f.truncate(RAM)
        gfd = os.open(guest, os.O_RDWR)
        env = dict(os.environ)
        env['PS5WL_GPUD_TEST_VIRGL'] = '1'
        env.setdefault('EGL_PLATFORM', 'surfaceless')
        env.setdefault('VK_ICD_FILENAMES', '/usr/share/vulkan/icd.d/lvp_icd.json')
        log = open(path / 'gpud.log', 'w+')
        server = subprocess.Popen([str(exe), str(path / 'vtest'), str(path / 'render'), str(guest)], env=env, stderr=log)
        try:
            for _ in range(200):
                log.seek(0)
                if 'gpud inplace ready' in log.read():
                    break
                if server.poll() is not None:
                    log.seek(0)
                    raise RuntimeError('gpud exited before ready: ' + log.read())
                time.sleep(0.05)
            else:
                raise RuntimeError('gpud did not arm RAMMAP within 10 seconds')
            anchor = wire.Conn(path / 'vtest', 'video-upload-anchor', capset=2)
            anchor.send(GET_PARAM, [PARAM_ATTACH_RUNS])
            if anchor.recv(GET_PARAM, 2) != (1, 1):
                raise RuntimeError('ATTACH_RUNS is not armed')
            results = []
            g = Guest(gfd)
            clients = [Client(i, path / 'vtest', g, args, results) for i in range(args.ctxs)]
            start = time.time()
            for c in clients:
                c.start()
            for c in clients:
                c.join()
            sb_ok, sb_text = short_backing(path / 'vtest', g, args)
            print('SHORT_BACKING %s: %s' % ('ok' if sb_ok else 'FAIL', sb_text))
            planes = sum(c.planes for c in results)
            bad = sum(c.bad for c in results) + (0 if sb_ok else 1)
            for c in results:
                for line in [c.first] + c.errors:
                    if line:
                        print('%s: %s' % (c.name, line))
            print('VIDEO_UPLOAD planes=%d mismatching_planes=%d errors=%d ctxs=%d frames=%d seconds=%.1f' % (
                planes, bad, sum(len(c.errors) for c in results), args.ctxs, args.frames, time.time() - start))
            failed = bad > 0 or any(c.errors for c in results) or planes == 0
            elapsed = time.time() - start
            log.seek(0)
            res_lines = [x for x in log.read().splitlines() if x.startswith('gpud res ')]
            kinds, per_ctx = {}, {}
            for x in res_lines:
                kinds[x.split()[2]] = kinds.get(x.split()[2], 0) + 1
                key = (re.search(r' name=(\S+)', x).group(1), x.split()[2] + (re.search(r' class=(\S+)', x).group(1) if ' class=' in x else '') + ('/watch' if ' watch=1' in x or x.startswith('gpud res watch ') else ''))
                per_ctx[key] = per_ctx.get(key, 0) + 1
            op = 'op=TRANSFER3D' if args.buffers else 'op=COPY_TRANSFER3D'
            xfers = [x for x in res_lines if op in x]
            to_flags, from_flags = ('flags=', 'flags=') if args.buffers else ('flags=0x1', 'flags=0x3')   # COPY_TRANSFER3D: synchronized / synchronized + read from host
            trace_ok = args.puts or args.clears or (all(kinds.get(k) for k in ('create', 'attach', 'unref', 'xfer'))
                        and all(n <= (WATCH_BURST + WATCH_PER_S * (elapsed + 1) + 2 if k[1].endswith('/watch') else 32 + 4 * (elapsed + 1) + 2) for k, n in per_ctx.items())     # the bucket of a kind: a burst, then 4 a second (a watched texture's: 400, then 10)
                        and any('to-host' in x and to_flags in x and 'stride=' in x for x in xfers)
                        and any('from-host' in x and from_flags in x for x in xfers))
            print('gpud res lines: %s per connection and kind max %d; trace %s' % (kinds, max(per_ctx.values(), default=0), 'ok' if trace_ok else 'FAIL'))
            failed = failed or not trace_ok
            if args.control:
                print('control: %s' % ('mismatch found, as it must' if bad else 'FAIL: the control did not trigger a mismatch'))
                failed = not bad or not trace_ok
            if failed and not args.control:
                log.seek(0)
                print('gpud-host-inplace log (without the `gpud res` lines):\n' + '\n'.join(x for x in log.read().splitlines() if not x.startswith('gpud res '))[-6000:], file=sys.stderr)
            print('VTEST_VIDEO_UPLOAD_RESULT %s' % ('FAIL' if failed else 'PASS'))
            anchor.s.close()
            return 1 if failed else 0
        finally:
            server.terminate()
            try:
                server.wait(10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
            if sys.exc_info()[0]:
                log.seek(0)
                print('gpud-host-inplace log:\n' + log.read()[-3000:], file=sys.stderr)
            os.close(gfd)


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('gpud')
    ap.add_argument('--frames', type=int, default=3)
    ap.add_argument('--ctxs', type=int, default=3)
    ap.add_argument('--control', action='store_true')
    ap.add_argument('--hazard', action='store_true')
    ap.add_argument('--big', action='store_true', help='also 1920x1080')
    ap.add_argument('--reread', action='store_true', help='on a mismatch, read the texture again after 300 ms (late data or lost data)')
    ap.add_argument('--clears', action='store_true', help='instead of frames: a CLEAR into R10G10B10A2 / R8G8B8A8 textures (shared, scanout, render target) and a read-back of every texel')
    ap.add_argument('--puts', action='store_true', help='instead of frames: vtest TRANSFER_PUT / TRANSFER_GET round trips of whole textures at padded row pitches (the core\'s TRANSFER_TO_HOST_3D path)')
    ap.add_argument('--buffers', type=int, help='instead of frames: round trips of one scattered buffer of this many bytes (TRANSFER3D to the host and back)')
    ap.add_argument('--only', help='WxH:kind (i420, nv12, rgba): only that frame shape')
    a = ap.parse_args()
    raise SystemExit(run(Path(a.gpud).resolve(), a))
