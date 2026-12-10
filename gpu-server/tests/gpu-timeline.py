#!/usr/bin/env python3
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import runpy
import socket
import sys
import tempfile
from threading import Event, Thread
import unittest
from unittest.mock import patch
import zlib

TIMELINE = runpy.run_path(Path(__file__).resolve().parents[2] / 'tools/gpu-timeline.py')
COLLECTOR = runpy.run_path(Path(__file__).resolve().parents[2] / 'tools/gpu-capture.py')
CPU = ('P5TL1\t1010\t100000\t1030\t3\t2\n'
       '1000\t1120\t1234567890000000\tS\t7\t5\tSUBMIT_CMD2\n'
       '1040\t1080\t1234567890000000\tA\t0\t0\tvkQueueSubmit\n'
       '1140\t0\t1234567890000000\tR\t0\t0\tunfinished\n')
FRAMES = [{'frame': 0, 'batches': [{'events': [
    {'event': 'radv_begin_cmd_buffer', 'time_ns': '100000', 'params': {}},
    {'event': 'radv_begin_Draw', 'time_ns': '101000', 'params': {'vertex_count': 3}},
    {'event': 'radv_end_Draw', 'time_ns': '102000', 'params': {}},
    {'event': 'radv_end_cmd_buffer', 'time_ns': '104000', 'params': {}},
]}]}]


class TimelineTest(unittest.TestCase):
    def test_merge_tsc_gpu_and_guest(self):
        with tempfile.TemporaryDirectory() as tmp:
            cpu = Path(tmp) / 'capture.cpu'
            gpu = Path(tmp) / 'capture.gpu.json'
            cpu.write_text(CPU)
            gpu.write_text(json.dumps(FRAMES))
            frames = TIMELINE['gpu_frames'](gpu)
            self.assertEqual(frames, FRAMES)
            kwin = (['200.000003 ioctl(18</dev/dri/card0>, DRM_IOCTL_VIRTGPU_WAIT, 0) = 0 <0.000047>'],
                    200_000_000_000, 1000)
            merged = TIMELINE['trace_events'](TIMELINE['cpu_trace'](cpu), frames, 1000, kwin)
            by_name = {e['name']: e for e in merged['traceEvents'] if e['ph'] != 'M'}
            self.assertEqual(by_name['SUBMIT_CMD2']['dur'], 120)
            self.assertEqual(by_name['vkQueueSubmit']['ts'], 40)
            self.assertEqual(by_name['cmd_buffer']['ts'], 20)
            self.assertEqual(by_name['Draw']['dur'], 1)
            self.assertEqual(by_name['Draw']['args']['vertex_count'], 3)
            self.assertEqual(by_name['DRM_IOCTL_VIRTGPU_WAIT']['dur'], 47)
            self.assertEqual(by_name['GPU/CPU clock calibration']['args'],
                             {'uncertainty_us': 10, 'cpu_dropped': 2, 'cpu_open_scopes': 1})
            self.assertNotIn('unfinished', by_name)

    def test_refuse_incomplete_and_unaligned(self):
        with tempfile.TemporaryDirectory() as tmp:
            cpu = Path(tmp) / 'capture.cpu'
            gpu = Path(tmp) / 'capture.gpu.json'
            cpu.write_text(CPU.replace('100000\t1030', '0\t1030', 1))
            with self.assertRaisesRegex(ValueError, 'calibration missing'):
                TIMELINE['cpu_trace'](cpu)
            gpu.write_text(json.dumps(FRAMES)[:-3])
            with self.assertRaisesRegex(ValueError, 'incomplete'):
                TIMELINE['gpu_frames'](gpu)

    def test_ack_artifacts_and_checksum(self):
        def lines(kind, data):
            zipped = zlib.compress(data)
            pieces = [zipped[i:i + 41] for i in range(0, len(zipped), 41)]
            prefix = f'[22 ms] compositor info: gpu timeline artifact id=9.1 kind={kind}'
            yield f'{prefix} begin bytes={len(data)}'
            for seq, piece in enumerate(pieces):
                yield f'{prefix} chunk seq={seq} data={piece.hex()}'
            yield f'{prefix} end chunks={len(pieces)} crc32={zlib.crc32(data):08x}'

        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            path = out / 'ack'
            records = [*lines('cpu', CPU.encode()), *lines('gpu', json.dumps(FRAMES).encode())]
            path.write_text(''.join(f'14 PHASE3_ACK sys-buf off=0 len={len(line)} {line.encode().hex()}\n'
                                    for line in records))
            cpu, gpu = TIMELINE['extract_ack'](path, '9.1', out)
            self.assertEqual(cpu.read_text(), CPU)
            self.assertEqual(json.loads(gpu.read_text()), FRAMES)
            path.write_text('\n'.join(records[:-1] + [records[-1][:-8] + '00000000']))
            with self.assertRaisesRegex(ValueError, 'checksum mismatch'):
                TIMELINE['extract_ack'](path, '9.1', out)
            path.write_text('\n'.join(records[:1] + records[2:]))
            with self.assertRaisesRegex(ValueError, 'missing chunk 0'):
                TIMELINE['extract_ack'](path, '9.1', out)


class CollectorTest(unittest.TestCase):
    def test_cpu_and_gpu_raw_streams(self):
        servers = [socket.socket(), socket.socket()]
        for server in servers:
            server.bind(('127.0.0.1', 0))
            server.listen(1)
        COLLECTOR['PORTS'].update(cpu=servers[0].getsockname()[1],
                                  gpu=servers[1].getsockname()[1])
        payloads = (CPU.encode(), json.dumps(FRAMES).encode())

        def serve(server, payload):
            with server:
                peer, _ = server.accept()
                with peer:
                    peer.sendall(payload)

        threads = [Thread(target=serve, args=(s, data)) for s, data in zip(servers, payloads)]
        for thread in threads:
            thread.start()
        with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(max_workers=2) as workers:
            cancel = Event()
            paths = [Path(tmp) / 'capture.cpu', Path(tmp) / 'capture.gpu.json']
            jobs = [workers.submit(COLLECTOR['collect'], '127.0.0.1', kind, path, cancel)
                    for kind, path in zip(('cpu', 'gpu'), paths)]
            for job in jobs:
                job.result(timeout=3)
            self.assertEqual([path.read_bytes() for path in paths], list(payloads))
        for thread in threads:
            thread.join(timeout=3)
            self.assertFalse(thread.is_alive())

    def test_other_stream_failure_cancels_idle_receiver(self):
        server = socket.socket()
        server.bind(('127.0.0.1', 0))
        server.listen(1)
        server.settimeout(2)
        COLLECTOR['PORTS']['cpu'] = server.getsockname()[1]
        failed = socket.socket()
        failed.bind(('127.0.0.1', 0))
        COLLECTOR['PORTS']['gpu'] = failed.getsockname()[1]
        failed.close()

        def hold_receiver():
            with server:
                try:
                    peer, _ = server.accept()
                except socket.timeout:
                    return
                with peer:
                    peer.settimeout(2)
                    try:
                        peer.recv(1)
                    except socket.timeout:
                        pass

        thread = Thread(target=hold_receiver)
        thread.start()
        with tempfile.TemporaryDirectory() as tmp:
            args = ['gpu-capture.py', '127.0.0.1', '--timeline', str(Path(tmp) / 'capture')]
            with patch.object(sys, 'argv', args), self.assertRaises(OSError):
                COLLECTOR['main']()
        thread.join(timeout=3)
        self.assertFalse(thread.is_alive())


if __name__ == '__main__':
    unittest.main()
