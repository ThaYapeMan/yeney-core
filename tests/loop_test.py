# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Exercise threaded and socket wakeups without using elapsed time as a verdict."""
from dataclasses import dataclass
import os
import struct
import time
from threading import Event
from unittest.mock import patch

from fake_lms import Session


@dataclass(frozen=True)
class Loop:
    rounds: int
    productive: int
    waits_with_work: int
    socket_wakeups: int
    worker_wakeups: int
    deadlines: int
    interruptions: int


def checkpoint(session, stamp):
    log = session.base.with_suffix('.log').read_text().splitlines()
    matching = [row.split()[2:] for row in log if row.startswith(f'loop {stamp} ')]
    assert len(matching) == 1, f'expected one loop checkpoint for {stamp}, found {len(matching)}'
    return Loop(*(int(x) for x in matching[0]))


def assert_event_bound(before, after):
    rounds = after.rounds - before.rounds
    events = (after.socket_wakeups - before.socket_wakeups
              + after.worker_wakeups - before.worker_wakeups
              + after.deadlines - before.deadlines
              + after.interruptions - before.interruptions)
    productive = after.productive - before.productive
    assert rounds <= events + productive + 1, (before, after)
    return rounds, events, productive


with patch.dict(os.environ, {'YENEY_TEST_LOOP': '1'}):
    with Session() as session:
        session.lms.timer(101)
        time.sleep(.2)  # Give an unconditional idle poll a chance to turn.
        session.lms.timer(102)
        idle = assert_event_bound(checkpoint(session, 101), checkpoint(session, 102))
        assert idle[0] <= 3 and idle[2] == 0, idle
        assert checkpoint(session, 101).deadlines == checkpoint(session, 102).deadlines
        print(f'PASS idle loop: rounds={idle[0]} limit=3, no deadline while connected and idle')

        source = session.source(struct.pack('<hh', 100, -100) * 8000 * 4)
        session.lms.strm('s', source, rate=8000)
        started = False
        decoded = False
        while not (started and decoded):
            packet = session.lms.read()
            started |= packet.get('event') == 'STMs'
            decoded |= packet.get('event') == 'STMd'
        session.lms.timer(103)
        time.sleep(.2)
        session.lms.timer(104)
        steady = assert_event_bound(checkpoint(session, 103), checkpoint(session, 104))
        assert steady[2] == 0, steady
        assert checkpoint(session, 104).deadlines > checkpoint(session, 103).deadlines
        print(f'PASS steady play loop: rounds={steady[0]} event_bound={steady[1] + 1}')
        session.lms.wait('STMu')
        assert len(session.data()) == 8000 * 4 * 8
        stats = checkpoint(session, 0)
        assert stats.waits_with_work == 0 and stats.productive > 0, stats
        print(f'PASS whole track: timed_waits_with_work={stats.waits_with_work} '
              f'productive_rounds={stats.productive}')

    with Session(mode='queue') as session:
        pcm = struct.pack('<hh', 100, -100) * 8000 * 12
        # Hold the HTTP suffix so the fixture controls where the command lands.
        release = Event()
        source = session.source(pcm, first=len(pcm) // 2, release=release)
        session.lms.strm('s', source, rate=8000)
        session.lms.wait('STMs')
        answer = session.lms.timer(105)
        assert 0 < answer['received'] < len(pcm), answer
        release.set()
        session.lms.wait('STMd')
        assert checkpoint(session, 105).productive > 0
        print(f'PASS control during production: answer received_at_bytes={answer["received"]} '
              f'whole_track_bytes={len(pcm)}')

with patch.dict(os.environ, {'YENEY_TEST_NATIVE_EOF': '1'}), Session(mode='queue') as session:
    release = Event()
    source = session.source(bytes(8000 * 4), first=8192, release=release)
    session.lms.strm('s', source, rate=8000)
    session.lms.wait('STMs')
    assert not any(line.startswith('decode-complete ')
                   for line in session.base.with_suffix('.events').read_text().splitlines())
    release.set()
    session.lms.wait('STMd')
    order = [p.get('event', p['op']) for p in session.lms.packets]
    assert order.index('DSCO') < order.index('STMd'), order
    assert len(session.data()) == 8000 * 8
    print('PASS native decoder: held LMS body delays sealing; DSCO precedes STMd; 8000 frames')
