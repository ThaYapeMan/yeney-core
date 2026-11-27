# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Wire and PCM parity for fixed fixtures recorded at core 0963d2b."""
import hashlib
import io
import os
from pathlib import Path
import subprocess
import tempfile
import wave

from fake_lms import ROOT as core, Session, pcm

fixtures = core / 'tests' / 'fixtures'
wire_events = {'DSCO', 'STMl', 'STMs', 'STMd'}
results = {}

def record_wire(name, follow_on):
    with Session(mode='queue') as session:
        source, _ = pcm(rate=8000, seconds=1601 / 8000)
        lms = session.lms
        lms.strm('s', session.source(source), rate=8000, autostart=0, threshold=16, transition=1)
        lms.wait('STMl')
        lms.strm('u')
        lms.wait('STMd')
        if follow_on:
            lms.strm('s', session.source(source), rate=8000, threshold=16)
            lms.wait('STMd')
        lms.wait('STMu')
        samples = session.data()
        result = {
            'wire': [p.get('event', p['op']) for p in lms.packets if p.get('event', p['op']) in wire_events],
            'frames': len(samples) // 8,
            'sha256': hashlib.sha256(samples).hexdigest(),
        }
        results[name] = result

def record_decode(name, codec, data, directory, convert=False):
    input_path = directory / 'input'
    output_path = directory / 'pcm'
    input_path.write_bytes(data)
    env = os.environ.copy()
    if convert:
        env['YENEY_TEST_DECIMATE'] = '1'
    result = subprocess.run(
        [core / 'decoder-test', codec, input_path, output_path],
        check=True, capture_output=True, text=True, env=env,
    )
    output = output_path.read_bytes()
    results[name] = {
        'frames': len(output) // 8,
        'sha256': hashlib.sha256(output).hexdigest(),
        'decoder_summary': result.stdout.strip().splitlines()[-2:],
    }

record_wire('whole', False)
record_wire('gapless', True)

with tempfile.TemporaryDirectory(prefix='deliver-02-parity-') as temporary:
    directory = Path(temporary)
    for name, codec, fixture in (
        ('FLAC16', 'f', 'flac-16-2.flac'),
        ('FLAC24', 'f', 'flac-24-2.flac'),
        ('ALAC', 'l', 'queue-alac-regular.m4a'),
        ('seek', 'l', 'queue-alac-seek.m4a'),
        ('final_partial_block', 'l', 'queue-alac-short.m4a'),
    ):
        record_decode(name, codec, (fixtures / fixture).read_bytes(), directory)
    for name, rate, frames, convert in (('WAV', 44100, 4099, False), ('converted96', 96000, 16391, True)):
        wave_data = io.BytesIO()
        with wave.open(wave_data, 'wb') as wav:
            wav.setparams((2, 2, rate, 0, 'NONE', 'not compressed'))
            wav.writeframes(pcm(rate=rate, seconds=frames / rate)[0])
        record_decode(name, 'p', wave_data.getvalue(), directory, convert=convert)

baseline_wire = {
    'whole': ['DSCO', 'STMl', 'STMs', 'STMd'],
    'gapless': ['DSCO', 'STMl', 'STMs', 'STMd', 'DSCO', 'STMs', 'STMd'],
}
baseline_pcm = {
    'whole': (1601, '0c664bfbd913a433e977982c4070403987961952ad48e57c22c80be5553031f1'),
    'gapless': (3202, 'cd2da03646fbe3fb06b25afacedce27c51ab6df01ede044cc8b3bb343563ec0d'),
    'FLAC16': (18000, '36ad99d48cc7ed19cb64ac94ebaa3dced9878a8e92aa2f553d94aebc80a85820'),
    'FLAC24': (18000, '0b3c12fedd721eebead4ebf55898bcc3a7bbb687bb78a0499586319bdfaa76f6'),
    'ALAC': (12017, '97fdcc7ed2c2fd3bd3bbf047ecd870b8f65407a3226a1831e756f8c9e9f025c5'),
    'seek': (7921, 'c3f6fc4068e96e3199afe184e4b7870d3ea4783879f6f674e41a1ada2f414c71'),
    'final_partial_block': (7921, '115a226b1460ea7a06321f720ea0742d4f0c23095f0edcaa884678aec82a4f45'),
    'WAV': (4099, 'cc435a0f1089df11a68158e40ebc9e53f997fedc59ff77d5e0535a8b1ee28f80'),
    'converted96': (8196, 'fa386f7119d238ca40819b98d9133ed809f8dd062ef6a15cf67e447f0091729e'),
}
for case, expected in baseline_wire.items():
    actual = results[case]['wire']
    assert actual == expected, (case, actual, expected)
    print(f'PASS baseline status order: {case} {" ".join(actual)}')
for case, expected in baseline_pcm.items():
    actual = results[case]
    assert (actual['frames'], actual['sha256']) == expected, (case, actual, expected)
    print(f'PASS baseline PCM: {case} frames={actual["frames"]} sha256={actual["sha256"]}')
