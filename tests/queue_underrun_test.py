# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Queue starvation with an independent renderer and explicit positions."""
import os
from pathlib import Path
import signal
import struct
import subprocess
import tempfile
import threading
import time
import unittest

from fake_lms import HTTP, LMS, ROOT


class Renderer:
    def __init__(self, folder):
        self.position = Path(folder) / 'position'
        self.lms = LMS()
        self.sources = []
        self.serial = 0
        self.process = subprocess.Popen([
            str(ROOT / 'test-speaker'), str(self.lms.listener.getsockname()[1]),
            str(self.position),
        ], env={**os.environ, 'YENEY_TEST_REMOTE': '1'}, stdout=subprocess.DEVNULL)

    def source(self, **options):
        body = struct.pack('<hh', 100, -100) * 8000
        source = HTTP(body, **options)
        self.sources.append(source)
        return source

    def report(self, milliseconds, state='r'):
        self.serial += 1
        pending = self.position.with_suffix('.next')
        pending.write_text(f'{self.serial} {milliseconds} {state}\n')
        pending.replace(self.position)

    def events(self, after=0):
        return [packet.get('event') for packet in self.lms.packets[after:]]

    def close(self):
        self.process.send_signal(signal.SIGTERM)
        self.process.wait(3)
        self.lms.close()
        for source in self.sources:
            source.close()


class QueueUnderrun(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix='queue-underrun-')
        self.addCleanup(folder.cleanup)
        self.renderer = Renderer(folder.name)
        self.addCleanup(self.renderer.close)
        self.lms = self.renderer.lms
        self.lms.accept()

    def start_intact_row(self):
        self.lms.strm('s', self.renderer.source(), rate=8000)
        self.lms.wait('DSCO')
        self.renderer.report(0)
        self.lms.wait('STMs')
        self.lms.wait('STMd')
        # The reported submitted cursor is exhausted, while the remote
        # renderer owns the complete, currently playing row independently.
        self.renderer.report(1000)
        self.lms.timer()
        return len(self.lms.packets)

    def test_successor_body_delay(self):
        mark = self.start_intact_row()
        release = threading.Event()
        successor = self.renderer.source(first=0, release=release)
        started = time.monotonic()
        self.lms.strm('s', successor, rate=8000)
        timer = threading.Timer(max(0, started + .025 - time.monotonic()), release.set)
        timer.start()
        try:
            self.lms.wait('DSCO')
        finally:
            timer.cancel()
            timer.join()
        self.lms.timer()
        self.assertNotIn('STMo', self.renderer.events(mark))

    def test_stalled_successor_keeps_speaker_confirmed_end(self):
        mark = self.start_intact_row()
        successor = self.renderer.source(first=0, release=threading.Event())
        self.lms.strm('s', successor, rate=8000)
        self.lms.wait('STMh')
        self.lms.timer()
        self.renderer.report(1000, 's')
        self.lms.wait('STMu')
        self.lms.timer()
        events = self.renderer.events(mark)
        self.assertNotIn('STMo', events)
        self.assertEqual(events.count('STMs'), 0)
        self.assertEqual(events.count('STMu'), 1)

    def test_incomplete_sounding_row_reports_starvation_once(self):
        release = threading.Event()
        source = self.renderer.source(first=800 * 4, release=release)
        self.lms.rebuffer_delay = .2
        self.lms.strm('s', source, rate=8000)
        self.renderer.report(0)
        self.lms.wait('STMs')
        self.lms.timer()
        self.assertNotIn('STMo', self.renderer.events())
        self.renderer.report(100)
        self.lms.wait('STMo')
        self.renderer.report(100, 'p')
        self.lms.wait('STMp')
        release.set()
        self.lms.wait('DSCO')
        deadline = time.monotonic() + 2
        while self.lms.rebuffer_commands != ['p', 'u'] and time.monotonic() < deadline:
            self.lms.timer()
        self.assertEqual(self.lms.rebuffer_commands, ['p', 'u'])
        self.renderer.report(100)
        self.lms.wait('STMr')
        if 'STMd' not in self.renderer.events():
            self.lms.wait('STMd')
        self.assertEqual(self.renderer.events().count('STMo'), 1)


if __name__ == '__main__':
    unittest.main()
