from concurrent.futures import ThreadPoolExecutor
from http.client import HTTPConnection
import io
import json
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory
import threading
import unittest
from unittest.mock import patch

from tools import home_hub


SOURCE = 'https://cache.libria.fun/{}.mp4'
VIEWER = 'a' * 32
SECOND = 'b' * 32


class HubJobTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(TemporaryDirectory()))
        self.hub = home_hub.Hub(self.root, b'', self.encode, mode='open', workers=1)
        self.pool = self.enterContext(ThreadPoolExecutor(4))
        self.server = self.enterContext(home_hub.Server(('127.0.0.1', 0), home_hub.Handler))
        self.server.hub = self.hub
        self.pool.submit(self.server.serve_forever, poll_interval=0.02)
        self.addCleanup(self.server.shutdown)
        self.encoded = threading.Event()
        self.finish = threading.Event()
        self.addCleanup(self.hub.shutdown)
        self.addCleanup(self.finish.set)

    def encode(self, args, should_stop):
        path = Path(args[-1])
        path.write_bytes(b'#EXTM3U\n')
        for i in range(2):
            (path.parent / f'segment{i:05d}.ts').write_bytes(b'segment')
        self.encoded.set()
        return self.finish.wait(5)

    def request(self, identity, name, **headers):
        connection = HTTPConnection(*self.server.server_address, timeout=2)
        try:
            connection.request('POST' if name == 'cancel' else 'GET', f'/jobs/{identity}/{name}', headers=headers)
            response = connection.getresponse()
            return response.status, response.read()
        finally:
            connection.close()

    def test_encoder_errors_use_fixed_categories(self):
        reasons = {}
        home_hub.read_encoder_errors(io.BytesIO(
            b'Failed to resolve hostname private.invalid\nConnection timed out\n'
            b'Connection refused https://private.invalid/media?token=private\n'), reasons)
        self.assertEqual(set(reasons.values()), {'upstream timeout', 'upstream DNS error',
                                                 'upstream connection error'})

    def test_duration_metadata_is_bounded_and_contains_no_upstream_text(self):
        path = self.root / 'duration-ms'
        home_hub.record_duration(self.root, b'  Duration: 00:24:13.37, start: 1.4, private-url')
        self.assertEqual(path.read_text(), '1453370')
        for line in (b'Duration: N/A', b'Duration: 25:00:00.00,', b'Duration: 00:99:00.00,'):
            path.unlink(missing_ok=True)
            home_hub.record_duration(self.root, line)
            self.assertFalse(path.exists())

    def test_first_segment_serves_progressive_playlist_with_duration(self):
        _, identity = self.hub.submit(SOURCE.format(1), VIEWER)
        self.assertTrue(self.encoded.wait(2))
        folder = self.root / identity
        (folder / 'segment00001.ts').unlink()
        (folder / 'index.m3u8').write_bytes(b'#EXTM3U\n#EXTINF:1.001,\nsegment00000.ts\n')
        home_hub.record_duration(folder, b'Duration: 00:24:00.00, start: 0')
        self.assertEqual(self.request(identity, 'index.m3u8')[0], 503)
        status, body = self.request(identity, 'index.m3u8', **{'X-Hikari-Progressive': '1'})
        self.assertEqual(status, 200)
        self.assertIn(b'#EXT-X-HIKARI-DURATION:1440000\n', body)
        self.assertEqual(self.request(identity, 'segment00000.ts')[0], 503)
        self.assertEqual(self.request(identity, 'segment00000.ts', **{'X-Hikari-Progressive': '1'}),
                         (200, b'segment'))

    def test_startup_logs_only_first_playlist_and_no_capabilities(self):
        source = SOURCE.format(1) + '?token=private'
        with patch('builtins.print') as output:
            status, identity = self.hub.submit(source, VIEWER)
            self.assertEqual(status, 200)
            self.assertTrue(self.encoded.wait(2))
            for _ in range(2):
                status, _ = self.request(identity, 'index.m3u8', **{'X-Hikari-Progressive': '1'})
                self.assertEqual(status, 200)
            log = '\n'.join(call.args[0] for call in output.call_args_list)
            self.assertEqual(log.count('first playlist opened'), 1)
            self.assertIn('in queue', log)
            for secret in ('private', identity, VIEWER):
                self.assertNotIn(secret, log)

    def hold_cleanup(self, target):
        entered = threading.Event()
        release = threading.Event()
        original = shutil.rmtree

        def slow(path, *args, **kwargs):
            if path == self.root / target:
                entered.set()
                if not release.wait(8):
                    raise TimeoutError('cleanup did not resume')
            return original(path, *args, **kwargs)

        self.enterContext(patch.object(shutil, 'rmtree', side_effect=slow))
        self.addCleanup(release.set)
        return entered, release

    @unittest.skipUnless(shutil.which('ffmpeg') and shutil.which('ffprobe'), 'requires FFmpeg and ffprobe')
    def test_shared_stream_decodes_after_one_viewer_leaves(self):
        # Keep the actual output options. A synthetic input avoids CDN and account access.
        def encode(args, should_stop):
            if not self.finish.wait(5):
                return False
            inputs = ['-nostdin', '-hide_banner', '-loglevel', 'error', '-f', 'lavfi', '-i',
                      'testsrc2=size=640x360:rate=24:duration=4[out0];anullsrc=r=44100:cl=stereo:d=4[out1]']
            return home_hub.process_encoder('ffmpeg')(inputs + args[args.index('-map'):], should_stop)

        self.hub.encode = encode
        status, identity = self.hub.submit(SOURCE.format(1), VIEWER)
        self.assertEqual(status, 200)
        self.assertEqual(self.hub.submit(SOURCE.format(1), SECOND), (200, identity))
        self.assertEqual(self.hub.cancel(identity, VIEWER), 200)
        worker = self.hub.workers[identity]
        self.finish.set()
        worker.join(15)
        self.assertFalse(worker.is_alive())
        status, playlist = self.request(identity, 'index.m3u8')
        self.assertEqual(status, 200)
        self.assertIn(b'#EXT-X-ENDLIST', playlist)
        segments = []
        for name in playlist.decode().splitlines():
            if name.endswith('.ts'):
                status, data = self.request(identity, name)
                self.assertEqual(status, 200)
                segments.append(data)
        self.assertGreaterEqual(len(segments), 2)
        media = b''.join(segments)
        probe = subprocess.run(['ffprobe', '-v', 'error', '-of', 'json', '-show_entries',
                                'stream=codec_name,width,height,profile,sample_rate', 'pipe:0'],
                               input=media, stdout=subprocess.PIPE, timeout=10, check=True)
        video, audio = json.loads(probe.stdout)['streams']
        self.assertEqual((video['codec_name'], video['width'], video['height']), ('h264', 480, 270))
        self.assertIn(video['profile'], ('Baseline', 'Constrained Baseline'))
        self.assertEqual((audio['codec_name'], audio['profile'], audio['sample_rate']), ('aac', 'LC', '44100'))
        # Only the first AAC frame per PES has a file position. The PSP feeds
        # audio as the TS arrives, so a valid stream can still starve playback.
        packets = subprocess.run(['ffprobe', '-v', 'error', '-select_streams', 'a:0',
                                  '-show_entries', 'packet=pos,pts_time', '-of', 'json', 'pipe:0'],
                                 input=media, stdout=subprocess.PIPE, timeout=10, check=True)
        starts = [float(p['pts_time']) for p in json.loads(packets.stdout)['packets'] if 'pos' in p]
        self.assertGreater(len(starts), 1)
        self.assertLess(max(b - a for a, b in zip(starts, starts[1:])), 0.05)
        subprocess.run(['ffmpeg', '-v', 'error', '-xerror', '-i', 'pipe:0', '-f', 'null', '-'],
                       input=media, timeout=10, check=True)

    def test_failed_worker_start_does_not_consume_a_slot(self):
        with patch.object(threading.Thread, 'start', side_effect=RuntimeError):
            _, failed = self.hub.submit(SOURCE.format(1), VIEWER)
        self.assertEqual(self.request(failed, 'index.m3u8'), (502, b''))
        self.assertFalse(self.hub.workers)
        status, retry = self.hub.submit(SOURCE.format(1), VIEWER)
        self.assertEqual(status, 200)
        self.assertNotEqual(retry, failed)
        self.assertTrue(self.encoded.wait(2))

    def fill_cache(self):
        ids = [f'{i:032x}' for i in range(6)]
        for i, identity in enumerate(ids):
            directory = self.root / identity
            directory.mkdir()
            (directory / 'segment00000.ts').write_bytes(b'segment')
            self.hub.jobs[identity] = home_hub.Job(SOURCE.format(i), state='ready',
                                                   viewers={VIEWER} if i else set())
        return ids

    def test_shutdown_waits_for_cleanup_and_wakes_submitters(self):
        ids = self.fill_cache()
        entered, release = self.hold_cleanup(ids[0])
        evicting = self.pool.submit(self.hub.submit, SOURCE.format('new'), VIEWER)
        self.assertTrue(entered.wait(2))
        waiting = threading.Event()
        wait = self.hub.slots.wait

        def signal_wait(*args, **kwargs):
            waiting.set()
            return wait(*args, **kwargs)

        with patch.object(self.hub.slots, 'wait', side_effect=signal_wait):
            other = self.pool.submit(self.hub.submit, SOURCE.format('other'), SECOND)
            self.assertTrue(waiting.wait(2))
            self.assertEqual(len(list(self.root.iterdir())), 6)
            shutdown = self.pool.submit(self.hub.shutdown)
            self.assertEqual(other.result(2), (503, None))
            self.assertFalse(shutdown.done())
            release.set()
            shutdown.result(2)
        self.assertEqual(evicting.result(2), (503, None))
        self.assertFalse(self.hub.retiring)
        self.assertFalse(self.hub.workers)
        self.assertFalse((self.root / ids[0]).exists())

    def test_eviction_does_not_block_other_viewers(self):
        ids = self.fill_cache()
        entered, release = self.hold_cleanup(ids[0])
        new = self.pool.submit(self.hub.submit, SOURCE.format('new'), VIEWER)
        self.assertTrue(entered.wait(2))
        self.assertEqual(self.request(ids[1], 'cancel', **{'X-Hikari-Viewer': VIEWER}), (200, b''))
        self.assertEqual(self.request(ids[2], 'segment00000.ts', Range='bytes=3-'), (206, b'ment'))
        self.assertEqual(self.request(ids[0], 'segment00000.ts'), (404, b''))
        shared = self.pool.submit(self.hub.submit, SOURCE.format(2), SECOND)
        self.assertEqual(shared.result(2), (200, ids[2]))
        same = self.pool.submit(self.hub.submit, SOURCE.format('new'), SECOND)
        release.set()
        self.assertEqual(new.result(2), same.result(2))
        self.assertEqual(new.result()[0], 200)
        self.assertEqual(self.hub.jobs[new.result()[1]].viewers, {VIEWER, SECOND})
        self.assertEqual(set(self.hub.jobs), {path.name for path in self.root.iterdir()})
        self.assertEqual(len(self.hub.jobs), 6)
        self.assertIn(ids[1], self.hub.jobs)

    def test_cancel_queued_job_keeps_active_stream_available(self):
        _, active = self.hub.submit(SOURCE.format(1), VIEWER)
        self.assertTrue(self.encoded.wait(2))
        _, queued = self.hub.submit(SOURCE.format(2), SECOND)
        entered, release = self.hold_cleanup(queued)
        cancel = self.pool.submit(self.hub.cancel, queued, SECOND)
        self.assertTrue(entered.wait(2))
        self.assertEqual(self.request(queued, 'index.m3u8'), (404, b''))
        self.assertEqual(self.request(active, 'segment00000.ts', **{'X-Hikari-Progressive': '1'}), (200, b'segment'))
        release.set()
        self.assertEqual(cancel.result(2), 200)
        self.assertFalse((self.root / queued).exists())

    def test_cancel_running_job_starts_next_before_cleanup_finishes(self):
        status, first = self.hub.submit(SOURCE.format(1), VIEWER)
        self.assertEqual(status, 200)
        self.assertTrue(self.encoded.wait(2))
        self.assertEqual(self.hub.submit(SOURCE.format(1), SECOND), (200, first))
        self.assertEqual(self.hub.cancel(first, VIEWER), 200)
        self.assertFalse(self.hub.jobs[first].cancelled.is_set())
        self.assertEqual(self.request(first, 'index.m3u8'), (503, b''))
        self.assertEqual(self.request(first, 'index.m3u8', **{'X-Hikari-Progressive': '1'}), (200, b'#EXTM3U\n'))
        _, next_job = self.hub.submit(SOURCE.format(2), VIEWER)
        self.assertEqual(self.request(next_job, 'index.m3u8'), (503, b''))
        _, queued = self.hub.submit(SOURCE.format(3), VIEWER)
        self.assertEqual(self.hub.submit(SOURCE.format(4), VIEWER), (429, None))
        self.assertEqual(self.hub.cancel(queued, VIEWER), 200)
        self.assertFalse((self.root / queued).exists())
        entered, release = self.hold_cleanup(first)
        first_worker = self.hub.workers[first]
        self.encoded.clear()
        self.assertEqual(self.hub.cancel(first, SECOND), 200)
        self.finish.set()
        self.assertTrue(entered.wait(2))
        self.assertTrue(self.encoded.wait(2))
        with self.hub.lock:
            worker = self.hub.workers.get(next_job)
        if worker:
            worker.join(2)
        self.assertEqual(self.request(first, 'index.m3u8'), (404, b''))
        self.assertEqual(self.request(next_job, 'segment00000.ts'), (200, b'segment'))
        release.set()
        first_worker.join(2)
        self.assertFalse((self.root / first).exists())
